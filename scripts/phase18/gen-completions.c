/* gen-completions.c -- grammar-constrained Kaze completions from a local GGUF.
 *
 * Phase 18 acceptance support: this harness loads one GGUF already on disk,
 * constrains sampling with dist/grammars/kaze.gbnf through llama.cpp's grammar
 * sampler, and writes `count` samples into an output directory as
 * sample_NNNN.kaze.  scripts/phase18-gates.sh then validates every sample with
 * `./bin/kaze check`.  No weights are downloaded; the caller points at a GGUF.
 *
 * This file is a test harness, not part of the compiler or runtime: it is the
 * same "local llama.cpp as the constrained-decoding backend" dependency that
 * scripts/machine_constrained_gen.py already has, but it keeps the model
 * loaded across samples so 1,000 completions are minutes, not hours.
 *
 * Build (inside the gate):
 *   cc -O2 -I "$LLAMA_DIR/include" -I "$LLAMA_DIR/ggml/include" \
 *      scripts/phase18/gen-completions.c -o "$TMP/gen-completions" \
 *      -L "$LLAMA_DIR/build/bin" -lllama -lggml -lggml-base \
 *      -Wl,-rpath,"$LLAMA_DIR/build/bin"
 *
 *   gen-completions <gguf> <gbnf> <outdir> <count> <max_tokens> <seed0>
 */
#include "llama.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Incomplete Kaze programs.  Each prompt ends mid-construct so the completion
 * has to produce real statements or expressions, not just a comment block.
 * They are generic language shapes (loops, records, helpers, capabilities),
 * not one domain's code. */
static const char *PROMPTS[] = {
    "action main() -> num:\n    let total = 0\n    for i in [1, 2, 3]:\n        total +=",
    "record Point:\n    x: num\n    y: num\n\naction main() -> num:\n    let p = Point(x: 1, y: 2)\n    return",
    "action clamp(v: num, lo: num, hi: num) -> num:\n    if v < lo:\n        return lo\n    if v >",
    "action sum(xs: list) -> num:\n    let s = 0\n    for x in xs:\n        s += x\n    return",
    "filter is_even(n: num) -> bool:\n    return",
    "action count_words(t: text) -> num:\n    let n = 0\n    for w in t.split(\" \"):\n        if len(w) > 0:\n            n += 1\n    return",
    "action main() -> text:\n    let xs = [3, 1, 2]\n    xs.push(4)\n    return",
    "action pick(flag: bool) -> num:\n    if flag:\n        return 1\n    otherwise:",
};
#define NPROMPTS ((int)(sizeof PROMPTS / sizeof PROMPTS[0]))

