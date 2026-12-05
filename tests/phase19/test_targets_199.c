/* tests/phase19/test_targets_199.c -- Plan 19 gate 19.10d helper.
 *
 *   csv <path>     open a numeric multi-target CSV, print records, width and rows
 *   jsonl <path>   open a JSONL feature/label-array file, print the same
 *   bad-csv <path> / bad-jsonl <path>
 *                  print the open error (the open must fail)
 *
 * Rows are printed one per line as "row x... y..." so the Python driver can
 * sort them; CSV shuffles with a seeded window, JSONL preserves file order.
 */
#include "kaze_dataset.h"
#include "kaze_tensor.h"

#include <stdio.h>
#include <string.h>

static int dump(const char *kind, kaze_dataset_t *d)
{
    int batches = 0;

    if (d == NULL) {
        return 1;
    }
    printf("%s records=%lld width=%d\n", kind,
           (long long)dataset_num_records(d), dataset_label_width(d));
    while (dataset_next_batch(d)) {
        const kaze_tensor_t *x = dataset_batch_x(d);
        const kaze_tensor_t *y = dataset_batch_y(d);
        int rows = dataset_batch_rows(d);
        int i;
        if (x == NULL || y == NULL || x->rank != 2 || y->rank != 2) {
            fprintf(stderr, "%s batch is not rank-2 x/y\n", kind);
            return 1;
        }
        for (i = 0; i < rows; i++) {
            int64_t j;
            printf("%s row", kind);
            for (j = 0; j < x->shape[1]; j++) {
                printf(" %.6g",
                       (double)kaze_tensor_get(x, i * x->shape[1] + j));
            }
            for (j = 0; j < y->shape[1]; j++) {
                printf(" %.6g",
                       (double)kaze_tensor_get(y, i * y->shape[1] + j));
            }
            printf("\n");
        }
        batches++;
    }
    if (dataset_error(d)[0] != '\0') {
        fprintf(stderr, "%s read: %s\n", kind, dataset_error(d));
        return 1;
    }
    printf("%s batches=%d\n", kind, batches);
    dataset_close(d);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s csv|jsonl|bad-csv|bad-jsonl <path>\n", argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "csv") == 0) {
        return dump("csv", dataset_csv_targets_open(argv[2], 16, 2, 2, 2));
    }
    if (strcmp(argv[1], "jsonl") == 0) {
        return dump("jsonl",
                    dataset_jsonl_targets_open(argv[2], 16, "x", "y"));
    }
    if (strcmp(argv[1], "bad-csv") == 0) {
        kaze_dataset_t *d = dataset_csv_targets_open(argv[2], 16, 2, 2, 2);
        if (d != NULL) {
            fprintf(stderr, "bad-csv unexpectedly opened\n");
            dataset_close(d);
            return 1;
        }
        printf("bad-csv error=%s\n", dataset_error(NULL));
        return 0;
    }
    if (strcmp(argv[1], "bad-jsonl") == 0) {
        kaze_dataset_t *d = dataset_jsonl_targets_open(argv[2], 16, "x", "y");
        if (d != NULL) {
            fprintf(stderr, "bad-jsonl unexpectedly opened\n");
            dataset_close(d);
            return 1;
        }
        printf("bad-jsonl error=%s\n", dataset_error(NULL));
        return 0;
    }
    fprintf(stderr, "unknown mode %s\n", argv[1]);
    return 2;
}
