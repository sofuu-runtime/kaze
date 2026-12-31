/* kaze_kir_ext.c — thin hosted bridge: std/bin, std/bit, std/ioq -> dist/. */
#include "kaze_kir_ext.h"
#include "kaze_kir_rt.h"
#include "kaze_fs.h"
#include "kaze_bitfield.h"
#include "kaze_ioq.h"

#include <stdlib.h>
#include <string.h>

static int kz_kir_ext_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    /* ---- std/bin (dist/kaze_fs.c) ---- */
    if (strcmp(name, "bin_last_error") == 0) { *out = kz_kir_str(kaze_file_error()); return 1; }
    if (strcmp(name, "bin_open_fd") == 0 && nargs >= 2) { *out = kz_kir_i64(kaze_bin_open_fd(kz_kir_as_cstr(args[0]), kz_kir_as_i64(args[1]) != 0)); return 1; }
    if (strcmp(name, "bin_close_fd") == 0 && nargs >= 1) { *out = kz_kir_bool(kaze_bin_close_fd((int)kz_kir_as_i64(args[0]))); return 1; }
    if (strcmp(name, "bin_fsync") == 0 && nargs >= 1) { *out = kz_kir_bool(kaze_bin_fsync((int)kz_kir_as_i64(args[0]))); return 1; }
    if (strcmp(name, "bin_set_nocache") == 0 && nargs >= 2) { *out = kz_kir_bool(kaze_bin_set_nocache((int)kz_kir_as_i64(args[0]), kz_kir_as_i64(args[1]) != 0)); return 1; }
    if (strcmp(name, "bin_file_size") == 0 && nargs >= 1) { *out = kz_kir_i64(kaze_file_size(kz_kir_as_cstr(args[0]))); return 1; }
    if (strcmp(name, "bin_buffer_new") == 0 && nargs >= 1) {
        int64_t n = kz_kir_as_i64(args[0]);
        kaze_bin_buf_t *b = kaze_bin_buf_new(n > 0 ? (size_t)n : 0u);
        int h = b ? kaze_bin_handle_new(b) : 0;
        if (b && !h) kaze_bin_buf_free(b);
        *out = kz_kir_i64(h); return 1;
    }
    if (strcmp(name, "bin_buffer_free") == 0 && nargs >= 1) { *out = kz_kir_bool(kaze_bin_handle_free((int)kz_kir_as_i64(args[0]))); return 1; }
    if (strcmp(name, "bin_buffer_len") == 0 && nargs >= 1) {
        kaze_bin_buf_t *b = kaze_bin_handle_get((int)kz_kir_as_i64(args[0]));
        *out = kz_kir_i64(b ? (int64_t)b->len : 0); return 1;
    }
    if (strcmp(name, "bin_buffer_get") == 0 && nargs >= 2) {
        kaze_bin_buf_t *b = kaze_bin_handle_get((int)kz_kir_as_i64(args[0]));
        int64_t i = kz_kir_as_i64(args[1]);
        *out = kz_kir_i64((b && i >= 0 && (size_t)i < b->len) ? (int64_t)b->data[i] : -1); return 1;
    }
    if (strcmp(name, "bin_buffer_set") == 0 && nargs >= 3) {
        kaze_bin_buf_t *b = kaze_bin_handle_get((int)kz_kir_as_i64(args[0]));
        int64_t i = kz_kir_as_i64(args[1]);
        if (!b || i < 0 || (size_t)i >= b->len) { *out = kz_kir_bool(0); return 1; }
        b->data[i] = (uint8_t)(kz_kir_as_i64(args[2]) & 0xFF);
        *out = kz_kir_bool(1); return 1;
    }
    if (strcmp(name, "bin_buffer_get_u16") == 0 && nargs >= 2) { *out = kz_kir_i64(kaze_bin_get_u16(kaze_bin_handle_get((int)kz_kir_as_i64(args[0])), (size_t)kz_kir_as_i64(args[1]))); return 1; }
    if (strcmp(name, "bin_buffer_set_u16") == 0 && nargs >= 3) { *out = kz_kir_bool(kaze_bin_set_u16(kaze_bin_handle_get((int)kz_kir_as_i64(args[0])), (size_t)kz_kir_as_i64(args[1]), (uint64_t)kz_kir_as_i64(args[2]))); return 1; }
    if (strcmp(name, "bin_buffer_get_u32") == 0 && nargs >= 2) { *out = kz_kir_i64(kaze_bin_get_u32(kaze_bin_handle_get((int)kz_kir_as_i64(args[0])), (size_t)kz_kir_as_i64(args[1]))); return 1; }
    if (strcmp(name, "bin_buffer_set_u32") == 0 && nargs >= 3) { *out = kz_kir_bool(kaze_bin_set_u32(kaze_bin_handle_get((int)kz_kir_as_i64(args[0])), (size_t)kz_kir_as_i64(args[1]), (uint64_t)kz_kir_as_i64(args[2]))); return 1; }
    if (strcmp(name, "bin_buffer_get_i32") == 0 && nargs >= 2) { *out = kz_kir_i64(kaze_bin_get_i32(kaze_bin_handle_get((int)kz_kir_as_i64(args[0])), (size_t)kz_kir_as_i64(args[1]))); return 1; }
    if (strcmp(name, "bin_buffer_set_i32") == 0 && nargs >= 3) { *out = kz_kir_bool(kaze_bin_set_i32(kaze_bin_handle_get((int)kz_kir_as_i64(args[0])), (size_t)kz_kir_as_i64(args[1]), kz_kir_as_i64(args[2]))); return 1; }
    if (strcmp(name, "bin_buffer_crc32c") == 0 && nargs >= 3) {
        kaze_bin_buf_t *b = kaze_bin_handle_get((int)kz_kir_as_i64(args[0]));
        int64_t off = kz_kir_as_i64(args[1]), len = kz_kir_as_i64(args[2]);
        if (!b || off < 0 || len < 0 || (size_t)off + (size_t)len > b->len) { *out = kz_kir_i64(0); return 1; }
        *out = kz_kir_i64((int64_t)kaze_crc32c(b->data + off, (size_t)len)); return 1;
    }
    if (strcmp(name, "bin_buffer_slice") == 0 && nargs >= 3) {
        kaze_bin_buf_t *s = kaze_bin_buf_slice(kaze_bin_handle_get((int)kz_kir_as_i64(args[0])), (size_t)kz_kir_as_i64(args[1]), (size_t)kz_kir_as_i64(args[2]));
        int h = s ? kaze_bin_handle_new(s) : 0;
        if (s && !h) kaze_bin_buf_free(s);
        *out = kz_kir_i64(h); return 1;
    }
    if (strcmp(name, "bin_read_handle") == 0 && nargs >= 1) {
        kaze_bin_buf_t *b = kaze_bin_read_alloc(kz_kir_as_cstr(args[0]));
        int h = b ? kaze_bin_handle_new(b) : 0;
        if (b && !h) kaze_bin_buf_free(b);
        *out = kz_kir_i64(h); return 1;
    }
    if (strcmp(name, "bin_write_handle") == 0 && nargs >= 2) {
        kaze_bin_buf_t *b = kaze_bin_handle_get((int)kz_kir_as_i64(args[1]));
        *out = kz_kir_bool(b ? kaze_bin_write_all(kz_kir_as_cstr(args[0]), b->data, b->len) : false); return 1;
    }
    if (strcmp(name, "bin_mmap_handle") == 0 && nargs >= 3) {
        kaze_bin_buf_t *b = kaze_bin_mmap_alloc(kz_kir_as_cstr(args[0]), kz_kir_as_i64(args[1]), (size_t)kz_kir_as_i64(args[2]));
        int h = b ? kaze_bin_handle_new(b) : 0;
        if (b && !h) kaze_bin_buf_free(b);
        *out = kz_kir_i64(h); return 1;
    }
    if (strcmp(name, "bin_pread_handle") == 0 && nargs >= 3) {
        int64_t req = kz_kir_as_i64(args[2]);
        kaze_bin_buf_t *b = (req >= 0) ? kaze_bin_pread_alloc((int)kz_kir_as_i64(args[0]), kz_kir_as_i64(args[1]), (size_t)req) : NULL;
        if (b && b->len != (size_t)req) { kaze_bin_buf_free(b); b = NULL; }
        {
            int h = b ? kaze_bin_handle_new(b) : 0;
            if (b && !h) kaze_bin_buf_free(b);
            *out = kz_kir_i64(h); return 1;
        }
    }
    if (strcmp(name, "bin_pwrite_handle") == 0 && nargs >= 4) {
        kaze_bin_buf_t *b = kaze_bin_handle_get((int)kz_kir_as_i64(args[2]));
        int64_t len = kz_kir_as_i64(args[3]);
        *out = kz_kir_bool((b && len >= 0 && (size_t)len <= b->len) ? kaze_bin_pwrite_all((int)kz_kir_as_i64(args[0]), kz_kir_as_i64(args[1]), b->data, (size_t)len) : false); return 1;
    }
    if (strcmp(name, "bin_pread_fill") == 0 && nargs >= 4) {
        kaze_bin_buf_t *b = kaze_bin_handle_get((int)kz_kir_as_i64(args[2]));
        int64_t len = kz_kir_as_i64(args[3]);
        *out = kz_kir_bool((b && len >= 0) ? kaze_bin_pread_into((int)kz_kir_as_i64(args[0]), kz_kir_as_i64(args[1]), b->data, b->len, (size_t)len) : false); return 1;
    }

    /* ---- std/bit (dist/kaze_bitfield.c) ---- */
    if (strcmp(name, "bitplane_error") == 0) { *out = kz_kir_str(kaze_bitfield_error()); return 1; }
    if (strcmp(name, "bitplane_new") == 0 && nargs >= 2) {
        kaze_bitplane_t *bp = kaze_bp_new(kz_kir_as_i64(args[0]), kz_kir_as_i64(args[1]));
        int h = bp ? kaze_bp_handle_new(bp) : 0;
        if (bp && !h) kaze_bp_free(bp);
        *out = kz_kir_i64(h); return 1;
    }
    if (strcmp(name, "bitplane_wrap") == 0 && nargs >= 3) {
        kaze_bin_buf_t *b = kaze_bin_handle_get((int)kz_kir_as_i64(args[0]));
        int64_t rows = kz_kir_as_i64(args[1]), cols = kz_kir_as_i64(args[2]);
        int64_t need = kaze_bp_bytes_for(rows, cols);
        kaze_bitplane_t *bp = NULL;
        if (b && need > 0 && (int64_t)b->len == need && ((uintptr_t)b->data & 7u) == 0) {
            bp = b->mapped ? kaze_bp_wrap_ro(rows, cols, need / (rows * 8), (uint64_t *)(void *)b->data)
                           : kaze_bp_wrap(rows, cols, need / (rows * 8), (uint64_t *)(void *)b->data);
        }
        {
            int h = bp ? kaze_bp_handle_new(bp) : 0;
            if (bp && !h) kaze_bp_free(bp);
            *out = kz_kir_i64(h); return 1;
        }
    }
    if (strcmp(name, "bitplane_wrap_at") == 0 && nargs >= 4) {
        kaze_bin_buf_t *b = kaze_bin_handle_get((int)kz_kir_as_i64(args[0]));
        int64_t off = kz_kir_as_i64(args[1]), rows = kz_kir_as_i64(args[2]), cols = kz_kir_as_i64(args[3]);
        int64_t need = kaze_bp_bytes_for(rows, cols);
        kaze_bitplane_t *bp = NULL;
        if (b && off >= 0 && need > 0 && (uint64_t)off <= (uint64_t)b->len && (uint64_t)need <= (uint64_t)b->len - (uint64_t)off && ((uintptr_t)(b->data + off) & 7u) == 0) {
            bp = b->mapped ? kaze_bp_wrap_ro(rows, cols, need / (rows * 8), (uint64_t *)(void *)(b->data + off))
                           : kaze_bp_wrap(rows, cols, need / (rows * 8), (uint64_t *)(void *)(b->data + off));
        }
        {
            int h = bp ? kaze_bp_handle_new(bp) : 0;
            if (bp && !h) kaze_bp_free(bp);
            *out = kz_kir_i64(h); return 1;
        }
    }
    if (strcmp(name, "bitplane_free") == 0 && nargs >= 1) { *out = kz_kir_bool(kaze_bp_handle_free((int)kz_kir_as_i64(args[0]))); return 1; }
    if (strcmp(name, "bitplane_clear") == 0 && nargs >= 1) { kaze_bp_clear(kaze_bp_handle_get((int)kz_kir_as_i64(args[0]))); *out = kz_kir_bool(1); return 1; }
    if (strcmp(name, "bitplane_set") == 0 && nargs >= 4) { *out = kz_kir_bool(kaze_bp_set(kaze_bp_handle_get((int)kz_kir_as_i64(args[0])), kz_kir_as_i64(args[1]), kz_kir_as_i64(args[2]), (int)kz_kir_as_i64(args[3]))); return 1; }
    if (strcmp(name, "bitplane_get") == 0 && nargs >= 3) { *out = kz_kir_i64(kaze_bp_get(kaze_bp_handle_get((int)kz_kir_as_i64(args[0])), kz_kir_as_i64(args[1]), kz_kir_as_i64(args[2]))); return 1; }
    if (strcmp(name, "bitplane_row_bytes") == 0 && nargs >= 1) { *out = kz_kir_i64(kaze_bp_row_bytes(kaze_bp_handle_get((int)kz_kir_as_i64(args[0])))); return 1; }
    if (strcmp(name, "bitplane_total_bytes") == 0 && nargs >= 1) { *out = kz_kir_i64(kaze_bp_total_bytes(kaze_bp_handle_get((int)kz_kir_as_i64(args[0])))); return 1; }
    if (strcmp(name, "bitplane_popcount") == 0 && nargs >= 2) { *out = kz_kir_i64(kaze_bp_popcount_row(kaze_bp_handle_get((int)kz_kir_as_i64(args[0])), kz_kir_as_i64(args[1]))); return 1; }
    if (strcmp(name, "bitplane_popcount_masked") == 0 && nargs >= 4) {
        kaze_bitplane_t *bp = kaze_bp_handle_get((int)kz_kir_as_i64(args[0]));
        kaze_bitplane_t *m = kaze_bp_handle_get((int)kz_kir_as_i64(args[2]));
        int64_t row = kz_kir_as_i64(args[1]), mrow = kz_kir_as_i64(args[3]);
        if (!bp || !m || !m->words || mrow < 0 || mrow >= m->rows) { *out = kz_kir_i64(0); return 1; }
        *out = kz_kir_i64(kaze_bp_popcount_masked(bp, row, m->words + (size_t)mrow * (size_t)m->stride_u64, m->stride_u64)); return 1;
    }
    if (strcmp(name, "bitplane_popcount_diff") == 0 && nargs >= 6) {
        kaze_bitplane_t *bp = kaze_bp_handle_get((int)kz_kir_as_i64(args[0]));
        kaze_bitplane_t *p = kaze_bp_handle_get((int)kz_kir_as_i64(args[2]));
        kaze_bitplane_t *n = kaze_bp_handle_get((int)kz_kir_as_i64(args[4]));
        int64_t row = kz_kir_as_i64(args[1]), prow = kz_kir_as_i64(args[3]), nrow = kz_kir_as_i64(args[5]);
        if (!bp || !p || !n || !p->words || !n->words || prow < 0 || prow >= p->rows || nrow < 0 || nrow >= n->rows) { *out = kz_kir_i64(0); return 1; }
        if (p->stride_u64 != n->stride_u64 || p->stride_u64 < bp->stride_u64) { *out = kz_kir_i64(0); return 1; }
        *out = kz_kir_i64(kaze_bp_popcount_diff(bp, row, p->words + (size_t)prow * (size_t)p->stride_u64, n->words + (size_t)nrow * (size_t)n->stride_u64, p->stride_u64)); return 1;
    }
    if (strcmp(name, "bitplane_popcnt_dot") == 0 && nargs >= 3) {
        kaze_bitplane_t *m = kaze_bp_handle_get((int)kz_kir_as_i64(args[0]));
        kaze_bitplane_t *p = kaze_bp_handle_get((int)kz_kir_as_i64(args[1]));
        KzKirObj *lo = (args[2] & KZ_KIR_TAG_MASK) == KZ_KIR_TAG_OBJ ? (KzKirObj *)(uintptr_t)(args[2] & KZ_KIR_PAY_MASK) : NULL;
        size_t n = (lo && lo->kind == KZ_KIR_VEC && lo->as.v) ? lo->as.v->len : 0u, i;
        KzKirVal res = kz_kir_vec_new((int64_t)n);
        if (n > 0 && m && p && n <= 2147483647u) {
            int32_t *ids = (int32_t *)malloc(n * sizeof *ids);
            uint32_t *vals = (uint32_t *)malloc(n * sizeof *vals);
            if (ids && vals) {
                for (i = 0; i < n; i++) ids[i] = (int32_t)kz_kir_as_i64(lo->as.v->items[i]);
                kaze_bitplane_popcnt_dot(m, p, ids, (int32_t)n, vals);
                for (i = 0; i < n; i++) kz_kir_vec_push(res, kz_kir_i64((int64_t)vals[i]));
            }
            free(ids); free(vals);
        }
        *out = res; return 1;
    }
    if (strcmp(name, "bitplane_popcnt_dot_into") == 0 && nargs >= 4) {
        kaze_bitplane_t *m = kaze_bp_handle_get((int)kz_kir_as_i64(args[0]));
        kaze_bitplane_t *p = kaze_bp_handle_get((int)kz_kir_as_i64(args[1]));
        int64_t count = kz_kir_as_i64(args[2]);
        kaze_bin_buf_t *ob = kaze_bin_handle_get((int)kz_kir_as_i64(args[3]));
        if (count < 0 || !ob || (size_t)count * 4u > ob->len) { *out = kz_kir_bool(0); return 1; }
        if (count == 0) { *out = kz_kir_bool(1); return 1; }
        if (!m || !p || !m->words || !p->words || count > p->rows) { *out = kz_kir_bool(0); return 1; }
        {
            int64_t stride = m->stride_u64 < p->stride_u64 ? m->stride_u64 : p->stride_u64;
            int64_t used = ((m->cols_bits < p->cols_bits ? m->cols_bits : p->cols_bits) + 63) / 64;
            int64_t r;
            if (stride > used) stride = used;
            for (r = 0; r < count; ++r) {
                uint32_t c = (uint32_t)kaze_popcount_and(p->words + (size_t)r * (size_t)p->stride_u64, m->words, stride);
                size_t o = (size_t)r * 4u;
                ob->data[o] = (uint8_t)(c & 255u); ob->data[o + 1] = (uint8_t)((c >> 8) & 255u);
                ob->data[o + 2] = (uint8_t)((c >> 16) & 255u); ob->data[o + 3] = (uint8_t)((c >> 24) & 255u);
            }
        }
        *out = kz_kir_bool(1); return 1;
    }
    if (strcmp(name, "bitplane_popcnt_diff") == 0 && nargs >= 4) {
        kaze_bitplane_t *f = kaze_bp_handle_get((int)kz_kir_as_i64(args[0]));
        kaze_bitplane_t *p = kaze_bp_handle_get((int)kz_kir_as_i64(args[1]));
        kaze_bitplane_t *n = kaze_bp_handle_get((int)kz_kir_as_i64(args[2]));
        KzKirObj *lo = (args[3] & KZ_KIR_TAG_MASK) == KZ_KIR_TAG_OBJ ? (KzKirObj *)(uintptr_t)(args[3] & KZ_KIR_PAY_MASK) : NULL;
        size_t cnt = (lo && lo->kind == KZ_KIR_VEC && lo->as.v) ? lo->as.v->len : 0u, i;
        KzKirVal res = kz_kir_vec_new((int64_t)cnt);
        if (cnt > 0 && f && p && n && cnt <= 2147483647u) {
            int32_t *ids = (int32_t *)malloc(cnt * sizeof *ids);
            int64_t *vals = (int64_t *)malloc(cnt * sizeof *vals);
            if (ids && vals) {
                for (i = 0; i < cnt; i++) ids[i] = (int32_t)kz_kir_as_i64(lo->as.v->items[i]);
                kaze_bitplane_popcnt_diff(f, p, n, ids, (int32_t)cnt, vals);
                for (i = 0; i < cnt; i++) kz_kir_vec_push(res, kz_kir_i64(vals[i]));
            }
            free(ids); free(vals);
        }
        *out = res; return 1;
    }
    if (strcmp(name, "bitplane_store") == 0 && nargs >= 2) {
        kaze_bitplane_t *bp = kaze_bp_handle_get((int)kz_kir_as_i64(args[0]));
        kaze_bin_buf_t *b = kaze_bin_handle_get((int)kz_kir_as_i64(args[1]));
        *out = kz_kir_bool((bp && b) ? kaze_bp_store(bp, b->data, b->len) : false); return 1;
    }
    if (strcmp(name, "bitplane_load") == 0 && nargs >= 2) {
        kaze_bitplane_t *bp = kaze_bp_handle_get((int)kz_kir_as_i64(args[0]));
        kaze_bin_buf_t *b = kaze_bin_handle_get((int)kz_kir_as_i64(args[1]));
        *out = kz_kir_bool((bp && b) ? kaze_bp_load(bp, b->data, b->len) : false); return 1;
    }

    /* ---- std/ioq (dist/kaze_ioq.c) ---- */
    if (strcmp(name, "ioq_queue_error") == 0 && nargs >= 1) { *out = kz_kir_str(kaze_ioq_error(kaze_ioq_handle_get((int)kz_kir_as_i64(args[0])))); return 1; }
    if (strcmp(name, "ioq_queue_open") == 0 && nargs >= 3) {
        kaze_ioq_t *q = kaze_ioq_open((int)kz_kir_as_i64(args[0]), (int)kz_kir_as_i64(args[1]), (int)kz_kir_as_i64(args[2]));
        int h = q ? kaze_ioq_handle_new(q) : 0;
        if (q && !h) kaze_ioq_close(q);
        *out = kz_kir_i64(h); return 1;
    }
    if ((strcmp(name, "ioq_queue_submit") == 0 || strcmp(name, "ioq_queue_submit_read") == 0) && nargs >= 4) {
        kaze_ioq_t *q = kaze_ioq_handle_get((int)kz_kir_as_i64(args[0]));
        kaze_bin_buf_t *b = kaze_bin_handle_get((int)kz_kir_as_i64(args[3]));
        int64_t len = kz_kir_as_i64(args[2]);
        *out = kz_kir_i64((q && b && len >= 0 && (size_t)len <= b->len) ? kaze_ioq_submit(q, kz_kir_as_i64(args[1]), (size_t)len, b->data) : -1); return 1;
    }
    if (strcmp(name, "ioq_queue_submit_write") == 0 && nargs >= 4) {
        kaze_ioq_t *q = kaze_ioq_handle_get((int)kz_kir_as_i64(args[0]));
        kaze_bin_buf_t *b = kaze_bin_handle_get((int)kz_kir_as_i64(args[3]));
        int64_t len = kz_kir_as_i64(args[2]);
        *out = kz_kir_i64((q && b && len >= 0 && (size_t)len <= b->len) ? kaze_ioq_submit_write(q, kz_kir_as_i64(args[1]), (size_t)len, b->data) : -1); return 1;
    }
    if (strcmp(name, "ioq_queue_poll") == 0 && nargs >= 1) { *out = kz_kir_i64(kaze_ioq_poll(kaze_ioq_handle_get((int)kz_kir_as_i64(args[0])))); return 1; }
    if (strcmp(name, "ioq_queue_wait") == 0 && nargs >= 2) { *out = kz_kir_bool(kaze_ioq_wait(kaze_ioq_handle_get((int)kz_kir_as_i64(args[0])), (int)kz_kir_as_i64(args[1]))); return 1; }
    if (strcmp(name, "ioq_queue_ok") == 0 && nargs >= 2) { *out = kz_kir_bool(kaze_ioq_ok(kaze_ioq_handle_get((int)kz_kir_as_i64(args[0])), (int)kz_kir_as_i64(args[1]))); return 1; }
    if (strcmp(name, "ioq_queue_close") == 0 && nargs >= 1) {
        /* handle_free drains, joins, and releases the queue. */
        *out = kz_kir_bool(kaze_ioq_handle_free((int)kz_kir_as_i64(args[0])));
        return 1;
    }
    if (strcmp(name, "ioq_queue_ready") == 0 && nargs >= 1) { *out = kz_kir_i64(kaze_ioq_ready(kaze_ioq_handle_get((int)kz_kir_as_i64(args[0])))); return 1; }
    if (strcmp(name, "ioq_queue_inflight") == 0 && nargs >= 1) { *out = kz_kir_i64(kaze_ioq_inflight(kaze_ioq_handle_get((int)kz_kir_as_i64(args[0])))); return 1; }
    return 0;
}

void kz_kir_ext_register(void)
{
    kz_kir_rt_set_ext(kz_kir_ext_dispatch);
}
