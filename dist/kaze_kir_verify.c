/* kaze_kir_verify.c — standalone zero-heap post-opt KIR verifier (Plan 35 U1).
 *
 * Pure ANSI C99. Zero malloc/free. Every table is allocated from either the
 * caller-supplied kaze_arena_t (marked and rewound) or a bounded static buffer
 * when running freestanding without an arena.
 */
#include "kaze_kir_verify.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ── hard table caps (bounded memory, safe on MCU/Wasm) ────────────────── */

#ifdef KAZE_NO_HEAP
#define KV_MAX_NEEDS     64u
#define KV_MAX_FUNCS     256u
#define KV_MAX_CALLS     512u
#define KV_MAX_BLOCKS    256u
#define KV_MAX_VALS      2048u
#define KV_MAX_TOKENS    40u
#else
#define KV_MAX_NEEDS     128u
#define KV_MAX_FUNCS     2048u
#define KV_MAX_CALLS     16384u
#define KV_MAX_BLOCKS    2048u
#define KV_MAX_VALS      12288u
#define KV_MAX_TOKENS    128u
#endif
#define KV_MAX_SECRETS   64u
#define KV_MAX_SUCCS     16u
#define KV_BIT_WORDS     ((KV_MAX_BLOCKS + 31u) / 32u)
#define KV_SEC_WORDS     ((KV_MAX_SECRETS + 31u) / 32u)
#define KV_NAME_LEN      64u

typedef struct kv_block {
    char name[KV_NAME_LEN];
    uint32_t succ[KV_MAX_SUCCS];
    uint32_t nsucc;
    uint8_t terminated;
    uint8_t has_loop_tick;
    uint8_t is_exit_ret;
    uint8_t is_exit_trap;
    uint32_t dom[KV_BIT_WORDS];
    /* Must-zeroed secret bitset at block entry and exit (rule 4). */
    uint32_t sec_in[KV_SEC_WORDS];
    uint32_t sec_gen[KV_SEC_WORDS];
    uint32_t sec_out[KV_SEC_WORDS];
    uint32_t line;
} kv_block_t;

typedef struct kv_val {
    char name[KV_NAME_LEN];
    uint32_t def_blk;
    uint8_t has_region;
    uint8_t is_secret;
    int32_t region;
    int32_t secret_idx; /* index into secrets[], or -1 */
    uint32_t line;
} kv_val_t;

typedef struct kv_edge_fix {
    uint32_t from_blk;
    char target[KV_NAME_LEN];
    uint32_t line;
} kv_edge_fix_t;

typedef struct kv_use_fix {
    uint32_t blk;
    char val[KV_NAME_LEN];
    uint32_t line;
} kv_use_fix_t;

typedef struct kv_func_rec {
    char name[KV_NAME_LEN];
    uint8_t has_frame_enter;
    uint8_t has_frame_leave;
    uint8_t has_ret;
    uint32_t line;
    uint32_t call_start;
    uint32_t call_count;
} kv_func_rec_t;

typedef struct kv_ws {
    char needs[KV_MAX_NEEDS][KV_NAME_LEN];
    uint32_t nneeds;

    kv_func_rec_t funcs[KV_MAX_FUNCS];
    uint32_t nfuncs;
    char calls[KV_MAX_CALLS][KV_NAME_LEN];
    uint32_t ncalls;

    /* per-function scratch */
    kv_block_t blocks[KV_MAX_BLOCKS];
    uint32_t nblocks;
    kv_val_t vals[KV_MAX_VALS];
    uint32_t nvals;
    char secrets[KV_MAX_SECRETS][KV_NAME_LEN];
    uint32_t nsecrets;

    kv_edge_fix_t edges[KV_MAX_BLOCKS * 4u];
    uint32_t nedges;
    kv_use_fix_t uses[KV_MAX_VALS * 3u];
    uint32_t nuses;

    uint8_t reachable[KV_MAX_BLOCKS];
    uint8_t dfs_color[KV_MAX_BLOCKS];
    uint8_t fn_reach[KV_MAX_FUNCS];
} kv_ws_t;

static kv_ws_t g_kv_static_ws;

/* ── diagnostics helpers ───────────────────────────────────────────────── */

static int kv_fail(kz_kir_diag_t *d, uint32_t rule, uint32_t line,
                   const char *fn, const char *fmt, ...)
{
    if (d != NULL) {
        va_list ap;
        memset(d, 0, sizeof *d);
        snprintf(d->code, sizeof d->code, "E_KAZE_IR_INVALID");
        d->line = line;
        d->rule = rule;
        if (fn != NULL) snprintf(d->func, sizeof d->func, "%s", fn);
        va_start(ap, fmt);
        vsnprintf(d->message, sizeof d->message, fmt, ap);
        va_end(ap);
    }
    return 0;
}

static void kv_copy(char *dst, size_t cap, const char *src, size_t slen)
{
    size_t n = slen < (cap - 1u) ? slen : (cap - 1u);
    if (n > 0) memcpy(dst, src, n);
    dst[n] = '\0';
}

/* ── KIR ISA tables (mirror compiler/kir_isa.kaze exactly) ─────────────── */

static int kv_is_type(const char *t)
{
    static const char *const k_types[] = {
        "void", "bool", "i64", "f64", "u8", "ptr", "str_view",
        "struct", "slice", "vec", "val"
    };
    size_t i;
    for (i = 0; i < sizeof k_types / sizeof k_types[0]; i++) {
        if (strcmp(t, k_types[i]) == 0) return 1;
    }
    return 0;
}

