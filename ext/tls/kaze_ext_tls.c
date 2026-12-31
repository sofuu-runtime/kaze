/* kaze_ext_tls.c -- system OpenSSL client. Fail closed if OpenSSL is absent. */
#include "kaze_ext_tls.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef KAZE_HAVE_OPENSSL
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#define TLS_MAX 8
#define TLS_TAG 0x81u

#ifdef KAZE_HAVE_OPENSSL
typedef struct {
    int fd;
    SSL *ssl;
    SSL_CTX *ctx;
} TlsConn;
#endif

static kz_kir_ext_fn g_prev = NULL;
#ifdef KAZE_HAVE_OPENSSL
static KzExtSlot g_slots[TLS_MAX];
static uint32_t g_next = 1;
static int g_ssl_ready = 0;

static void tls_init_lib(void)
{
    if (g_ssl_ready) return;
    OPENSSL_init_ssl(0, NULL);
    g_ssl_ready = 1;
}

static int tls_tcp_connect(const char *host, int port)
{
    struct addrinfo hints, *res = NULL, *rp;
    char portbuf[16];
    int fd = -1;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portbuf, sizeof portbuf, "%d", port);
    if (getaddrinfo(host, portbuf, &hints, &res) != 0) return -1;
    for (rp = res; rp; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}
#endif

static int tls_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "tls_", 4) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("net");
#ifndef KAZE_HAVE_OPENSSL
    (void)nargs; (void)args;
    kz_ext_recover("E_EXT_TLS_UNAVAILABLE");
    *out = kz_kir_i64(0);
    return 1;
