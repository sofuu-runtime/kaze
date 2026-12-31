/* kaze_bc_verify.c — static, ahead-of-time Kaze bytecode verifier (Plan 30).
 *
 * Runs before opcode 0: container and table bounds, opcode/operand legality,
 * instruction-boundary jumps, CFG stack depth and try balance, termination,
 * and capability manifest/grant checks.
 *
 * Pure C99, no OS calls, no dynamic allocation. The default entry point uses a
 * bounded static workspace (KZ_VERIFY_STATIC_BYTES); the VM passes its own
 * arena to kz_vm_verify_arena() and rewinds it afterwards.
 */
#include "kaze_bc_verify.h"

#include <math.h>
#include <string.h>

#define V_BADCODE "E_KAZE_BADCODE"
#define V_CAP_DENIED "E_KAZE_CAP_DENIED"
#define V_MAX_STACK 256
#define V_MAX_TRY 64
#define V_MAX_NEEDS 65536u
#define V_MAX_CONSTS 1000000u
#define V_MAX_CAPS 1000000u
#define V_MAX_ITEMS 1000000u
#define V_MAX_CODE 67108864u
#define V_MAX_PARAMS 255u

static uint8_t v_static_workspace[KZ_VERIFY_STATIC_BYTES];

typedef struct {
    kaze_arena_t *arena;
    uint8_t *base;
    size_t cap;
    size_t used;
} v_pool;

typedef struct {
    size_t used;
    kaze_arena_mark_t arena_mark;
    int arena_ok;
} v_pool_mark;

typedef struct {
    const uint8_t *p;
    uint32_t len;
} v_text;

typedef struct {
    v_text family;
    uint8_t argc;
} v_cap;

typedef struct {
    const uint8_t *code;
    uint32_t ncode;
    uint8_t nparams;
    uint8_t slots;
} v_item;

typedef struct {
    const uint8_t *p;
    size_t len;
    size_t at;
    int bad;
} v_reader;

static void *v_pool_alloc(v_pool *pool, size_t n, size_t align)
{
    size_t off;
    if (n == 0) n = 1;
    if (pool->arena != NULL) {
        return kmalloc(pool->arena, n);
    }
    if (align < 1u) align = 1u;
    off = (pool->used + (align - 1u)) & ~(align - 1u);
    if (off < pool->used || off > pool->cap || n > pool->cap - off) {
        return NULL;
    }
    pool->used = off + n;
    return pool->base + off;
}

static v_pool_mark v_pool_save(v_pool *pool)
{
    v_pool_mark m;
    m.used = pool->used;
    m.arena_ok = 0;
    memset(&m.arena_mark, 0, sizeof m.arena_mark);
    if (pool->arena != NULL) {
        m.arena_mark = kaze_arena_mark(pool->arena);
        m.arena_ok = 1;
    }
    return m;
}

static void v_pool_restore(v_pool *pool, v_pool_mark m)
{
    if (pool->arena != NULL) {
        if (m.arena_ok) (void)kaze_arena_rewind(pool->arena, m.arena_mark);
    } else {
        pool->used = m.used;
    }
}

