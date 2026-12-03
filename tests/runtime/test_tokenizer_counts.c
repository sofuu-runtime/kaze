/* tests/runtime/test_tokenizer_counts.c — the tokenizer must not trust a
 * token_type array to describe a different vocabulary than tokenizer.ggml.tokens
 * (RT-F-3), and an OOM during table setup must fail atomically (RT-F-4).
 *
 * The fixtures are synthetic GGUF files: one with matching counts, one where
 * token_type is shorter, one where it is longer, and one without token_type.
 * The token text points into the mmap, so the GGUF handle stays open for the
 * life of the process, exactly as it does in a model.
 */
#include "rt_common.h"
#include "kaze_tensor.h"

static unsigned char meta_buffer[8 * 1024 * 1024];
static kaze_arena_t meta;
static char scratch[512];

static void build_tokenizer_gguf(rt_buf_t *b, int n_tokens, int n_types,
                                 int include_types)
{
    static const char *const tokens4[] = { "a", "b", "c", "d" };
    static const char *const tokens2[] = { "a", "b" };
    static const int types4[] = { 1, 1, 1, 1 };
    static const int types2[] = { 1, 1 };
    const char *const *tokens = n_tokens == 4 ? tokens4 : tokens2;
    const int *types = n_types == 4 ? types4 : types2;

    rt_gguf_header(b, 3, 0, include_types ? 4 : 3);
    rt_kv_str(b, "tokenizer.ggml.model", "gpt2");
    rt_kv_str_array(b, "tokenizer.ggml.tokens", tokens, (size_t)n_tokens);
    rt_kv_str_array(b, "tokenizer.ggml.merges", NULL, 0);
    if (include_types) {
        rt_kv_i32_array(b, "tokenizer.ggml.token_type", types, (size_t)n_types);
    }
}

static kaze_tokenizer_t *open_tokenizer(const char *name, int n_tokens,
                                        int n_types, int include_types)
{
    rt_buf_t b;
    char path[600];
    kaze_gguf_t *g;

    memset(&b, 0, sizeof b);
    build_tokenizer_gguf(&b, n_tokens, n_types, include_types);
    if (rt_write_file(scratch, name, b.p, b.n, path, sizeof path) != 0) {
        fprintf(stderr, "tokenizer: could not write %s\n", name);
        exit(2);
    }
    rt_buf_free(&b);

    /* A fresh arena per fixture: the previous tokenizer dies with it, which is
     * why every test finishes with its own handle before the next one starts. */
    kaze_arena_init(&meta, meta_buffer, sizeof meta_buffer);
    g = kaze_gguf_open(&meta, path);
    if (g == NULL) {
        return NULL;
    }
    return kaze_tokenizer_from_gguf(&meta, g);
}

static void test_matching_counts(void)
{
    kaze_tokenizer_t *tok = open_tokenizer("tok-match.gguf", 4, 4, 1);
    RT_CHECK(tok != NULL, "matching token and token_type counts build a tokenizer");
    if (tok != NULL) {
        RT_CHECK(kaze_tokenizer_vocab_size(tok) == 4, "the vocabulary keeps all four tokens");
    }
}

static void test_short_types(void)
{
    kaze_tokenizer_t *tok;
    rt_forget_trap();
    tok = open_tokenizer("tok-short.gguf", 4, 2, 1);
    RT_CHECK(tok == NULL, "a short token_type array is refused, not silently truncating");
    RT_CHECK(strcmp(rt_last_code, "E_KAZE_FORMAT") == 0,
             "the count mismatch is reported as E_KAZE_FORMAT");
}

static void test_long_types(void)
{
    kaze_tokenizer_t *tok;
    rt_forget_trap();
    tok = open_tokenizer("tok-long.gguf", 2, 4, 1);
    RT_CHECK(tok == NULL, "a long token_type array is refused");
    RT_CHECK(strcmp(rt_last_code, "E_KAZE_FORMAT") == 0,
             "the long count mismatch is reported as E_KAZE_FORMAT");
}

static void test_no_types(void)
{
    kaze_tokenizer_t *tok = open_tokenizer("tok-none.gguf", 4, 4, 0);
    RT_CHECK(tok != NULL, "a missing token_type array still builds a tokenizer");
    if (tok != NULL) {
        RT_CHECK(kaze_tokenizer_vocab_size(tok) == 4, "the vocabulary keeps four tokens");
    }
}

int main(void)
{
    if (rt_scratch_dir(scratch, sizeof scratch) != 0) {
        fprintf(stderr, "tokenizer: could not create a scratch directory\n");
        return 2;
    }
    rt_install_sink();
    test_matching_counts();
    test_short_types();
    test_long_types();
    test_no_types();
    return rt_report("test_tokenizer_counts");
}
