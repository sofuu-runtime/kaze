/* kaze_ext_kv.c -- file-backed key-value store. */
#include "kaze_ext_kv.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KV_MAX 32
#define KV_TAG 0x21u

typedef struct { char *path; } KvDb;

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_slots[KV_MAX];
static uint32_t g_next = 1;

static int kv_read_all(const char *path, unsigned char **out, size_t *n)
{
    FILE *f = fopen(path, "rb");
    long sz;
    if (!f) { *out = NULL; *n = 0; return 1; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    sz = ftell(f);
    if (sz < 0 || sz > 64 * 1024 * 1024) { fclose(f); return 0; }
    rewind(f);
    *out = (unsigned char *)malloc((size_t)sz + 1);
    if (!*out) { fclose(f); return 0; }
    *n = fread(*out, 1, (size_t)sz, f);
    fclose(f);
    return 1;
}

static int kv_write_all(const char *path, const unsigned char *buf, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    if (n && fwrite(buf, 1, n, f) != n) { fclose(f); return 0; }
    fclose(f);
    return 1;
}

static int kv_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "kv_", 3) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("storage");
    if (strcmp(name, "kv_open") == 0 && nargs >= 1) {
        KvDb *db = (KvDb *)calloc(1, sizeof *db);
        const char *path = kz_ext_cstr(args[0]);
        int64_t h;
        if (!db || !path || !path[0]) { free(db); kz_ext_recover("E_EXT_KV_FAIL"); *out = kz_kir_i64(0); return 1; }
        db->path = strdup(path);
        h = kz_ext_slot_put(g_slots, KV_MAX, &g_next, KV_TAG, db);
        if (!h) { free(db->path); free(db); kz_ext_recover("E_EXT_KV_FAIL"); *out = kz_kir_i64(0); return 1; }
        *out = kz_kir_i64(h);
        return 1;
    }
    if (strcmp(name, "kv_close") == 0 && nargs >= 1) {
        KvDb *db = (KvDb *)kz_ext_slot_close(g_slots, KV_MAX, KV_TAG, kz_ext_i64(args[0]));
        if (!db) { kz_ext_recover("E_EXT_KV_HANDLE"); *out = kz_kir_bool(0); return 1; }
        free(db->path); free(db);
        *out = kz_kir_bool(1);
        return 1;
    }
    if ((strcmp(name, "kv_get") == 0 || strcmp(name, "kv_set") == 0 || strcmp(name, "kv_delete") == 0) && nargs >= 2) {
        KvDb *db = (KvDb *)kz_ext_slot_get(g_slots, KV_MAX, KV_TAG, kz_ext_i64(args[0]));
        const char *key = kz_ext_cstr(args[1]);
        unsigned char *buf = NULL;
        size_t n = 0, i = 0, klen;
        if (!db) { kz_ext_recover("E_EXT_KV_HANDLE"); *out = kz_kir_str(""); return 1; }
        if (!kv_read_all(db->path, &buf, &n)) { kz_ext_recover("E_EXT_KV_FAIL"); *out = kz_kir_str(""); return 1; }
        klen = strlen(key);
        if (strcmp(name, "kv_get") == 0) {
            while (i + 8 <= n) {
                uint32_t kl = (uint32_t)buf[i] | ((uint32_t)buf[i+1]<<8) | ((uint32_t)buf[i+2]<<16) | ((uint32_t)buf[i+3]<<24);
                uint32_t vl = (uint32_t)buf[i+4] | ((uint32_t)buf[i+5]<<8) | ((uint32_t)buf[i+6]<<16) | ((uint32_t)buf[i+7]<<24);
                i += 8;
                if (i + kl + vl > n) break;
                if (kl == klen && memcmp(buf + i, key, klen) == 0) {
                    *out = kz_ext_str_n((const char *)buf + i + kl, vl);
                    free(buf);
                    return 1;
                }
                i += kl + vl;
            }
            free(buf);
            *out = kz_kir_str("");
            return 1;
        }
        {
            const char *v = (nargs >= 3) ? kz_ext_cstr(args[2]) : "";
            size_t vnew = strlen(v);
            unsigned char *nb = (unsigned char *)malloc(n + klen + vnew + 16);
            size_t nn = 0;
            if (!nb) { free(buf); kz_ext_recover("E_EXT_KV_FAIL"); *out = kz_kir_bool(0); return 1; }
            i = 0;
            while (i + 8 <= n) {
                uint32_t kl = (uint32_t)buf[i] | ((uint32_t)buf[i+1]<<8) | ((uint32_t)buf[i+2]<<16) | ((uint32_t)buf[i+3]<<24);
                uint32_t vl = (uint32_t)buf[i+4] | ((uint32_t)buf[i+5]<<8) | ((uint32_t)buf[i+6]<<16) | ((uint32_t)buf[i+7]<<24);
                size_t rec = 8 + kl + vl;
                if (i + rec > n) break;
                if (!(kl == klen && memcmp(buf + i + 8, key, klen) == 0)) {
                    memcpy(nb + nn, buf + i, rec);
                    nn += rec;
                }
                i += rec;
            }
            if (strcmp(name, "kv_set") == 0) {
                nb[nn++] = (unsigned char)klen; nb[nn++] = (unsigned char)(klen >> 8); nb[nn++] = (unsigned char)(klen >> 16); nb[nn++] = (unsigned char)(klen >> 24);
                nb[nn++] = (unsigned char)vnew; nb[nn++] = (unsigned char)(vnew >> 8); nb[nn++] = (unsigned char)(vnew >> 16); nb[nn++] = (unsigned char)(vnew >> 24);
                memcpy(nb + nn, key, klen); nn += klen;
                memcpy(nb + nn, v, vnew); nn += vnew;
            }
            if (!kv_write_all(db->path, nb, nn)) {
                free(nb); free(buf); kz_ext_recover("E_EXT_KV_FAIL"); *out = kz_kir_bool(0); return 1;
            }
            free(nb); free(buf);
            *out = kz_kir_bool(1);
            return 1;
        }
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void kv_shutdown(void)
{
    uint32_t i;
    for (i = 0; i < KV_MAX; i++) {
        KvDb *db = (KvDb *)g_slots[i].ptr;
        if (db) { free(db->path); free(db); g_slots[i].ptr = NULL; }
    }
}

void kz_ext_register_kv(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "kv";
    d.required_cap = "storage";
    d.dispatch = kv_dispatch;
    d.shutdown = kv_shutdown;
    kz_ext_register(&d);
}