#else
    tls_init_lib();
    if (strcmp(name, "tls_available") == 0) {
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "tls_connect") == 0 && nargs >= 2) {
        const char *host = kz_ext_cstr(args[0]);
        int port = (int)kz_ext_i64(args[1]);
        TlsConn *c;
        int64_t h;
        if (!host || !host[0] || port <= 0) {
            kz_ext_recover("E_EXT_TLS_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        c = (TlsConn *)calloc(1, sizeof *c);
        if (!c) {
            kz_ext_recover("E_EXT_TLS_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        c->fd = tls_tcp_connect(host, port);
        if (c->fd < 0) {
            free(c);
            kz_ext_recover("E_EXT_TLS_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        c->ctx = SSL_CTX_new(TLS_client_method());
        if (!c->ctx) {
            close(c->fd); free(c);
            kz_ext_recover("E_EXT_TLS_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        SSL_CTX_set_default_verify_paths(c->ctx);
        SSL_CTX_set_verify(c->ctx, SSL_VERIFY_PEER, NULL);
        c->ssl = SSL_new(c->ctx);
        SSL_set_fd(c->ssl, c->fd);
        SSL_set_tlsext_host_name(c->ssl, host);
        if (SSL_connect(c->ssl) != 1) {
            SSL_free(c->ssl); SSL_CTX_free(c->ctx); close(c->fd); free(c);
            kz_ext_recover("E_EXT_TLS_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        h = kz_ext_slot_put(g_slots, TLS_MAX, &g_next, TLS_TAG, c);
        *out = kz_kir_i64(h);
        return 1;
    }
    if (strcmp(name, "tls_write") == 0 && nargs >= 2) {
        TlsConn *c = (TlsConn *)kz_ext_slot_get(g_slots, TLS_MAX, TLS_TAG, kz_ext_i64(args[0]));
        const char *msg = kz_ext_cstr(args[1]);
        int n = msg ? (int)strlen(msg) : 0;
        if (!c) { kz_ext_recover("E_EXT_TLS_HANDLE"); *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(SSL_write(c->ssl, msg ? msg : "", n) == n);
        return 1;
    }
    if (strcmp(name, "tls_read") == 0 && nargs >= 1) {
        TlsConn *c = (TlsConn *)kz_ext_slot_get(g_slots, TLS_MAX, TLS_TAG, kz_ext_i64(args[0]));
        char buf[4096];
        int n;
        if (!c) { kz_ext_recover("E_EXT_TLS_HANDLE"); *out = kz_kir_str(""); return 1; }
        n = SSL_read(c->ssl, buf, (int)sizeof buf - 1);
        if (n < 0) n = 0;
        buf[n] = 0;
        *out = kz_ext_str_n(buf, (size_t)n);
        return 1;
    }
    if (strcmp(name, "tls_close") == 0 && nargs >= 1) {
        TlsConn *c = (TlsConn *)kz_ext_slot_close(g_slots, TLS_MAX, TLS_TAG, kz_ext_i64(args[0]));
        if (c) {
            if (c->ssl) { SSL_shutdown(c->ssl); SSL_free(c->ssl); }
            if (c->ctx) SSL_CTX_free(c->ctx);
            if (c->fd >= 0) close(c->fd);
            free(c);
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "tls_roundtrip") == 0) {
        EVP_PKEY *pkey = NULL;
        EVP_PKEY_CTX *kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
        X509 *cert = NULL;
        SSL_CTX *sctx = NULL, *cctx = NULL;
        SSL *ss = NULL, *cs = NULL;
        int lfd = -1, afd = -1, cfd = -1;
        struct sockaddr_in addr;
        socklen_t alen = sizeof addr;
        char buf[64];
        int n;
        if (!kctx || EVP_PKEY_keygen_init(kctx) <= 0 ||
            EVP_PKEY_CTX_set_rsa_keygen_bits(kctx, 2048) <= 0 ||
            EVP_PKEY_keygen(kctx, &pkey) <= 0) {
            if (kctx) EVP_PKEY_CTX_free(kctx);
            kz_ext_recover("E_EXT_TLS_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        EVP_PKEY_CTX_free(kctx);
        cert = X509_new();
        ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
        X509_gmtime_adj(X509_get_notBefore(cert), 0);
        X509_gmtime_adj(X509_get_notAfter(cert), 3600);
        X509_set_pubkey(cert, pkey);
        {
            X509_NAME *nm = X509_get_subject_name(cert);
            X509_NAME_add_entry_by_txt(nm, "CN", MBSTRING_ASC, (unsigned char *)"localhost", -1, -1, 0);
            X509_set_issuer_name(cert, nm);
        }
        X509_sign(cert, pkey, EVP_sha256());
        lfd = socket(AF_INET, SOCK_STREAM, 0);
        memset(&addr, 0, sizeof addr);
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (lfd < 0 || bind(lfd, (struct sockaddr *)&addr, sizeof addr) != 0 ||
            listen(lfd, 1) != 0 || getsockname(lfd, (struct sockaddr *)&addr, &alen) != 0) {
            goto fail;
        }
        cfd = socket(AF_INET, SOCK_STREAM, 0);
        if (cfd < 0 || connect(cfd, (struct sockaddr *)&addr, sizeof addr) != 0) goto fail;
        afd = accept(lfd, NULL, NULL);
        if (afd < 0) goto fail;
        sctx = SSL_CTX_new(TLS_server_method());
        cctx = SSL_CTX_new(TLS_client_method());
        SSL_CTX_use_certificate(sctx, cert);
        SSL_CTX_use_PrivateKey(sctx, pkey);
        SSL_CTX_set_verify(cctx, SSL_VERIFY_NONE, NULL);
        ss = SSL_new(sctx); cs = SSL_new(cctx);
        SSL_set_fd(ss, afd); SSL_set_fd(cs, cfd);
        fcntl(afd, F_SETFL, O_NONBLOCK);
        fcntl(cfd, F_SETFL, O_NONBLOCK);
        {
            int spins = 0, sok = 0, cok = 0;
            while (spins < 1000 && (!sok || !cok)) {
                if (!cok) {
                    int rc = SSL_connect(cs);
                    if (rc == 1) cok = 1;
                    else {
                        int err = SSL_get_error(cs, rc);
                        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) goto fail;
                    }
                }
                if (!sok) {
                    int rc = SSL_accept(ss);
                    if (rc == 1) sok = 1;
                    else {
                        int err = SSL_get_error(ss, rc);
                        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) goto fail;
                    }
                }
                spins++;
            }
            if (!sok || !cok) goto fail;
        }
        fcntl(afd, F_SETFL, 0);
        fcntl(cfd, F_SETFL, 0);
        if (SSL_write(cs, "ping", 4) != 4) goto fail;
        n = SSL_read(ss, buf, sizeof buf - 1);
        if (n < 0) n = 0;
        buf[n] = 0;
        SSL_free(ss); SSL_free(cs);
        SSL_CTX_free(sctx); SSL_CTX_free(cctx);
        close(afd); close(cfd); close(lfd);
        X509_free(cert); EVP_PKEY_free(pkey);
        *out = kz_kir_str(buf);
        return 1;
fail:
        if (ss) SSL_free(ss);
        if (cs) SSL_free(cs);
        if (sctx) SSL_CTX_free(sctx);
        if (cctx) SSL_CTX_free(cctx);
        if (afd >= 0) close(afd);
        if (cfd >= 0) close(cfd);
        if (lfd >= 0) close(lfd);
        if (cert) X509_free(cert);
        if (pkey) EVP_PKEY_free(pkey);
        kz_ext_recover("E_EXT_TLS_FAIL");
        *out = kz_kir_str("");
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
#endif
}

static void tls_shutdown(void)
{
#ifdef KAZE_HAVE_OPENSSL
    uint32_t i;
    for (i = 0; i < TLS_MAX; i++) {
        TlsConn *c = (TlsConn *)g_slots[i].ptr;
        if (!c) continue;
        if (c->ssl) { SSL_shutdown(c->ssl); SSL_free(c->ssl); }
        if (c->ctx) SSL_CTX_free(c->ctx);
        if (c->fd >= 0) close(c->fd);
        free(c);
        g_slots[i].ptr = NULL;
    }
#endif
}

void kz_ext_register_tls(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "tls";
    d.required_cap = "net";
    d.dispatch = tls_dispatch;
    d.shutdown = tls_shutdown;
    kz_ext_register(&d);
}
