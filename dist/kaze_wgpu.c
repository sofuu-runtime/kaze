/* kaze_wgpu.c -- WebGPU (WGSL) backend for the Kaze tensor runtime.
 *
 * The WGSL shaders live in dist/shaders as .wgsl files. This file mirrors the
 * Metal/Vulkan hook table over wgpu-native's webgpu.h C API. Compile with
 * -DKAZE_HAVE_WGPU and link `-lwgpu_native` (macOS: include and lib directories
 * under `brew --prefix wgpu-native`; the loader finds WGPU_NATIVE_PATH or the
 * dylib beside the executable). Without KAZE_HAVE_WGPU the translation unit is
 * a stub that registers the backend name and reports itself unavailable, so a
 * host without a WebGPU runtime still links kaze_gpu.c and stays on the CPU.
 *
 * Each dispatch uploads inputs into host-visible storage buffers, submits one
 * compute pass and maps the result back. GGUF weight buffers are cached by
 * (pointer, size) because the mmap is immutable for the model lifetime, so the
 * weight traffic is paid once per tensor rather than once per token.
 */
#include "kaze_gpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef KAZE_HAVE_WGPU

#include <webgpu.h>
#include <wgpu.h>

#define KW_MAX_CACHE 2048
#define KW_WG 64

/* Shader source strings are embedded by scripts/gen-wgsl-header.py into
 * dist/kaze_wgsl.h so a installed `kaze` binary needs only libwgpu_native. */
#include "kaze_wgsl.h"

enum {
    KW_MATMUL = 0,
    KW_MATMUL_QUANT,
    KW_RMS_NORM,
    KW_SILU,
    KW_SILU_MUL,
    KW_ROPE,
    KW_PIPELINES
};

typedef struct kw_pipe_t {
    WGPUShaderModule module;
    WGPUComputePipeline pipe;
    WGPUBindGroupLayout layout;
    int nbind;
} kw_pipe_t;

typedef struct kw_cache_entry_t {
    const void *key;
    size_t size;
    WGPUBuffer buf;
} kw_cache_entry_t;

typedef struct kw_buf_t {
    WGPUBuffer buf;
    size_t size;
    int cached;
} kw_buf_t;

typedef struct kw_ctx_t {
    int state; /* 0 unused, 1 ready, -1 failed */
    WGPUInstance inst;
    WGPUAdapter adapter;
    WGPUDevice dev;
    WGPUQueue queue;
    kw_pipe_t pipes[KW_PIPELINES];
    kw_cache_entry_t cache[KW_MAX_CACHE];
    int ncache;
    int last_error;
} kw_ctx_t;

static kw_ctx_t g_kw;

static void kw_note(const char *what)
{
    const char *trace = getenv("KAZE_GPU_TRACE");
    if (trace != NULL && trace[0] != '\0') {
        fprintf(stderr, "kaze-wgpu: %s failed\n", what);
    }
}

static void kw_adapter_cb(WGPURequestAdapterStatus status, WGPUAdapter adapter,
                          WGPUStringView message, void *u1, void *u2)
{
    (void)message;
    (void)u2;
    if (status == WGPURequestAdapterStatus_Success) {
        *(WGPUAdapter *)u1 = adapter;
    }
}

static void kw_device_cb(WGPURequestDeviceStatus status, WGPUDevice device,
                         WGPUStringView message, void *u1, void *u2)
{
    (void)message;
    (void)u2;
    if (status == WGPURequestDeviceStatus_Success) {
        *(WGPUDevice *)u1 = device;
    }
}

static void kw_error_cb(WGPUDevice const *device, WGPUErrorType type,
                        WGPUStringView message, void *u1, void *u2)
{
    (void)device;
    (void)u2;
    if (u1 != NULL) {
        *(int *)u1 = (int)type;
    }
    if (type != WGPUErrorType_NoError) {
        const char *trace = getenv("KAZE_GPU_TRACE");
        if (trace != NULL && trace[0] != '\0') {
            fprintf(stderr, "kaze-wgpu: device error %d: %.*s\n", (int)type,
                    (int)message.length, message.data != NULL ? message.data : "");
        }
    }
}

