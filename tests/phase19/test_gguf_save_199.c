/* tests/phase19/test_gguf_save_199.c -- Plan 19 gate 19.10e helper.
 *
 *   roundtrip <path>   write F32/F16/BF16 tensors with metadata, reopen and
 *                      print the tensor table, metadata and every value
 *   badname <path>     an empty tensor name must be refused with a message
 *   overwrite <path>   a second save over an existing file must replace it
 */
#include "kaze_tensor.h"
#include "kaze_quant.h"

#include <stdio.h>
#include <string.h>

static int save_fixture(const char *path)
{
    kaze_arena_t arena;
    kaze_tensor_t *f, *h, *b;
    int64_t s23[2] = {2, 3}, s4[1] = {4}, s22[2] = {2, 2};
    const char *names[3] = {"two.three", "half", "brain"};
    const kaze_tensor_t *tensors[3];
    const char *mk[2] = {"general.name", "kaze.plan"};
    const char *mv[2] = {"kaze-test", "19.10e"};
    int i;

    if (!kaze_arena_init_heap(&arena, 1u << 20)) {
        return 1;
    }
    f = kaze_tensor_zeros(&arena, KAZE_DTYPE_F32, 2, s23);
    h = kaze_tensor_zeros(&arena, KAZE_DTYPE_F16, 1, s4);
    b = kaze_tensor_zeros(&arena, KAZE_DTYPE_BF16, 2, s22);
    if (f == NULL || h == NULL || b == NULL) {
        kaze_arena_free(&arena);
        return 1;
    }
    for (i = 0; i < 6; i++) {
        kaze_tensor_set(f, i, (float)i * 0.25f);
    }
    for (i = 0; i < 4; i++) {
        kaze_tensor_set(h, i, (float)i + 1.5f);
        kaze_tensor_set(b, i, (float)(i * 10) + 0.125f);
    }
    tensors[0] = f;
    tensors[1] = h;
    tensors[2] = b;
    if (!kaze_gguf_save(path, names, tensors, 3, mk, mv, 2)) {
        fprintf(stderr, "save: %s\n", kaze_gguf_save_error());
        kaze_arena_free(&arena);
        return 1;
    }
    kaze_arena_free(&arena);
    return 0;
}

int main(int argc, char **argv)
{
    kaze_arena_t meta;
    kaze_gguf_t *g;
    size_t i, k;
    const char *nm = NULL, *pl = NULL;
    const char *order[3] = {"two.three", "half", "brain"};

    if (argc != 3) {
        fprintf(stderr, "usage: %s roundtrip|badname|overwrite <path>\n", argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "badname") == 0) {
        kaze_arena_t arena;
        kaze_tensor_t *t;
        int64_t s[1] = {2};
        const char *names[1] = {""};
        const kaze_tensor_t *ts[1];
        bool ok;
        if (!kaze_arena_init_heap(&arena, 1u << 20)) {
            return 1;
        }
        t = kaze_tensor_zeros(&arena, KAZE_DTYPE_F32, 1, s);
        ts[0] = t;
        ok = kaze_gguf_save(argv[2], names, ts, 1, NULL, NULL, 0);
        printf("badname ok=%d error=%s\n", ok ? 1 : 0, kaze_gguf_save_error());
        kaze_arena_free(&arena);
        return ok ? 1 : 0;
    }
    if (strcmp(argv[1], "roundtrip") == 0 || strcmp(argv[1], "overwrite") == 0) {
        if (save_fixture(argv[2]) != 0) {
            return 1;
        }
        if (strcmp(argv[1], "overwrite") == 0 && save_fixture(argv[2]) != 0) {
            return 1;
        }
        if (!kaze_arena_init_heap(&meta, 1u << 20)) {
            return 1;
        }
        g = kaze_gguf_open(&meta, argv[2]);
        if (g == NULL) {
            fprintf(stderr, "reopen failed\n");
            return 1;
        }
        (void)kaze_gguf_meta_str(g, "general.name", &nm);
        (void)kaze_gguf_meta_str(g, "kaze.plan", &pl);
        printf("tensors=%zu meta=%zu name=%s plan=%s\n",
               kaze_gguf_tensor_count(g), kaze_gguf_meta_count(g),
               nm != NULL ? nm : "?", pl != NULL ? pl : "?");
        for (k = 0; k < 3; k++) {
            const kaze_tensor_t *t = kaze_gguf_tensor(g, order[k]);
            if (t == NULL) {
                fprintf(stderr, "missing tensor %s\n", order[k]);
                return 1;
            }
            printf("%s rank=%d dims", order[k], t->rank);
            for (i = 0; i < (size_t)t->rank; i++) {
                printf(" %lld", (long long)t->shape[i]);
            }
            printf(" values");
            for (i = 0; i < (size_t)kaze_tensor_numel(t); i++) {
                printf(" %.6g", (double)kaze_tensor_get(t, (int64_t)i));
            }
            printf("\n");
        }
        kaze_gguf_close(g);
        kaze_arena_free(&meta);
        return 0;
    }
    fprintf(stderr, "unknown mode %s\n", argv[1]);
    return 2;
}
