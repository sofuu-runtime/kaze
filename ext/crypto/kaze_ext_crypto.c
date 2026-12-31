/* kaze_ext_crypto.c -- AEAD + Ed25519 via libsodium or OpenSSL. */
#include "kaze_ext_crypto.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef KAZE_HAVE_SODIUM
#include <sodium.h>
#endif
#ifdef KAZE_HAVE_OPENSSL
#include <openssl/evp.h>
#include <openssl/rand.h>
#endif

static kz_kir_ext_fn g_prev = NULL;

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int hex_decode(const char *s, unsigned char *out, size_t cap, size_t *n)
{
    size_t i, len;
    if (!s) return 0;
    len = strlen(s);
    if (len % 2 != 0 || len / 2 > cap) return 0;
    for (i = 0; i < len; i += 2) {
        int hi = hex_nibble(s[i]), lo = hex_nibble(s[i + 1]);
        if (hi < 0 || lo < 0) return 0;
        out[i / 2] = (unsigned char)((hi << 4) | lo);
    }
    *n = len / 2;
    return 1;
}

static KzKirVal hex_encode(const unsigned char *p, size_t n)
{
    static const char *hex = "0123456789abcdef";
    char *buf = (char *)malloc(n * 2 + 1);
    size_t i;
    KzKirVal v;
    if (!buf) return kz_kir_str("");
    for (i = 0; i < n; i++) {
        buf[i * 2] = hex[p[i] >> 4];
        buf[i * 2 + 1] = hex[p[i] & 15];
    }
    buf[n * 2] = 0;
    v = kz_kir_str(buf);
    free(buf);
    return v;
}

static int crypto_ready(void)
{
#ifdef KAZE_HAVE_SODIUM
    return sodium_init() >= 0;
#elif defined(KAZE_HAVE_OPENSSL)
    return 1;
#else
    return 0;
#endif
}