static int kw_build_pipeline(kw_pipe_t *out, const char *wgsl, int nbind)
{
    WGPUShaderModuleDescriptor smd = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    WGPUShaderSourceWGSL src;
    WGPUComputePipelineDescriptor cpd = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;

    memset(out, 0, sizeof *out);
    memset(&src, 0, sizeof src);
    src.chain.sType = (WGPUSType)WGPUSType_ShaderSourceWGSL;
    src.chain.next = NULL;
    src.code.data = wgsl;
    src.code.length = WGPU_STRLEN;
    smd.label.data = "kaze";
    smd.label.length = WGPU_STRLEN;
    smd.nextInChain = &src.chain;
    out->module = wgpuDeviceCreateShaderModule(g_kw.dev, &smd);
    if (out->module == NULL) {
        kw_note("createShaderModule");
        return -1;
    }
    cpd.label.data = "kaze";
    cpd.label.length = WGPU_STRLEN;
    cpd.compute.module = out->module;
    cpd.compute.entryPoint.data = "main";
    cpd.compute.entryPoint.length = WGPU_STRLEN;
    out->pipe = wgpuDeviceCreateComputePipeline(g_kw.dev, &cpd);
    if (out->pipe == NULL) {
        kw_note("createComputePipeline");
        return -1;
    }
    out->layout = wgpuComputePipelineGetBindGroupLayout(out->pipe, 0);
    if (out->layout == NULL) {
        kw_note("getBindGroupLayout");
        return -1;
    }
    out->nbind = nbind;
    return 0;
}

static int kw_init(void)
{
    WGPURequestAdapterCallbackInfo aci;
    WGPURequestDeviceCallbackInfo dci;
    WGPUDeviceDescriptor dd;
    int tries;

    if (g_kw.state != 0) {
        return g_kw.state == 1 ? 0 : -1;
    }
    g_kw.state = -1;
    g_kw.inst = wgpuCreateInstance(NULL);
    if (g_kw.inst == NULL) {
        kw_note("createInstance");
        return -1;
    }
    memset(&aci, 0, sizeof aci);
    aci.mode = WGPUCallbackMode_AllowProcessEvents;
    aci.callback = kw_adapter_cb;
    aci.userdata1 = &g_kw.adapter;
    wgpuInstanceRequestAdapter(g_kw.inst, NULL, aci);
    for (tries = 0; tries < 10000 && g_kw.adapter == NULL; tries++) {
        wgpuInstanceProcessEvents(g_kw.inst);
    }
    if (g_kw.adapter == NULL) {
        kw_note("requestAdapter");
        wgpuInstanceRelease(g_kw.inst);
        g_kw.inst = NULL;
        return -1;
    }
    memset(&dd, 0, sizeof dd);
    dd.label.data = "kaze";
    dd.label.length = WGPU_STRLEN;
    dd.defaultQueue.label.data = "kaze";
    dd.defaultQueue.label.length = WGPU_STRLEN;
    dd.uncapturedErrorCallbackInfo.callback = kw_error_cb;
    dd.uncapturedErrorCallbackInfo.userdata1 = &g_kw.last_error;
    memset(&dci, 0, sizeof dci);
    dci.mode = WGPUCallbackMode_AllowProcessEvents;
    dci.callback = kw_device_cb;
    dci.userdata1 = &g_kw.dev;
    wgpuAdapterRequestDevice(g_kw.adapter, &dd, dci);
    for (tries = 0; tries < 10000 && g_kw.dev == NULL; tries++) {
        wgpuInstanceProcessEvents(g_kw.inst);
    }
    if (g_kw.dev == NULL) {
        kw_note("requestDevice");
        wgpuAdapterRelease(g_kw.adapter);
        wgpuInstanceRelease(g_kw.inst);
        g_kw.adapter = NULL;
        g_kw.inst = NULL;
        return -1;
    }
    g_kw.queue = wgpuDeviceGetQueue(g_kw.dev);
    if (g_kw.queue == NULL) {
        kw_note("getQueue");
        return -1;
    }
    if (kw_build_pipeline(&g_kw.pipes[KW_MATMUL], kaze_wgsl_matmul, 4) != 0 ||
        kw_build_pipeline(&g_kw.pipes[KW_MATMUL_QUANT], kaze_wgsl_matmul_quant, 4) != 0 ||
        kw_build_pipeline(&g_kw.pipes[KW_RMS_NORM], kaze_wgsl_rms_norm, 4) != 0 ||
        kw_build_pipeline(&g_kw.pipes[KW_SILU], kaze_wgsl_silu, 3) != 0 ||
        kw_build_pipeline(&g_kw.pipes[KW_SILU_MUL], kaze_wgsl_silu_mul, 4) != 0 ||
        kw_build_pipeline(&g_kw.pipes[KW_ROPE], kaze_wgsl_rope, 2) != 0) {
        return -1;
    }
    g_kw.state = 1;
    return 0;
}