static int kv_is_opcode(const char *op)
{
    static const char *const k_ops[] = {
        "const_i64", "const_f64", "const_bool", "const_unit", "const_str", "copy",
        "iadd_checked", "isub_checked", "imul_checked", "idiv_checked", "imod_checked",
        "iadd_wrap", "isub_wrap", "imul_wrap", "iadd_sat", "isub_sat", "imul_sat",
        "fadd", "fsub", "fmul", "fdiv", "fassert_finite",
        "arena_alloc", "arena_mark", "arena_rewind", "bounds_check", "secret_zero",
        "br", "cond_br", "switch", "call", "call_cap", "ret",
        "trap", "loop_tick", "frame_enter", "frame_leave", "fuel_tick",
        "par_for", "par_map", "par_filter"
    };
    size_t i;
    for (i = 0; i < sizeof k_ops / sizeof k_ops[0]; i++) {
        if (strcmp(op, k_ops[i]) == 0) return 1;
    }
    return 0;
}

static int kv_is_terminator(const char *op)
{
    return strcmp(op, "br") == 0 || strcmp(op, "cond_br") == 0 ||
           strcmp(op, "switch") == 0 || strcmp(op, "ret") == 0 ||
           strcmp(op, "trap") == 0;
}

static int kv_is_side_effect(const char *s)
{
    return strcmp(s, "Pure") == 0 || strcmp(s, "ReadOnly") == 0 ||
           strcmp(s, "IdempotentWrite") == 0 ||
           strcmp(s, "NonIdempotentWrite") == 0 ||
           strcmp(s, "Irreversible") == 0;
}

static int kv_is_outcome(const char *s)
{
    return strcmp(s, "Ok") == 0 || strcmp(s, "Denied") == 0 ||
           strcmp(s, "Invalid") == 0 || strcmp(s, "Transient") == 0 ||
           strcmp(s, "OutcomeUnknown") == 0 || strcmp(s, "Cancelled") == 0 ||
           strcmp(s, "Fatal") == 0;
}

static int kv_is_forbidden_jmp(const char *s)
{
    return strcmp(s, "setjmp") == 0 || strcmp(s, "longjmp") == 0 ||
           strcmp(s, "_setjmp") == 0 || strcmp(s, "_longjmp") == 0 ||
           strcmp(s, "sigsetjmp") == 0 || strcmp(s, "siglongjmp") == 0 ||
           strcmp(s, "__builtin_setjmp") == 0 || strcmp(s, "__builtin_longjmp") == 0;
}

static int kv_has_need(const kv_ws_t *ws, const char *fam)
{
    uint32_t i;
    for (i = 0; i < ws->nneeds; i++) {
        if (strcmp(ws->needs[i], fam) == 0) return 1;
    }
    return 0;
}

/* ── tokenizer (whitespace + quoted strings, strips trailing @line) ────── */

static int kv_tokenize_line(const char *line, size_t len,
                            char toks[KV_MAX_TOKENS][KV_NAME_LEN],
                            uint32_t *out_n)
{
    size_t i = 0;
    uint32_t n = 0;
    while (i < len && n < KV_MAX_TOKENS) {
        size_t start;
        while (i < len && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) i++;
        if (i >= len) break;
        if (line[i] == '"') {
            /* skip quoted string literal, store marker "\"\"" */
            i++;
            while (i < len) {
                if (line[i] == '\\' && i + 1u < len) { i += 2u; continue; }
                if (line[i] == '"') { i++; break; }
                i++;
            }
            kv_copy(toks[n++], KV_NAME_LEN, "\"\"", 2u);
            continue;
        }
        start = i;
        while (i < len && line[i] != ' ' && line[i] != '\t' && line[i] != '\r') i++;
        kv_copy(toks[n++], KV_NAME_LEN, line + start, i - start);
    }
    *out_n = n;
    return 1;
}

/* Parse %vN:<type>[:r<id>][:secret] */
static int kv_parse_typed_ssa(const char *tok, char name[KV_NAME_LEN],
                              char ty[KV_NAME_LEN], uint8_t *has_reg,
                              int32_t *reg, uint8_t *is_sec)
{
    const char *p = tok;
    const char *colon;
    *has_reg = 0;
    *reg = 0;
    *is_sec = 0;
    if (p[0] != '%') return 0;
    colon = strchr(p, ':');
    if (colon == NULL) return 0;
    kv_copy(name, KV_NAME_LEN, p, (size_t)(colon - p));
    p = colon + 1;
    colon = strchr(p, ':');
    if (colon == NULL) {
        kv_copy(ty, KV_NAME_LEN, p, strlen(p));
        return kv_is_type(ty);
    }
    kv_copy(ty, KV_NAME_LEN, p, (size_t)(colon - p));
    if (!kv_is_type(ty)) return 0;
    p = colon + 1;
    while (p != NULL && *p != '\0') {
        const char *next = strchr(p, ':');
        size_t slen = next ? (size_t)(next - p) : strlen(p);
        char tag[KV_NAME_LEN];
        kv_copy(tag, sizeof tag, p, slen);
        if (strcmp(tag, "secret") == 0) {
            *is_sec = 1;
        } else if (tag[0] == 'r' && tag[1] >= '0' && tag[1] <= '9') {
            int32_t rv = 0;
            size_t k;
            for (k = 1; k < slen; k++) {
                if (tag[k] < '0' || tag[k] > '9') return 0;
                if (rv > 1000000) return 0;
                rv = rv * 10 + (int32_t)(tag[k] - '0');
            }
            *has_reg = 1;
            *reg = rv;
        } else {
            return 0;
        }
        p = next ? next + 1 : NULL;
    }
    return 1;
}