static int crypto_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "crypto_", 7) != 0 || strcmp(name, "crypto_eq") == 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    if (!crypto_ready()) {
        kz_ext_recover("E_EXT_CRYPTO_UNAVAILABLE");
        *out = kz_kir_str("");
        return 1;
    }
    if (strcmp(name, "crypto_available") == 0) {
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "crypto_aead_seal") == 0 && nargs >= 3) {
        unsigned char key[32], nonce[12], pt[4096], ct[4096 + 16];
        size_t kn = 0, nn = 0, pn = 0;
        const char *ptxt = kz_ext_cstr(args[2]);
        if (!hex_decode(kz_ext_cstr(args[0]), key, sizeof key, &kn) || kn != 32 ||
            !hex_decode(kz_ext_cstr(args[1]), nonce, sizeof nonce, &nn) || nn != 12) {
            kz_ext_recover("E_EXT_CRYPTO_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        pn = ptxt ? strlen(ptxt) : 0;
        if (pn > sizeof pt) {
            kz_ext_recover("E_EXT_CRYPTO_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        if (pn) memcpy(pt, ptxt, pn);
#ifdef KAZE_HAVE_SODIUM
        {
            unsigned long long clen = 0;
            if (crypto_aead_chacha20poly1305_ietf_encrypt(ct, &clen, pt, pn, NULL, 0, NULL, nonce, key) != 0) {
                kz_ext_recover("E_EXT_CRYPTO_FAIL");
                *out = kz_kir_str("");
                return 1;
            }
            *out = hex_encode(ct, (size_t)clen);
            return 1;
        }
#else
        {
            EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
            int len = 0, total = 0;
            if (!ctx || EVP_EncryptInit_ex(ctx, EVP_chacha20_poly1305(), NULL, key, nonce) != 1 ||
                EVP_EncryptUpdate(ctx, ct, &len, pt, (int)pn) != 1) {
                if (ctx) EVP_CIPHER_CTX_free(ctx);
                kz_ext_recover("E_EXT_CRYPTO_FAIL");
                *out = kz_kir_str("");
                return 1;
            }
            total = len;
            if (EVP_EncryptFinal_ex(ctx, ct + total, &len) != 1) {
                EVP_CIPHER_CTX_free(ctx);
                kz_ext_recover("E_EXT_CRYPTO_FAIL");
                *out = kz_kir_str("");
                return 1;
            }
            total += len;
            if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, 16, ct + total) != 1) {
                EVP_CIPHER_CTX_free(ctx);
                kz_ext_recover("E_EXT_CRYPTO_FAIL");
                *out = kz_kir_str("");
                return 1;
            }
            EVP_CIPHER_CTX_free(ctx);
            *out = hex_encode(ct, (size_t)total + 16);
            return 1;
        }
#endif
    }
    if (strcmp(name, "crypto_aead_open") == 0 && nargs >= 3) {
        unsigned char key[32], nonce[12], ct[4096 + 16], pt[4096];
        size_t kn = 0, nn = 0, cn = 0;
        if (!hex_decode(kz_ext_cstr(args[0]), key, sizeof key, &kn) || kn != 32 ||
            !hex_decode(kz_ext_cstr(args[1]), nonce, sizeof nonce, &nn) || nn != 12 ||
            !hex_decode(kz_ext_cstr(args[2]), ct, sizeof ct, &cn) || cn < 16) {
            kz_ext_recover("E_EXT_CRYPTO_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
#ifdef KAZE_HAVE_SODIUM
        {
            unsigned long long plen = 0;
            if (crypto_aead_chacha20poly1305_ietf_decrypt(pt, &plen, NULL, ct, cn, NULL, 0, nonce, key) != 0) {
                kz_ext_recover("E_EXT_CRYPTO_FAIL");
                *out = kz_kir_str("");
                return 1;
            }
            *out = kz_ext_str_n((const char *)pt, (size_t)plen);
            return 1;
        }
#else
        {
            EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
            int len = 0, total = 0;
            size_t body = cn - 16;
            if (!ctx || EVP_DecryptInit_ex(ctx, EVP_chacha20_poly1305(), NULL, key, nonce) != 1 ||
                EVP_DecryptUpdate(ctx, pt, &len, ct, (int)body) != 1) {
                if (ctx) EVP_CIPHER_CTX_free(ctx);
                kz_ext_recover("E_EXT_CRYPTO_FAIL");
                *out = kz_kir_str("");
                return 1;
            }
            total = len;
            if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, 16, ct + body) != 1 ||
                EVP_DecryptFinal_ex(ctx, pt + total, &len) != 1) {
                EVP_CIPHER_CTX_free(ctx);
                kz_ext_recover("E_EXT_CRYPTO_FAIL");
                *out = kz_kir_str("");
                return 1;
            }
            total += len;
            EVP_CIPHER_CTX_free(ctx);
            *out = kz_ext_str_n((const char *)pt, (size_t)total);
            return 1;
        }
#endif
    }
    if (strcmp(name, "crypto_sign_keypair") == 0) {
        unsigned char pk[32], sk[64];
#ifdef KAZE_HAVE_SODIUM
        crypto_sign_keypair(pk, sk);
        {
            char both[256];
            KzKirVal a = hex_encode(pk, 32);
            KzKirVal b = hex_encode(sk, 64);
            snprintf(both, sizeof both, "%s:%s", kz_kir_as_cstr(a), kz_kir_as_cstr(b));
            *out = kz_kir_str(both);
            return 1;
        }
#else
        {
            EVP_PKEY *pkey = NULL;
            EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, NULL);
            size_t pklen = 32, sklen = 32;
            unsigned char seed[32];
            char both[256];
            KzKirVal a, b;
            if (!ctx || EVP_PKEY_keygen_init(ctx) <= 0 || EVP_PKEY_keygen(ctx, &pkey) <= 0 ||
                EVP_PKEY_get_raw_public_key(pkey, pk, &pklen) != 1 ||
                EVP_PKEY_get_raw_private_key(pkey, seed, &sklen) != 1) {
                if (pkey) EVP_PKEY_free(pkey);
                if (ctx) EVP_PKEY_CTX_free(ctx);
                kz_ext_recover("E_EXT_CRYPTO_FAIL");
                *out = kz_kir_str("");
                return 1;
            }
            memcpy(sk, seed, 32);
            memcpy(sk + 32, pk, 32);
            a = hex_encode(pk, 32);
            b = hex_encode(sk, 64);
            snprintf(both, sizeof both, "%s:%s", kz_kir_as_cstr(a), kz_kir_as_cstr(b));
            EVP_PKEY_free(pkey);
            EVP_PKEY_CTX_free(ctx);
            *out = kz_kir_str(both);
            return 1;
        }
#endif
    }
    if (strcmp(name, "crypto_sign") == 0 && nargs >= 2) {
        unsigned char sk[64], sig[64];
        size_t skn = 0;
        const char *msg = kz_ext_cstr(args[1]);
        size_t mn = msg ? strlen(msg) : 0;
        if (!hex_decode(kz_ext_cstr(args[0]), sk, sizeof sk, &skn) || skn != 64) {
            kz_ext_recover("E_EXT_CRYPTO_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
#ifdef KAZE_HAVE_SODIUM
        crypto_sign_detached(sig, NULL, (const unsigned char *)(msg ? msg : ""), mn, sk);
        *out = hex_encode(sig, 64);
        return 1;
#else
        {
            EVP_PKEY *pkey = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, NULL, sk, 32);
            EVP_MD_CTX *md = EVP_MD_CTX_new();
            size_t siglen = 64;
            if (!pkey || !md || EVP_DigestSignInit(md, NULL, NULL, NULL, pkey) != 1 ||
                EVP_DigestSign(md, sig, &siglen, (const unsigned char *)(msg ? msg : ""), mn) != 1) {
                if (md) EVP_MD_CTX_free(md);
                if (pkey) EVP_PKEY_free(pkey);
                kz_ext_recover("E_EXT_CRYPTO_FAIL");
                *out = kz_kir_str("");
                return 1;
            }
            EVP_MD_CTX_free(md);
            EVP_PKEY_free(pkey);
            *out = hex_encode(sig, 64);
            return 1;
        }
#endif
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void crypto_shutdown(void) {}

void kz_ext_register_crypto(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "crypto";
    d.required_cap = "";
    d.dispatch = crypto_dispatch;
    d.shutdown = crypto_shutdown;
    kz_ext_register(&d);
}