static size_t kw_align4(size_t n)
{
    return (n + 3u) & ~(size_t)3u;
}

static WGPUBuffer kw_new_buffer(size_t size, WGPUBufferUsage usage)
{
    WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
    bd.label.data = "kaze";
    bd.label.length = WGPU_STRLEN;
    bd.size = kw_align4(size);
    bd.usage = usage;
    bd.mappedAtCreation = 0;
    return wgpuDeviceCreateBuffer(g_kw.dev, &bd);
}

static int kw_upload(const void *data, size_t size, kw_buf_t *out, int cache)
{
    WGPUBuffer buf;
    int i;

    memset(out, 0, sizeof *out);
    if (cache && data != NULL) {
        for (i = 0; i < g_kw.ncache; i++) {
            if (g_kw.cache[i].key == data && g_kw.cache[i].size == size) {
                out->buf = g_kw.cache[i].buf;
                out->size = size;
                out->cached = 1;
                return 0;
            }
        }
    }
    buf = kw_new_buffer(size, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst |
                              WGPUBufferUsage_CopySrc);
    if (buf == NULL) {
        kw_note("createBuffer");
        return -1;
    }
    if (data != NULL) {
        wgpuQueueWriteBuffer(g_kw.queue, buf, 0, data, size);
    } else {
        /* Zero the output buffer so trailing padding words are deterministic. */
        void *zero = calloc(1u, kw_align4(size));
        if (zero == NULL) {
            wgpuBufferRelease(buf);
            return -1;
        }
        wgpuQueueWriteBuffer(g_kw.queue, buf, 0, zero, kw_align4(size));
        free(zero);
    }
    if (cache && data != NULL) {
        if (g_kw.ncache >= KW_MAX_CACHE) {
            wgpuBufferRelease(g_kw.cache[0].buf);
            memmove(&g_kw.cache[0], &g_kw.cache[1],
                    (size_t)(KW_MAX_CACHE - 1) * sizeof g_kw.cache[0]);
            g_kw.ncache = KW_MAX_CACHE - 1;
        }
        g_kw.cache[g_kw.ncache].key = data;
        g_kw.cache[g_kw.ncache].size = size;
        g_kw.cache[g_kw.ncache].buf = buf;
        g_kw.ncache++;
        out->buf = buf;
        out->size = size;
        out->cached = 1;
        return 0;
    }
    out->buf = buf;
    out->size = size;
    out->cached = 0;
    return 0;
}

