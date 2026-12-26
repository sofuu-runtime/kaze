/* Plan 28 negative fixture: ask the QBE backend to render a load from a slot
 * the slot table does not declare. The probe calls the compiler's real
 * qbe_stmt helper and prints its returned diagnostic. */
#define main kaze_probe_compiler_main
#include "kaze.c"
#undef main
#include <stdio.h>
#include <string.h>
int main(void) {
    if (!kaze_arena_init_heap(&kz_arena, (size_t)16 * 1024 * 1024)) return 2;
    KzValue vals[5];
    vals[0] = kz_str("load");
    vals[1] = kz_str("d0");
    vals[2] = kz_str("ghost");
    vals[3] = kz_str("");
    vals[4] = kz_str("");
    KzValue ins = kz_record_new_IRInstr(5, vals, NULL);
    KzValue slots = kz_list_from(0, NULL);
    KzValue msgs = kz_list_from(0, NULL);
    KzValue strs = kz_list_from(0, NULL);
    KzValue out = kaze_fn_qbe_stmt(ins, slots, msgs, strs, kz_num(0), kz_str(""), kz_num(0));
    const char *s = kz_to_string(out);
    printf("%s", s);
    int ok = strstr(s, "E_KAZE_QBE_UNKNOWN_SLOT") != NULL &&
             strstr(s, "undeclared slot 'ghost'") != NULL;
    kaze_arena_free(&kz_arena);
    return ok ? 1 : 0;
}
