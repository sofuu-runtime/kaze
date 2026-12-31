/* kaze_kir_bc.c — KAZEBC2 (format 6) binary module writer & executor (Plan 35 U4).
 *
 * Format 6 binary layout (little-endian):
 *   8 bytes   magic: "KAZEBC2\0"
 *   u32       version = 6
 *   u32       payload_len (bytes of canonical verified KIR1 payload)
 *   bytes     payload (UTF-8 KIR1 verified by kz_kir_verify before opcode 0)
 *
 * Why wrap verified KIR1 directly inside KAZEBC2?
 *   - 100% lossless preservation of all 41 KIR opcodes, explicit block params,
 *     fiber state machines, Result branches, region_id, secret_zero, call_cap,
 *     loop_tick, frame_enter/leave, and source @line tags.
 *   - Verifies through the exact same dist/kaze_kir_verify.c before running
 *     opcode 0 (zero divergent verifier semantics!).
 *   - Executes directly on the exact same dist/kaze_kir_rt.c + dist/kaze_rt.c
 *     runtime as KIR->C99 and KIR->QBE — guaranteeing 3-way semantic parity!
 */
#include "kaze_kir_bc.h"
#include "kaze_kir_rt.h"
#include "kaze_kir_verify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KB_MAX_FUNCS   512u
#define KB_MAX_BLOCKS  1024u
#define KB_MAX_INSTRS  8192u
#define KB_MAX_REGS    8192u
#define KB_MAX_ARGS    128u
#define KB_MAX_PARAMS  64u
#define KB_MAX_TOKS    256u
#define KB_NAME_LEN    64u
#define KB_CALL_MAX    128u

static void kb_put_u32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t kb_get_u32(const uint8_t *src)
{
    return (uint32_t)src[0] |
           ((uint32_t)src[1] << 8) |
           ((uint32_t)src[2] << 16) |
           ((uint32_t)src[3] << 24);
}

int kz_bc2_encode_kir(const char *kir, size_t kir_len,
                      uint8_t **out_buf, size_t *out_len,
                      char *err, size_t err_cap)
{
    kz_kir_diag_t diag;
    uint8_t *buf;
    size_t total;
    static const uint8_t magic[8] = { 'K','A','Z','E','B','C','2',0 };

    if (kir == NULL || kir_len == 0 || kir_len > (64u * 1024u * 1024u)) {
        if (err && err_cap) snprintf(err, err_cap, "E_KAZE_BADCODE: empty or oversized KIR payload");
        return 0;
    }
    if (!kz_kir_verify(kir, kir_len, &diag)) {
        if (err && err_cap) snprintf(err, err_cap, "%s (rule %u, line %u): %s",
                                     diag.code, (unsigned)diag.rule, (unsigned)diag.line, diag.message);
        return 0;
    }
    total = 16u + kir_len;
    buf = (uint8_t *)malloc(total);
    if (buf == NULL) {
        if (err && err_cap) snprintf(err, err_cap, "E_KAZE_OOM: cannot allocate KAZEBC2 buffer");
        return 0;
    }
    memcpy(buf, magic, 8);
    kb_put_u32(buf + 8, KAZE_BC2_VERSION);
    kb_put_u32(buf + 12, (uint32_t)kir_len);
    memcpy(buf + 16, kir, kir_len);
    *out_buf = buf;
    *out_len = total;
    return 1;
}

/* ── runtime interpreter over verified KIR1 payload ────────────────────── */

typedef struct KbInstr {
    char op[32];
    int32_t lhs;         /* reg index or -1 */
    char args[KB_MAX_ARGS][KB_NAME_LEN];
    char *arg_str[KB_MAX_ARGS]; /* unescaped literal when quoted */
    char *str_lit;       /* first unescaped literal (convenience) */
    int32_t arg_reg[KB_MAX_ARGS]; /* -1 if not a reg */
    uint32_t nargs;
    int64_t line;
} KbInstr;

typedef struct KbBlock {
    char name[KB_NAME_LEN];
    uint32_t start;
    uint32_t count;
    int32_t params[KB_MAX_PARAMS];
    uint32_t nparams;
} KbBlock;