static int kw_upload_uniform(const void *data, size_t size, kw_buf_t *out)
{
    WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
    void *padded;

    memset(out, 0, sizeof *out);
    padded = calloc(1u, kw_align4(size));
    if (padded == NULL) {
        return -1;
    }
    if (data != NULL && size > 0) {
        memcpy(padded, data, size);
    }
    bd.label.data = "kaze";
    bd.label.length = WGPU_STRLEN;
    bd.size = kw_align4(size) > 0 ? kw_align4(size) : 16u;
    bd.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst |
               WGPUBufferUsage_CopySrc | WGPUBufferUsage_Uniform;
    bd.mappedAtCreation = 0;
    out->buf = wgpuDeviceCreateBuffer(g_kw.dev, &bd);
    if (out->buf == NULL) {
        free(padded);
        kw_note("createUniformBuffer");
        return -1;
    }
    wgpuQueueWriteBuffer(g_kw.queue, out->buf, 0, padded, bd.size);
    free(padded);
    out->size = bd.size;
    return 0;
}

static void kw_release(kw_buf_t *b)
{
    if (!b->cached && b->buf != NULL) {
        wgpuBufferRelease(b->buf);
    }
    b->buf = NULL;
}

typedef struct kw_map_wait_t {
    int done;
    int failed;
} kw_map_wait_t;

static void kw_map_cb(WGPUMapAsyncStatus status, WGPUStringView message,
                      void *u1, void *u2)
{
    kw_map_wait_t *w = (kw_map_wait_t *)u1;
    (void)message;
    (void)u2;
    if (status == WGPUMapAsyncStatus_Success) {
        w->done = 1;
    } else {
        w->failed = 1;
    }
}

static int kw_read(WGPUBuffer src, void *dst, size_t size)
{
    kw_map_wait_t wait;
    WGPUBufferMapCallbackInfo ci;
    WGPUBuffer staging;
    WGPUBufferDescriptor sd = WGPU_BUFFER_DESCRIPTOR_INIT;
    WGPUCommandEncoder enc;
    WGPUCommandEncoderDescriptor ed = WGPU_COMMAND_ENCODER_DESCRIPTOR_INIT;
    WGPUCommandBuffer cb;
    WGPUCommandBufferDescriptor cbd = WGPU_COMMAND_BUFFER_DESCRIPTOR_INIT;
    const void *map;
    int tries;

    /* A mapped buffer may only carry COPY_DST (plus MAP_READ), so read back
     * through a staging buffer instead of mapping a STORAGE buffer. */
    sd.label.data = "kaze-readback";
    sd.label.length = WGPU_STRLEN;
    sd.size = kw_align4(size);
    sd.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    sd.mappedAtCreation = 0;
    staging = wgpuDeviceCreateBuffer(g_kw.dev, &sd);
    if (staging == NULL) {
        kw_note("createStaging");
        return -1;
    }
    ed.label.data = "kaze";
    ed.label.length = WGPU_STRLEN;
    enc = wgpuDeviceCreateCommandEncoder(g_kw.dev, &ed);
    wgpuCommandEncoderCopyBufferToBuffer(enc, src, 0, staging, 0, size);
    cbd.label.data = "kaze";
    cbd.label.length = WGPU_STRLEN;
    cb = wgpuCommandEncoderFinish(enc, &cbd);
    wgpuQueueSubmit(g_kw.queue, 1, &cb);
    wgpuCommandBufferRelease(cb);
    wgpuCommandEncoderRelease(enc);

    memset(&wait, 0, sizeof wait);
    memset(&ci, 0, sizeof ci);
    ci.mode = WGPUCallbackMode_AllowProcessEvents;
    ci.callback = kw_map_cb;
    ci.userdata1 = &wait;
    wgpuBufferMapAsync(staging, WGPUMapMode_Read, 0, size, ci);
    for (tries = 0; tries < 100000 && !wait.done && !wait.failed; tries++) {
        wgpuDevicePoll(g_kw.dev, 1, NULL);
    }
    if (!wait.done) {
        kw_note("mapAsync");
        wgpuBufferRelease(staging);
        return -1;
    }
    map = wgpuBufferGetMappedRange(staging, 0, size);
    if (map == NULL) {
        kw_note("getMappedRange");
        wgpuBufferUnmap(staging);
        wgpuBufferRelease(staging);
        return -1;
    }
    memcpy(dst, map, size);
    wgpuBufferUnmap(staging);
    wgpuBufferRelease(staging);
    return 0;
}

