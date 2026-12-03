/* tests/runtime/test_ingest_hostile.c — GGUF and SafeTensors header parsing
 * must refuse malformed input with a trap, never a crash (RT-F-2 and the
 * ingestion half of Wave 1).
 *
 * The fixtures are generated in TMPDIR: a valid minimal file of each format
 * proves the parser accepts the shape it promises, and the hostile cases prove
 * a buffer-filling number, a truncated header, a bogus version and an out-of-bounds
 * tensor are rejected. Run under ASan first; the long-number case is the stack
 * overflow the audit reproduced.
 */
#include "rt_common.h"
#include "kaze_tensor.h"

#include <math.h>

static char scratch[512];

static void write_or_die(const char *name, rt_buf_t *b, char *path, size_t cap)
{
    if (rt_write_file(scratch, name, b->p, b->n, path, cap) != 0) {
        fprintf(stderr, "ingest: could not write %s\n", name);
        exit(2);
    }
}

/* --- SafeTensors --------------------------------------------------------- */

static void st_file(rt_buf_t *b, const char *json, const void *data, size_t n)
{
    size_t raw = strlen(json);
    /* SafeTensors aligns the header so tensor data starts 8-byte aligned; a
     * fixture that skips the pad would make every f32 load misaligned. */
    size_t header_len = (raw + 7u) & ~(size_t)7u;
    size_t i;

    rt_b_u64(b, (unsigned long long)header_len);
    rt_b_bytes(b, json, raw);
    for (i = raw; i < header_len; i++) {
        rt_b_u8(b, ' ');
    }
    rt_b_bytes(b, data, n);
}

static void safe_valid(void)
{
    static const char json[] =
        "{\"a\":{\"dtype\":\"F32\",\"shape\":[2],\"data_offsets\":[0,8]}}";
    float values[2];
    rt_buf_t b;
    char path[600];
    static unsigned char meta_buffer[4 * 1024 * 1024];
    kaze_arena_t meta;
    kaze_gguf_t *g;
    const kaze_tensor_t *t;

    memset(&b, 0, sizeof b);
    values[0] = 1.5f;
    values[1] = -2.25f;
    st_file(&b, json, values, sizeof values);
    write_or_die("valid.safetensors", &b, path, sizeof path);
    rt_buf_free(&b);

    kaze_arena_init(&meta, meta_buffer, sizeof meta_buffer);
    rt_forget_trap();
    g = kaze_safetensors_open(&meta, path);
    RT_CHECK(g != NULL, "a valid SafeTensors file opens");
    if (g != NULL) {
        t = kaze_gguf_tensor(g, "a");
        RT_CHECK(t != NULL, "the tensor table has the named entry");
        if (t != NULL) {
            RT_CHECK(t->dtype == KAZE_DTYPE_F32, "the dtype is F32");
            RT_CHECK(t->rank == 1 && t->shape[0] == 2, "the shape is [2]");
            rt_near(((const float *)t->data)[0], 1.5f, 0.0f, "first value");
            rt_near(((const float *)t->data)[1], -2.25f, 0.0f, "second value");
        }
        kaze_gguf_close(g);
    }
}

static void safe_long_number(void)
{
    char json[1024];
    size_t k = 0;
    int i;
    rt_buf_t b;
    char path[600];
    static unsigned char meta_buffer[4 * 1024 * 1024];
    kaze_arena_t meta;
    kaze_gguf_t *g;

    k += (size_t)snprintf(json + k, sizeof json - k,
                          "{\"a\":{\"dtype\":\"F32\",\"shape\":[");
    for (i = 0; i < 63; i++) {
        json[k++] = '7';
    }
    /* The exponent is the part the old reader wrote without a bound check; it
     * is unreachable in the new reader because the digit run already fails. */
    k += (size_t)snprintf(json + k, sizeof json - k,
                          "e+12345],\"data_offsets\":[0,4]}}");
    memset(&b, 0, sizeof b);
    st_file(&b, json, "abcd", 4);
    write_or_die("long-number.safetensors", &b, path, sizeof path);
    rt_buf_free(&b);

    kaze_arena_init(&meta, meta_buffer, sizeof meta_buffer);
    rt_forget_trap();
    g = kaze_safetensors_open(&meta, path);
    RT_CHECK(g == NULL, "a number that fills the buffer, then an exponent, is refused");
    RT_CHECK(strcmp(rt_last_code, "E_KAZE_FORMAT") == 0,
             "the hostile number is reported as E_KAZE_FORMAT");
    if (g != NULL) {
        kaze_gguf_close(g);
    }
}