static int kv_find_block(const kv_ws_t *ws, const char *name)
{
    uint32_t i;
    for (i = 0; i < ws->nblocks; i++) {
        if (strcmp(ws->blocks[i].name, name) == 0) return (int)i;
    }
    return -1;
}

static int kv_find_val(const kv_ws_t *ws, const char *name)
{
    uint32_t i;
    for (i = 0; i < ws->nvals; i++) {
        if (strcmp(ws->vals[i].name, name) == 0) return (int)i;
    }
    return -1;
}

static int kv_find_func(const kv_ws_t *ws, const char *name)
{
    uint32_t i;
    for (i = 0; i < ws->nfuncs; i++) {
        if (strcmp(ws->funcs[i].name, name) == 0) return (int)i;
    }
    return -1;
}

static int kv_add_val(kv_ws_t *ws, const char *name, uint32_t def_blk,
                      uint8_t has_reg, int32_t reg, uint8_t is_sec,
                      uint32_t line, const char *fn, kz_kir_diag_t *diag)
{
    kv_val_t *v;
    if (kv_find_val(ws, name) >= 0) {
        return kv_fail(diag, 1, line, fn, "SSA value '%s' is defined more than once", name);
    }
    if (ws->nvals >= KV_MAX_VALS) {
        return kv_fail(diag, 1, line, fn, "function exceeds verifier SSA cap (%u)", KV_MAX_VALS);
    }
    v = &ws->vals[ws->nvals++];
    memset(v, 0, sizeof *v);
    kv_copy(v->name, sizeof v->name, name, strlen(name));
    v->def_blk = def_blk;
    v->has_region = has_reg;
    v->region = reg;
    v->is_secret = is_sec;
    v->secret_idx = -1;
    v->line = line;
    if (is_sec) {
        if (ws->nsecrets >= KV_MAX_SECRETS) {
            return kv_fail(diag, 4, line, fn, "function exceeds secret slot cap (%u)", KV_MAX_SECRETS);
        }
        v->secret_idx = (int32_t)ws->nsecrets;
        kv_copy(ws->secrets[ws->nsecrets++], KV_NAME_LEN, name, strlen(name));
    }
    return 1;
}

static int kv_parse_region_num(const char *tok, int32_t *out)
{
    int32_t v = 0;
    size_t i = 0;
    if (tok[0] == 'r') i = 1;
    if (tok[i] == '\0') return 0;
    for (; tok[i] != '\0'; i++) {
        if (tok[i] < '0' || tok[i] > '9') return 0;
        if (v > 1000000) return 0;
        v = v * 10 + (int32_t)(tok[i] - '0');
    }
    *out = v;
    return 1;
}

/* ── per-function CFG, dominance, secret-zero, and loop checks ─────────── */

static void kv_mark_reachable(kv_ws_t *ws, uint32_t b)
{
    uint32_t i;
    if (b >= ws->nblocks || ws->reachable[b]) return;
    ws->reachable[b] = 1;
    for (i = 0; i < ws->blocks[b].nsucc; i++) {
        kv_mark_reachable(ws, ws->blocks[b].succ[i]);
    }
}

static int kv_check_cycle_has_tick(kv_ws_t *ws, uint32_t u,
                                   uint32_t stack[KV_MAX_BLOCKS], uint32_t sp,
                                   const char *fn, kz_kir_diag_t *diag)
{
    uint32_t i;
    ws->dfs_color[u] = 1; /* grey (on stack) */
    stack[sp++] = u;
    for (i = 0; i < ws->blocks[u].nsucc; i++) {
        uint32_t v = ws->blocks[u].succ[i];
        if (v >= ws->nblocks) continue;
        if (ws->dfs_color[v] == 1) {
            /* Found a back-edge u -> v; ensure at least one block in v..u has loop_tick. */
            int32_t k = (int32_t)sp - 1;
            int has_tick = 0;
            while (k >= 0) {
                if (ws->blocks[stack[k]].has_loop_tick) { has_tick = 1; break; }
                if (stack[k] == v) break;
                k--;
            }
            if (!has_tick) {
                return kv_fail(diag, 6, ws->blocks[v].line, fn,
                               "CFG loop cycle at block '%s' contains no loop_tick instruction",
                               ws->blocks[v].name);
            }
        } else if (ws->dfs_color[v] == 0) {
            if (!kv_check_cycle_has_tick(ws, v, stack, sp, fn, diag)) return 0;
        }
    }
    ws->dfs_color[u] = 2; /* black */
    return 1;
}