static int kw_dispatch(int which, uint32_t groups, const float *p0, const float *p1,
                       kw_buf_t *bufs, int nbuf, kw_buf_t *uniform)
{
    kw_pipe_t *p = &g_kw.pipes[which];
    float params[8];
    WGPUCommandEncoder enc;
    WGPUCommandEncoderDescriptor ed = WGPU_COMMAND_ENCODER_DESCRIPTOR_INIT;
    WGPUComputePassDescriptor pd = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
    WGPUComputePassEncoder pass;
    WGPUCommandBuffer cb;
    WGPUCommandBufferDescriptor cbd = WGPU_COMMAND_BUFFER_DESCRIPTOR_INIT;
    WGPUBindGroupEntry entries[4];
    WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    WGPUBindGroup bg;
    int i;

    memset(params, 0, sizeof params);
    if (p0 != NULL) memcpy(&params[0], p0, 4u * sizeof(float));
    if (p1 != NULL) memcpy(&params[4], p1, 4u * sizeof(float));
    if (kw_upload_uniform(params, sizeof params, uniform) != 0) {
        return -1;
    }
    memset(entries, 0, sizeof entries);
    for (i = 0; i < nbuf && i < 3; i++) {
        entries[i].binding = (uint32_t)i;
        entries[i].buffer = bufs[i].buf;
        entries[i].offset = 0;
        entries[i].size = kw_align4(bufs[i].size);
    }
    entries[nbuf].binding = (uint32_t)nbuf;
    entries[nbuf].buffer = uniform->buf;
    entries[nbuf].offset = 0;
    entries[nbuf].size = sizeof params;
    bgd.layout = p->layout;
    bgd.entryCount = (size_t)(nbuf + 1);
    bgd.entries = entries;
    bg = wgpuDeviceCreateBindGroup(g_kw.dev, &bgd);
    if (bg == NULL) {
        kw_note("createBindGroup");
        kw_release(uniform);
        return -1;
    }
    ed.label.data = "kaze";
    ed.label.length = WGPU_STRLEN;
    enc = wgpuDeviceCreateCommandEncoder(g_kw.dev, &ed);
    pd.label.data = "kaze";
    pd.label.length = WGPU_STRLEN;
    pass = wgpuCommandEncoderBeginComputePass(enc, &pd);
    wgpuComputePassEncoderSetPipeline(pass, p->pipe);
    wgpuComputePassEncoderSetBindGroup(pass, 0, bg, 0, NULL);
    wgpuComputePassEncoderDispatchWorkgroups(pass, groups, 1, 1);
    wgpuComputePassEncoderEnd(pass);
    wgpuComputePassEncoderRelease(pass);
    cbd.label.data = "kaze";
    cbd.label.length = WGPU_STRLEN;
    cb = wgpuCommandEncoderFinish(enc, &cbd);
    wgpuQueueSubmit(g_kw.queue, 1, &cb);
    wgpuCommandBufferRelease(cb);
    wgpuCommandEncoderRelease(enc);
    /* Ensure the submission completed before the output buffer is mapped. */
    for (i = 0; i < 100; i++) {
        if (wgpuDevicePoll(g_kw.dev, 1, NULL)) break;
    }
    wgpuBindGroupRelease(bg);
    kw_release(uniform);
    return 0;
}

