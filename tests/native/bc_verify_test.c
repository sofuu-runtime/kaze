/* bc_verify_test.c -- deterministic unit tests for dist/kaze_bc_verify.c (Plan 30).
 *
 * Builds minimal format-5 Kaze bytecode modules in memory and asserts, for
 * each verification rule, that kz_vm_verify() returns the expected verdict
 * with the expected diagnostic code and message.
 */
#include "kaze_bc_verify.h"
#include "kaze_embed.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned char *p;
    size_t len;
    size_t cap;
} TB;

static int g_checks = 0;
static int g_failures = 0;

static void tb_need(TB *b, size_t n)
{
    if (b->len + n <= b->cap) return;
    while (b->len + n > b->cap) b->cap = b->cap ? b->cap * 2 : 256;
    b->p = (unsigned char *)realloc(b->p, b->cap);
}

static void tb_u8(TB *b, unsigned v)
{
    tb_need(b, 1);
    b->p[b->len++] = (unsigned char)(v & 0xffu);
}

static void tb_u16(TB *b, unsigned v)
{
    tb_u8(b, v);
    tb_u8(b, v >> 8);
}

static void tb_u32(TB *b, unsigned v)
{
    tb_u8(b, v);
    tb_u8(b, v >> 8);
    tb_u8(b, v >> 16);
    tb_u8(b, v >> 24);
}

static void tb_f64(TB *b, double d)
{
    uint64_t bits = 0;
    int i;
    memcpy(&bits, &d, sizeof bits);
    tb_need(b, 8);
    for (i = 0; i < 8; i++) b->p[b->len++] = (unsigned char)((bits >> (8 * i)) & 0xffu);
}

static void tb_text(TB *b, const char *s)
{
    size_t n = s != NULL ? strlen(s) : 0;
    tb_u32(b, (unsigned)n);
    tb_need(b, n);
    if (n > 0) memcpy(b->p + b->len, s, n);
    b->len += n;
}

static void tb_bytes(TB *b, const void *p, size_t n)
{
    tb_need(b, n);
    memcpy(b->p + b->len, p, n);
    b->len += n;
}

typedef struct {
    TB b;
    int version;
} Mod;

static void mod_start(Mod *m, int version)
{
    static const unsigned char magic[8] = { 'K', 'A', 'Z', 'E', 'B', 'C', '1', 0 };
    memset(m, 0, sizeof *m);
    m->version = version;
    tb_bytes(&m->b, magic, 8);
    tb_u16(&m->b, (unsigned)version);
    if (version >= 4) tb_text(&m->b, "");
}

static void mod_needs(Mod *m, const char *const *needs, int n)
{
    int i;
    tb_u32(&m->b, (unsigned)n);
    for (i = 0; i < n; i++) tb_text(&m->b, needs[i]);
}

static void mod_const_num(Mod *m, double d)
{
    tb_u32(&m->b, 1);
    tb_u8(&m->b, 0);
    tb_f64(&m->b, d);
}

static void mod_const_bool(Mod *m, int v)
{
    tb_u32(&m->b, 1);
    tb_u8(&m->b, 2);
    tb_u8(&m->b, (unsigned)v);
}

static void mod_caps_empty(Mod *m)
{
    tb_u32(&m->b, 0);
}

static void mod_cap(Mod *m, const char *family, const char *op, int argc)
{
    tb_u32(&m->b, 1);
    tb_text(&m->b, family);
    tb_text(&m->b, op);
    tb_u8(&m->b, (unsigned)argc);
}

static void mod_items_begin(Mod *m, int count)
{
    tb_u32(&m->b, (unsigned)count);
}

static void mod_item(Mod *m, int tag, int slots, int bound, const char *name,
                      const unsigned *code, size_t ncode)
{
    size_t i;
    tb_u8(&m->b, (unsigned)tag);
    tb_f64(&m->b, 0.0);
    tb_u32(&m->b, 1);
    tb_u8(&m->b, (unsigned)slots);
    if (m->version >= 5) tb_u16(&m->b, (unsigned)bound);
    tb_text(&m->b, name);
    if (m->version >= 4) tb_text(&m->b, "");
    tb_u32(&m->b, 0); /* params */
    tb_u32(&m->b, (unsigned)ncode);
    for (i = 0; i < ncode; i++) tb_u32(&m->b, code[i]);
}