static void safe_truncated(void)
{
    char json[] = "{\"a\":{\"dtype\":\"F32\",\"shape\":[1],\"data_offsets\":[0,4]}}";
    unsigned long long header_len = (unsigned long long)strlen(json);
    unsigned char file[8 + sizeof json];
    rt_buf_t b;
    char path[600];
    static unsigned char meta_buffer[4 * 1024 * 1024];
    kaze_arena_t meta;
    kaze_gguf_t *g;

    /* Declare the real header length but ship only half the JSON. */
    memcpy(file, &header_len, 8);
    memcpy(file + 8, json, sizeof json - 1);
    memset(&b, 0, sizeof b);
    rt_b_bytes(&b, file, 8 + sizeof json - 20);
    write_or_die("truncated.safetensors", &b, path, sizeof path);
    rt_buf_free(&b);

    kaze_arena_init(&meta, meta_buffer, sizeof meta_buffer);
    rt_forget_trap();
    g = kaze_safetensors_open(&meta, path);
    RT_CHECK(g == NULL, "a truncated header is refused");
    RT_CHECK(strcmp(rt_last_code, "E_KAZE_FORMAT") == 0,
             "the truncated header is reported as E_KAZE_FORMAT");
    if (g != NULL) {
        kaze_gguf_close(g);
    }
}

static void safe_header_past_end(void)
{
    unsigned long long header_len = 0xFFFFFFFFFFFFFFFFull;
    rt_buf_t b;
    char path[600];
    static unsigned char meta_buffer[4 * 1024 * 1024];
    kaze_arena_t meta;
    kaze_gguf_t *g;

    memset(&b, 0, sizeof b);
    rt_b_u64(&b, header_len);
    rt_b_bytes(&b, "{}", 2);
    write_or_die("past-end.safetensors", &b, path, sizeof path);
    rt_buf_free(&b);

    kaze_arena_init(&meta, meta_buffer, sizeof meta_buffer);
    rt_forget_trap();
    g = kaze_safetensors_open(&meta, path);
    RT_CHECK(g == NULL, "a header length past the end of the file is refused");
    if (g != NULL) {
        kaze_gguf_close(g);
    }
}

/* --- GGUF ---------------------------------------------------------------- */

static void gguf_minimal(rt_buf_t *b, unsigned version)
{
    rt_gguf_header(b, version, 0, 0);
}

static void gguf_valid(void)
{
    rt_buf_t b;
    char path[600];
    static unsigned char meta_buffer[4 * 1024 * 1024];
    kaze_arena_t meta;
    kaze_gguf_t *g;
    const char *arch = NULL;

    memset(&b, 0, sizeof b);
    rt_gguf_header(&b, 3, 0, 1);
    rt_kv_str(&b, "general.architecture", "llama");
    write_or_die("valid.gguf", &b, path, sizeof path);
    rt_buf_free(&b);

    kaze_arena_init(&meta, meta_buffer, sizeof meta_buffer);
    rt_forget_trap();
    g = kaze_gguf_open(&meta, path);
    RT_CHECK(g != NULL, "a minimal GGUF file opens");
    if (g != NULL) {
        RT_CHECK(kaze_gguf_meta_str(g, "general.architecture", &arch),
                 "the architecture metadata is readable");
        RT_CHECK(arch != NULL && strcmp(arch, "llama") == 0,
                 "the architecture value survives parsing");
        kaze_gguf_close(g);
    }
}

