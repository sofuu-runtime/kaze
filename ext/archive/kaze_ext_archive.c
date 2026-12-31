/* kaze_ext_archive.c -- ustar tar and stored zip with mandatory output caps. */
#include "kaze_ext_archive.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static kz_kir_ext_fn g_prev = NULL;

static int path_ok(const char *p)
{
    if (p == NULL || p[0] == 0) return 0;
    if (strstr(p, "..") != NULL) return 0;
    if (p[0] == '/') return 0;
    return 1;
}

static unsigned tar_sum(const unsigned char *h)
{
    unsigned s = 0;
    int i;
    for (i = 0; i < 512; i++) s += (i >= 148 && i < 156) ? 32u : h[i];
    return s;
}

static int tar_dispatch_list(const char *path, KzKirVal *out)
{
    FILE *f = fopen(path, "rb");
    unsigned char hdr[512];
    KzKirVal vec = kz_kir_vec_new(0);
    if (!f) { kz_ext_recover("E_EXT_ARCHIVE_OPEN"); *out = vec; return 1; }
    while (fread(hdr, 1, 512, f) == 512) {
        char name[101];
        unsigned size = 0;
        int i, empty = 1;
        for (i = 0; i < 512; i++) if (hdr[i]) empty = 0;
        if (empty) break;
        memcpy(name, hdr, 100); name[100] = 0;
        for (i = 0; i < 11; i++) {
            char c = (char)hdr[124 + i];
            if (c >= '0' && c <= '7') size = (size << 3) + (unsigned)(c - '0');
        }
        kz_kir_vec_push(vec, kz_kir_str(name));
        if (fseek(f, (long)((size + 511u) & ~511u), SEEK_CUR) != 0) break;
    }
    fclose(f);
    *out = vec;
    return 1;
}

static int tar_extract_one(const char *archive, const char *member, const char *dest, int64_t max_out)
{
    FILE *f = fopen(archive, "rb");
    unsigned char hdr[512];
    if (!f) return 0;
    while (fread(hdr, 1, 512, f) == 512) {
        char name[101];
        unsigned size = 0;
        int i, empty = 1;
        for (i = 0; i < 512; i++) if (hdr[i]) empty = 0;
        if (empty) break;
        memcpy(name, hdr, 100); name[100] = 0;
        for (i = 0; i < 11; i++) {
            char c = (char)hdr[124 + i];
            if (c >= '0' && c <= '7') size = (size << 3) + (unsigned)(c - '0');
        }
        if (strcmp(name, member) == 0) {
            FILE *o;
            unsigned left = size;
            char buf[4096];
            if ((int64_t)size > max_out) { fclose(f); kz_ext_recover("E_EXT_ARCHIVE_LIMIT"); return -1; }
            o = fopen(dest, "wb");
            if (!o) { fclose(f); return 0; }
            while (left > 0) {
                size_t chunk = left > sizeof buf ? sizeof buf : left;
                if (fread(buf, 1, chunk, f) != chunk) { fclose(o); fclose(f); return 0; }
                if (fwrite(buf, 1, chunk, o) != chunk) { fclose(o); fclose(f); return 0; }
                left -= (unsigned)chunk;
            }
            fclose(o); fclose(f); return 1;
        }
        if (fseek(f, (long)((size + 511u) & ~511u), SEEK_CUR) != 0) break;
    }
    fclose(f);
    return 0;
}