static void v_copy(char *dst, size_t cap, const char *src)
{
    size_t n;
    if (cap == 0) return;
    if (src == NULL) src = "";
    n = strlen(src);
    if (n >= cap) n = cap - 1u;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int v_fail_full(kz_verify_diag_t *d, const char *code, uint32_t item,
                        uint32_t offset, uint8_t opcode, int has_opcode,
                        uint32_t line, const char *msg)
{
    if (d != NULL) {
        memset(d, 0, sizeof *d);
        v_copy(d->code, sizeof d->code, code);
        d->item_index = item;
        d->offset = offset;
        d->opcode = opcode;
        d->has_opcode = has_opcode ? 1u : 0u;
        d->line = line;
        v_copy(d->message, sizeof d->message, msg);
    }
    return 0;
}

static int v_fail(kz_verify_diag_t *d, const char *code, uint32_t item,
                   uint32_t offset, uint8_t opcode, uint32_t line,
                   const char *msg)
{
    return v_fail_full(d, code, item, offset, opcode, 1, line, msg);
}

static int v_fail_no_op(kz_verify_diag_t *d, const char *code, uint32_t item,
                         uint32_t offset, uint32_t line, const char *msg)
{
    return v_fail_full(d, code, item, offset, 0, 0, line, msg);
}

static uint16_t v_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t v_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static double v_f64(const uint8_t *p)
{
    uint64_t bits = 0;
    double d;
    int i;
    for (i = 0; i < 8; i++) bits |= (uint64_t)p[i] << (8 * i);
    memcpy(&d, &bits, sizeof d);
    return d;
}

static uint8_t vr_u8(v_reader *r)
{
    if (r->bad || r->at >= r->len) {
        r->bad = 1;
        return 0;
    }
    return r->p[r->at++];
}

static uint16_t vr_u16(v_reader *r)
{
    uint16_t v;
    if (r->bad || r->len - r->at < 2u) {
        r->bad = 1;
        return 0;
    }
    v = v_u16(r->p + r->at);
    r->at += 2u;
    return v;
}

static uint32_t vr_u32(v_reader *r)
{
    uint32_t v;
    if (r->bad || r->len - r->at < 4u) {
        r->bad = 1;
        return 0;
    }
    v = v_u32(r->p + r->at);
    r->at += 4u;
    return v;
}

static double vr_f64(v_reader *r)
{
    double d;
    if (r->bad || r->len - r->at < 8u) {
        r->bad = 1;
        return 0.0;
    }
    d = v_f64(r->p + r->at);
    r->at += 8u;
    return d;
}

static int vr_text(v_reader *r, v_text *out)
{
    uint32_t n = vr_u32(r);
    if (r->bad || (size_t)n > r->len - r->at) {
        r->bad = 1;
        return 0;
    }
    out->p = r->p + r->at;
    out->len = n;
    r->at += n;
    return 1;
}

static int v_text_is(v_text t, const char *s)
{
    size_t n = strlen(s);
    if ((size_t)t.len != n) return 0;
    if (n == 0) return 1;
    return memcmp(t.p, s, n) == 0;
}

/* Mirrors compiler/ast.kaze family_of_word: a needs entry may be a family
 * name, an alias or a device instance. Unknown words belong to `device`. */
static const char *v_canon_family(v_text t)
{
    if (v_text_is(t, "drone")) return "drone";
    if (v_text_is(t, "rover")) return "rover";
    if (v_text_is(t, "sensor")) return "sensor";
    if (v_text_is(t, "device")) return "device";
    if (v_text_is(t, "memory")) return "memory";
    if (v_text_is(t, "policy")) return "policy";
    if (v_text_is(t, "log")) return "log";
    if (v_text_is(t, "alert")) return "alert";
    if (v_text_is(t, "ai")) return "ai";
    if (v_text_is(t, "tool")) return "tool";
    if (v_text_is(t, "swarm")) return "swarm";
    if (v_text_is(t, "storage")) return "storage";
    if (v_text_is(t, "media")) return "media";
    if (v_text_is(t, "net")) return "net";
    if (v_text_is(t, "proc")) return "proc";
    if (v_text_is(t, "fs")) return "memory";
    if (v_text_is(t, "regs")) return "regs";
    if (v_text_is(t, "host")) return "host";
    if (v_text_is(t, "tools")) return "tool";
    if (v_text_is(t, "agent") || v_text_is(t, "model") || v_text_is(t, "llm")) return "ai";
    if (v_text_is(t, "lidar") || v_text_is(t, "camera") ||
        v_text_is(t, "thermostat") || v_text_is(t, "probe")) return "sensor";
    if (v_text_is(t, "fan") || v_text_is(t, "mister") || v_text_is(t, "pump") ||
        v_text_is(t, "relay") || v_text_is(t, "valve") || v_text_is(t, "motor") ||
        v_text_is(t, "light")) return "device";
    return "device";
}

/* A capability table family must already be a canonical family name. */
static int v_is_cap_family(v_text t)
{
    if (v_text_is(t, "drone") || v_text_is(t, "rover") || v_text_is(t, "sensor") ||
        v_text_is(t, "device") || v_text_is(t, "memory") || v_text_is(t, "policy") ||
        v_text_is(t, "log") || v_text_is(t, "alert") || v_text_is(t, "ai") ||
        v_text_is(t, "tool") || v_text_is(t, "swarm") || v_text_is(t, "regs") ||
        v_text_is(t, "storage") || v_text_is(t, "media") || v_text_is(t, "net") ||
        v_text_is(t, "proc") || v_text_is(t, "host")) {
        return 1;
    }
    return 0;
}

static int v_family_declared(const char *family, const char **need_families, uint32_t nneeds)
{
    uint32_t i;
    for (i = 0; i < nneeds; i++) {
        if (strcmp(need_families[i], family) == 0) return 1;
    }
    return 0;
}

static int v_granted(const char *family, const char *const *granted_caps, size_t n_granted)
{
    size_t i;
    for (i = 0; i < n_granted; i++) {
        const char *g = granted_caps[i] != NULL ? granted_caps[i] : "";
        v_text gt;
        gt.p = (const uint8_t *)g;
        gt.len = (uint32_t)strlen(g);
        if (strcmp(v_canon_family(gt), family) == 0) return 1;
    }
    return 0;
}

static int v_text_copy(char *dst, size_t cap, v_text t)
{
    size_t n = t.len < cap - 1u ? (size_t)t.len : cap - 1u;
    size_t i;
    if (cap == 0) return 0;
    for (i = 0; i < n; i++) {
        uint8_t c = t.p[i];
        dst[i] = (c >= 0x20u && c < 0x7fu) ? (char)c : '?';
    }
    dst[n] = '\0';
    return 1;
}

static int v_op_has_imm(uint32_t op)
{
    if (op == 0 || op == 20 || op == 21 || op == 22 || op == 26 || op == 27 ||
        op == 29 || op == 31 || op == 32 || op == 44 || op == 46 || op == 47) {
        return 1;
    }
    return 0;
}

static int v_op_is_jump(uint32_t op)
{
    if (op == 20 || op == 21 || op == 29 || op == 31 || op == 32 || op == 44) return 1;
    return 0;
}

/* Fixed argument count encoded in (w >> 8) & 0xff for the opcodes that check it,
 * or -1 when the opcode has no fixed count. */
static int v_fixed_argc(uint32_t op)
{
    switch (op) {
    case 49: case 50: case 52: case 57: case 60: case 61: case 62:
    case 68: case 69: case 70:
        return 1;
    case 54: case 55: case 56: case 59: case 63: case 64: case 67:
        return 2;
    case 51: case 65: case 71:
        return 3;
    case 53: case 58: case 66:
        return 0;
    default:
        return -1;
    }
}

/* Stack effect of one instruction; returns 0 for an unknown opcode. */
static int v_stack_effect(uint32_t op, uint32_t a, uint32_t *pops, uint32_t *pushes)
{
    *pops = 0;
    *pushes = 0;
    switch (op) {
    case 0: case 1: *pushes = 1; return 1;
    case 2: *pops = 1; return 1;
    case 3: *pops = a; *pushes = 1; return 1;
    case 4: *pops = 2; *pushes = 1; return 1;
    case 5: *pops = 1; *pushes = 1; return 1;
    case 6: *pops = 1; return 1;
    case 7: case 8: case 9: case 10: case 11: *pops = 2; *pushes = 1; return 1;
    case 12: *pops = 1; *pushes = 1; return 1;
    case 13: case 14: case 15: case 16: case 17: case 18: *pops = 2; *pushes = 1; return 1;
    case 19: *pops = 1; *pushes = 1; return 1;
    case 20: return 1;
    case 21: *pops = 1; return 1;
    case 22: *pops = a; *pushes = 1; return 1;
    case 23: case 24: *pops = 1; return 1;
    case 25: return 1;
    case 26: return 1;
    case 27: return 1;
    case 28: return 1;
    case 29: *pops = 1; return 1;
    case 30: *pops = 2; *pushes = 1; return 1;
    case 31: case 32: *pops = 2; return 1;
    case 33: *pops = a; *pushes = 1; return 1;
    case 34: *pops = 2; *pushes = 1; return 1;
    case 35: *pops = 1; *pushes = 1; return 1;
    case 36: *pops = 2; *pushes = 1; return 1;
    case 37: case 38: *pops = 1; *pushes = 1; return 1;
    case 39: *pops = 2; *pushes = 1; return 1;
    case 40: case 41: case 42: *pops = 1; *pushes = 1; return 1;
    case 43: *pops = 2; *pushes = 1; return 1;
    case 44: return 1;
    case 45: return 1;
    case 46: *pushes = 1; return 1;
    case 47: *pops = a; *pushes = 1; return 1;
    case 48: *pops = 2u * a; *pushes = 1; return 1;
    case 49: case 50: *pops = 1; *pushes = 1; return 1;
    case 51: *pops = 3; *pushes = 1; return 1;
    case 52: *pops = 1; *pushes = 1; return 1;
    case 53: *pushes = 1; return 1;
    case 54: case 55: case 56: *pops = 2; *pushes = 1; return 1;
    case 57: *pops = 1; *pushes = 1; return 1;
    case 58: *pushes = 1; return 1;
    case 59: *pops = 2; *pushes = 1; return 1;
    case 60: case 61: case 62: *pops = 1; *pushes = 1; return 1;
    case 63: case 64: *pops = 2; *pushes = 1; return 1;
    case 65: *pops = 3; *pushes = 1; return 1;
    case 66: *pushes = 1; return 1;
    case 67: *pops = 2; *pushes = 1; return 1;
    case 68: case 69: case 70: *pops = 1; *pushes = 1; return 1;
    case 71: *pops = 3; *pushes = 1; return 1;
    default: return 0;
    }
}

static int v_push_state(uint32_t pc, uint32_t ncode, int16_t *depth, int8_t *tryd,
                         uint32_t *queue, uint32_t *tail, int depth_now, int try_now,
                         uint32_t *fail_pc)
{
    if (pc >= ncode) {
        *fail_pc = pc;
        return -1;
    }
    if (depth[pc] == -1) {
        depth[pc] = (int16_t)depth_now;
        tryd[pc] = (int8_t)try_now;
        if (*tail >= ncode) {
            *fail_pc = pc;
            return -3;
        }
        queue[(*tail)++] = pc;
        return 1;
    }
    if ((int)depth[pc] != depth_now || (int)tryd[pc] != try_now) {
        *fail_pc = pc;
        return -2;
    }
    return 0;
}

static int v_check_item(kz_verify_diag_t *out, uint32_t item_index, const v_item *it,
                         const v_cap *caps, uint32_t ncaps, uint32_t nconsts,
                         const v_item *items, uint32_t nitems,
                         const char **need_families, uint32_t nneeds,
                         v_pool *pool)
{
    uint32_t ncode = it->ncode;
    const uint8_t *code = it->code;
    uint8_t *is_start;
    int16_t *depth;
    int8_t *tryd;
    uint32_t *queue;
    uint32_t pc;
    char msg[256];
    char fam[120];

    if (ncode == 0) {
        return v_fail_no_op(out, V_BADCODE, item_index, 0, 0, "the routine has an empty instruction stream");
    }
    is_start = (uint8_t *)v_pool_alloc(pool, ncode, 1);
    depth = (int16_t *)v_pool_alloc(pool, (size_t)ncode * sizeof(int16_t), 2);
    tryd = (int8_t *)v_pool_alloc(pool, ncode, 1);
    queue = (uint32_t *)v_pool_alloc(pool, (size_t)ncode * sizeof(uint32_t), 4);
    if (is_start == NULL || depth == NULL || tryd == NULL || queue == NULL) {
        return v_fail_no_op(out, V_BADCODE, item_index, 0, 0, "the verifier workspace is exhausted");
    }
    memset(is_start, 0, ncode);
    memset(depth, 0xff, (size_t)ncode * sizeof(int16_t));
    memset(tryd, 0, ncode);

    /* ---- 1. linear scan: every word belongs to a well-formed instruction ---- */
    pc = 0;
    while (pc < ncode) {
        uint32_t w = v_u32(code + (size_t)pc * 4u);
        uint32_t op = w & 0xffu;
        uint32_t a = (w >> 8) & 0xffu;
        uint32_t imm = 0;
        if (op > 71u) {
            snprintf(msg, sizeof msg, "unknown opcode %lu", (unsigned long)op);
            return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0, msg);
        }
        is_start[pc] = 1;
        if (v_op_has_imm(op)) {
            if (pc + 1u >= ncode) {
                return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0,
                              "truncated immediate instruction");
            }
            imm = v_u32(code + (size_t)(pc + 1u) * 4u);
        }
        switch (op) {
        case 0:
            if (imm >= nconsts) {
                return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0,
                              "constant index out of range");
            }
            break;
        case 22:
            if (imm >= ncaps) {
                return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0,
                              "capability index out of range");
            }
            if (a != (uint32_t)caps[imm].argc) {
                return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0,
                              "CALL_CAP argument count does not match the capability table");
            }
            {
                const char *fam_name = "?";
                v_text famt = caps[imm].family;
                if (v_text_is(famt, "host")) fam_name = "host";
                else fam_name = v_canon_family(famt);
                if (strcmp(fam_name, "host") != 0 &&
                    v_family_declared(fam_name, need_families, nneeds) == 0) {
                    v_text_copy(fam, sizeof fam, famt);
                    snprintf(msg, sizeof msg,
                             "capability '%s' is called but not declared in needs[]", fam);
                    return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0, msg);
                }
            }
            break;
        case 46:
            if (imm == 0u) {
                return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0,
                              "LINK_LOST with a zero window would always be true");
            }
            break;
        case 47:
            if (imm >= nitems) {
                return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0,
                              "routine item out of range");
            }
            if (a != (uint32_t)items[imm].nparams) {
                return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0,
                              "CALL_ROUTINE argument count does not match the callee's parameters");
            }
            break;
        case 33:
            if (a != 2u && a != 3u) {
                return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0,
                              "VECNEW with a bad width");
            }
            break;
        default:
            {
                int want = v_fixed_argc(op);
                if (want >= 0 && a != (uint32_t)want) {
                    snprintf(msg, sizeof msg, "opcode %lu needs %d argument(s)", (unsigned long)op, want);
                    return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0, msg);
                }
            }
            break;
        }
        if (op == 1 || op == 2 || op == 44) {
            uint32_t nlocals = it->slots;
            if ((uint32_t)it->nparams > nlocals) nlocals = it->nparams;
            if (nlocals == 0) nlocals = 1;
            if (op == 44) {
                /* 255 means "no error slot"; any other slot must exist. */
                if (a != 255u && a >= nlocals) {
                    return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0,
                                  "TRY_BEGIN error slot is out of range");
                }
            } else if (a >= nlocals) {
                return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0,
                              op == 1 ? "LOAD from a missing slot" : "STORE to a missing slot");
            }
        }
        pc += v_op_has_imm(op) ? 2u : 1u;
    }

    /* ---- 2. jump targets must be instruction boundaries inside the item ---- */
    pc = 0;
    while (pc < ncode) {
        uint32_t w = v_u32(code + (size_t)pc * 4u);
        uint32_t op = w & 0xffu;
        if (v_op_is_jump(op)) {
            int32_t rel = (int32_t)v_u32(code + (size_t)(pc + 1u) * 4u);
            int64_t target = (int64_t)(pc + 2u) + (int64_t)rel;
            if (target < 0 || target >= (int64_t)ncode) {
                return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0,
                              "a jump left the code");
            }
            if (is_start[(uint32_t)target] == 0) {
                return v_fail(out, V_BADCODE, item_index, pc, (uint8_t)op, 0,
                              "a jump did not land on an instruction boundary");
            }
        }
        pc += v_op_has_imm(op) ? 2u : 1u;
    }

    /* ---- 3. CFG walk: stack depth, try depth, merges, termination ---- */
    {
        uint32_t head = 0, tail = 0;
        depth[0] = 0;
        tryd[0] = 0;
        queue[tail++] = 0;
        while (head < tail) {
            uint32_t at = queue[head++];
            uint32_t w = v_u32(code + (size_t)at * 4u);
            uint32_t op = w & 0xffu;
            uint32_t a = (w >> 8) & 0xffu;
            uint32_t pops = 0, pushes = 0;
            int dnow = (int)depth[at];
            int tnow = (int)tryd[at];
            uint32_t next_pc = at + (v_op_has_imm(op) ? 2u : 1u);
            int rc;
            if (!v_stack_effect(op, a, &pops, &pushes)) {
                return v_fail(out, V_BADCODE, item_index, at, (uint8_t)op, 0,
                              "unknown opcode");
            }
            if (dnow < (int)pops) {
                snprintf(msg, sizeof msg,
                         "stack underflow: opcode %lu pops %lu values, but depth is %d",
                         (unsigned long)op, (unsigned long)pops, dnow);
                return v_fail(out, V_BADCODE, item_index, at, (uint8_t)op, 0, msg);
            }
            if ((uint32_t)(dnow - (int)pops + (int)pushes) > (uint32_t)V_MAX_STACK) {
                return v_fail(out, V_BADCODE, item_index, at, (uint8_t)op, 0,
                              "the value stack would overflow 256 entries");
            }
            {
                int nd = dnow - (int)pops + (int)pushes;
                if (op == 20) {
                    int32_t rel = (int32_t)v_u32(code + (size_t)(at + 1u) * 4u);
                    rc = v_push_state((uint32_t)((int64_t)next_pc + (int64_t)rel), ncode, depth, tryd, queue, &tail, nd, tnow, &pc);
                } else if (op == 21 || op == 29) {
                    int32_t rel = (int32_t)v_u32(code + (size_t)(at + 1u) * 4u);
                    rc = v_push_state((uint32_t)((int64_t)next_pc + (int64_t)rel), ncode, depth, tryd, queue, &tail, nd, tnow, &pc);
                    if (rc >= -1) rc = v_push_state(next_pc, ncode, depth, tryd, queue, &tail, nd, tnow, &pc);
                } else if (op == 31 || op == 32) {
                    int32_t rel = (int32_t)v_u32(code + (size_t)(at + 1u) * 4u);
                    rc = v_push_state((uint32_t)((int64_t)next_pc + (int64_t)rel), ncode, depth, tryd, queue, &tail, nd, tnow, &pc);
                    if (rc >= -1) rc = v_push_state(next_pc, ncode, depth, tryd, queue, &tail, nd, tnow, &pc);
                } else if (op == 44) {
                    int32_t rel = (int32_t)v_u32(code + (size_t)(at + 1u) * 4u);
                    if (tnow + 1 > V_MAX_TRY) {
                        return v_fail(out, V_BADCODE, item_index, at, (uint8_t)op, 0,
                                      "more than 64 nested 'try' blocks");
                    }
                    rc = v_push_state(next_pc, ncode, depth, tryd, queue, &tail, nd, tnow + 1, &pc);
                    if (rc >= -1) {
                        rc = v_push_state((uint32_t)((int64_t)next_pc + (int64_t)rel), ncode, depth, tryd, queue, &tail, nd, tnow, &pc);
                    }
                } else if (op == 45) {
                    if (tnow <= 0) {
                        return v_fail(out, V_BADCODE, item_index, at, (uint8_t)op, 0,
                                      "TRY_END ran without an active try block");
                    }
                    rc = v_push_state(next_pc, ncode, depth, tryd, queue, &tail, nd, tnow - 1, &pc);
                } else if (op == 23 || op == 24 || op == 25 || op == 27 || op == 28) {
                    rc = 1; /* terminator: no successor */
                } else {
                    rc = v_push_state(next_pc, ncode, depth, tryd, queue, &tail, nd, tnow, &pc);
                }
                if (rc == -1) {
                    return v_fail(out, V_BADCODE, item_index, at, (uint8_t)op, 0,
                                  "control flow falls off the end of the routine");
                }
                if (rc == -2) {
                    snprintf(msg, sizeof msg,
                             "inconsistent stack depth at a control-flow merge into offset %lu",
                             (unsigned long)pc);
                    return v_fail(out, V_BADCODE, item_index, at, (uint8_t)op, 0, msg);
                }
                if (rc == -3) {
                    return v_fail(out, V_BADCODE, item_index, at, (uint8_t)op, 0,
                                  "the verifier worklist overflowed");
                }
            }
        }
    }
    return 1;
}