static int kv_verify_function_end(kv_ws_t *ws, const char *fn, uint32_t fn_line,
                                  kz_kir_diag_t *diag)
{
    uint32_t i, j, w;
    int changed;
    uint32_t dfs_stack[KV_MAX_BLOCKS];

    if (ws->nblocks == 0) {
        return kv_fail(diag, 2, fn_line, fn, "function '%s' has no basic blocks", fn);
    }

    /* Rule 2: every block ends with a terminator; resolve edge targets. */
    for (i = 0; i < ws->nblocks; i++) {
        if (!ws->blocks[i].terminated) {
            return kv_fail(diag, 2, ws->blocks[i].line, fn,
                           "basic block '%s' does not end with a terminator",
                           ws->blocks[i].name);
        }
        ws->blocks[i].nsucc = 0;
    }
    for (i = 0; i < ws->nedges; i++) {
        int dst = kv_find_block(ws, ws->edges[i].target);
        uint32_t src = ws->edges[i].from_blk;
        if (dst < 0) {
            return kv_fail(diag, 2, ws->edges[i].line, fn,
                           "branch target block '%s' does not exist", ws->edges[i].target);
        }
        if (ws->blocks[src].nsucc < KV_MAX_SUCCS) {
            ws->blocks[src].succ[ws->blocks[src].nsucc++] = (uint32_t)dst;
        }
    }

    /* Reachability from entry block 0. */
    memset(ws->reachable, 0, sizeof ws->reachable);
    kv_mark_reachable(ws, 0);

    /* Rule 1: iterative dominator computation over reachable blocks. */
    for (i = 0; i < ws->nblocks; i++) {
        if (i == 0) {
            memset(ws->blocks[i].dom, 0, sizeof ws->blocks[i].dom);
            ws->blocks[i].dom[0] = 1u;
        } else {
            memset(ws->blocks[i].dom, 0xFF, sizeof ws->blocks[i].dom);
        }
    }
    changed = 1;
    while (changed) {
        changed = 0;
        for (i = 1; i < ws->nblocks; i++) {
            uint32_t ndom[KV_BIT_WORDS];
            int has_pred = 0;
            uint32_t p, s;
            if (!ws->reachable[i]) continue;
            memset(ndom, 0xFF, sizeof ndom);
            for (p = 0; p < ws->nblocks; p++) {
                if (!ws->reachable[p]) continue;
                for (s = 0; s < ws->blocks[p].nsucc; s++) {
                    if (ws->blocks[p].succ[s] == i) {
                        for (w = 0; w < KV_BIT_WORDS; w++) ndom[w] &= ws->blocks[p].dom[w];
                        has_pred = 1;
                        break;
                    }
                }
            }
            if (!has_pred) continue;
            ndom[i / 32u] |= (1u << (i % 32u));
            for (w = 0; w < KV_BIT_WORDS; w++) {
                if (ndom[w] != ws->blocks[i].dom[w]) {
                    ws->blocks[i].dom[w] = ndom[w];
                    changed = 1;
                }
            }
        }
    }

    /* Rule 1: verify every SSA use is defined and dominated by its definition. */
    for (i = 0; i < ws->nuses; i++) {
        int vi = kv_find_val(ws, ws->uses[i].val);
        uint32_t use_b = ws->uses[i].blk;
        uint32_t def_b;
        if (vi < 0) {
            return kv_fail(diag, 1, ws->uses[i].line, fn,
                           "use of undefined SSA value '%s'", ws->uses[i].val);
        }
        if (!ws->reachable[use_b]) continue;
        def_b = ws->vals[vi].def_blk;
        if ((ws->blocks[use_b].dom[def_b / 32u] & (1u << (def_b % 32u))) == 0) {
            return kv_fail(diag, 1, ws->uses[i].line, fn,
                           "SSA value '%s' (defined in block '%s') does not dominate use in block '%s'",
                           ws->uses[i].val, ws->blocks[def_b].name, ws->blocks[use_b].name);
        }
    }

    /* Rule 4: must-zero dataflow for every secret-flagged slot on all exits. */
    if (ws->nsecrets > 0) {
        uint32_t full[KV_SEC_WORDS];
        memset(full, 0, sizeof full);
        for (i = 0; i < ws->nsecrets; i++) full[i / 32u] |= (1u << (i % 32u));
        for (i = 0; i < ws->nblocks; i++) {
            if (i == 0) {
                memset(ws->blocks[i].sec_in, 0, sizeof ws->blocks[i].sec_in);
            } else {
                memcpy(ws->blocks[i].sec_in, full, sizeof full);
            }
            memcpy(ws->blocks[i].sec_out, ws->blocks[i].sec_gen, sizeof full);
        }
        changed = 1;
        while (changed) {
            changed = 0;
            for (i = 0; i < ws->nblocks; i++) {
                uint32_t nin[KV_SEC_WORDS];
                uint32_t nout[KV_SEC_WORDS];
                uint32_t p, s;
                if (!ws->reachable[i]) continue;
                if (i == 0) {
                    memset(nin, 0, sizeof nin);
                } else {
                    int has_pred = 0;
                    memcpy(nin, full, sizeof full);
                    for (p = 0; p < ws->nblocks; p++) {
                        if (!ws->reachable[p]) continue;
                        for (s = 0; s < ws->blocks[p].nsucc; s++) {
                            if (ws->blocks[p].succ[s] == i) {
                                for (w = 0; w < KV_SEC_WORDS; w++) nin[w] &= ws->blocks[p].sec_out[w];
                                has_pred = 1;
                                break;
                            }
                        }
                    }
                    if (!has_pred) memset(nin, 0, sizeof nin);
                }
                for (w = 0; w < KV_SEC_WORDS; w++) {
                    nout[w] = nin[w] | ws->blocks[i].sec_gen[w];
                    if (nin[w] != ws->blocks[i].sec_in[w] || nout[w] != ws->blocks[i].sec_out[w]) {
                        ws->blocks[i].sec_in[w] = nin[w];
                        ws->blocks[i].sec_out[w] = nout[w];
                        changed = 1;
                    }
                }
            }
        }
        for (i = 0; i < ws->nblocks; i++) {
            if (!ws->reachable[i]) continue;
            if (ws->blocks[i].is_exit_ret || ws->blocks[i].is_exit_trap) {
                for (j = 0; j < ws->nsecrets; j++) {
                    if ((ws->blocks[i].sec_out[j / 32u] & (1u << (j % 32u))) == 0) {
                        return kv_fail(diag, 4, ws->blocks[i].line, fn,
                                       "secret slot '%s' is not zeroed with secret_zero on exit block '%s'",
                                       ws->secrets[j], ws->blocks[i].name);
                    }
                }
            }
        }
    }

    /* Rule 6: every CFG loop cycle must contain a loop_tick. */
    memset(ws->dfs_color, 0, sizeof ws->dfs_color);
    if (!kv_check_cycle_has_tick(ws, 0, dfs_stack, 0, fn, diag)) return 0;

    return 1;
}