static void gguf_bad_version(void)
{
    rt_buf_t b;
    char path[600];
    static unsigned char meta_buffer[4 * 1024 * 1024];
    kaze_arena_t meta;
    kaze_gguf_t *g;

    memset(&b, 0, sizeof b);
    gguf_minimal(&b, 1);
    write_or_die("bad-version.gguf", &b, path, sizeof path);
    rt_buf_free(&b);

    kaze_arena_init(&meta, meta_buffer, sizeof meta_buffer);
    rt_forget_trap();
    g = kaze_gguf_open(&meta, path);
    RT_CHECK(g == NULL, "GGUF version 1 is refused");
    RT_CHECK(strcmp(rt_last_code, "E_KAZE_FORMAT") == 0,
             "the bad version is reported as E_KAZE_FORMAT");
    if (g != NULL) {
        kaze_gguf_close(g);
    }
}

static void gguf_truncated(void)
{
    rt_buf_t b;
    char path[600];
    static unsigned char meta_buffer[4 * 1024 * 1024];
    kaze_arena_t meta;
    kaze_gguf_t *g;

    memset(&b, 0, sizeof b);
    rt_gguf_header(&b, 3, 0, 0);
    b.n = 12; /* cut inside the tensor count */
    write_or_die("truncated.gguf", &b, path, sizeof path);
    rt_buf_free(&b);

    kaze_arena_init(&meta, meta_buffer, sizeof meta_buffer);
    rt_forget_trap();
    g = kaze_gguf_open(&meta, path);
    RT_CHECK(g == NULL, "a truncated GGUF header is refused");
    if (g != NULL) {
        kaze_gguf_close(g);
    }
}

static void gguf_tensor_out_of_bounds(void)
{
    rt_buf_t b;
    char path[600];
    static unsigned char meta_buffer[4 * 1024 * 1024];
    kaze_arena_t meta;
    kaze_gguf_t *g;

    memset(&b, 0, sizeof b);
    rt_gguf_header(&b, 3, 1, 0);
    rt_b_str(&b, "x");
    rt_b_u32(&b, 1);        /* ndims */
    rt_b_u64(&b, 16);       /* dims[0] */
    rt_b_u32(&b, 0);        /* ggml type F32 */
    rt_b_u64(&b, 0);        /* offset */
    while (b.n % 32 != 0) {
        rt_b_u8(&b, 0);
    }
    /* The table ends at the data offset; 16 f32 values are not present. */
    write_or_die("oob.gguf", &b, path, sizeof path);
    rt_buf_free(&b);

    kaze_arena_init(&meta, meta_buffer, sizeof meta_buffer);
    rt_forget_trap();
    g = kaze_gguf_open(&meta, path);
    RT_CHECK(g == NULL, "a tensor whose data is outside the file is refused");
    RT_CHECK(strcmp(rt_last_code, "E_KAZE_FORMAT") == 0,
             "the out-of-bounds tensor is reported as E_KAZE_FORMAT");
    if (g != NULL) {
        kaze_gguf_close(g);
    }
}

static void gguf_missing_file(void)
{
    static unsigned char meta_buffer[1024 * 1024];
    kaze_arena_t meta;
    kaze_gguf_t *g;
    char path[600];

    (void)snprintf(path, sizeof path, "%s/does-not-exist.gguf", scratch);
    kaze_arena_init(&meta, meta_buffer, sizeof meta_buffer);
    rt_forget_trap();
    g = kaze_gguf_open(&meta, path);
    RT_CHECK(g == NULL, "a missing model file is refused");
    RT_CHECK(strcmp(rt_last_code, "E_KAZE_IO") == 0,
             "the missing file is reported as E_KAZE_IO");
    if (g != NULL) {
        kaze_gguf_close(g);
    }
}

int main(void)
{
    if (rt_scratch_dir(scratch, sizeof scratch) != 0) {
        fprintf(stderr, "ingest: could not create a scratch directory\n");
        return 2;
    }
    rt_install_sink();
    safe_valid();
    safe_long_number();
    safe_truncated();
    safe_header_past_end();
    gguf_valid();
    gguf_bad_version();
    gguf_truncated();
    gguf_tensor_out_of_bounds();
    gguf_missing_file();
    return rt_report("test_ingest_hostile");
}
