/* tests/phase19/test_image_199.c -- Plan 19 gate 19.10a helper.
 *
 * Three subcommands keep the fixture generation and pixel comparison in the
 * gate's Python driver:
 *   decode <image> <raw>          PNG/JPEG/IDX-first-image -> raw 8-bit pixels
 *   idx <file> <index> <raw>      one IDX record -> raw 8-bit pixels
 *   dataset <dir> <batch> <c> <h> <w>
 *                                  open an image directory, print its record
 *                                  count, batch count and first pixel
 */
#include "kaze_dataset.h"
#include "kaze_image.h"
#include "kaze_tensor.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int write_raw(const char *path, const kaze_image_t *img)
{
    FILE *fp = fopen(path, "wb");
    size_t n;

    if (fp == NULL) {
        perror(path);
        return 1;
    }
    n = (size_t)img->width * (size_t)img->height * (size_t)img->channels;
    if (fwrite(img->pixels, 1, n, fp) != n) {
        fclose(fp);
        fprintf(stderr, "short write to %s\n", path);
        return 1;
    }
    fclose(fp);
    return 0;
}

static int cmd_decode(const char *path, const char *raw)
{
    kaze_image_t img;
    char err[256];

    if (!kaze_image_decode_file(path, KAZE_IMAGE_UNKNOWN, &img, err, sizeof err)) {
        fprintf(stderr, "decode %s: %s\n", path, err);
        return 1;
    }
    if (write_raw(raw, &img) != 0) {
        kaze_image_free(&img);
        return 1;
    }
    printf("%d %d %d\n", (int)img.width, (int)img.height, (int)img.channels);
    kaze_image_free(&img);
    return 0;
}

static int cmd_idx(const char *path, const char *index, const char *raw)
{
    FILE *fp = fopen(path, "rb");
    long size;
    uint8_t *buf;
    kaze_image_t img;
    char err[256];
    int64_t count;

    if (fp == NULL) {
        perror(path);
        return 1;
    }
    if (fseek(fp, 0, SEEK_END) != 0 || (size = ftell(fp)) < 0 ||
        fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return 1;
    }
    buf = (uint8_t *)malloc((size_t)size);
    if (buf == NULL || fread(buf, 1, (size_t)size, fp) != (size_t)size) {
        free(buf);
        fclose(fp);
        return 1;
    }
    fclose(fp);
    count = kaze_image_idx_count(buf, (size_t)size);
    if (!kaze_image_decode_idx_index(buf, (size_t)size, strtoll(index, NULL, 10),
                                     &img, err, sizeof err)) {
        fprintf(stderr, "idx %s: %s\n", path, err);
        free(buf);
        return 1;
    }
    free(buf);
    if (write_raw(raw, &img) != 0) {
        kaze_image_free(&img);
        return 1;
    }
    printf("%lld %d %d %d\n", (long long)count, (int)img.width,
           (int)img.height, (int)img.channels);
    kaze_image_free(&img);
    return 0;
}

static int cmd_dataset(const char *dir, const char *batch, const char *channels,
                       const char *height, const char *width)
{
    kaze_dataset_t *d;
    int batches = 0;
    int c = 0, h = 0;
    const char *err;

    d = dataset_images_open(dir, atoi(batch), atoi(channels), atoi(height),
                            atoi(width));
    if (d == NULL) {
        fprintf(stderr, "dataset open %s: %s\n", dir, dataset_error(NULL));
        return 1;
    }
    while (dataset_next_batch(d)) {
        const kaze_tensor_t *x = dataset_batch_x(d);
        if (x == NULL || x->rank != 4) {
            fprintf(stderr, "dataset batch has no rank-4 x\n");
            return 1;
        }
        if (batches == 0) {
            c = (int)x->shape[1];
            h = (int)x->shape[2];
        }
        batches++;
    }
    err = dataset_error(d);
    if (err != NULL && err[0] != '\0') {
        fprintf(stderr, "dataset read %s: %s\n", dir, err);
        return 1;
    }
    printf("%lld %d %d %d\n", (long long)dataset_num_records(d), batches, c, h);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "decode") == 0) {
        return cmd_decode(argv[2], argv[3]);
    }
    if (argc >= 5 && strcmp(argv[1], "idx") == 0) {
        return cmd_idx(argv[2], argv[3], argv[4]);
    }
    if (argc >= 7 && strcmp(argv[1], "dataset") == 0) {
        return cmd_dataset(argv[2], argv[3], argv[4], argv[5], argv[6]);
    }
    fprintf(stderr, "usage: %s decode|idx|dataset ...\n", argv[0]);
    return 2;
}
