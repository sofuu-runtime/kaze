/* tests/phase19/test_image_ops_199.c -- Plan 19 gate 19.10b helper.
 *
 * Builds one deterministic [1,1,5,6] tensor, applies every deterministic image
 * transform and writes the raw F32 results for the Python reference:
 *
 *   run <dir>   write x, resize-up, resize-down, normalize, crop(seed 42),
 *               crop(seed 43), hflip(prob 0/1/0.5), jitter(seed 42 twice and
 *               seed 43) plus shapes.txt.
 *
 * The gate compares resize against torch's align_corners=False bilinear
 * interpolation, and the seeded ops against a Python reimplementation of the
 * same mix64 stream. A second `run` into another directory must be
 * byte-identical, which pins determinism.
 */
#include "kaze_image.h"
#include "kaze_tensor.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int write_f32(const char *dir, const char *name, const kaze_tensor_t *t)
{
    char path[4096];
    FILE *fp;
    int64_t n = kaze_tensor_numel(t);
    int64_t i;

    if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path) {
        return 1;
    }
    fp = fopen(path, "wb");
    if (fp == NULL) {
        perror(path);
        return 1;
    }
    for (i = 0; i < n; i++) {
        float v = kaze_tensor_get(t, i);
        if (fwrite(&v, sizeof v, 1, fp) != 1) {
            fclose(fp);
            return 1;
        }
    }
    fclose(fp);
    return 0;
}

static int write_shapes(const char *dir)
{
    char path[4096];
    FILE *fp;

    if (snprintf(path, sizeof path, "%s/shapes.txt", dir) >= (int)sizeof path) {
        return 1;
    }
    fp = fopen(path, "w");
    if (fp == NULL) {
        perror(path);
        return 1;
    }
    fputs("ok\n", fp);
    fclose(fp);
    return 0;
}

int main(int argc, char **argv)
{
    kaze_arena_t arena;
    kaze_tensor_t *x, *mean, *std, *t;
    int64_t shape[4] = {1, 1, 5, 6};
    int64_t one[1] = {1};
    const char *dir;
    int64_t i;
    int rc = 0;

    if (argc != 3 || strcmp(argv[1], "run") != 0) {
        fprintf(stderr, "usage: %s run <dir>\n", argv[0]);
        return 2;
    }
    dir = argv[2];
    if (!kaze_arena_init_heap(&arena, 4u << 20)) {
        fprintf(stderr, "arena init failed\n");
        return 1;
    }
    x = kaze_tensor_alloc(&arena, KAZE_DTYPE_F32, 4, shape);
    mean = kaze_tensor_alloc(&arena, KAZE_DTYPE_F32, 1, one);
    std = kaze_tensor_alloc(&arena, KAZE_DTYPE_F32, 1, one);
    if (x == NULL || mean == NULL || std == NULL) {
        fprintf(stderr, "tensor alloc failed\n");
        return 1;
    }
    for (i = 0; i < 30; i++) {
        kaze_tensor_set(x, i, (float)(i % 97) / 96.0f);
    }
    kaze_tensor_set(mean, 0, 0.25f);
    kaze_tensor_set(std, 0, 0.5f);

    rc |= write_f32(dir, "x.f32", x);
    t = kaze_image_resize_bilinear(&arena, x, 8, 9);
    rc |= (t == NULL) || write_f32(dir, "resize_up.f32", t);
    t = kaze_image_resize_bilinear(&arena, x, 3, 4);
    rc |= (t == NULL) || write_f32(dir, "resize_down.f32", t);
    t = kaze_image_normalize(&arena, x, mean, std);
    rc |= (t == NULL) || write_f32(dir, "normalize.f32", t);
    t = kaze_image_random_crop(&arena, x, 5, 6, 1, 42);
    rc |= (t == NULL) || write_f32(dir, "crop42.f32", t);
    t = kaze_image_random_crop(&arena, x, 5, 6, 1, 43);
    rc |= (t == NULL) || write_f32(dir, "crop43.f32", t);
    t = kaze_image_random_hflip(&arena, x, 0.0f, 42);
    rc |= (t == NULL) || write_f32(dir, "flip0.f32", t);
    t = kaze_image_random_hflip(&arena, x, 1.0f, 42);
    rc |= (t == NULL) || write_f32(dir, "flip1.f32", t);
    t = kaze_image_random_hflip(&arena, x, 0.5f, 42);
    rc |= (t == NULL) || write_f32(dir, "flip_half.f32", t);
    t = kaze_image_color_jitter(&arena, x, 0.3f, 42);
    rc |= (t == NULL) || write_f32(dir, "jitter42a.f32", t);
    t = kaze_image_color_jitter(&arena, x, 0.3f, 42);
    rc |= (t == NULL) || write_f32(dir, "jitter42b.f32", t);
    t = kaze_image_color_jitter(&arena, x, 0.3f, 43);
    rc |= (t == NULL) || write_f32(dir, "jitter43.f32", t);
    rc |= write_shapes(dir);
    kaze_arena_free(&arena);
    return rc;
}
