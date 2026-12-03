/* tests/runtime/test_llama_failures.c — every kaze_llama_open error path must
 * release the handle, the two heap arenas, the KV arena and the mmap (RT-F-6).
 * Under ASan a missed close is a leak report or a use-after-free on the next
 * call; under the plain build the checks prove the failure stays a NULL return
 * with a structured code instead of a half-built model.
 */
#include "rt_common.h"
#include "kaze_tensor.h"

static char scratch[512];

static void write_gguf(const char *name, rt_buf_t *b, char *path, size_t cap)
{
    if (rt_write_file(scratch, name, b->p, b->n, path, cap) != 0) {
        fprintf(stderr, "llama: could not write %s\n", name);
        exit(2);
    }
}

static void expect_failure(const char *what, const char *path, const char *code)
{
    kaze_llama_t *m;

    rt_forget_trap();
    m = kaze_llama_open(path);
    RT_CHECK(m == NULL, what);
    if (m != NULL) {
        kaze_llama_close(m);
    }
    RT_CHECK(strcmp(rt_last_code, code) == 0, "the failure carries the documented code");
}

static void test_missing_and_truncated(void)
{
    char path[600];
    rt_buf_t b;

    (void)snprintf(path, sizeof path, "%s/no-such-model.gguf", scratch);
    expect_failure("a missing model path is refused", path, "E_KAZE_IO");

    memset(&b, 0, sizeof b);
    rt_gguf_header(&b, 3, 0, 0);
    b.n = 12;
    write_gguf("truncated.gguf", &b, path, sizeof path);
    rt_buf_free(&b);
    expect_failure("a truncated model is refused", path, "E_KAZE_FORMAT");
}

static void test_wrong_architecture(void)
{
    char path[600];
    rt_buf_t b;

    memset(&b, 0, sizeof b);
    rt_gguf_header(&b, 3, 0, 1);
    rt_kv_str(&b, "general.architecture", "gpt2");
    write_gguf("wrong-arch.gguf", &b, path, sizeof path);
    rt_buf_free(&b);
    expect_failure("a non-llama architecture is refused", path, "E_KAZE_FORMAT");
}

static void test_missing_hyperparameters(void)
{
    char path[600];
    rt_buf_t b;

    memset(&b, 0, sizeof b);
    rt_gguf_header(&b, 3, 0, 1);
    rt_kv_str(&b, "general.architecture", "llama");
    write_gguf("no-hyper.gguf", &b, path, sizeof path);
    rt_buf_free(&b);
    expect_failure("missing hyperparameters are refused", path, "E_KAZE_FORMAT");
}

static void test_missing_tensors(void)
{
    char path[600];
    rt_buf_t b;

    memset(&b, 0, sizeof b);
    rt_gguf_header(&b, 3, 0, 6);
    rt_kv_str(&b, "general.architecture", "llama");
    rt_kv_i64(&b, "llama.block_count", 1);
    rt_kv_i64(&b, "llama.embedding_length", 8);
    rt_kv_i64(&b, "llama.attention.head_count", 1);
    rt_kv_i64(&b, "llama.attention.head_count_kv", 1);
    rt_kv_i64(&b, "llama.feed_forward_length", 16);
    rt_kv_i64(&b, "llama.vocab_size", 16);
    write_gguf("no-tensors.gguf", &b, path, sizeof path);
    rt_buf_free(&b);
    /* The model gets as far as the KV arena and the layer loop before the
     * missing weights stop it, so the cleanup has real resources to release. */
    expect_failure("missing weight tensors are refused", path, "E_KAZE_FORMAT");
}

int main(void)
{
    if (rt_scratch_dir(scratch, sizeof scratch) != 0) {
        fprintf(stderr, "llama: could not create a scratch directory\n");
        return 2;
    }
    rt_install_sink();
    test_missing_and_truncated();
    test_wrong_architecture();
    test_missing_hyperparameters();
    test_missing_tensors();
    return rt_report("test_llama_failures");
}