static int v_check_module(const uint8_t *bc, size_t bc_len,
                           const char *const *granted_caps, size_t n_granted_caps,
                           kz_verify_diag_t *out, v_pool *pool)
{
    static const uint8_t magic[8] = { 'K', 'A', 'Z', 'E', 'B', 'C', '1', 0 };
    v_reader r;
    uint16_t version;
    v_text root;
    uint32_t nneeds = 0, nconsts = 0, ncaps = 0, nitems = 0, i, j;
    const char **need_families = NULL;
    v_cap *caps = NULL;
    v_item *items = NULL;
    char msg[256];
    char fam[120];

    memset(&r, 0, sizeof r);
    r.p = bc;
    r.len = bc_len;
    if (bc == NULL || bc_len < 10u || memcmp(bc, magic, 8) != 0) {
        return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, 0, 0,
                      "not a Kaze module: the magic number does not match");
    }
    r.at = 8;
    version = vr_u16(&r);
    if (version != 1 && version != 2 && version != 4 && version != 5) {
        return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, 8, 0,
                      "unsupported Kaze bytecode version; supported versions are 1, 2, 4 and 5");
    }
    if (version >= 4) {
        if (!vr_text(&r, &root)) {
            return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                          "truncated module root origin");
        }
    }
    nneeds = vr_u32(&r);
    if (r.bad || nneeds > V_MAX_NEEDS) {
        return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                      "needs table is truncated or too large");
    }
    if (nneeds > 0) {
        need_families = (const char **)v_pool_alloc(pool, (size_t)nneeds * sizeof(const char *), sizeof(void *));
        if (need_families == NULL) {
            return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                          "the verifier workspace is exhausted");
        }
        for (i = 0; i < nneeds; i++) {
            v_text t;
            if (!vr_text(&r, &t)) {
                return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                              "truncated needs entry");
            }
            need_families[i] = v_canon_family(t);
        }
    }
    nconsts = vr_u32(&r);
    if (r.bad || nconsts > V_MAX_CONSTS) {
        return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                      "constant table is truncated or too large");
    }
    for (i = 0; i < nconsts; i++) {
        uint8_t kind = vr_u8(&r);
        if (kind == 0) {
            double d = vr_f64(&r);
            if (!isfinite(d)) {
                return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                              "a number constant is not finite");
            }
        } else if (kind == 1) {
            v_text t;
            if (!vr_text(&r, &t)) {
                return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                              "truncated text constant");
            }
        } else if (kind == 2) {
            uint8_t b = vr_u8(&r);
            if (b > 1u) {
                return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                              "a bool constant must be 0 or 1");
            }
        } else {
            return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                          "unknown constant kind");
        }
        if (r.bad) {
            return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                          "truncated constant table");
        }
    }
    ncaps = vr_u32(&r);
    if (r.bad || ncaps > V_MAX_CAPS) {
        return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                      "capability table is truncated or too large");
    }
    if (ncaps > 0) {
        caps = (v_cap *)v_pool_alloc(pool, (size_t)ncaps * sizeof(v_cap), sizeof(void *));
        if (caps == NULL) {
            return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                          "the verifier workspace is exhausted");
        }
        for (i = 0; i < ncaps; i++) {
            v_text op;
            if (!vr_text(&r, &caps[i].family) || !vr_text(&r, &op)) {
                return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                              "truncated capability table");
            }
            caps[i].argc = vr_u8(&r);
            if (r.bad) {
                return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                              "truncated capability table");
            }
            if (v_is_cap_family(caps[i].family) == 0) {
                v_text_copy(fam, sizeof fam, caps[i].family);
                snprintf(msg, sizeof msg, "unknown capability family '%s'", fam);
                return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0, msg);
            }
        }
    }
    nitems = vr_u32(&r);
    if (r.bad || nitems > V_MAX_ITEMS) {
        return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                      "item table is truncated or too large");
    }
    if (nitems > 0) {
        items = (v_item *)v_pool_alloc(pool, (size_t)nitems * sizeof(v_item), sizeof(void *));
        if (items == NULL) {
            return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                          "the verifier workspace is exhausted");
        }
    }
    for (i = 0; i < nitems; i++) {
        uint8_t tag = vr_u8(&r);
        double period = vr_f64(&r);
        uint32_t line = vr_u32(&r);
        uint8_t slots = vr_u8(&r);
        uint16_t bound = 0;
        v_text name, origin, param;
        uint32_t nparams, ncode;
        if (version >= 5) bound = vr_u16(&r);
        if (!vr_text(&r, &name)) {
            return v_fail_no_op(out, V_BADCODE, i, (uint32_t)r.at, 0, "truncated item name");
        }
        if (version >= 4) {
            if (!vr_text(&r, &origin)) {
                return v_fail_no_op(out, V_BADCODE, i, (uint32_t)r.at, 0, "truncated item origin");
            }
        }
        if (r.bad) {
            return v_fail_no_op(out, V_BADCODE, i, (uint32_t)r.at, 0, "truncated item header");
        }
        if (tag > 4u) {
            return v_fail_no_op(out, V_BADCODE, i, (uint32_t)r.at, line, "item tag must be 0..4");
        }
        if (!isfinite(period)) {
            return v_fail_no_op(out, V_BADCODE, i, (uint32_t)r.at, line, "item period is not finite");
        }
        if (bound > 256u) {
            return v_fail_no_op(out, V_BADCODE, i, (uint32_t)r.at, line, "recursion bound must be 0..256");
        }
        nparams = vr_u32(&r);
        if (r.bad || nparams > V_MAX_PARAMS) {
            return v_fail_no_op(out, V_BADCODE, i, (uint32_t)r.at, line, "item parameter count is invalid");
        }
        for (j = 0; j < nparams; j++) {
            if (!vr_text(&r, &param)) {
                return v_fail_no_op(out, V_BADCODE, i, (uint32_t)r.at, line, "truncated item parameter");
            }
        }
        ncode = vr_u32(&r);
        if (r.bad || ncode > V_MAX_CODE) {
            return v_fail_no_op(out, V_BADCODE, i, (uint32_t)r.at, line, "item code is too large");
        }
        if ((size_t)ncode > (r.len - r.at) / 4u) {
            return v_fail_no_op(out, V_BADCODE, i, (uint32_t)r.at, line, "truncated item code");
        }
        items[i].code = r.p + r.at;
        items[i].ncode = ncode;
        items[i].nparams = (uint8_t)nparams;
        items[i].slots = slots;
        r.at += (size_t)ncode * 4u;
        if (version == 2) {
            uint32_t nlm = vr_u32(&r);
            if (r.bad || (nlm != 0 && nlm != ncode)) {
                return v_fail_no_op(out, V_BADCODE, i, (uint32_t)r.at, line, "line map length is invalid");
            }
            if ((size_t)nlm > (r.len - r.at) / 4u) {
                return v_fail_no_op(out, V_BADCODE, i, (uint32_t)r.at, line, "truncated line map");
            }
            r.at += (size_t)nlm * 4u;
        }
    }
    if (r.at != r.len) {
        return v_fail_no_op(out, V_BADCODE, KZ_VERIFY_NO_ITEM, (uint32_t)r.at, 0,
                      "unexpected trailing bytes after the last table");
    }

    /* ---- capability grants ---- */
    if (granted_caps != NULL) {
        for (i = 0; i < nneeds; i++) {
            if (v_granted(need_families[i], granted_caps, n_granted_caps) == 0) {
                snprintf(msg, sizeof msg, "capability '%s' is not granted by the host", need_families[i]);
                return v_fail_no_op(out, V_CAP_DENIED, KZ_VERIFY_NO_ITEM, 0, 0, msg);
            }
        }
    }

    /* ---- every item: operands, boundaries, CFG, stack, try, termination ---- */
    for (i = 0; i < nitems; i++) {
        v_pool_mark mark = v_pool_save(pool);
        int ok = v_check_item(out, i, &items[i], caps, ncaps, nconsts, items, nitems,
                               need_families, nneeds, pool);
        v_pool_restore(pool, mark);
        if (!ok) {
            return 0;
        }
    }
    return 1;
}

int kz_vm_verify(const uint8_t *bc, size_t bc_len,
                  const char *const *granted_caps, size_t n_granted_caps,
                  kz_verify_diag_t *out_diag)
{
    v_pool pool;
    pool.arena = NULL;
    pool.base = v_static_workspace;
    pool.cap = sizeof v_static_workspace;
    pool.used = 0;
    return v_check_module(bc, bc_len, granted_caps, n_granted_caps, out_diag, &pool);
}

int kz_vm_verify_arena(const uint8_t *bc, size_t bc_len,
                        const char *const *granted_caps, size_t n_granted_caps,
                        kz_verify_diag_t *out_diag, kaze_arena_t *arena)
{
    v_pool pool;
    v_pool_mark mark;
    int ok;
    if (arena == NULL) {
        return kz_vm_verify(bc, bc_len, granted_caps, n_granted_caps, out_diag);
    }
    pool.arena = arena;
    pool.base = NULL;
    pool.cap = 0;
    pool.used = 0;
    mark = v_pool_save(&pool);
    ok = v_check_module(bc, bc_len, granted_caps, n_granted_caps, out_diag, &pool);
    v_pool_restore(&pool, mark);
    return ok;
}