/* Rule 6: call-graph recursion check across the module. */
static void kv_fn_dfs(kv_ws_t *ws, uint32_t fi)
{
    uint32_t i;
    kv_func_rec_t *fr = &ws->funcs[fi];
    for (i = 0; i < fr->call_count; i++) {
        int ti = kv_find_func(ws, ws->calls[fr->call_start + i]);
        if (ti < 0) continue;
        if (!ws->fn_reach[ti]) {
            ws->fn_reach[ti] = 1;
            kv_fn_dfs(ws, (uint32_t)ti);
        }
    }
}

static int kv_check_recursion(kv_ws_t *ws, kz_kir_diag_t *diag)
{
    uint32_t i;
    for (i = 0; i < ws->nfuncs; i++) {
        memset(ws->fn_reach, 0, sizeof ws->fn_reach);
        kv_fn_dfs(ws, i);
        if (ws->fn_reach[i]) {
            if (!ws->funcs[i].has_frame_enter) {
                return kv_fail(diag, 6, ws->funcs[i].line, ws->funcs[i].name,
                               "recursive function '%s' is missing frame_enter",
                               ws->funcs[i].name);
            }
            if (ws->funcs[i].has_ret && !ws->funcs[i].has_frame_leave) {
                return kv_fail(diag, 6, ws->funcs[i].line, ws->funcs[i].name,
                               "recursive function '%s' is missing frame_leave before ret",
                               ws->funcs[i].name);
            }
        }
    }
    return 1;
}

/* ── main entrypoints ──────────────────────────────────────────────────── */