static int kw_matmul_run(const float *a, const float *b, float *c,
                         int64_t m, int64_t n, int64_t k, int ta, int tb)
{
    kw_buf_t ba, bb, bc, u;
    float p0[4], p1[4];
    uint32_t groups;
    int rc = -1;

    if (k <= 0 || m <= 0 || n <= 0) return -1;
    if (kw_upload(a, (size_t)((ta ? k : m) * (ta ? m : k)) * sizeof(float), &ba, 0) != 0)
        return -1;
    if (kw_upload(b, (size_t)((tb ? n : k) * (tb ? k : n)) * sizeof(float), &bb, 0) != 0) {
        kw_release(&ba);
        return -1;
    }
    if (kw_upload(NULL, (size_t)(m * n) * sizeof(float), &bc, 0) != 0) {
        kw_release(&ba);
        kw_release(&bb);
        return -1;
    }
    p0[0] = (float)m; p0[1] = (float)n; p0[2] = (float)k; p0[3] = (float)ta;
    p1[0] = (float)tb; p1[1] = 0.0f; p1[2] = 0.0f; p1[3] = 0.0f;
    groups = (uint32_t)((m * n + KW_WG - 1) / KW_WG);
    {
        kw_buf_t bufs[3];
        bufs[0] = ba; bufs[1] = bb; bufs[2] = bc;
        if (kw_dispatch(KW_MATMUL, groups, p0, p1, bufs, 3, &u) == 0) {
            rc = kw_read(bc.buf, c, (size_t)(m * n) * sizeof(float));
        }
    }
    kw_release(&ba);
    kw_release(&bb);
    kw_release(&bc);
    return rc;
}

static int kw_matmul_quant_run(const float *x, int64_t m, int64_t k,
                               const uint8_t *wdata, int w_dtype, int64_t n,
                               size_t w_row_bytes, float *out)
{
    kw_buf_t bx, bw, bo, u;
    float p0[4], p1[4];
    uint32_t groups;
    int rc = -1;
    size_t wbytes;
    uint8_t *padded;

    if (w_dtype != 5 /* KAZE_DTYPE_Q8_0 */) return -1;
    if (m <= 0 || n <= 0 || k <= 0 || (k % 32) != 0) return -1;
    if (w_row_bytes != (size_t)(k / 32) * 34u) return -1;
    wbytes = (size_t)n * w_row_bytes;
    if (kw_upload(x, (size_t)(m * k) * sizeof(float), &bx, 0) != 0) return -1;
    /* array<u32> needs a 4-byte-aligned storage size. */
    padded = (uint8_t *)calloc(1u, kw_align4(wbytes));
    if (padded == NULL) {
        kw_release(&bx);
        return -1;
    }
    memcpy(padded, wdata, wbytes);
    {
        int up = kw_upload(padded, kw_align4(wbytes), &bw, 0);
        free(padded);
        if (up != 0) {
            kw_release(&bx);
            return -1;
        }
    }
    if (kw_upload(NULL, (size_t)(m * n) * sizeof(float), &bo, 0) != 0) {
        kw_release(&bx);
        kw_release(&bw);
        return -1;
    }
    p0[0] = (float)m; p0[1] = (float)n; p0[2] = (float)k; p0[3] = 0.0f;
    p1[0] = 0.0f; p1[1] = 0.0f; p1[2] = 0.0f; p1[3] = 0.0f;
    groups = (uint32_t)((m * n + KW_WG - 1) / KW_WG);
    {
        kw_buf_t bufs[3];
        bufs[0] = bx; bufs[1] = bw; bufs[2] = bo;
        if (kw_dispatch(KW_MATMUL_QUANT, groups, p0, p1, bufs, 3, &u) == 0) {
            rc = kw_read(bo.buf, out, (size_t)(m * n) * sizeof(float));
        }
    }
    kw_release(&bx);
    kw_release(&bw);
    kw_release(&bo);
    return rc;
}