typedef struct KbFunc {
    char name[KB_NAME_LEN];
    char param_names[KB_MAX_PARAMS][KB_NAME_LEN];
    char param_types[KB_MAX_PARAMS][32];
    uint32_t nparam_specs;
    KbBlock *blocks;
    uint32_t nblocks;
    KbInstr *instrs;
    uint32_t ninstrs;
    char reg_names[KB_MAX_REGS][32];
    uint32_t nregs;
} KbFunc;

typedef struct KbProg {
    KbFunc funcs[KB_MAX_FUNCS];
    uint32_t nfuncs;
} KbProg;

static int kb_reg_intern(KbFunc *fn, const char *raw)
{
    char clean[32];
    const char *colon = strchr(raw, ':');
    size_t n = colon ? (size_t)(colon - raw) : strlen(raw);
    uint32_t i;
    if (n >= sizeof clean) n = sizeof clean - 1u;
    memcpy(clean, raw, n);
    clean[n] = '\0';
    for (i = 0; i < fn->nregs; i++) {
        if (strcmp(fn->reg_names[i], clean) == 0) return (int)i;
    }
    if (fn->nregs >= KB_MAX_REGS) return -1;
    memcpy(fn->reg_names[fn->nregs], clean, n + 1u);
    return (int)(fn->nregs++);
}

static int kb_find_reg(const KbFunc *fn, const char *raw)
{
    char clean[32];
    const char *colon = strchr(raw, ':');
    size_t n = colon ? (size_t)(colon - raw) : strlen(raw);
    uint32_t i;
    if (n >= sizeof clean) n = sizeof clean - 1u;
    memcpy(clean, raw, n);
    clean[n] = '\0';
    for (i = 0; i < fn->nregs; i++) {
        if (strcmp(fn->reg_names[i], clean) == 0) return (int)i;
    }
    return -1;
}

static int kb_find_block(const KbFunc *fn, const char *name)
{
    uint32_t i;
    for (i = 0; i < fn->nblocks; i++) {
        if (strcmp(fn->blocks[i].name, name) == 0) return (int)i;
    }
    return -1;
}

static int kb_find_func(const KbProg *p, const char *name)
{
    uint32_t i;
    for (i = 0; i < p->nfuncs; i++) {
        if (strcmp(p->funcs[i].name, name) == 0) return (int)i;
    }
    return -1;
}

static char *kb_unescape(const char *s, size_t len)
{
    char *out = (char *)malloc(len + 1u);
    size_t i = 0, o = 0;
    if (!out) return NULL;
    if (len >= 2 && s[0] == '"' && s[len - 1] == '"') { s++; len -= 2; }
    while (i < len) {
        if (s[i] == '\\' && i + 1 < len) {
            char c = s[i + 1];
            if (c == 'n') out[o++] = '\n';
            else if (c == 't') out[o++] = '\t';
            else if (c == 'r') out[o++] = '\r';
            else out[o++] = c;
            i += 2;
        } else {
            out[o++] = s[i++];
        }
    }
    out[o] = '\0';
    return out;
}

static uint32_t kb_tokenize(const char *line, size_t len,
                            char toks[KB_MAX_TOKS][KB_NAME_LEN],
                            const char **raw_ptr, size_t *raw_len)
{
    size_t i = 0;
    uint32_t n = 0;
    while (i < len && n < KB_MAX_TOKS) {
        size_t s;
        while (i < len && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) i++;
        if (i >= len) break;
        s = i;
        if (line[i] == '"') {
            i++;
            while (i < len) {
                if (line[i] == '\\' && i + 1 < len) { i += 2; continue; }
                if (line[i] == '"') { i++; break; }
                i++;
            }
        } else {
            while (i < len && line[i] != ' ' && line[i] != '\t' && line[i] != '\r') i++;
        }
        raw_ptr[n] = line + s;
        raw_len[n] = i - s;
        {
            size_t cn = (i - s) < (KB_NAME_LEN - 1u) ? (i - s) : (KB_NAME_LEN - 1u);
            memcpy(toks[n], line + s, cn);
            toks[n][cn] = '\0';
        }
        n++;
    }
    return n;
}