/* A standard one-item module: needs (optional), one number const 0, optional
 * cap (family non-NULL), one action "main" with the given code. */
static void build_simple(Mod *m, const char *need, const char *capfam,
                          const char *capop, int capargc, int slots, int bound,
                          const unsigned *code, size_t ncode)
{
    mod_start(m, 5);
    if (need != NULL) {
        const char *needs[1];
        needs[0] = need;
        mod_needs(m, needs, 1);
    } else {
        mod_needs(m, NULL, 0);
    }
    mod_const_num(m, 0.0);
    if (capfam != NULL) mod_cap(m, capfam, capop, capargc);
    else mod_caps_empty(m);
    mod_items_begin(m, 1);
    mod_item(m, 0, slots, bound, "main", code, ncode);
}

static void check_valid(const char *label, const Mod *m,
                         const char *const *grants, size_t ngrants)
{
    kz_verify_diag_t d;
    int ok = kz_vm_verify(m->b.p, m->b.len, grants, ngrants, &d);
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL %s: expected valid, got %s: %s (item %u offset %u)\n",
               label, d.code, d.message, (unsigned)d.item_index, (unsigned)d.offset);
    } else {
        printf("ok   %s\n", label);
    }
}

static void check_invalid(const char *label, const Mod *m,
                           const char *want_code, const char *want_msg,
                           const char *const *grants, size_t ngrants)
{
    kz_verify_diag_t d;
    int ok = kz_vm_verify(m->b.p, m->b.len, grants, ngrants, &d);
    g_checks++;
    if (ok) {
        g_failures++;
        printf("FAIL %s: expected invalid (%s), got valid\n", label, want_msg);
    } else if (strcmp(d.code, want_code) != 0 || strstr(d.message, want_msg) == NULL) {
        g_failures++;
        printf("FAIL %s: expected %s / '%s', got %s / '%s'\n",
               label, want_code, want_msg, d.code, d.message);
    } else {
        printf("ok   %s\n", label);
    }
    free(m->b.p);
}

static void mod_free(Mod *m)
{
    free(m->b.p);
    m->b.p = NULL;
}