static int kw_rms_norm_run(const float *x, const float *w, float *y,
                           int64_t rows, int64_t width, float eps)
{
    kw_buf_t bx, bw, by, u;
    float p0[4], p1[4];
    uint32_t groups;
    int rc = -1;

    if (rows <= 0 || width <= 0 || x == NULL || w == NULL || y == NULL) return -1;
    if (kw_upload(x, (size_t)(rows * width) * sizeof(float), &bx, 0) != 0) return -1;
    if (kw_upload(w, (size_t)width * sizeof(float), &bw, 0) != 0) {
        kw_release(&bx);
        return -1;
    }
    if (kw_upload(NULL, (size_t)(rows * width) * sizeof(float), &by, 0) != 0) {
        kw_release(&bx);
        kw_release(&bw);
        return -1;
    }
    p0[0] = (float)rows; p0[1] = (float)width; p0[2] = eps; p0[3] = 0.0f;
    p1[0] = 0.0f; p1[1] = 0.0f; p1[2] = 0.0f; p1[3] = 0.0f;
    groups = (uint32_t)((rows + KW_WG - 1) / KW_WG);
    {
        kw_buf_t bufs[3];
        bufs[0] = bx; bufs[1] = bw; bufs[2] = by;
        if (kw_dispatch(KW_RMS_NORM, groups, p0, p1, bufs, 3, &u) == 0) {
            rc = kw_read(by.buf, y, (size_t)(rows * width) * sizeof(float));
        }
    }
    kw_release(&bx);
    kw_release(&bw);
    kw_release(&by);
    return rc;
}

static int kw_silu_run(const float *x, float *y, int64_t n)
{
    kw_buf_t bx, by, u;
    float p0[4], p1[4];
    uint32_t groups;
    int rc = -1;

    if (n <= 0 || x == NULL || y == NULL) return -1;
    if (kw_upload(x, (size_t)n * sizeof(float), &bx, 0) != 0) return -1;
    if (kw_upload(NULL, (size_t)n * sizeof(float), &by, 0) != 0) {
        kw_release(&bx);
        return -1;
    }
    p0[0] = (float)n; p0[1] = 0.0f; p0[2] = 0.0f; p0[3] = 0.0f;
    p1[0] = 0.0f; p1[1] = 0.0f; p1[2] = 0.0f; p1[3] = 0.0f;
    groups = (uint32_t)((n + KW_WG - 1) / KW_WG);
    {
        kw_buf_t bufs[2];
        bufs[0] = bx; bufs[1] = by;
        if (kw_dispatch(KW_SILU, groups, p0, p1, bufs, 2, &u) == 0) {
            rc = kw_read(by.buf, y, (size_t)n * sizeof(float));
        }
    }
    kw_release(&bx);
    kw_release(&by);
    return rc;
}

static int kw_silu_mul_run(const float *gate, const float *up, float *out, int64_t n)
{
    kw_buf_t bg, bu, bo, u;
    float p0[4], p1[4];
    uint32_t groups;
    int rc = -1;

    if (n <= 0 || gate == NULL || up == NULL || out == NULL) return -1;
    if (kw_upload(gate, (size_t)n * sizeof(float), &bg, 0) != 0) return -1;
    if (kw_upload(up, (size_t)n * sizeof(float), &bu, 0) != 0) {
        kw_release(&bg);
        return -1;
    }
    if (kw_upload(NULL, (size_t)n * sizeof(float), &bo, 0) != 0) {
        kw_release(&bg);
        kw_release(&bu);
        return -1;
    }
    p0[0] = (float)n; p0[1] = 0.0f; p0[2] = 0.0f; p0[3] = 0.0f;
    p1[0] = 0.0f; p1[1] = 0.0f; p1[2] = 0.0f; p1[3] = 0.0f;
    groups = (uint32_t)((n + KW_WG - 1) / KW_WG);
    {
        kw_buf_t bufs[3];
        bufs[0] = bg; bufs[1] = bu; bufs[2] = bo;
        if (kw_dispatch(KW_SILU_MUL, groups, p0, p1, bufs, 3, &u) == 0) {
            rc = kw_read(bo.buf, out, (size_t)n * sizeof(float));
        }
    }
    kw_release(&bg);
    kw_release(&bu);
    kw_release(&bo);
    return rc;
}