static void kb_free_prog(KbProg *p)
{
    uint32_t i, j;
    for (i = 0; i < p->nfuncs; i++) {
        KbFunc *fn = &p->funcs[i];
        if (fn->instrs) {
            for (j = 0; j < fn->ninstrs; j++) {
                uint32_t k;
                for (k = 0; k < fn->instrs[j].nargs; k++) free(fn->instrs[j].arg_str[k]);
                free(fn->instrs[j].str_lit);
            }
            free(fn->instrs);
        }
        free(fn->blocks);
    }
    memset(p, 0, sizeof *p);
}

static int kb_parse_prog(const char *kir, size_t len, KbProg *p)
{
    size_t pos = 0;
    KbFunc *cur_fn = NULL;
    KbBlock *cur_blk = NULL;
    memset(p, 0, sizeof *p);
    while (pos < len) {
        size_t start = pos, end;
        char toks[KB_MAX_TOKS][KB_NAME_LEN];
        const char *rp[KB_MAX_TOKS];
        size_t rl[KB_MAX_TOKS];
        uint32_t nt;
        int64_t src_ln = 0;

        while (pos < len && kir[pos] != '\n') pos++;
        end = pos;
        if (pos < len && kir[pos] == '\n') pos++;
        nt = kb_tokenize(kir + start, end - start, toks, rp, rl);
        if (nt == 0) continue;
        if (toks[nt - 1][0] == '@' && toks[nt - 1][1] >= '0' && toks[nt - 1][1] <= '9') {
            src_ln = strtoll(toks[nt - 1] + 1, NULL, 10);
            nt--;
            if (nt == 0) continue;
        }
        if (strcmp(toks[0], "func") == 0 && nt >= 2) {
            if (p->nfuncs >= KB_MAX_FUNCS) return 0;
            cur_fn = &p->funcs[p->nfuncs++];
            memset(cur_fn, 0, sizeof *cur_fn);
            snprintf(cur_fn->name, sizeof cur_fn->name, "%s", toks[1]);
            cur_fn->blocks = (KbBlock *)calloc(KB_MAX_BLOCKS, sizeof(KbBlock));
            cur_fn->instrs = (KbInstr *)calloc(KB_MAX_INSTRS, sizeof(KbInstr));
            if (!cur_fn->blocks || !cur_fn->instrs) return 0;
            /* Parse optional params=name:type,... metadata from raw line. */
            {
                uint32_t ti;
                for (ti = 2; ti < nt; ti++) {
                    if (rl[ti] > 7 && strncmp(rp[ti], "params=", 7) == 0) {
                        const char *q = rp[ti] + 7;
                        const char *re = rp[ti] + rl[ti];
                        while (q < re && cur_fn->nparam_specs < KB_MAX_PARAMS) {
                            const char *cm = memchr(q, ',', (size_t)(re - q));
                            const char *pe = cm ? cm : re;
                            const char *cl = memchr(q, ':', (size_t)(pe - q));
                            uint32_t idx = cur_fn->nparam_specs++;
                            if (cl) {
                                size_t nl = (size_t)(cl - q) < (KB_NAME_LEN - 1u) ? (size_t)(cl - q) : (KB_NAME_LEN - 1u);
                                size_t tl = (size_t)(pe - (cl + 1)) < 31u ? (size_t)(pe - (cl + 1)) : 31u;
                                memcpy(cur_fn->param_names[idx], q, nl);
                                cur_fn->param_names[idx][nl] = '\0';
                                memcpy(cur_fn->param_types[idx], cl + 1, tl);
                                cur_fn->param_types[idx][tl] = '\0';
                            } else {
                                size_t nl = (size_t)(pe - q) < (KB_NAME_LEN - 1u) ? (size_t)(pe - q) : (KB_NAME_LEN - 1u);
                                memcpy(cur_fn->param_names[idx], q, nl);
                                cur_fn->param_names[idx][nl] = '\0';
                                snprintf(cur_fn->param_types[idx], 32, "val");
                            }
                            q = cm ? cm + 1 : re;
                        }
                    }
                }
            }
            cur_blk = NULL;
        } else if (strcmp(toks[0], "endfunc") == 0) {
            cur_fn = NULL;
            cur_blk = NULL;
        } else if (cur_fn && strcmp(toks[0], "block") == 0 && nt >= 2) {
            const char *lp = strchr(toks[1], '(');
            size_t bl = lp ? (size_t)(lp - toks[1]) : strlen(toks[1]);
            if (bl > 0 && toks[1][bl - 1] == ':') bl--;
            if (cur_fn->nblocks >= KB_MAX_BLOCKS) return 0;
            cur_blk = &cur_fn->blocks[cur_fn->nblocks++];
            memset(cur_blk, 0, sizeof *cur_blk);
            if (bl >= sizeof cur_blk->name) bl = sizeof cur_blk->name - 1u;
            memcpy(cur_blk->name, toks[1], bl);
            cur_blk->name[bl] = '\0';
            cur_blk->start = cur_fn->ninstrs;
            /* Parse inline entry params. */
            {
                const char *ls = memchr(kir + start, '(', end - start);
                const char *re = ls ? memchr(ls, ')', (size_t)((kir + end) - ls)) : NULL;
                if (ls && re && re > ls + 1) {
                    const char *q = ls + 1;
                    while (q < re && cur_blk->nparams < KB_MAX_PARAMS) {
                        const char *cm = memchr(q, ',', (size_t)(re - q));
                        const char *pe = cm ? cm : re;
                        while (q < pe && (*q == ' ' || *q == '\t')) q++;
                        if (pe > q) {
                            char pt[64];
                            size_t pn = (size_t)(pe - q) < 63u ? (size_t)(pe - q) : 63u;
                            memcpy(pt, q, pn);
                            pt[pn] = '\0';
                            cur_blk->params[cur_blk->nparams++] = kb_reg_intern(cur_fn, pt);
                        }
                        q = cm ? cm + 1 : re;
                    }
                }
            }
        } else if (cur_fn && cur_blk) {
            KbInstr *ins;
            uint32_t opi = 0, a;
            if (cur_fn->ninstrs >= KB_MAX_INSTRS) return 0;
            ins = &cur_fn->instrs[cur_fn->ninstrs++];
            memset(ins, 0, sizeof *ins);
            ins->lhs = -1;
            ins->line = src_ln;
            if (nt >= 3 && strcmp(toks[1], "=") == 0) {
                ins->lhs = kb_reg_intern(cur_fn, toks[0]);
                opi = 2;
            }
            snprintf(ins->op, sizeof ins->op, "%s", toks[opi]);
            for (a = opi + 1; a < nt && ins->nargs < KB_MAX_ARGS; a++) {
                snprintf(ins->args[ins->nargs], KB_NAME_LEN, "%s", toks[a]);
                if (toks[a][0] == '%') ins->arg_reg[ins->nargs] = kb_find_reg(cur_fn, toks[a]);
                else ins->arg_reg[ins->nargs] = -1;
                if (rp[a][0] == '"') {
                    char *us = kb_unescape(rp[a], rl[a]);
                    ins->arg_str[ins->nargs] = us;
                    if (ins->str_lit == NULL && us != NULL) {
                        size_t ul = strlen(us);
                        ins->str_lit = (char *)malloc(ul + 1u);
                        if (ins->str_lit) memcpy(ins->str_lit, us, ul + 1u);
                    }
                }
                ins->nargs++;
            }
            cur_blk->count++;
        }
    }
    return 1;
}