int main(void)
{
    Mod m;
    static const unsigned code_retunit[] = { 25 };
    static const unsigned code_const_ret[] = { 0, 0, 24 };
    static const unsigned code_bad_op[] = { 200 };
    static const unsigned code_const_oob[] = { 0, 5, 25 };
    static const unsigned code_local_oob[] = { 1 + (4 << 8), 25 };
    static const unsigned code_store_oob[] = { 0, 0, 2 + (4 << 8), 25 };
    static const unsigned code_cap_oob[] = { 0, 0, 22, 5, 25 };
    static const unsigned code_cap_argc[] = { 0, 0, 22, 0, 25 };
    static const unsigned code_callr_oob[] = { 0, 0, 47, 9, 25 };
    static const unsigned code_jump_mid[] = { 20, 0, 0, 0, 25 };
    static const unsigned code_jump_oob[] = { 20, 100, 25 };
    static const unsigned code_underflow[] = { 24 };
    static const unsigned code_tryend[] = { 45, 25 };
    static const unsigned code_falloff[] = { 0, 0 };
    static const unsigned code_vecnew[] = { 0, 0, 0, 0, 33, 1, 25 };
    static const unsigned code_char_bad[] = { 49, 25 };
    static const unsigned code_merge[] = { 0, 0, 21, 2, 0, 0, 25 };
    static const unsigned code_trap[] = { 27, 0, 25 };

    /* ---- 1. valid minimal modules ---- */
    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_retunit, 1);
    check_valid("valid minimal RetUnit module", &m, NULL, 0);
    mod_free(&m);

    build_simple(&m, NULL, NULL, NULL, 0, 2, 0, code_const_ret, 3);
    check_valid("valid Const/Ret module", &m, NULL, 0);
    mod_free(&m);

    /* ---- 2. container and header errors ---- */
    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_retunit, 1);
    m.b.p[0] = 'X';
    check_invalid("bad magic", &m, "E_KAZE_BADCODE", "magic number does not match", NULL, 0);

    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_retunit, 1);
    m.b.p[8] = 3;
    m.b.p[9] = 0;
    check_invalid("bad version 3", &m, "E_KAZE_BADCODE", "unsupported Kaze bytecode version", NULL, 0);

    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_retunit, 1);
    tb_u8(&m.b, 0);
    check_invalid("trailing byte", &m, "E_KAZE_BADCODE", "unexpected trailing bytes", NULL, 0);

    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_retunit, 1);
    m.b.len -= 2;
    check_invalid("truncated item code", &m, "E_KAZE_BADCODE", "truncated", NULL, 0);

    /* ---- 3. constant table errors ---- */
    mod_start(&m, 5);
    mod_needs(&m, NULL, 0);
    mod_const_num(&m, NAN);
    mod_caps_empty(&m);
    mod_items_begin(&m, 1);
    mod_item(&m, 0, 0, 0, "main", code_retunit, 1);
    check_invalid("non-finite number constant", &m, "E_KAZE_BADCODE", "not finite", NULL, 0);

    mod_start(&m, 5);
    mod_needs(&m, NULL, 0);
    mod_const_bool(&m, 2);
    mod_caps_empty(&m);
    mod_items_begin(&m, 1);
    mod_item(&m, 0, 0, 0, "main", code_retunit, 1);
    check_invalid("bool constant 2", &m, "E_KAZE_BADCODE", "bool constant must be 0 or 1", NULL, 0);

    /* ---- 4. item header errors ---- */
    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_retunit, 1);
    /* patch the tag: header is magic(8)+ver(2)+root(4)+needs(4)+consts(4+1+8)+caps(4)+nitems(4) = 39 */
    m.b.p[39] = 9;
    check_invalid("item tag 9", &m, "E_KAZE_BADCODE", "item tag must be 0..4", NULL, 0);

    build_simple(&m, NULL, NULL, NULL, 0, 0, 300, code_retunit, 1);
    check_invalid("recursion bound 300", &m, "E_KAZE_BADCODE", "recursion bound must be 0..256", NULL, 0);

    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_local_oob, 2);
    check_invalid("LoadLocal slot 4 with 0 slots", &m, "E_KAZE_BADCODE", "LOAD from a missing slot", NULL, 0);

    build_simple(&m, NULL, NULL, NULL, 0, 1, 0, code_store_oob, 4);
    check_invalid("StoreLocal slot 4 with 1 slot", &m, "E_KAZE_BADCODE", "STORE to a missing slot", NULL, 0);

    /* ---- 5. opcode/operand errors ---- */
    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_bad_op, 1);
    check_invalid("unknown opcode 200", &m, "E_KAZE_BADCODE", "unknown opcode 200", NULL, 0);

    {
        static const unsigned code_op72[] = { 72 };
        static const unsigned code_op255[] = { 255 };
        build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_op72, 1);
        check_invalid("unknown opcode 72", &m, "E_KAZE_BADCODE", "unknown opcode 72", NULL, 0);
        build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_op255, 1);
        check_invalid("unknown opcode 255", &m, "E_KAZE_BADCODE", "unknown opcode 255", NULL, 0);
    }

    {
        static const unsigned code_try_slot[] = { 44 + (5 << 8), 0, 25 };
        build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_try_slot, 3);
        check_invalid("TryBegin error slot out of range", &m, "E_KAZE_BADCODE",
                       "TRY_BEGIN error slot is out of range", NULL, 0);
    }

    {
        static const unsigned code_try_noslot[] = { 44 + (255 << 8), 1, 25, 25 };
        build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_try_noslot, 4);
        check_valid("TryBegin with no error slot (255)", &m, NULL, 0);
        mod_free(&m);
    }

    {
        /* integer-overflow table count: 0xffffffff needs entries */
        mod_start(&m, 5);
        tb_u32(&m.b, 0xffffffffu);
        check_invalid("overflowing needs count", &m, "E_KAZE_BADCODE",
                       "needs table is truncated or too large", NULL, 0);
    }

    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_const_oob, 3);
    check_invalid("Const index out of range", &m, "E_KAZE_BADCODE", "constant index out of range", NULL, 0);

    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_cap_oob, 4);
    check_invalid("CallCap index out of range", &m, "E_KAZE_BADCODE", "capability index out of range", NULL, 0);

    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_vecnew, 7);
    check_invalid("VecNew width 1", &m, "E_KAZE_BADCODE", "VECNEW with a bad width", NULL, 0);

    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_char_bad, 2);
    check_invalid("Character without its fixed argument", &m, "E_KAZE_BADCODE", "needs 1 argument(s)", NULL, 0);

    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_callr_oob, 4);
    check_invalid("CallRoutine target out of range", &m, "E_KAZE_BADCODE", "routine item out of range", NULL, 0);

    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_merge, 7);
    check_invalid("inconsistent merge depth", &m, "E_KAZE_BADCODE", "inconsistent stack depth", NULL, 0);

    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_underflow, 1);
    check_invalid("Ret stack underflow", &m, "E_KAZE_BADCODE", "stack underflow", NULL, 0);

    /* 257 pushes then RetUnit -> stack would overflow 256 at the 257th push */
    {
        unsigned code[515];
        int i;
        for (i = 0; i < 515; i++) code[i] = 0;
        for (i = 0; i < 257; i++) { code[i * 2] = 0; code[i * 2 + 1] = 0; }
        code[514] = 25;
        build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code, 515);
        check_invalid("stack overflow past 256", &m, "E_KAZE_BADCODE", "overflow 256", NULL, 0);
    }

    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_jump_oob, 3);
    check_invalid("jump out of range", &m, "E_KAZE_BADCODE", "left the code", NULL, 0);

    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_tryend, 2);
    check_invalid("TryEnd without TryBegin", &m, "E_KAZE_BADCODE", "TRY_END ran without an active try block", NULL, 0);

    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_falloff, 2);
    check_invalid("fall off the end", &m, "E_KAZE_BADCODE", "falls off the end", NULL, 0);

    /* mid-instruction jump: Jmp at 0 with rel 1 -> target 3, while Const at 2 has its imm at 3 */
    {
        static const unsigned code_jump_mid2[] = { 0, 0, 20, 0, 25 };
        /* jump at word 2, target = 4 + rel; set rel=-1 -> target 3 (imm word of the Const at 2, still boundary?) */
        unsigned c[5];
        c[0] = 0; c[1] = 0; c[2] = 20; c[3] = (unsigned)-1; c[4] = 25;
        build_simple(&m, NULL, NULL, NULL, 0, 0, 0, c, 5);
        check_invalid("jump into an immediate word", &m, "E_KAZE_BADCODE", "instruction boundary", NULL, 0);
        (void)code_jump_mid;
        (void)code_jump_mid2;
    }

    /* ---- 6. Trap opcode ---- */
    build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_trap, 3);
    check_valid("valid Trap referencing const 0", &m, NULL, 0);
    mod_free(&m);

    /* ---- 7. CallCap: argc, needs, grants ---- */
    build_simple(&m, "log", "log", "info", 0, 0, 0, code_cap_argc, 5);
    check_valid("CallCap log.info with needs: log", &m, NULL, 0);
    mod_free(&m);

    build_simple(&m, "log", "log", "info", 0, 0, 0, code_cap_argc, 5);
    {
        const char *grants_ok[1];
        const char *grants_bad[1];
        grants_ok[0] = "log";
        grants_bad[0] = "drone";
        check_valid("CallCap log.info granted log", &m, grants_ok, 1);
        check_invalid("CallCap log.info granted drone", &m, "E_KAZE_CAP_DENIED",
                       "capability 'log' is not granted", grants_bad, 1);
    }

    build_simple(&m, NULL, "log", "info", 0, 0, 0, code_cap_argc, 5);
    check_invalid("CallCap log.info without needs", &m, "E_KAZE_BADCODE",
                   "not declared in needs[]", NULL, 0);

    build_simple(&m, "log", "log", "info", 1, 0, 0, code_cap_argc, 5);
    check_invalid("CallCap argc mismatch", &m, "E_KAZE_BADCODE",
                   "CALL_CAP argument count", NULL, 0);

    build_simple(&m, "fan", "device", "set_relay", 0, 0, 0, code_cap_argc, 5);
    check_valid("needs alias fan authorizes device call", &m, NULL, 0);
    mod_free(&m);

    build_simple(&m, "device", "bogus", "op", 0, 0, 0, code_cap_argc, 5);
    check_invalid("unknown capability family", &m, "E_KAZE_BADCODE",
                   "unknown capability family", NULL, 0);

    /* ---- 8. CallRoutine argc --- two actions ---- */
    {
        const unsigned caller[] = { 0, 0, 47, 1, 25 };
        const unsigned callee[] = { 0, 0, 24 };
        mod_start(&m, 5);
        mod_needs(&m, NULL, 0);
        mod_const_num(&m, 0.0);
        mod_caps_empty(&m);
        mod_items_begin(&m, 2);
        mod_item(&m, 0, 0, 0, "main", caller, 5);
        mod_item(&m, 0, 0, 0, "helper", callee, 3);
        check_valid("CallRoutine argc matches callee params", &m, NULL, 0);
        mod_free(&m);
    }
    {
        const unsigned caller[] = { 0, 0, 303, 1, 25 };
        const unsigned callee[] = { 0, 0, 24 };
        mod_start(&m, 5);
        mod_needs(&m, NULL, 0);
        mod_const_num(&m, 0.0);
        mod_caps_empty(&m);
        mod_items_begin(&m, 2);
        mod_item(&m, 0, 0, 0, "main", caller, 5);
        mod_item(&m, 0, 0, 0, "helper", callee, 3);
        check_invalid("CallRoutine argc mismatch", &m, "E_KAZE_BADCODE",
                       "CALL_ROUTINE argument count", NULL, 0);
    }

    /* ---- 9. nested try ceiling ---- */
    {
        unsigned code[195];
        int i;
        /* 65 nested TryBegin instructions; each handler points at its own
         * RetUnit after the chain so handler edges never merge with the
         * fallthrough path. */
        for (i = 0; i < 65; i++) {
            code[i * 2] = 44;
            code[i * 2 + 1] = (unsigned)(128 - i);
        }
        for (i = 0; i < 65; i++) code[130 + i] = 25;
        build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code, 195);
        check_invalid("65 nested try blocks", &m, "E_KAZE_BADCODE",
                       "more than 64 nested", NULL, 0);
    }

    /* ---- 10. verifier is wired into kz_vm_create and the arena variant ---- */
    {
        kz_vm_t *vm;
        build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_retunit, 1);
        vm = kz_vm_create(m.b.p, m.b.len, (size_t)1 << 20, 1000u);
        g_checks++;
        if (vm == NULL) {
            g_failures++;
            printf("FAIL kz_vm_create rejected a valid module: %s\n", kz_vm_last_error());
        } else {
            printf("ok   kz_vm_create accepts a valid module\n");
            kz_vm_destroy(vm);
        }
        mod_free(&m);
    }
    {
        kz_vm_t *vm;
        build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_bad_op, 1);
        vm = kz_vm_create(m.b.p, m.b.len, (size_t)1 << 20, 1000u);
        g_checks++;
        if (vm != NULL) {
            g_failures++;
            printf("FAIL kz_vm_create accepted an unknown opcode\n");
            kz_vm_destroy(vm);
        } else if (strstr(kz_vm_last_error(), "E_KAZE_BADCODE") == NULL ||
                   strstr(kz_vm_last_error(), "unknown opcode 200") == NULL) {
            g_failures++;
            printf("FAIL kz_vm_create error was %s\n", kz_vm_last_error());
        } else {
            printf("ok   kz_vm_create refuses an unknown opcode via kz_vm_verify\n");
        }
        mod_free(&m);
    }
    {
        kaze_arena_t arena;
        kz_verify_diag_t d;
        if (kaze_arena_init_heap(&arena, (size_t)1 << 20)) {
            int ok;
            build_simple(&m, NULL, NULL, NULL, 0, 0, 0, code_retunit, 1);
            ok = kz_vm_verify_arena(m.b.p, m.b.len, NULL, 0, &d, &arena);
            g_checks++;
            if (!ok) {
                g_failures++;
                printf("FAIL kz_vm_verify_arena rejected a valid module: %s\n", d.code);
            } else {
                printf("ok   kz_vm_verify_arena accepts a valid module\n");
            }
            mod_free(&m);
            kaze_arena_free(&arena);
        }
    }

    printf("bc-verify-test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