static int kw_rope_run(float *v, int64_t heads, int64_t head_dim, int64_t rope_dims,
                       int64_t pos, float theta)
{
    kw_buf_t bv, u;
    float p0[4], p1[4];
    uint32_t groups;
    int rc = -1;
    size_t bytes;

    if (heads <= 0 || head_dim <= 0 || rope_dims <= 0 || rope_dims > head_dim) return -1;
    bytes = (size_t)(heads * head_dim) * sizeof(float);
    if (kw_upload(v, bytes, &bv, 0) != 0) return -1;
    p0[0] = theta; p0[1] = (float)heads; p0[2] = (float)head_dim; p0[3] = (float)rope_dims;
    p1[0] = (float)pos; p1[1] = 0.0f; p1[2] = 0.0f; p1[3] = 0.0f;
    groups = (uint32_t)((heads + KW_WG - 1) / KW_WG);
    if (kw_dispatch(KW_ROPE, groups, p0, p1, &bv, 1, &u) == 0) {
        rc = kw_read(bv.buf, v, bytes);
    }
    kw_release(&bv);
    return rc;
}

static int kaze_wgpu_matmul(const float *a, const float *b, float *c,
                            int64_t batch, int64_t m, int64_t n, int64_t k,
                            int ta, int tb)
{
    int64_t i;
    if (g_kw.state != 1) return -1;
    for (i = 0; i < batch; i++) {
        const float *ap = a + i * m * k;
        const float *bp = b + i * k * n;
        float *cp = c + i * m * n;
        if (kw_matmul_run(ap, bp, cp, m, n, k, ta, tb) != 0) return -1;
    }
    return 0;
}

static int kaze_wgpu_matmul_quant(const float *x, int64_t m, int64_t k,
                                  const uint8_t *wdata, int w_dtype, int64_t n,
                                  size_t w_row_bytes, float *out)
{
    if (g_kw.state != 1) return -1;
    return kw_matmul_quant_run(x, m, k, wdata, w_dtype, n, w_row_bytes, out);
}

static int kaze_wgpu_rms_norm(const float *x, const float *w, float *y,
                              int64_t rows, int64_t width, float eps)
{
    if (g_kw.state != 1) return -1;
    return kw_rms_norm_run(x, w, y, rows, width, eps);
}

static int kaze_wgpu_silu(const float *x, float *y, int64_t n)
{
    if (g_kw.state != 1) return -1;
    return kw_silu_run(x, y, n);
}

static int kaze_wgpu_silu_mul(const float *gate, const float *up, float *out, int64_t n)
{
    if (g_kw.state != 1) return -1;
    return kw_silu_mul_run(gate, up, out, n);
}

static int kaze_wgpu_rope(float *v, int64_t heads, int64_t head_dim,
                          int64_t rope_dims, int64_t pos, float theta)
{
    if (g_kw.state != 1) return -1;
    return kw_rope_run(v, heads, head_dim, rope_dims, pos, theta);
}

static bool kaze_wgpu_available(void)
{
    return kw_init() == 0;
}

static void kaze_wgpu_flush_cache(void)
{
    int i;
    for (i = 0; i < g_kw.ncache; i++) {
        if (g_kw.cache[i].buf != NULL) {
            wgpuBufferRelease(g_kw.cache[i].buf);
            g_kw.cache[i].buf = NULL;
        }
        g_kw.cache[i].key = NULL;
        g_kw.cache[i].size = 0;
    }
    g_kw.ncache = 0;
}

#endif /* KAZE_HAVE_WGPU */

__attribute__((constructor))
static void kaze_wgpu_register(void)
{
    kaze_gpu_hooks_t hooks;

    memset(&hooks, 0, sizeof hooks);
    hooks.name = "wgpu";
#ifdef KAZE_HAVE_WGPU
    hooks.available = kaze_wgpu_available;
    hooks.matmul = kaze_wgpu_matmul;
    hooks.matmul_quant = kaze_wgpu_matmul_quant;
    hooks.rms_norm = kaze_wgpu_rms_norm;
    hooks.silu = kaze_wgpu_silu;
    hooks.silu_mul = kaze_wgpu_silu_mul;
    hooks.rope = kaze_wgpu_rope;
    hooks.flush_cache = kaze_wgpu_flush_cache;
#else
    hooks.available = NULL;
#endif
    kaze_gpu_register(&hooks);
}