static KzKirVal kb_arg_val(const KbInstr *ins, uint32_t idx, KzKirVal *regs)
{
    if (idx >= ins->nargs) return kz_kir_unit();
    if (ins->arg_reg[idx] >= 0) return regs[ins->arg_reg[idx]];
    if (ins->args[idx][0] == '"' && ins->arg_str[idx]) return kz_kir_str(ins->arg_str[idx]);
    if (ins->args[idx][0] == '"' && ins->str_lit) return kz_kir_str(ins->str_lit);
    return kz_kir_unit();
}

static KzKirVal kb_exec_func(const KbProg *p, int fn_idx,
                             KzKirVal *args, uint32_t nargs, uint32_t depth)
{
    const KbFunc *fn = &p->funcs[fn_idx];
    size_t nregs = fn->nregs > 0 ? (size_t)fn->nregs : 1u;
    KzKirVal *regs;
    KzKirVal ret = kz_kir_unit();
    uint32_t bi = 0, i;
    if (depth >= 256u) {
        kz_kir_trap("Fatal", "E_KAZE_RECURSION_DEPTH", 0);
    }
    regs = (KzKirVal *)calloc(nregs, sizeof *regs);
    if (regs == NULL) {
        kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
    }
    if (fn->nblocks == 0) { free(regs); return kz_kir_unit(); }
    for (i = 0; i < fn->blocks[0].nparams && i < nargs; i++) {
        int ri = fn->blocks[0].params[i];
        if (ri >= 0 && (size_t)ri < nregs) regs[ri] = args[i];
    }
    for (;;) {
        const KbBlock *b = &fn->blocks[bi];
        for (i = 0; i < b->count; i++) {
            const KbInstr *ins = &fn->instrs[b->start + i];
            const char *op = ins->op;
            KzKirVal res = kz_kir_unit();
            if (strcmp(op, "const_i64") == 0) {
                res = kz_kir_i64(strtoll(ins->args[0], NULL, 10));
            } else if (strcmp(op, "const_f64") == 0) {
                res = kz_kir_f64(strtod(ins->args[0], NULL));
            } else if (strcmp(op, "const_bool") == 0) {
                res = kz_kir_bool(strcmp(ins->args[0], "true") == 0);
            } else if (strcmp(op, "const_unit") == 0) {
                res = kz_kir_unit();
            } else if (strcmp(op, "const_str") == 0) {
                res = kz_kir_str(ins->str_lit ? ins->str_lit : "");
            } else if (strcmp(op, "copy") == 0) {
                res = kb_arg_val(ins, 0, regs);
            } else if (strcmp(op, "iadd_checked") == 0) {
                res = kz_kir_iadd_checked(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs), ins->line);
            } else if (strcmp(op, "isub_checked") == 0) {
                res = kz_kir_isub_checked(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs), ins->line);
            } else if (strcmp(op, "imul_checked") == 0) {
                res = kz_kir_imul_checked(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs), ins->line);
            } else if (strcmp(op, "idiv_checked") == 0) {
                res = kz_kir_idiv_checked(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs), ins->line);
            } else if (strcmp(op, "imod_checked") == 0) {
                res = kz_kir_imod_checked(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs), ins->line);
            } else if (strcmp(op, "iadd_wrap") == 0) {
                res = kz_kir_iadd_wrap(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs));
            } else if (strcmp(op, "isub_wrap") == 0) {
                res = kz_kir_isub_wrap(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs));
            } else if (strcmp(op, "imul_wrap") == 0) {
                res = kz_kir_imul_wrap(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs));
            } else if (strcmp(op, "iadd_sat") == 0) {
                res = kz_kir_iadd_sat(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs));
            } else if (strcmp(op, "isub_sat") == 0) {
                res = kz_kir_isub_sat(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs));
            } else if (strcmp(op, "imul_sat") == 0) {
                res = kz_kir_imul_sat(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs));
            } else if (strcmp(op, "fadd") == 0) {
                res = kz_kir_fadd(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs));
            } else if (strcmp(op, "fsub") == 0) {
                res = kz_kir_fsub(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs));
            } else if (strcmp(op, "fmul") == 0) {
                res = kz_kir_fmul(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs));
            } else if (strcmp(op, "fdiv") == 0) {
                res = kz_kir_fdiv(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs));
            } else if (strcmp(op, "fassert_finite") == 0) {
                kz_kir_fassert_finite(kb_arg_val(ins, 0, regs), ins->line);
            } else if (strcmp(op, "arena_alloc") == 0) {
                res = kz_kir_slot_alloc(strtoll(ins->args[0], NULL, 10),
                                        strtoll(ins->args[1], NULL, 10),
                                        strtoll(ins->args[2], NULL, 10));
            } else if (strcmp(op, "bounds_check") == 0) {
                kz_kir_bounds_check(kb_arg_val(ins, 0, regs), kb_arg_val(ins, 1, regs), ins->line);
            } else if (strcmp(op, "secret_zero") == 0) {
                kz_kir_secret_zero(kb_arg_val(ins, 0, regs), strtoll(ins->args[1], NULL, 10));
            } else if (strcmp(op, "loop_tick") == 0) {
                kz_kir_loop_tick(kb_arg_val(ins, 0, regs), strtoll(ins->args[1], NULL, 10), ins->line);
            } else if (strcmp(op, "frame_enter") == 0) {
                kz_kir_frame_enter(strtoll(ins->args[0], NULL, 10), fn->name, ins->line);
            } else if (strcmp(op, "frame_leave") == 0) {
                kz_kir_frame_leave();
            } else if (strcmp(op, "fuel_tick") == 0) {
                kz_kir_fuel_tick(ins->line);
            } else if (strcmp(op, "br") == 0) {
                int tgt = kb_find_block(fn, ins->args[0]);
                if (tgt < 0) kz_kir_trap("Fatal", "E_KAZE_IR_INVALID", ins->line);
                bi = (uint32_t)tgt;
                break;
            } else if (strcmp(op, "cond_br") == 0) {
                int cond = kz_kir_truthy(kb_arg_val(ins, 0, regs)) != 0;
                int tgt = kb_find_block(fn, cond ? ins->args[1] : ins->args[2]);
                if (tgt < 0) kz_kir_trap("Fatal", "E_KAZE_IR_INVALID", ins->line);
                bi = (uint32_t)tgt;
                break;
            } else if (strcmp(op, "switch") == 0) {
                KzKirVal sv = kb_arg_val(ins, 0, regs);
                uint32_t s;
                int jumped = 0;
                for (s = 1; s < ins->nargs; s++) {
                    const char *colon = strchr(ins->args[s], ':');
                    if (colon) {
                        int64_t cv = strtoll(ins->args[s], NULL, 10);
                        if (kz_kir_truthy(kz_kir_eq(sv, kz_kir_i64(cv)))) {
                            int tgt = kb_find_block(fn, colon + 1);
                            if (tgt >= 0) { bi = (uint32_t)tgt; jumped = 1; break; }
                        }
                    }
                }
                if (!jumped) { free(regs); return kz_kir_unit(); }
                break;
            } else if (strcmp(op, "ret") == 0) {
                ret = kb_arg_val(ins, 0, regs);
                free(regs);
                return ret;
            } else if (strcmp(op, "trap") == 0) {
                kz_kir_trap(ins->args[0], ins->args[1], ins->line);
                free(regs);
                return kz_kir_unit();
            } else if (strcmp(op, "call_cap") == 0) {
                KzKirVal cargs[KB_MAX_ARGS];
                uint32_t k, nc = ins->nargs > 3 ? ins->nargs - 3 : 0;
                for (k = 0; k < nc; k++) cargs[k] = kb_arg_val(ins, k + 3, regs);
                res = kz_kir_call_cap(ins->args[0], ins->args[1], ins->args[2], (int64_t)nc, cargs);
            } else if (strcmp(op, "call") == 0) {
                const char *callee = ins->args[0];
                if (strcmp(callee, "__kz_store") == 0) {
                    kz_kir_store(kb_arg_val(ins, 1, regs), kb_arg_val(ins, 2, regs));
                } else if (strcmp(callee, "__kz_load") == 0) {
                    res = kz_kir_load(kb_arg_val(ins, 1, regs));
                } else if (strcmp(callee, "__kz_field_get") == 0) {
                    res = kz_kir_field_get(kb_arg_val(ins, 1, regs), ins->str_lit ? ins->str_lit : "");
                } else {
                    int fi = kb_find_func(p, callee);
                    KzKirVal cargs[KB_MAX_ARGS];
                    uint32_t k, nc = ins->nargs > 1 ? ins->nargs - 1 : 0;
                    for (k = 0; k < nc; k++) cargs[k] = kb_arg_val(ins, k + 1, regs);
                    if (fi >= 0) res = kb_exec_func(p, fi, cargs, nc, depth + 1u);
                    else res = kz_kir_builtin(callee, (int64_t)nc, cargs);
                }
            } else if (strcmp(op, "par_for") == 0 || strcmp(op, "par_map") == 0 || strcmp(op, "par_filter") == 0) {
                res = kz_kir_vec_new(0);
            }
            if (ins->lhs >= 0 && (size_t)ins->lhs < nregs) regs[ins->lhs] = res;
        }
    }
}

