/* test_tokenizer.c -- gate 19.7.4b harness for the BPE encoder.
 *
 * The encoder is only trustworthy if it is the exact inverse of the decoder:
 * a training run reads losses off predictions and never looks at the text
 * again, so a byte that flips on the way in is invisible until the model
 * learns the wrong thing. This harness therefore round-trips text through
 * kaze_tokenizer_encode -> kaze_tokenizer_decode and compares the bytes.
 *
 *   ./test_tokenizer <vocab.gguf> [text ...]
 *
 * With no text arguments it runs the built-in corpus (punctuation, runs of
 * spaces, digits, contractions, non-ASCII Latin). Every check prints ok/FAIL
 * and the exit status is non-zero when anything failed.
 *
 * The vocabulary is read from a local GGUF, never downloaded: the gpt2
 * vocab-only fixtures under ~/llama.cpp/models/ are the intended input.
 */
#include "kaze_tensor.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

static void check_impl(int ok, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    if (ok) {
        g_pass++;
        printf("ok   ");
    } else {
        g_fail++;
        printf("FAIL (%s:%d) ", file, line);
    }
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

#define CHECK(cond, ...) check_impl((cond) ? 1 : 0, __FILE__, __LINE__, __VA_ARGS__)

static const char *const g_corpus[] = {
    "Hello, world!",
    "The quick brown fox jumps over the lazy dog.",
    "  leading and trailing spaces  ",
    "tabs\tand\nnewlines\r\n",
    "digits 0123456789 and 42",
    "don't stop believin', it's fine",
    "punctuation !?;:()[]{}<>=+-*/%&|^~",
    "caf\xc3\xa9 na\xc3\xafve r\xc3\xa9sum\xc3\xa9",
    /* Non-Latin scripts go through byte-fallback one byte at a time, so the
     * round trip stays exact even though the merge table has no piece for them. */
    "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e CJK \xf0\x9f\x9a\x80 emoji",
    "trailing space ",
    "",
    "a",
    "The the the the the"
};

/* Compare with a visible diff so a failure names the byte that moved. */
static void report_mismatch(const char *text, const char *back, size_t n_in,
                            size_t n_out)
{
    size_t i;
    size_t n = n_in < n_out ? n_in : n_out;

    printf("     in : ");
    for (i = 0; i < n_in; i++) {
        printf("%02x ", (unsigned char)text[i]);
    }
    printf("\n     out: ");
    for (i = 0; i < n_out; i++) {
        printf("%02x ", (unsigned char)back[i]);
    }
    printf("\n");
    for (i = 0; i <= n; i++) {
        if (i == n) {
            if (n_in != n_out) {
                printf("     first difference: length %zu vs %zu\n", n_in, n_out);
            }
            return;
        }
        if (text[i] != back[i]) {
            printf("     first difference at byte %zu: 0x%02x vs 0x%02x\n", i,
                   (unsigned char)text[i], (unsigned char)back[i]);
            return;
        }
    }
}

static int round_trip(const kaze_tokenizer_t *tok, kaze_arena_t *scratch,
                      const char *text)
{
    size_t n_in = strlen(text);
    size_t need = 0;
    int32_t *ids;
    char *back;
    size_t back_len;
    int ok;

    kaze_arena_reset(scratch);
    /* Ask for the length first with a zero-capacity buffer. */
    if (kaze_tokenizer_encode(scratch, tok, text, NULL, 0, &need)) {
        /* fitted in zero bytes: only the empty string */
        ids = NULL;
        ok = need == 0;
        if (!ok) {
            printf("FAIL empty encode wrote %zu ids\n", need);
            g_fail++;
            return 0;
        }
    } else {
        ids = (int32_t *)malloc((need == 0 ? 1 : need) * sizeof(int32_t));
        if (ids == NULL) {
            printf("FAIL out of memory for %zu ids\n", need);
            g_fail++;
            return 0;
        }
        if (!kaze_tokenizer_encode(scratch, tok, text, ids, need, &need)) {
            printf("FAIL encode of \"%s\" failed with cap %zu\n", text, need);
            free(ids);
            g_fail++;
            return 0;
        }
    }
    back = kaze_tokenizer_decode(scratch, tok, ids, need);
    back_len = back != NULL ? strlen(back) : 0;
    ok = back != NULL && back_len == n_in && memcmp(back, text, n_in) == 0;
    {
        char head[160];
        size_t k, used = 0;
        head[0] = '\0';
        for (k = 0; k < need && k < 8u && used + 8u < sizeof head; k++) {
            int w = snprintf(head + used, sizeof head - used, "%s%d",
                             k == 0u ? "" : " ", (int)ids[k]);
            if (w < 0) {
                break;
            }
            used += (size_t)w;
        }
        check_impl(ok, __FILE__, __LINE__, "round trip \"%s\" -> %zu ids [%s] -> \"%s\"",
                   text, need, head, back != NULL ? back : "(null)");
    }
    if (!ok && back != NULL) {
        report_mismatch(text, back, n_in, back_len);
    }
    free(ids);
    return ok;
}

int main(int argc, char **argv)
{
    kaze_arena_t meta;
    kaze_arena_t scratch;
    kaze_gguf_t *g;
    kaze_tokenizer_t *tok;
    const char *path;
    int i;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <vocab.gguf> [text ...]\n", argv[0]);
        return 2;
    }
    path = argv[1];
    if (!kaze_arena_init_heap(&meta, 8u * 1024u * 1024u)) {
        fprintf(stderr, "cannot start the metadata arena\n");
        return 2;
    }
    if (!kaze_arena_init_heap(&scratch, 256u * 1024u)) {
        fprintf(stderr, "cannot start the scratch arena\n");
        return 2;
    }
    g = kaze_gguf_open(&meta, path);
    if (g == NULL) {
        fprintf(stderr, "cannot open %s\n", path);
        return 2;
    }
    {
        const char *model = NULL;
        if (!kaze_gguf_meta_str(g, "tokenizer.ggml.model", &model) || model == NULL) {
            fprintf(stderr, "%s has no tokenizer.ggml.model\n", path);
            return 2;
        }
        if (strcmp(model, "gpt2") != 0) {
            fprintf(stderr, "%s is a %s tokenizer; this encoder reads gpt2 byte-level BPE\n",
                    path, model);
            return 77;
        }
    }
    tok = kaze_tokenizer_from_gguf(&meta, g);
    if (tok == NULL) {
        fprintf(stderr, "cannot build a tokenizer from %s\n", path);
        return 2;
    }
    printf("vocab      %zu\n", kaze_tokenizer_vocab_size(tok));
    printf("bos        %d\n", (int)kaze_tokenizer_bos(tok));
    printf("eos        %d\n", (int)kaze_tokenizer_eos(tok));

    if (argc > 2) {
        for (i = 2; i < argc; i++) {
            (void)round_trip(tok, &scratch, argv[i]);
        }
    } else {
        for (i = 0; i < (int)(sizeof g_corpus / sizeof g_corpus[0]); i++) {
            (void)round_trip(tok, &scratch, g_corpus[i]);
        }
    }

    /* Capacity contract: a too-small buffer writes nothing and reports the
     * length it needs, so the caller can grow once and retry. */
    {
        static const char *text = "The quick brown fox jumps over the lazy dog.";
        size_t need = 0;
        size_t again = 0;
        int32_t small[2] = { -1, -1 };
        int fits;

        kaze_arena_reset(&scratch);
        fits = kaze_tokenizer_encode(&scratch, tok, text, small, 2u, &need);
        CHECK(!fits && need > 2u, "short buffer reports the required length (%zu)", need);
        CHECK(small[0] == -1 && small[1] == -1, "short buffer writes nothing");
        {
            int32_t *buf = (int32_t *)malloc(need * sizeof(int32_t));
            CHECK(buf != NULL, "grow to the reported length");
            if (buf != NULL) {
                kaze_arena_reset(&scratch);
                CHECK(kaze_tokenizer_encode(&scratch, tok, text, buf, need, &again) &&
                          again == need,
                      "retry at the reported length succeeds (%zu ids)", again);
                free(buf);
            }
        }
    }

    /* The ids of a known prefix must be a prefix of the ids of the whole, or
     * the windowing in the dataset reader would stitch unrelated text. */
    {
        size_t n1 = 0, n2 = 0;
        int32_t *a;
        int32_t *b;
        kaze_arena_reset(&scratch);
        a = (int32_t *)kaze_tokenize(&scratch, tok, "Hello", 5u, &n1);
        b = (int32_t *)kaze_tokenize(&scratch, tok, "Hello, world!", 13u, &n2);
        CHECK(a != NULL && b != NULL && n1 > 0u && n2 >= n1 &&
                  memcmp(a, b, n1 * sizeof(int32_t)) == 0,
              "a prefix of the text encodes to a prefix of the ids (%zu of %zu)", n1, n2);
    }

    printf("%d checks, %d failed\n", g_pass + g_fail, g_fail);
    if (g_fail != 0) {
        printf("FAIL tokenizer round trip\n");
        return 1;
    }
    printf("PASS tokenizer round trip\n");
    kaze_arena_free(&scratch);
    kaze_arena_free(&meta);
    return 0;
}