static int tar_create_file(const char *archive, const char *src, const char *member)
{
    FILE *in, *out;
    unsigned char hdr[512];
    struct stat st;
    unsigned size, pad, sum;
    int i;
    if (!path_ok(member) || stat(src, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    in = fopen(src, "rb");
    if (!in) return 0;
    out = fopen(archive, "wb");
    if (!out) { fclose(in); return 0; }
    memset(hdr, 0, 512);
    snprintf((char *)hdr, 100, "%s", member);
    memcpy(hdr + 100, "0000644", 7);
    memcpy(hdr + 108, "0000000", 7);
    memcpy(hdr + 116, "0000000", 7);
    size = (unsigned)st.st_size;
    for (i = 10; i >= 0; i--) { hdr[124 + i] = (unsigned char)('0' + (size & 7)); size >>= 3; }
    hdr[156] = '0';
    memcpy(hdr + 257, "ustar", 5);
    memcpy(hdr + 263, "00", 2);
    sum = tar_sum(hdr);
    snprintf((char *)hdr + 148, 8, "%06o", sum);
    hdr[154] = 0; hdr[155] = ' ';
    fwrite(hdr, 1, 512, out);
    {
        char buf[4096];
        size_t n;
        unsigned wrote = 0;
        while ((n = fread(buf, 1, sizeof buf, in)) > 0) { fwrite(buf, 1, n, out); wrote += (unsigned)n; }
        pad = (512u - (wrote % 512u)) % 512u;
        if (pad) { memset(buf, 0, pad); fwrite(buf, 1, pad, out); }
    }
    memset(hdr, 0, 512); fwrite(hdr, 1, 512, out); fwrite(hdr, 1, 512, out);
    fclose(in); fclose(out);
    return 1;
}

static uint32_t zip_crc32(const unsigned char *p, size_t n)
{
    uint32_t c = 0xffffffffu;
    size_t i;
    int k;
    for (i = 0; i < n; i++) {
        c ^= p[i];
        for (k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & (uint32_t)-(int)(c & 1u));
    }
    return c ^ 0xffffffffu;
}

static int zip_create_file(const char *archive, const char *src, const char *member)
{
    FILE *in, *out;
    unsigned char *data;
    long sz;
    uint32_t crc;
    unsigned char loc[30], cen[46], end[22];
    if (!path_ok(member)) return 0;
    in = fopen(src, "rb");
    if (!in) return 0;
    fseek(in, 0, SEEK_END); sz = ftell(in); rewind(in);
    if (sz < 0 || sz > 64 * 1024 * 1024) { fclose(in); return 0; }
    data = (unsigned char *)malloc((size_t)sz + 1);
    if (!data) { fclose(in); return 0; }
    if (sz && fread(data, 1, (size_t)sz, in) != (size_t)sz) { free(data); fclose(in); return 0; }
    fclose(in);
    crc = zip_crc32(data, (size_t)sz);
    out = fopen(archive, "wb");
    if (!out) { free(data); return 0; }
    memset(loc, 0, 30);
    loc[0] = 'P'; loc[1] = 'K'; loc[2] = 3; loc[3] = 4;
    loc[8] = 0; loc[9] = 0;
    loc[14] = (unsigned char)crc; loc[15] = (unsigned char)(crc >> 8); loc[16] = (unsigned char)(crc >> 16); loc[17] = (unsigned char)(crc >> 24);
    loc[18] = (unsigned char)sz; loc[19] = (unsigned char)(sz >> 8); loc[20] = (unsigned char)(sz >> 16); loc[21] = (unsigned char)(sz >> 24);
    loc[22] = loc[18]; loc[23] = loc[19]; loc[24] = loc[20]; loc[25] = loc[21];
    loc[26] = (unsigned char)strlen(member);
    fwrite(loc, 1, 30, out); fwrite(member, 1, strlen(member), out); fwrite(data, 1, (size_t)sz, out);
    memset(cen, 0, 46);
    cen[0] = 'P'; cen[1] = 'K'; cen[2] = 1; cen[3] = 2;
    memcpy(cen + 16, loc + 14, 12);
    cen[28] = loc[26];
    cen[42] = 0;
    fwrite(cen, 1, 46, out); fwrite(member, 1, strlen(member), out);
    memset(end, 0, 22);
    end[0] = 'P'; end[1] = 'K'; end[2] = 5; end[3] = 6;
    end[8] = 1; end[10] = 1;
    {
        uint32_t cd = 46u + (uint32_t)strlen(member);
        uint32_t off = 30u + (uint32_t)strlen(member) + (uint32_t)sz;
        end[12] = (unsigned char)cd; end[13] = (unsigned char)(cd >> 8);
        end[16] = (unsigned char)off; end[17] = (unsigned char)(off >> 8); end[18] = (unsigned char)(off >> 16); end[19] = (unsigned char)(off >> 24);
    }
    fwrite(end, 1, 22, out);
    fclose(out); free(data);
    return 1;
}

static int zip_extract_one(const char *archive, const char *member, const char *dest, int64_t max_out)
{
    FILE *f = fopen(archive, "rb");
    unsigned char loc[30];
    if (!f) return 0;
    while (fread(loc, 1, 30, f) == 30) {
        unsigned nlen, xlen, csize, usize;
        char name[256];
        if (!(loc[0]=='P' && loc[1]=='K' && loc[2]==3 && loc[3]==4)) break;
        nlen = loc[26] | (loc[27] << 8);
        xlen = loc[28] | (loc[29] << 8);
        csize = loc[18] | (loc[19]<<8) | (loc[20]<<16) | (loc[21]<<24);
        usize = loc[22] | (loc[23]<<8) | (loc[24]<<16) | (loc[25]<<24);
        if (nlen >= sizeof name) { fclose(f); return 0; }
        if (fread(name, 1, nlen, f) != nlen) { fclose(f); return 0; }
        name[nlen] = 0;
        if (fseek(f, xlen, SEEK_CUR) != 0) { fclose(f); return 0; }
        if (strcmp(name, member) == 0) {
            FILE *o;
            unsigned char *buf;
            if ((int64_t)usize > max_out || (int64_t)csize > max_out) { fclose(f); kz_ext_recover("E_EXT_ARCHIVE_LIMIT"); return -1; }
            if (loc[8] != 0 || loc[9] != 0) { fclose(f); kz_ext_recover("E_EXT_ARCHIVE_METHOD"); return -1; }
            buf = (unsigned char *)malloc(csize + 1);
            if (!buf) { fclose(f); return 0; }
            if (csize && fread(buf, 1, csize, f) != csize) { free(buf); fclose(f); return 0; }
            o = fopen(dest, "wb");
            if (!o) { free(buf); fclose(f); return 0; }
            if (csize) fwrite(buf, 1, csize, o);
            fclose(o); free(buf); fclose(f); return 1;
        }
        if (fseek(f, csize, SEEK_CUR) != 0) break;
    }
    fclose(f);
    return 0;
}

static int archive_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || (strncmp(name, "tar_", 4) != 0 && strncmp(name, "zip_", 4) != 0)) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("memory");
    if (strcmp(name, "tar_list") == 0 && nargs >= 1) return tar_dispatch_list(kz_ext_cstr(args[0]), out);
    if (strcmp(name, "tar_create") == 0 && nargs >= 3) {
        *out = kz_kir_bool(tar_create_file(kz_ext_cstr(args[0]), kz_ext_cstr(args[1]), kz_ext_cstr(args[2])));
        return 1;
    }
    if (strcmp(name, "tar_extract") == 0 && nargs >= 4) {
        int rc = tar_extract_one(kz_ext_cstr(args[0]), kz_ext_cstr(args[1]), kz_ext_cstr(args[2]), kz_ext_i64(args[3]));
        if (rc < 0) { *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(rc == 1);
        return 1;
    }
    if (strcmp(name, "zip_create") == 0 && nargs >= 3) {
        *out = kz_kir_bool(zip_create_file(kz_ext_cstr(args[0]), kz_ext_cstr(args[1]), kz_ext_cstr(args[2])));
        return 1;
    }
    if (strcmp(name, "zip_extract") == 0 && nargs >= 4) {
        int rc = zip_extract_one(kz_ext_cstr(args[0]), kz_ext_cstr(args[1]), kz_ext_cstr(args[2]), kz_ext_i64(args[3]));
        if (rc < 0) { *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(rc == 1);
        return 1;
    }
    if (strcmp(name, "zip_list") == 0 && nargs >= 1) {
        FILE *f = fopen(kz_ext_cstr(args[0]), "rb");
        unsigned char loc[30];
        KzKirVal vec = kz_kir_vec_new(0);
        if (!f) { kz_ext_recover("E_EXT_ARCHIVE_OPEN"); *out = vec; return 1; }
        while (fread(loc, 1, 30, f) == 30) {
            unsigned nlen, xlen, csize;
            char name[256];
            if (!(loc[0]=='P' && loc[1]=='K' && loc[2]==3 && loc[3]==4)) break;
            nlen = loc[26] | (loc[27] << 8);
            xlen = loc[28] | (loc[29] << 8);
            csize = loc[18] | (loc[19]<<8) | (loc[20]<<16) | (loc[21]<<24);
            if (nlen >= sizeof name) break;
            if (fread(name, 1, nlen, f) != nlen) break;
            name[nlen] = 0;
            kz_kir_vec_push(vec, kz_kir_str(name));
            if (fseek(f, (long)(xlen + csize), SEEK_CUR) != 0) break;
        }
        fclose(f);
        *out = vec;
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void archive_shutdown(void) {}

void kz_ext_register_archive(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "archive";
    d.required_cap = "memory";
    d.dispatch = archive_dispatch;
    d.shutdown = archive_shutdown;
    kz_ext_register(&d);
}