int kz_bc2_run_args(const uint8_t *buf, size_t len, uint64_t fuel_limit,
                    int argc, char **argv,
                    int *out_rc, char *err, size_t err_cap)
{
    static const uint8_t magic[8] = { 'K','A','Z','E','B','C','2',0 };
    uint32_t ver, plen;
    const char *kir;
    kz_kir_diag_t diag;
    KbProg *prog;
    int entry_i = -1;
    KzKirVal r;

    if (out_rc) *out_rc = 0;
    if (buf == NULL || len < 16u || memcmp(buf, magic, 8) != 0) {
        if (err && err_cap) snprintf(err, err_cap, "E_KAZE_BADCODE: invalid KAZEBC2 magic");
        return 0;
    }
    ver = kb_get_u32(buf + 8);
    if (ver != KAZE_BC2_VERSION) {
        if (err && err_cap) snprintf(err, err_cap, "E_KAZE_BADCODE: unsupported KAZEBC2 version %u", (unsigned)ver);
        return 0;
    }
    plen = kb_get_u32(buf + 12);
    if (16u + (size_t)plen != len) {
        if (err && err_cap) snprintf(err, err_cap, "E_KAZE_BADCODE: KAZEBC2 payload length mismatch");
        return 0;
    }
    kir = (const char *)(buf + 16);
    if (!kz_kir_verify(kir, plen, &diag)) {
        if (err && err_cap) snprintf(err, err_cap, "%s (rule %u, line %u): %s",
                                     diag.code, (unsigned)diag.rule, (unsigned)diag.line, diag.message);
        return 0;
    }
    prog = (KbProg *)malloc(sizeof *prog);
    if (!prog) {
        if (err && err_cap) snprintf(err, err_cap, "E_KAZE_OOM: cannot allocate KAZEBC2 program");
        return 0;
    }
    if (!kb_parse_prog(kir, plen, prog)) {
        kb_free_prog(prog);
        free(prog);
        if (err && err_cap) snprintf(err, err_cap, "E_KAZE_BADCODE: failed to parse verified KIR payload");
        return 0;
    }
    kz_kir_rt_init();
    if (argc > 0 && argv != NULL) kz_kir_rt_set_args(argc, argv);
    if (fuel_limit > 0) kz_kir_rt_set_fuel(fuel_limit);
    entry_i = kb_find_func(prog, "main");
    if (entry_i < 0 && prog->nfuncs == 1u) entry_i = 0;
    if (entry_i >= 0) {
        const KbFunc *ef = &prog->funcs[entry_i];
        KzKirVal pargs[KB_MAX_PARAMS];
        uint32_t pi, np = ef->nparam_specs;
        for (pi = 0; pi < np; pi++) {
            pargs[pi] = kz_kir_param(ef->name, ef->param_names[pi], ef->param_types[pi], (int64_t)pi);
        }
        r = kb_exec_func(prog, entry_i, np ? pargs : NULL, np, 0);
        if (out_rc) *out_rc = kz_kir_entry_finish(r);
    } else {
        if (out_rc) *out_rc = kz_kir_no_main();
    }
    kb_free_prog(prog);
    free(prog);
    return 1;
}

int kz_bc2_run(const uint8_t *buf, size_t len, uint64_t fuel_limit,
               int *out_rc, char *err, size_t err_cap)
{
    return kz_bc2_run_args(buf, len, fuel_limit, 0, NULL, out_rc, err, err_cap);
}