static char *read_file(const char *path, long *out_len)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    long n;
    if (f == NULL) return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    buf = (char *)malloc((size_t)n + 1u);
    if (buf == NULL) { fclose(f); return NULL; }
    if (n > 0 && fread(buf, 1u, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    buf[n] = 0;
    if (out_len != NULL) *out_len = n;
    return buf;
}

int main(int argc, char **argv)
{
    const char *gguf, *gbnf, *outdir;
    int count, max_tokens;
    unsigned seed0;
    char *grammar;
    long grammar_len = 0;
    struct llama_model *model;
    struct llama_context *ctx;
    const struct llama_vocab *vocab;
    struct llama_model_params mp;
    struct llama_context_params cp;
    int i;

    if (argc < 7) {
        fprintf(stderr, "usage: %s <gguf> <gbnf> <outdir> <count> <max_tokens> <seed0>\n", argv[0]);
        return 2;
    }
    gguf = argv[1];
    gbnf = argv[2];
    outdir = argv[3];
    count = atoi(argv[4]);
    max_tokens = atoi(argv[5]);
    seed0 = (unsigned)strtoul(argv[6], NULL, 10);
    if (count <= 0 || max_tokens <= 0) return 2;

    grammar = read_file(gbnf, &grammar_len);
    if (grammar == NULL) {
        fprintf(stderr, "gen-completions: cannot read grammar %s\n", gbnf);
        return 2;
    }
    (void)grammar_len;

    llama_log_set(NULL, NULL);
    mp = llama_model_default_params();
    {
        /* Offload by default: the gate is about grammar validity, not about
         * pinning the host to one device. KAZE_GEN_GPU_LAYERS=0 forces CPU. */
        const char *gl = getenv("KAZE_GEN_GPU_LAYERS");
        mp.n_gpu_layers = gl != NULL && gl[0] != 0 ? atoi(gl) : 999;
    }
    model = llama_model_load_from_file(gguf, mp);
    if (model == NULL) {
        fprintf(stderr, "gen-completions: cannot load %s\n", gguf);
        free(grammar);
        return 2;
    }
    cp = llama_context_default_params();
    cp.n_ctx = 1024;
    cp.n_batch = 1024;
    {
        const char *th = getenv("KAZE_GEN_THREADS");
        cp.n_threads = th != NULL && th[0] != 0 ? atoi(th) : 8;
    }
    ctx = llama_init_from_model(model, cp);
    if (ctx == NULL) {
        fprintf(stderr, "gen-completions: cannot create the context\n");
        llama_model_free(model);
        free(grammar);
        return 2;
    }
    vocab = llama_model_get_vocab(model);

    for (i = 0; i < count; i++) {
        const char *prompt = PROMPTS[i % NPROMPTS];
        struct llama_sampler *chain;
        struct llama_sampler *gs;
        struct llama_batch batch;
        int ntok;
        int32_t *toks;
        int j;
        FILE *out;
        char path[4096];

        snprintf(path, sizeof path, "%s/sample_%04d.kaze", outdir, i);
        out = fopen(path, "wb");
        if (out == NULL) {
            fprintf(stderr, "gen-completions: cannot write %s\n", path);
            break;
        }

        /* Fresh KV state and a fresh grammar stack per sample. */
        llama_memory_clear(llama_get_memory(ctx), true);

        ntok = -llama_tokenize(vocab, prompt, (int)strlen(prompt), NULL, 0, true, true);
        if (ntok <= 0) { fclose(out); break; }
        toks = (int32_t *)malloc(((size_t)ntok + 1u) * sizeof(int32_t));
        if (toks == NULL) { fclose(out); break; }
        if (llama_tokenize(vocab, prompt, (int)strlen(prompt), toks, ntok, true, true) < 0) {
            free(toks);
            fclose(out);
            break;
        }
        batch = llama_batch_get_one(toks, ntok);
        if (llama_decode(ctx, batch) != 0) { free(toks); fclose(out); break; }
        free(toks);

        chain = llama_sampler_chain_init(llama_sampler_chain_default_params());
        gs = llama_sampler_init_grammar(vocab, grammar, "root");
        if (gs == NULL) {
            fprintf(stderr, "gen-completions: the grammar did not parse\n");
            llama_sampler_free(chain);
            fclose(out);
            break;
        }
        llama_sampler_chain_add(chain, gs);
        llama_sampler_chain_add(chain, llama_sampler_init_temp(0.8f));
        llama_sampler_chain_add(chain, llama_sampler_init_top_k(40));
        llama_sampler_chain_add(chain, llama_sampler_init_dist(seed0 + (unsigned)i));

        for (j = 0; j < max_tokens; j++) {
            llama_token id = llama_sampler_sample(chain, ctx, -1);
            char buf[256];
            int n;
            if (llama_vocab_is_eog(vocab, id)) break;
            n = llama_token_to_piece(vocab, id, buf, sizeof buf, 0, true);
            if (n > 0) fwrite(buf, 1u, (size_t)n, out);
            {
                llama_token one = id;
                struct llama_batch b2 = llama_batch_get_one(&one, 1);
                if (llama_decode(ctx, b2) != 0) break;
            }
        }
        llama_sampler_free(chain);
        fclose(out);
        if ((i + 1) % 100 == 0) fprintf(stderr, "gen-completions: %d/%d\n", i + 1, count);
    }

    llama_free(ctx);
    llama_model_free(model);
    free(grammar);
    return 0;
}