int kz_kir_verify_arena(const char *kir, size_t len,
                        kz_kir_diag_t *out_diag, kaze_arena_t *arena)
{
    kv_ws_t *ws = &g_kv_static_ws;
    kaze_arena_mark_t mark;
    int used_arena = 0;
    size_t pos = 0;
    uint32_t lineno = 0;
    int saw_header = 0;
    int in_func = 0;
    int32_t cur_fn = -1;
    int32_t cur_blk = -1;

    if (out_diag != NULL) memset(out_diag, 0, sizeof *out_diag);
    if (kir == NULL || len == 0) {
        return kv_fail(out_diag, 0, 1, NULL, "KIR input is empty");
    }
    if (arena != NULL) {
        mark = kaze_arena_mark(arena);
        ws = (kv_ws_t *)kmalloc(arena, sizeof *ws);
        if (ws == NULL) {
            return kv_fail(out_diag, 0, 0, NULL, "arena too small for KIR verifier workspace");
        }
        used_arena = 1;
    }
    memset(ws, 0, sizeof *ws);

    while (pos < len) {
        size_t start = pos;
        size_t end;
        char toks[KV_MAX_TOKENS][KV_NAME_LEN];
        uint32_t ntok = 0;
        const char *fn_name = cur_fn >= 0 ? ws->funcs[cur_fn].name : NULL;

        lineno++;
        while (pos < len && kir[pos] != '\n') pos++;
        end = pos;
        if (pos < len && kir[pos] == '\n') pos++;

        kv_tokenize_line(kir + start, end - start, toks, &ntok);
        if (ntok == 0) continue;
        if (toks[0][0] == '#') continue;

        /* Strip trailing @line tag. */
        if (ntok > 0 && toks[ntok - 1][0] == '@' && toks[ntok - 1][1] >= '0' && toks[ntok - 1][1] <= '9') {
            ntok--;
            if (ntok == 0) continue;
        }

        if (!saw_header) {
            if (ntok == 2 && strcmp(toks[0], "kir") == 0 && strcmp(toks[1], "1") == 0) {
                saw_header = 1;
                continue;
            }
            if (used_arena) kaze_arena_rewind(arena, mark);
            return kv_fail(out_diag, 0, lineno, NULL, "expected 'kir 1' header");
        }

        if (!in_func) {
            if (strcmp(toks[0], "need") == 0 && ntok >= 2) {
                if (ws->nneeds < KV_MAX_NEEDS) {
                    kv_copy(ws->needs[ws->nneeds++], KV_NAME_LEN, toks[1], strlen(toks[1]));
                }
                continue;
            }
            if (strcmp(toks[0], "record") == 0 && ntok >= 2) {
                continue;
            }
            if (strcmp(toks[0], "func") == 0 && ntok >= 2) {
                kv_func_rec_t *fr;
                if (ws->nfuncs >= KV_MAX_FUNCS) {
                    if (used_arena) kaze_arena_rewind(arena, mark);
                    return kv_fail(out_diag, 0, lineno, toks[1], "module exceeds function cap (%u)", KV_MAX_FUNCS);
                }
                cur_fn = (int32_t)ws->nfuncs++;
                fr = &ws->funcs[cur_fn];
                memset(fr, 0, sizeof *fr);
                kv_copy(fr->name, sizeof fr->name, toks[1], strlen(toks[1]));
                fr->line = lineno;
                fr->call_start = ws->ncalls;
                fr->call_count = 0;
                ws->nblocks = 0;
                ws->nvals = 0;
                ws->nsecrets = 0;
                ws->nedges = 0;
                ws->nuses = 0;
                cur_blk = -1;
                in_func = 1;
                continue;
            }
            if (used_arena) kaze_arena_rewind(arena, mark);
            return kv_fail(out_diag, 0, lineno, NULL, "unexpected top-level directive '%s'", toks[0]);
        }

        /* Inside func ... endfunc */
        if (strcmp(toks[0], "endfunc") == 0) {
            if (!kv_verify_function_end(ws, fn_name, ws->funcs[cur_fn].line, out_diag)) {
                if (used_arena) kaze_arena_rewind(arena, mark);
                return 0;
            }
            in_func = 0;
            cur_fn = -1;
            cur_blk = -1;
            continue;
        }

        if (strcmp(toks[0], "block") == 0 && ntok >= 2) {
            /* block b0(%v0:i64:r0, ...): */
            const char *braw = toks[1];
            const char *lp = strchr(braw, '(');
            char bname[KV_NAME_LEN];
            kv_block_t *blk;
            if (ws->nblocks >= KV_MAX_BLOCKS) {
                if (used_arena) kaze_arena_rewind(arena, mark);
                return kv_fail(out_diag, 2, lineno, fn_name, "function exceeds block cap (%u)", KV_MAX_BLOCKS);
            }
            if (lp != NULL) kv_copy(bname, sizeof bname, braw, (size_t)(lp - braw));
            else {
                size_t bl = strlen(braw);
                if (bl > 0 && braw[bl - 1] == ':') bl--;
                kv_copy(bname, sizeof bname, braw, bl);
            }
            if (kv_find_block(ws, bname) >= 0) {
                if (used_arena) kaze_arena_rewind(arena, mark);
                return kv_fail(out_diag, 2, lineno, fn_name, "duplicate basic block '%s'", bname);
            }
            cur_blk = (int32_t)ws->nblocks++;
            blk = &ws->blocks[cur_blk];
            memset(blk, 0, sizeof *blk);
            kv_copy(blk->name, sizeof blk->name, bname, strlen(bname));
            blk->line = lineno;
            /* Parse any inline block params inside line slice between '(' and ')'. */
            {
                const char *lstart = memchr(kir + start, '(', end - start);
                const char *rend = lstart ? memchr(lstart, ')', (size_t)((kir + end) - lstart)) : NULL;
                if (lstart != NULL && rend != NULL && rend > lstart + 1) {
                    const char *p = lstart + 1;
                    while (p < rend) {
                        const char *comma = memchr(p, ',', (size_t)(rend - p));
                        const char *pend = comma ? comma : rend;
                        char ptok[KV_NAME_LEN], pname[KV_NAME_LEN], pty[KV_NAME_LEN];
                        uint8_t hreg = 0, is_sec = 0;
                        int32_t rv = 0;
                        while (p < pend && (*p == ' ' || *p == '\t')) p++;
                        if (pend > p) {
                            kv_copy(ptok, sizeof ptok, p, (size_t)(pend - p));
                            if (!kv_parse_typed_ssa(ptok, pname, pty, &hreg, &rv, &is_sec)) {
                                if (used_arena) kaze_arena_rewind(arena, mark);
                                return kv_fail(out_diag, 1, lineno, fn_name,
                                               "invalid block parameter '%s'", ptok);
                            }
                            if (!kv_add_val(ws, pname, (uint32_t)cur_blk, hreg, rv, is_sec,
                                            lineno, fn_name, out_diag)) {
                                if (used_arena) kaze_arena_rewind(arena, mark);
                                return 0;
                            }
                        }
                        p = comma ? comma + 1 : rend;
                    }
                }
            }
            continue;
        }

        if (cur_blk < 0) {
            if (used_arena) kaze_arena_rewind(arena, mark);
            return kv_fail(out_diag, 2, lineno, fn_name, "instruction outside any basic block");
        }

        /* Rule 2: no instruction may follow a terminator. */
        if (ws->blocks[cur_blk].terminated) {
            if (used_arena) kaze_arena_rewind(arena, mark);
            return kv_fail(out_diag, 2, lineno, fn_name,
                           "instruction after terminator in block '%s'", ws->blocks[cur_blk].name);
        }

        /* Determine if line defines an SSA result (%vN:<ty> = <op> ...). */
        {
            uint32_t op_idx = 0;
            int has_lhs = 0;
            char lhs_name[KV_NAME_LEN], lhs_ty[KV_NAME_LEN];
            uint8_t lhs_hreg = 0, lhs_sec = 0;
            int32_t lhs_reg = 0;
            const char *op;
            uint32_t k;

            if (ntok >= 3 && strcmp(toks[1], "=") == 0) {
                has_lhs = 1;
                if (!kv_parse_typed_ssa(toks[0], lhs_name, lhs_ty, &lhs_hreg, &lhs_reg, &lhs_sec)) {
                    if (used_arena) kaze_arena_rewind(arena, mark);
                    return kv_fail(out_diag, 1, lineno, fn_name,
                                   "invalid SSA definition or type '%s'", toks[0]);
                }
                op_idx = 2;
            }
            op = toks[op_idx];

            /* Rule 7: forbid setjmp / longjmp anywhere. */
            if (kv_is_forbidden_jmp(op)) {
                if (used_arena) kaze_arena_rewind(arena, mark);
                return kv_fail(out_diag, 7, lineno, fn_name,
                               "forbidden non-local jump primitive '%s' in KIR", op);
            }
            /* Rule 8 (Plan 33 R5): reject stripped/raw unchecked integer div/mod/add/sub/mul. */
            if (strcmp(op, "idiv") == 0 || strcmp(op, "imod") == 0 ||
                strcmp(op, "iadd") == 0 || strcmp(op, "isub") == 0 || strcmp(op, "imul") == 0) {
                if (used_arena) kaze_arena_rewind(arena, mark);
                return kv_fail(out_diag, 8, lineno, fn_name,
                               "unchecked integer opcode '%s' forbidden in KIR; use *_checked/*_wrap/*_sat", op);
            }
            if (!kv_is_opcode(op)) {
                if (used_arena) kaze_arena_rewind(arena, mark);
                return kv_fail(out_diag, 1, lineno, fn_name,
                               "unknown KIR opcode '%s'", op);
            }

            /* Record SSA operand uses (before adding lhs so self-use is caught). */
            for (k = op_idx + 1u; k < ntok; k++) {
                if (kv_is_forbidden_jmp(toks[k])) {
                    if (used_arena) kaze_arena_rewind(arena, mark);
                    return kv_fail(out_diag, 7, lineno, fn_name,
                                   "forbidden non-local jump primitive '%s' in KIR", toks[k]);
                }
                if (toks[k][0] == '%' && ws->nuses < KV_MAX_VALS * 3u) {
                    kv_use_fix_t *u = &ws->uses[ws->nuses++];
                    u->blk = (uint32_t)cur_blk;
                    kv_copy(u->val, sizeof u->val, toks[k], strlen(toks[k]));
                    u->line = lineno;
                }
            }

            /* Rule 3: call_cap must name a declared `need` and valid SideEffectClass. */
            if (strcmp(op, "call_cap") == 0) {
                if (op_idx + 3u >= ntok) {
                    if (used_arena) kaze_arena_rewind(arena, mark);
                    return kv_fail(out_diag, 3, lineno, fn_name,
                                   "call_cap requires <family> <verb> <SideEffectClass>");
                }
                if (!kv_has_need(ws, toks[op_idx + 1u])) {
                    if (used_arena) kaze_arena_rewind(arena, mark);
                    return kv_fail(out_diag, 3, lineno, fn_name,
                                   "call_cap family '%s' is not declared in module needs",
                                   toks[op_idx + 1u]);
                }
                if (!kv_is_side_effect(toks[op_idx + 3u])) {
                    if (used_arena) kaze_arena_rewind(arena, mark);
                    return kv_fail(out_diag, 3, lineno, fn_name,
                                   "invalid SideEffectClass '%s' on call_cap",
                                   toks[op_idx + 3u]);
                }
            }

            /* Rule 5: check region ordering on __kz_store and record call graph. */
            if (strcmp(op, "call") == 0 && op_idx + 1u < ntok) {
                const char *callee = toks[op_idx + 1u];
                if (kv_is_forbidden_jmp(callee)) {
                    if (used_arena) kaze_arena_rewind(arena, mark);
                    return kv_fail(out_diag, 7, lineno, fn_name,
                                   "forbidden non-local jump target '%s' in KIR", callee);
                }
                if (strcmp(callee, "__kz_store") == 0 && op_idx + 3u < ntok) {
                    int dst_i = kv_find_val(ws, toks[op_idx + 2u]);
                    int src_i = kv_find_val(ws, toks[op_idx + 3u]);
                    if (dst_i >= 0 && src_i >= 0 &&
                        ws->vals[dst_i].has_region && ws->vals[src_i].has_region &&
                        ws->vals[src_i].region > ws->vals[dst_i].region) {
                        if (used_arena) kaze_arena_rewind(arena, mark);
                        return kv_fail(out_diag, 5, lineno, fn_name,
                                       "region escape: store from r%d into outer region r%d",
                                       (int)ws->vals[src_i].region, (int)ws->vals[dst_i].region);
                    }
                }
                if (ws->ncalls < KV_MAX_CALLS) {
                    kv_copy(ws->calls[ws->ncalls++], KV_NAME_LEN, callee, strlen(callee));
                    ws->funcs[cur_fn].call_count++;
                }
            }

            /* Rule 4: track secret_zero coverage in current block. */
            if (strcmp(op, "secret_zero") == 0 && op_idx + 1u < ntok) {
                int vi = kv_find_val(ws, toks[op_idx + 1u]);
                if (vi >= 0 && ws->vals[vi].secret_idx >= 0) {
                    uint32_t si = (uint32_t)ws->vals[vi].secret_idx;
                    ws->blocks[cur_blk].sec_gen[si / 32u] |= (1u << (si % 32u));
                }
            }

            /* Rule 5: arena_alloc region sanity. */
            if (strcmp(op, "arena_alloc") == 0 && op_idx + 1u < ntok) {
                int32_t rv = 0;
                if (!kv_parse_region_num(toks[op_idx + 1u], &rv) || rv < 0) {
                    if (used_arena) kaze_arena_rewind(arena, mark);
                    return kv_fail(out_diag, 5, lineno, fn_name,
                                   "invalid region id '%s' on arena_alloc", toks[op_idx + 1u]);
                }
                if (has_lhs && !lhs_hreg) { lhs_hreg = 1; lhs_reg = rv; }
            }

            /* Rule 6: track loop_tick and frame_enter/leave. */
            if (strcmp(op, "loop_tick") == 0) ws->blocks[cur_blk].has_loop_tick = 1;
            if (strcmp(op, "frame_enter") == 0) ws->funcs[cur_fn].has_frame_enter = 1;
            if (strcmp(op, "frame_leave") == 0) ws->funcs[cur_fn].has_frame_leave = 1;

            /* Record SSA definition. */
            if (has_lhs) {
                if (!kv_add_val(ws, lhs_name, (uint32_t)cur_blk, lhs_hreg, lhs_reg,
                                lhs_sec, lineno, fn_name, out_diag)) {
                    if (used_arena) kaze_arena_rewind(arena, mark);
                    return 0;
                }
            }

            /* Rule 2: handle terminators and collect CFG edges. */
            if (kv_is_terminator(op)) {
                ws->blocks[cur_blk].terminated = 1;
                if (strcmp(op, "ret") == 0) {
                    ws->blocks[cur_blk].is_exit_ret = 1;
                    ws->funcs[cur_fn].has_ret = 1;
                } else if (strcmp(op, "trap") == 0) {
                    if (op_idx + 1u < ntok && !kv_is_outcome(toks[op_idx + 1u])) {
                        if (used_arena) kaze_arena_rewind(arena, mark);
                        return kv_fail(out_diag, 3, lineno, fn_name,
                                       "invalid trap outcome '%s'", toks[op_idx + 1u]);
                    }
                    ws->blocks[cur_blk].is_exit_trap = 1;
                } else if (strcmp(op, "br") == 0 && op_idx + 1u < ntok) {
                    if (ws->nedges < KV_MAX_BLOCKS * 4u) {
                        kv_edge_fix_t *ef = &ws->edges[ws->nedges++];
                        ef->from_blk = (uint32_t)cur_blk;
                        kv_copy(ef->target, sizeof ef->target, toks[op_idx + 1u], strlen(toks[op_idx + 1u]));
                        ef->line = lineno;
                    }
                } else if (strcmp(op, "cond_br") == 0 && op_idx + 3u < ntok) {
                    if (ws->nedges + 1u < KV_MAX_BLOCKS * 4u) {
                        kv_edge_fix_t *e1 = &ws->edges[ws->nedges++];
                        kv_edge_fix_t *e2 = &ws->edges[ws->nedges++];
                        e1->from_blk = (uint32_t)cur_blk;
                        kv_copy(e1->target, sizeof e1->target, toks[op_idx + 2u], strlen(toks[op_idx + 2u]));
                        e1->line = lineno;
                        e2->from_blk = (uint32_t)cur_blk;
                        kv_copy(e2->target, sizeof e2->target, toks[op_idx + 3u], strlen(toks[op_idx + 3u]));
                        e2->line = lineno;
                    }
                } else if (strcmp(op, "switch") == 0) {
                    uint32_t s;
                    for (s = op_idx + 2u; s < ntok; s++) {
                        const char *colon = strchr(toks[s], ':');
                        const char *tgt = colon ? colon + 1 : toks[s];
                        if (ws->nedges < KV_MAX_BLOCKS * 4u) {
                            kv_edge_fix_t *ef = &ws->edges[ws->nedges++];
                            ef->from_blk = (uint32_t)cur_blk;
                            kv_copy(ef->target, sizeof ef->target, tgt, strlen(tgt));
                            ef->line = lineno;
                        }
                    }
                }
            }
        }
    }

    if (in_func) {
        if (used_arena) kaze_arena_rewind(arena, mark);
        return kv_fail(out_diag, 2, lineno, ws->funcs[cur_fn].name,
                       "unterminated function '%s' (missing endfunc)", ws->funcs[cur_fn].name);
    }
    if (!kv_check_recursion(ws, out_diag)) {
        if (used_arena) kaze_arena_rewind(arena, mark);
        return 0;
    }
    if (used_arena) kaze_arena_rewind(arena, mark);
    return 1;
}

int kz_kir_verify(const char *kir, size_t len, kz_kir_diag_t *out_diag)
{
    return kz_kir_verify_arena(kir, len, out_diag, NULL);
}
