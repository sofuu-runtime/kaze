/* Plan 28 negative fixture: exercise the compiler's own bc_fail/bc_emit path
 * with an opcode outside the frozen ISA table. The probe includes the
 * compiler translation unit directly so it calls the actual bc_emit helper;
 * no diagnostic text is fabricated here. */
#define main kaze_probe_compiler_main
#include "kaze.c"
#undef main
#include <stdio.h>
#include <string.h>
int main(void) {
    if (!kaze_arena_init_heap(&kz_arena, (size_t)16 * 1024 * 1024)) return 2;
    KzValue st = kaze_fn_bc_state(kz_str("probe"), kz_vbuf_new(), kz_vbuf_new(),
                                  kz_vbuf_new(), kz_vbuf_new(), kz_str(""));
    st = kaze_fn_bc_emit(st, kz_num(999), kz_num(0));
    KzValue msg = kz_vbuf_at(st, kz_num(5));
    const char *s = kz_to_string(msg);
    printf("%s\n", s);
    int ok = strstr(s, "E_KAZE_BAD_OPCODE") != NULL &&
             strstr(s, "frozen ISA table") != NULL;
    kaze_arena_free(&kz_arena);
    return ok ? 1 : 0;
}
