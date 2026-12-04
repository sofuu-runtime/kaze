/* kaze_metal.m — MetalPerformanceShaders GEMM for the Kaze tensor runtime.
 *
 * Build (only for hosts that want the optional GPU path):
 *   cc -O3 -fobjc-arc -I dist kaze_metal.m -framework Metal \
 *      -framework MetalPerformanceShaders -framework Foundation -o app ...
 *
 * MPSMatrixMultiplication is Apple's tuned GPU GEMM. It is the Metal backend the
 * Phase 12 plan asks for; a hand-written MSL kernel can replace this later
 * without changing the kaze_tensor API.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
#include <stdio.h>
#include <math.h>
#include <limits.h>

#include "kaze_gpu.h"
#include <inttypes.h>
#include <pthread.h>

#include "kaze_metal.h"

bool kaze_tensor_has_metal(void);

static id<MTLDevice> g_device = nil;
static id<MTLCommandQueue> g_queue = nil;

/* Defined below, beside the training path that shares them. The MPS GEMM above
 * checks its three buffer sizes with the same helper. */
static bool kaze_metal_bytes_for2(int64_t a, int64_t b, size_t elem_size, size_t *out);
static void kaze_metal_release_buffers(id<MTLBuffer> a, id<MTLBuffer> b,
                                       id<MTLBuffer> c, id<MTLBuffer> d,
                                       id<MTLBuffer> e);

static void kaze_metal_init_once(void)
{
    if (g_device == nil) {
        g_device = MTLCreateSystemDefaultDevice();
    }
    if (g_device != nil && g_queue == nil) {
        g_queue = [g_device newCommandQueue];
    }
}

bool kaze_metal_available(void)
{
    @autoreleasepool {
        kaze_metal_init_once();
        return g_device != nil;
    }
}

bool kaze_tensor_has_metal(void)
{
    return kaze_metal_available();
}

bool kaze_metal_matmul(const float *a, const float *b, float *c,
                       int64_t m, int64_t n, int64_t k)
{
    @autoreleasepool {
        id<MTLDevice> device;
        id<MTLCommandQueue> queue;
        id<MTLBuffer> buf_a;
        id<MTLBuffer> buf_b;
        id<MTLBuffer> buf_c;
        MPSMatrixDescriptor *desc_a;
        MPSMatrixDescriptor *desc_b;
        MPSMatrixDescriptor *desc_c;
        MPSMatrix *mat_a;
        MPSMatrix *mat_b;
        MPSMatrix *mat_c;
        MPSMatrixMultiplication *mul;
        id<MTLCommandBuffer> cmd;
        size_t bytes_a, bytes_b, bytes_c;

        if (m <= 0 || n <= 0 || k <= 0 || a == NULL || b == NULL || c == NULL) {
            return false;
        }
        /* Same checked geometry as the training path: a negative or overflowing
         * product is an error, never a silently truncated allocation. */
        if (!kaze_metal_bytes_for2(m, k, sizeof(float), &bytes_a) ||
            !kaze_metal_bytes_for2(k, n, sizeof(float), &bytes_b) ||
            !kaze_metal_bytes_for2(m, n, sizeof(float), &bytes_c)) {
            return false;
        }
        kaze_metal_init_once();
        device = g_device;
        queue = g_queue;
        if (device == nil || queue == nil) {
            return false;
        }
        buf_a = [device newBufferWithBytes:a
                                   length:(NSUInteger)bytes_a
                                  options:MTLResourceStorageModeShared];
        buf_b = [device newBufferWithBytes:b
                                   length:(NSUInteger)bytes_b
                                  options:MTLResourceStorageModeShared];
        buf_c = [device newBufferWithLength:(NSUInteger)bytes_c
                                    options:MTLResourceStorageModeShared];
        if (buf_a == nil || buf_b == nil || buf_c == nil) {
            kaze_metal_release_buffers(buf_a, buf_b, buf_c, nil, nil);
            return false;
        }
        desc_a = [MPSMatrixDescriptor matrixDescriptorWithRows:(NSUInteger)m
                                                       columns:(NSUInteger)k
                                                      rowBytes:(NSUInteger)((size_t)k * sizeof(float))
                                                      dataType:MPSDataTypeFloat32];
        desc_b = [MPSMatrixDescriptor matrixDescriptorWithRows:(NSUInteger)k
                                                       columns:(NSUInteger)n
                                                      rowBytes:(NSUInteger)((size_t)n * sizeof(float))
                                                      dataType:MPSDataTypeFloat32];
        desc_c = [MPSMatrixDescriptor matrixDescriptorWithRows:(NSUInteger)m
                                                       columns:(NSUInteger)n
                                                      rowBytes:(NSUInteger)((size_t)n * sizeof(float))
                                                      dataType:MPSDataTypeFloat32];
        mat_a = [[MPSMatrix alloc] initWithBuffer:buf_a descriptor:desc_a];
        mat_b = [[MPSMatrix alloc] initWithBuffer:buf_b descriptor:desc_b];
        mat_c = [[MPSMatrix alloc] initWithBuffer:buf_c descriptor:desc_c];
        mul = [[MPSMatrixMultiplication alloc]
                  initWithDevice:device
                     resultRows:(NSUInteger)m
                  resultColumns:(NSUInteger)n
                  interiorColumns:(NSUInteger)k];
        cmd = [queue commandBuffer];
        [mul encodeToCommandBuffer:cmd leftMatrix:mat_a rightMatrix:mat_b resultMatrix:mat_c];
        [cmd commit];
        [cmd waitUntilCompleted];
        if (cmd.status != MTLCommandBufferStatusCompleted) {
            kaze_metal_release_buffers(buf_a, buf_b, buf_c, nil, nil);
            return false;
        }
        memcpy(c, buf_c.contents, bytes_c);
        kaze_metal_release_buffers(buf_a, buf_b, buf_c, nil, nil);
        return true;
    }
}

/* ------------------------------------------------------------------------- */
/* Hand-written Metal Shading Language GEMM                                   */
/* ------------------------------------------------------------------------- */

static const char *kaze_gemm_msl_source =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "#define KAZE_TS 64\n"
    "#define KAZE_TK 16\n"
    "kernel void kaze_sgemm(const device float* A [[buffer(0)]],\n"
    "                       const device float* B [[buffer(1)]],\n"
    "                       device float* C [[buffer(2)]],\n"
    "                       constant int& M [[buffer(3)]],\n"
    "                       constant int& N [[buffer(4)]],\n"
    "                       constant int& K [[buffer(5)]],\n"
    "                       uint2 tgid [[threadgroup_position_in_grid]],\n"
    "                       uint2 tid [[thread_position_in_threadgroup]]) {\n"
    "    threadgroup float As[KAZE_TK][KAZE_TS];\n"
    "    threadgroup float Bs[KAZE_TK][KAZE_TS];\n"
    "    const uint tx = tid.x; const uint ty = tid.y;\n"
    "    const uint lane = ty * 16 + tx;\n"
    "    const int row0 = (int)(tgid.y * KAZE_TS) + (int)ty * 4;\n"
    "    const int col0 = (int)(tgid.x * KAZE_TS) + (int)tx * 4;\n"
    "    float a00 = 0.0f, a01 = 0.0f, a02 = 0.0f, a03 = 0.0f;\n"
    "    float a10 = 0.0f, a11 = 0.0f, a12 = 0.0f, a13 = 0.0f;\n"
    "    float a20 = 0.0f, a21 = 0.0f, a22 = 0.0f, a23 = 0.0f;\n"
    "    float a30 = 0.0f, a31 = 0.0f, a32 = 0.0f, a33 = 0.0f;\n"
    "    for (int k0 = 0; k0 < K; k0 += KAZE_TK) {\n"
    "        for (int i = (int)lane; i < KAZE_TS * KAZE_TK; i += 256) {\n"
    "            int r = i / KAZE_TK; int c = i - r * KAZE_TK;\n"
    "            int gr = (int)(tgid.y * KAZE_TS) + r; int gc = k0 + c;\n"
    "            As[c][r] = (gr < M && gc < K) ? A[gr * K + gc] : 0.0f;\n"
    "        }\n"
    "        for (int i = (int)lane; i < KAZE_TK * KAZE_TS; i += 256) {\n"
    "            int r = i / KAZE_TS; int c = i - r * KAZE_TS;\n"
    "            int gr = k0 + r; int gc = (int)(tgid.x * KAZE_TS) + c;\n"
    "            Bs[r][c] = (gr < K && gc < N) ? B[gr * N + gc] : 0.0f;\n"
    "        }\n"
    "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "        for (int kk = 0; kk < KAZE_TK; kk++) {\n"
    "            float x0 = As[kk][ty * 4 + 0]; float x1 = As[kk][ty * 4 + 1];\n"
    "            float x2 = As[kk][ty * 4 + 2]; float x3 = As[kk][ty * 4 + 3];\n"
    "            float y0 = Bs[kk][tx * 4 + 0]; float y1 = Bs[kk][tx * 4 + 1];\n"
    "            float y2 = Bs[kk][tx * 4 + 2]; float y3 = Bs[kk][tx * 4 + 3];\n"
    "            a00 += x0 * y0; a01 += x0 * y1; a02 += x0 * y2; a03 += x0 * y3;\n"
    "            a10 += x1 * y0; a11 += x1 * y1; a12 += x1 * y2; a13 += x1 * y3;\n"
    "            a20 += x2 * y0; a21 += x2 * y1; a22 += x2 * y2; a23 += x2 * y3;\n"
    "            a30 += x3 * y0; a31 += x3 * y1; a32 += x3 * y2; a33 += x3 * y3;\n"
    "        }\n"
    "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "    }\n"
    "    if (row0 + 0 < M && col0 + 0 < N) C[(row0 + 0) * N + col0 + 0] = a00;\n"
    "    if (row0 + 0 < M && col0 + 1 < N) C[(row0 + 0) * N + col0 + 1] = a01;\n"
    "    if (row0 + 0 < M && col0 + 2 < N) C[(row0 + 0) * N + col0 + 2] = a02;\n"
    "    if (row0 + 0 < M && col0 + 3 < N) C[(row0 + 0) * N + col0 + 3] = a03;\n"
    "    if (row0 + 1 < M && col0 + 0 < N) C[(row0 + 1) * N + col0 + 0] = a10;\n"
    "    if (row0 + 1 < M && col0 + 1 < N) C[(row0 + 1) * N + col0 + 1] = a11;\n"
    "    if (row0 + 1 < M && col0 + 2 < N) C[(row0 + 1) * N + col0 + 2] = a12;\n"
    "    if (row0 + 1 < M && col0 + 3 < N) C[(row0 + 1) * N + col0 + 3] = a13;\n"
    "    if (row0 + 2 < M && col0 + 0 < N) C[(row0 + 2) * N + col0 + 0] = a20;\n"
    "    if (row0 + 2 < M && col0 + 1 < N) C[(row0 + 2) * N + col0 + 1] = a21;\n"
    "    if (row0 + 2 < M && col0 + 2 < N) C[(row0 + 2) * N + col0 + 2] = a22;\n"
    "    if (row0 + 2 < M && col0 + 3 < N) C[(row0 + 2) * N + col0 + 3] = a23;\n"
    "    if (row0 + 3 < M && col0 + 0 < N) C[(row0 + 3) * N + col0 + 0] = a30;\n"
    "    if (row0 + 3 < M && col0 + 1 < N) C[(row0 + 3) * N + col0 + 1] = a31;\n"
    "    if (row0 + 3 < M && col0 + 2 < N) C[(row0 + 3) * N + col0 + 2] = a32;\n"
    "    if (row0 + 3 < M && col0 + 3 < N) C[(row0 + 3) * N + col0 + 3] = a33;\n"
    "}\n";

static id<MTLComputePipelineState> g_msl_pipeline = nil;
static int g_msl_state = 0; /* 0 untried, 1 ready, -1 unavailable */

static bool kaze_metal_msl_init(void)
{
    NSError *error = nil;
    id<MTLLibrary> library;
    id<MTLFunction> function;

    if (g_msl_state != 0) {
        return g_msl_state == 1;
    }
    kaze_metal_init_once();
    if (g_device == nil) {
        g_msl_state = -1;
        return false;
    }
    library = [g_device newLibraryWithSource:[NSString stringWithUTF8String:kaze_gemm_msl_source]
                                     options:nil
                                       error:&error];
    if (library == nil) {
        g_msl_state = -1;
        return false;
    }
    function = [library newFunctionWithName:@"kaze_sgemm"];
    if (function == nil) {
        g_msl_state = -1;
        return false;
    }
    g_msl_pipeline = [g_device newComputePipelineStateWithFunction:function error:&error];
    if (g_msl_pipeline == nil) {
        g_msl_state = -1;
        return false;
    }
    g_msl_state = 1;
    return true;
}

bool kaze_metal_msl_available(void)
{
    @autoreleasepool {
        return kaze_metal_msl_init();
    }
}

static id<MTLBuffer> kaze_msl_buffer(id<MTLDevice> device, const void *bytes, size_t n)
{
    if (bytes != NULL) {
        return [device newBufferWithBytes:bytes length:n options:MTLResourceStorageModeShared];
    }
    return [device newBufferWithLength:n options:MTLResourceStorageModeShared];
}

bool kaze_metal_matmul_msl(const float *a, const float *b, float *c,
                           int64_t m, int64_t n, int64_t k)
{
    @autoreleasepool {
        id<MTLBuffer> buf_a;
        id<MTLBuffer> buf_b;
        id<MTLBuffer> buf_c;
        id<MTLCommandBuffer> cmd;
        id<MTLComputeCommandEncoder> enc;
        int dim_m = (int)m, dim_n = (int)n, dim_k = (int)k;
        MTLSize groups;
        MTLSize threads;

        if (m <= 0 || n <= 0 || k <= 0 || a == NULL || b == NULL || c == NULL) {
            return false;
        }
        if (!kaze_metal_msl_init()) {
            return false;
        }
        buf_a = kaze_msl_buffer(g_device, a, (size_t)m * (size_t)k * sizeof(float));
        buf_b = kaze_msl_buffer(g_device, b, (size_t)k * (size_t)n * sizeof(float));
        buf_c = kaze_msl_buffer(g_device, NULL, (size_t)m * (size_t)n * sizeof(float));
        if (buf_a == nil || buf_b == nil || buf_c == nil) {
            return false;
        }
        cmd = [g_queue commandBuffer];
        enc = [cmd computeCommandEncoder];
        [enc setComputePipelineState:g_msl_pipeline];
        [enc setBuffer:buf_a offset:0 atIndex:0];
        [enc setBuffer:buf_b offset:0 atIndex:1];
        [enc setBuffer:buf_c offset:0 atIndex:2];
        [enc setBytes:&dim_m length:sizeof dim_m atIndex:3];
        [enc setBytes:&dim_n length:sizeof dim_n atIndex:4];
        [enc setBytes:&dim_k length:sizeof dim_k atIndex:5];
        groups = MTLSizeMake((NSUInteger)((n + 63) / 64), (NSUInteger)((m + 63) / 64), 1);
        threads = MTLSizeMake(16, 16, 1);
        [enc dispatchThreadgroups:groups threadsPerThreadgroup:threads];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        if (cmd.status != MTLCommandBufferStatusCompleted) {
            return false;
        }
        memcpy(c, buf_c.contents, (size_t)m * (size_t)n * sizeof(float));
        return true;
    }
}

/* ------------------------------------------------------------------------- */
/* Plan 19 training API                                                       */
/*                                                                            */
/* The MSL source lives in this file as a string and is compiled with         */
/* newLibraryWithSource on first use, so the backend still ships as           */
/* kaze_metal.m alone (no .metal resource file to install). Training buffers  */
/* use MTLResourceStorageModeShared, which is what makes the unified-memory   */
/* path free on Apple silicon: the copies below are memcpys into pages the GPU */
/* already wrote, not device-to-host DMA.                                     */
/* ------------------------------------------------------------------------- */

/* Metal reports shader compile failures as multi-line source diagnostics, so
 * the buffer holds a few hundred bytes more than a single line needs. */
#define KAZE_METAL_ERR_MAX 4096

static char g_metal_error[KAZE_METAL_ERR_MAX];
static pthread_mutex_t g_metal_error_lock = PTHREAD_MUTEX_INITIALIZER;

const char *kaze_metal_last_error(void)
{
    return g_metal_error;
}

void kaze_metal_clear_error(void)
{
    pthread_mutex_lock(&g_metal_error_lock);
    g_metal_error[0] = '\0';
    pthread_mutex_unlock(&g_metal_error_lock);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
static void kaze_metal_set_error(const char *fmt, ...)
{
    va_list ap;

    pthread_mutex_lock(&g_metal_error_lock);
    va_start(ap, fmt);
    (void)vsnprintf(g_metal_error, sizeof g_metal_error, fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(&g_metal_error_lock);
}

static void kaze_metal_set_nserror(const char *what, NSError *error)
{
    const char *detail = (error != nil) ? [[error localizedDescription] UTF8String] : NULL;

    kaze_metal_set_error("%s: %s", what, (detail != NULL) ? detail : "Metal gave no detail");
}

/* The same file is expected to build both with and without -fobjc-arc (the
 * build comment at the top shows the ARC form), so object release goes through
 * this macro: a no-op under ARC, a real release under manual retain/release. */
#if defined(__has_feature)
#if __has_feature(objc_arc)
#define KAZE_METAL_ARC 1
#endif
#endif
#ifndef KAZE_METAL_ARC
#define KAZE_METAL_ARC 0
#endif
#if KAZE_METAL_ARC
#define KAZE_METAL_RELEASE(obj) ((void)(obj))
#else
#define KAZE_METAL_RELEASE(obj) [(obj) release]
#endif

static void kaze_metal_release_buffers(id<MTLBuffer> a, id<MTLBuffer> b,
                                       id<MTLBuffer> c, id<MTLBuffer> d,
                                       id<MTLBuffer> e)
{
    KAZE_METAL_RELEASE(a);
    KAZE_METAL_RELEASE(b);
    KAZE_METAL_RELEASE(c);
    KAZE_METAL_RELEASE(d);
    KAZE_METAL_RELEASE(e);
}

/* Size checks before any allocation: a negative or overflowing count must be
 * an error with text, never a silent zero-length buffer. */
static bool kaze_metal_bytes_for(int64_t count, size_t elem_size, size_t *out)
{
    if (count <= 0 || out == NULL) {
        return false;
    }
    if ((uint64_t)count > (uint64_t)(SIZE_MAX / elem_size)) {
        return false;
    }
    *out = (size_t)count * elem_size;
    return true;
}

static bool kaze_metal_bytes_for2(int64_t a, int64_t b, size_t elem_size, size_t *out)
{
    uint64_t total;

    if (a <= 0 || b <= 0 || out == NULL) {
        return false;
    }
    total = (uint64_t)a * (uint64_t)b;
    if (total > (uint64_t)(SIZE_MAX / elem_size)) {
        return false;
    }
    *out = (size_t)total * elem_size;
    return true;
}

/* One thread per output element, transposed operands selected by TA/TB. */
static const char *kaze_train_msl_source =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "\n"
    "/* MSL ships no erf, so gelu uses the Abramowitz & Stegun 7.1.26 rational\n"
    " * approximation (max absolute error 1.5e-7, far inside the 1e-3 gate).\n"
    " * The CPU kernel in kaze_tensor.c calls libm erf directly. */\n"
    "static inline float kaze_erf(float x)\n"
    "{\n"
    "    const float sign = (x < 0.0f) ? -1.0f : 1.0f;\n"
    "    const float ax = fabs(x);\n"
    "    const float t = 1.0f / (1.0f + 0.3275911f * ax);\n"
    "    const float poly = t * (0.254829592f +\n"
    "        t * (-0.284496736f + t * (1.421413741f +\n"
    "        t * (-1.453152027f + t * 1.061405429f))));\n"
    "    return sign * (1.0f - poly * exp(-ax * ax));\n"
    "}\n"
    "\n"
    "/* C = op(A) @ op(B), row-major. TA/TB == 1 means that operand is stored\n"
    " * transposed (A is [K,M], B is [N,K]), which is all the backward pass of\n"
    " * Y = X @ W needs. */\n"
    "kernel void kaze_gemm_naive(const device float *A [[buffer(0)]],\n"
    "                            const device float *B [[buffer(1)]],\n"
    "                            device float *C [[buffer(2)]],\n"
    "                            constant int &M [[buffer(3)]],\n"
    "                            constant int &N [[buffer(4)]],\n"
    "                            constant int &K [[buffer(5)]],\n"
    "                            constant int &TA [[buffer(6)]],\n"
    "                            constant int &TB [[buffer(7)]],\n"
    "                            uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    const int i = (int)gid.y;\n"
    "    const int j = (int)gid.x;\n"
    "    float acc = 0.0f;\n"
    "    if (i >= M || j >= N) { return; }\n"
    "    for (int k = 0; k < K; ++k) {\n"
    "        const float a = TA ? A[(uint)k * (uint)M + (uint)i]\n"
    "                          : A[(uint)i * (uint)K + (uint)k];\n"
    "        const float b = TB ? B[(uint)j * (uint)K + (uint)k]\n"
    "                          : B[(uint)k * (uint)N + (uint)j];\n"
    "        acc += a * b;\n"
    "    }\n"
    "    C[(uint)i * (uint)N + (uint)j] = acc;\n"
    "}\n"
    "\n"
    "/* Tiled GEMM: a 16x16 threadgroup covers a 16x16 output tile and stages a\n"
    " * 16-wide K slab in threadgroup memory. Every thread computes one output,\n"
    " * so the barriers are uniform. Used when M, N and K are all at least 16. */\n"
    "#define KAZE_TS 16\n"
    "kernel void kaze_gemm_tiled(const device float *A [[buffer(0)]],\n"
    "                            const device float *B [[buffer(1)]],\n"
    "                            device float *C [[buffer(2)]],\n"
    "                            constant int &M [[buffer(3)]],\n"
    "                            constant int &N [[buffer(4)]],\n"
    "                            constant int &K [[buffer(5)]],\n"
    "                            constant int &TA [[buffer(6)]],\n"
    "                            constant int &TB [[buffer(7)]],\n"
    "                            uint2 tgid [[threadgroup_position_in_grid]],\n"
    "                            uint2 tid [[thread_position_in_threadgroup]])\n"
    "{\n"
    "    threadgroup float As[KAZE_TS][KAZE_TS];\n"
    "    threadgroup float Bs[KAZE_TS][KAZE_TS];\n"
    "    const int row0 = (int)(tgid.y * KAZE_TS);\n"
    "    const int col0 = (int)(tgid.x * KAZE_TS);\n"
    "    const int r = (int)tid.y;\n"
    "    const int c = (int)tid.x;\n"
    "    float acc = 0.0f;\n"
    "    for (int k0 = 0; k0 < K; k0 += KAZE_TS) {\n"
    "        const int ar = row0 + r;\n"
    "        const int ak = k0 + c;\n"
    "        As[r][c] = (ar < M && ak < K)\n"
    "            ? (TA ? A[(uint)ak * (uint)M + (uint)ar]\n"
    "                  : A[(uint)ar * (uint)K + (uint)ak])\n"
    "            : 0.0f;\n"
    "        const int bk = k0 + r;\n"
    "        const int bc = col0 + c;\n"
    "        Bs[r][c] = (bk < K && bc < N)\n"
    "            ? (TB ? B[(uint)bc * (uint)K + (uint)bk]\n"
    "                  : B[(uint)bk * (uint)N + (uint)bc])\n"
    "            : 0.0f;\n"
    "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "        for (int kk = 0; kk < KAZE_TS; ++kk) { acc += As[r][kk] * Bs[kk][c]; }\n"
    "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "    }\n"
    "    const int gr = row0 + r;\n"
    "    const int gc = col0 + c;\n"
    "    if (gr < M && gc < N) { C[(uint)gr * (uint)N + (uint)gc] = acc; }\n"
    "}\n"
    "\n"
    "/* Seven floats then one int: the layout of kaze_metal_adamw_args in the\n"
    " * host file, checked there with a compile-time size assertion. */\n"
    "struct KazeAdamwArgs {\n"
    "    float lr;\n"
    "    float b1;\n"
    "    float b2;\n"
    "    float eps;\n"
    "    float wd;\n"
    "    float b1c;\n"
    "    float b2c;\n"
    "    int n;\n"
    "};\n"
    "\n"
    "kernel void kaze_adamw(device float *p [[buffer(0)]],\n"
    "                       const device float *g [[buffer(1)]],\n"
    "                       device float *m [[buffer(2)]],\n"
    "                       device float *v [[buffer(3)]],\n"
    "                       constant KazeAdamwArgs &a [[buffer(4)]],\n"
    "                       uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if ((int)gid >= a.n) { return; }\n"
    "    const float gi = g[gid];\n"
    "    const float mi = a.b1 * m[gid] + (1.0f - a.b1) * gi;\n"
    "    const float vi = a.b2 * v[gid] + (1.0f - a.b2) * gi * gi;\n"
    "    const float mh = mi / a.b1c;\n"
    "    const float vh = vi / a.b2c;\n"
    "    const float pi = p[gid];\n"
    "    const float upd = mh / (sqrt(vh) + a.eps) + a.wd * pi;\n"
    "    m[gid] = mi;\n"
    "    v[gid] = vi;\n"
    "    p[gid] = pi - a.lr * upd;\n"
    "}\n"
    "\n"
    "kernel void kaze_relu(const device float *x [[buffer(0)]],\n"
    "                      device float *y [[buffer(1)]],\n"
    "                      constant int &n [[buffer(2)]],\n"
    "                      uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if ((int)gid >= n) { return; }\n"
    "    const float v = x[gid];\n"
    "    y[gid] = (v > 0.0f) ? v : 0.0f;\n"
    "}\n"
    "\n"
    "kernel void kaze_gelu(const device float *x [[buffer(0)]],\n"
    "                      device float *y [[buffer(1)]],\n"
    "                      constant int &n [[buffer(2)]],\n"
    "                      uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if ((int)gid >= n) { return; }\n"
    "    const float v = x[gid];\n"
    "    y[gid] = 0.5f * v * (1.0f + kaze_erf(v * 0.7071067811865476f));\n"
    "}\n"
    "\n"
    "kernel void kaze_silu(const device float *x [[buffer(0)]],\n"
    "                      device float *y [[buffer(1)]],\n"
    "                      constant int &n [[buffer(2)]],\n"
    "                      uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if ((int)gid >= n) { return; }\n"
    "    const float v = x[gid];\n"
    "    y[gid] = v / (1.0f + exp(-v));\n"
    "}\n";

typedef struct {
    id<MTLComputePipelineState> gemm_naive;
    id<MTLComputePipelineState> gemm_tiled;
    id<MTLComputePipelineState> adamw;
    id<MTLComputePipelineState> relu;
    id<MTLComputePipelineState> gelu;
    id<MTLComputePipelineState> silu;
} kaze_metal_train_pipelines;

static kaze_metal_train_pipelines g_train;
static id<MTLLibrary> g_train_library = nil;
static int g_train_state = 0; /* 0 untried, 1 ready, -1 unavailable */

static id<MTLComputePipelineState> kaze_metal_make_pipeline(id<MTLLibrary> library,
                                                            const char *name)
{
    NSError *error = nil;
    id<MTLFunction> function;
    id<MTLComputePipelineState> pipeline;
    char what[160];

    function = [library newFunctionWithName:[NSString stringWithUTF8String:name]];
    if (function == nil) {
        kaze_metal_set_error("training shader '%s' is missing from the compiled library", name);
        return nil;
    }
    pipeline = [g_device newComputePipelineStateWithFunction:function error:&error];
    if (pipeline == nil) {
        (void)snprintf(what, sizeof what, "pipeline for training shader '%s' failed", name);
        kaze_metal_set_nserror(what, error);
    }
    KAZE_METAL_RELEASE(function);
    return pipeline;
}

static bool kaze_metal_train_init(void)
{
    NSError *error = nil;
    id<MTLLibrary> library;

    if (g_train_state != 0) {
        return g_train_state == 1;
    }
    g_train_state = -1; /* a failed build is not retried on every call */
    kaze_metal_init_once();
    if (g_device == nil || g_queue == nil) {
        kaze_metal_set_error("no Metal device on this machine: MTLCreateSystemDefaultDevice"
                             " returned nil, so the GPU training path cannot run");
        return false;
    }
    library = [g_device newLibraryWithSource:[NSString stringWithUTF8String:kaze_train_msl_source]
                                     options:nil
                                       error:&error];
    if (library == nil) {
        kaze_metal_set_nserror("training shaders failed to compile from MSL source", error);
        return false;
    }
    g_train_library = library;
    g_train.gemm_naive = kaze_metal_make_pipeline(library, "kaze_gemm_naive");
    g_train.gemm_tiled = kaze_metal_make_pipeline(library, "kaze_gemm_tiled");
    g_train.adamw = kaze_metal_make_pipeline(library, "kaze_adamw");
    g_train.relu = kaze_metal_make_pipeline(library, "kaze_relu");
    g_train.gelu = kaze_metal_make_pipeline(library, "kaze_gelu");
    g_train.silu = kaze_metal_make_pipeline(library, "kaze_silu");
    if (g_train.gemm_naive == nil || g_train.gemm_tiled == nil || g_train.adamw == nil ||
        g_train.relu == nil || g_train.gelu == nil || g_train.silu == nil) {
        return false;
    }
    g_train_state = 1;
    return true;
}

bool kaze_metal_train_available(void)
{
    @autoreleasepool {
        return kaze_metal_train_init();
    }
}

static bool kaze_metal_submit(id<MTLCommandBuffer> cmd, const char *what)
{
    [cmd commit];
    [cmd waitUntilCompleted];
    if (cmd.status == MTLCommandBufferStatusCompleted) {
        return true;
    }
    kaze_metal_set_nserror(what, [cmd error]);
    return false;
}

static void kaze_metal_encode_gemm(id<MTLComputePipelineState> pipeline,
                                   id<MTLComputeCommandEncoder> encoder,
                                   id<MTLBuffer> a, id<MTLBuffer> b, id<MTLBuffer> c,
                                   int m, int n, int k, int ta, int tb, bool tiled)
{
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:a offset:0 atIndex:0];
    [encoder setBuffer:b offset:0 atIndex:1];
    [encoder setBuffer:c offset:0 atIndex:2];
    [encoder setBytes:&m length:sizeof m atIndex:3];
    [encoder setBytes:&n length:sizeof n atIndex:4];
    [encoder setBytes:&k length:sizeof k atIndex:5];
    [encoder setBytes:&ta length:sizeof ta atIndex:6];
    [encoder setBytes:&tb length:sizeof tb atIndex:7];
    if (tiled) {
        /* Uniform threadgroups: the kernel's barriers need every lane alive. */
        MTLSize groups = MTLSizeMake((NSUInteger)((n + 15) / 16),
                                     (NSUInteger)((m + 15) / 16), 1);
        MTLSize threads = MTLSizeMake(16, 16, 1);
        [encoder dispatchThreadgroups:groups threadsPerThreadgroup:threads];
    } else {
        /* Non-uniform grid: the driver launches exactly n*m threads. */
        NSUInteger w = 16, h = 16;
        MTLSize threads;
        MTLSize group;

        if (pipeline.maxTotalThreadsPerThreadgroup < (w * h)) {
            w = 8;
            h = 8;
        }
        threads = MTLSizeMake((NSUInteger)n, (NSUInteger)m, 1);
        group = MTLSizeMake(w, h, 1);
        [encoder dispatchThreads:threads threadsPerThreadgroup:group];
    }
}

static void kaze_metal_encode_elementwise(id<MTLComputePipelineState> pipeline,
                                          id<MTLComputeCommandEncoder> encoder,
                                          id<MTLBuffer> x, id<MTLBuffer> y, int n)
{
    NSUInteger width = 64;

    if (pipeline.maxTotalThreadsPerThreadgroup < width) {
        width = pipeline.maxTotalThreadsPerThreadgroup;
    }
    if (width == 0) {
        width = 1;
    }
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:x offset:0 atIndex:0];
    [encoder setBuffer:y offset:0 atIndex:1];
    [encoder setBytes:&n length:sizeof n atIndex:2];
    [encoder dispatchThreads:MTLSizeMake((NSUInteger)n, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(width, 1, 1)];
}

int kaze_metal_matmul_backward(const float *x, const float *w, const float *dy,
                               float *dx, float *dw,
                               int64_t B, int64_t D, int64_t H)
{
    @autoreleasepool {
        size_t bytes_x = 0;
        size_t bytes_w = 0;
        size_t bytes_dy = 0;
        bool tiled;
        id<MTLBuffer> buf_x = nil;
        id<MTLBuffer> buf_w = nil;
        id<MTLBuffer> buf_dy = nil;
        id<MTLBuffer> buf_dx = nil;
        id<MTLBuffer> buf_dw = nil;
        id<MTLCommandBuffer> cmd;
        id<MTLComputeCommandEncoder> enc;

        if (x == NULL || w == NULL || dy == NULL || dx == NULL || dw == NULL) {
            kaze_metal_set_error("matmul_backward: null tensor pointer");
            return -1;
        }
        if (B <= 0 || D <= 0 || H <= 0 ||
            B > (int64_t)INT32_MAX || D > (int64_t)INT32_MAX || H > (int64_t)INT32_MAX) {
            kaze_metal_set_error("matmul_backward: bad dims B=%" PRId64 " D=%" PRId64
                                 " H=%" PRId64, B, D, H);
            return -1;
        }
        if (!kaze_metal_bytes_for2(B, D, sizeof(float), &bytes_x) ||
            !kaze_metal_bytes_for2(D, H, sizeof(float), &bytes_w) ||
            !kaze_metal_bytes_for2(B, H, sizeof(float), &bytes_dy)) {
            kaze_metal_set_error("matmul_backward: B=%" PRId64 " D=%" PRId64 " H=%" PRId64
                                 " does not fit in size_t", B, D, H);
            return -1;
        }
        if (!kaze_metal_train_init()) {
            return -1;
        }
        /* Small shapes go one thread per output element; real layer shapes take
         * the tiled kernel. The tiled kernel needs its full 16x16 threadgroup. */
        tiled = (B >= 16 && D >= 16 && H >= 16 &&
                 g_train.gemm_tiled.maxTotalThreadsPerThreadgroup >= 256);
        buf_x = kaze_msl_buffer(g_device, x, bytes_x);
        buf_w = kaze_msl_buffer(g_device, w, bytes_w);
        buf_dy = kaze_msl_buffer(g_device, dy, bytes_dy);
        buf_dx = kaze_msl_buffer(g_device, NULL, bytes_x);
        buf_dw = kaze_msl_buffer(g_device, NULL, bytes_w);
        if (buf_x == nil || buf_w == nil || buf_dy == nil || buf_dx == nil || buf_dw == nil) {
            kaze_metal_set_error("matmul_backward: Metal could not allocate %zu + %zu + %zu"
                                 " byte shared buffers", bytes_x, bytes_w, bytes_dy);
            kaze_metal_release_buffers(buf_x, buf_w, buf_dy, buf_dx, buf_dw);
            return -1;
        }
        cmd = [g_queue commandBuffer];
        if (cmd == nil) {
            kaze_metal_set_error("matmul_backward: the Metal command queue gave no command buffer");
            kaze_metal_release_buffers(buf_x, buf_w, buf_dy, buf_dx, buf_dw);
            return -1;
        }

        /* dX [B,D] = dY [B,H] @ W^T: W is stored [D,H], so it is the transposed
         * operand of the GEMM. */
        enc = [cmd computeCommandEncoder];
        if (enc == nil) {
            kaze_metal_set_error("matmul_backward: no compute encoder for dX");
            kaze_metal_release_buffers(buf_x, buf_w, buf_dy, buf_dx, buf_dw);
            return -1;
        }
        kaze_metal_encode_gemm(tiled ? g_train.gemm_tiled : g_train.gemm_naive, enc,
                               buf_dy, buf_w, buf_dx, (int)B, (int)D, (int)H, 0, 1, tiled);
        [enc endEncoding];

        /* dW [D,H] = X^T @ dY: X is stored [B,D], so it is the transposed
         * operand here. */
        enc = [cmd computeCommandEncoder];
        if (enc == nil) {
            kaze_metal_set_error("matmul_backward: no compute encoder for dW");
            kaze_metal_release_buffers(buf_x, buf_w, buf_dy, buf_dx, buf_dw);
            return -1;
        }
        kaze_metal_encode_gemm(tiled ? g_train.gemm_tiled : g_train.gemm_naive, enc,
                               buf_x, buf_dy, buf_dw, (int)D, (int)H, (int)B, 1, 0, tiled);
        [enc endEncoding];

        if (!kaze_metal_submit(cmd, "matmul_backward: GPU dispatch failed")) {
            kaze_metal_release_buffers(buf_x, buf_w, buf_dy, buf_dx, buf_dw);
            return -1;
        }
        memcpy(dx, buf_dx.contents, bytes_x);
        memcpy(dw, buf_dw.contents, bytes_w);
        kaze_metal_release_buffers(buf_x, buf_w, buf_dy, buf_dx, buf_dw);
        return 0;
    }
}

/* Seven floats then one int: a constant buffer layout the MSL struct mirrors.
 * The assertion fails the build if a compiler ever pads this differently. */
typedef struct {
    float lr;
    float b1;
    float b2;
    float eps;
    float wd;
    float b1c;
    float b2c;
    int n;
} kaze_metal_adamw_args;

typedef char kaze_metal_adamw_args_layout_check[
    (sizeof(kaze_metal_adamw_args) == (8 * sizeof(float))) ? 1 : -1];

int kaze_metal_adamw(float *p, const float *g, float *m, float *v, int64_t n,
                     float lr, float b1, float b2, float eps, float wd,
                     int64_t step)
{
    @autoreleasepool {
        kaze_metal_adamw_args args;
        size_t bytes = 0;
        int elements;
        id<MTLBuffer> buf_p = nil;
        id<MTLBuffer> buf_g = nil;
        id<MTLBuffer> buf_m = nil;
        id<MTLBuffer> buf_v = nil;
        id<MTLCommandBuffer> cmd;
        id<MTLComputeCommandEncoder> enc;

        if (p == NULL || g == NULL || m == NULL || v == NULL) {
            kaze_metal_set_error("adamw: null tensor pointer");
            return -1;
        }
        if (n <= 0 || n > (int64_t)INT32_MAX) {
            kaze_metal_set_error("adamw: bad element count %" PRId64, n);
            return -1;
        }
        if (step < 1) {
            kaze_metal_set_error("adamw: step must start at 1 (got %" PRId64 ")", step);
            return -1;
        }
        if (!kaze_metal_bytes_for(n, sizeof(float), &bytes)) {
            kaze_metal_set_error("adamw: %" PRId64 " elements do not fit in size_t", n);
            return -1;
        }
        if (!kaze_metal_train_init()) {
            return -1;
        }
        elements = (int)n;
        /* Bias corrections are the double precision values kaze_opt_adamw
         * computes, rounded once to float for the kernel. */
        args.lr = lr;
        args.b1 = b1;
        args.b2 = b2;
        args.eps = eps;
        args.wd = wd;
        args.b1c = (float)(1.0 - pow((double)b1, (double)step));
        args.b2c = (float)(1.0 - pow((double)b2, (double)step));
        args.n = elements;
        /* b1 or b2 at 1 makes the bias correction zero: reject the update
         * instead of dividing by zero on the GPU. */
        if (!(args.b1c > 0.0f) || !(args.b2c > 0.0f)) {
            kaze_metal_set_error("adamw: beta1=%g and beta2=%g give a zero bias correction"
                                 " at step %" PRId64, (double)b1, (double)b2, step);
            return -1;
        }
        if (!isfinite((double)lr) || !isfinite((double)eps) || !isfinite((double)wd)) {
            kaze_metal_set_error("adamw: lr, eps and weight decay must be finite"
                                 " (lr=%g eps=%g wd=%g)", (double)lr, (double)eps, (double)wd);
            return -1;
        }

        buf_p = kaze_msl_buffer(g_device, p, bytes);
        buf_g = kaze_msl_buffer(g_device, g, bytes);
        buf_m = kaze_msl_buffer(g_device, m, bytes);
        buf_v = kaze_msl_buffer(g_device, v, bytes);
        if (buf_p == nil || buf_g == nil || buf_m == nil || buf_v == nil) {
            kaze_metal_set_error("adamw: Metal could not allocate four %zu byte shared"
                                 " buffers", bytes);
            kaze_metal_release_buffers(buf_p, buf_g, buf_m, buf_v, nil);
            return -1;
        }
        cmd = [g_queue commandBuffer];
        if (cmd == nil) {
            kaze_metal_set_error("adamw: the Metal command queue gave no command buffer");
            kaze_metal_release_buffers(buf_p, buf_g, buf_m, buf_v, nil);
            return -1;
        }
        enc = [cmd computeCommandEncoder];
        if (enc == nil) {
            kaze_metal_set_error("adamw: no compute encoder");
            kaze_metal_release_buffers(buf_p, buf_g, buf_m, buf_v, nil);
            return -1;
        }
        [enc setComputePipelineState:g_train.adamw];
        [enc setBuffer:buf_p offset:0 atIndex:0];
        [enc setBuffer:buf_g offset:0 atIndex:1];
        [enc setBuffer:buf_m offset:0 atIndex:2];
        [enc setBuffer:buf_v offset:0 atIndex:3];
        [enc setBytes:&args length:sizeof args atIndex:4];
        {
            NSUInteger width = 64;
            if (g_train.adamw.maxTotalThreadsPerThreadgroup < width) {
                width = g_train.adamw.maxTotalThreadsPerThreadgroup;
            }
            if (width == 0) {
                width = 1;
            }
            [enc dispatchThreads:MTLSizeMake((NSUInteger)n, 1, 1)
                threadsPerThreadgroup:MTLSizeMake(width, 1, 1)];
        }
        [enc endEncoding];
        if (!kaze_metal_submit(cmd, "adamw: GPU dispatch failed")) {
            kaze_metal_release_buffers(buf_p, buf_g, buf_m, buf_v, nil);
            return -1;
        }
        memcpy(p, buf_p.contents, bytes);
        memcpy(m, buf_m.contents, bytes);
        memcpy(v, buf_v.contents, bytes);
        kaze_metal_release_buffers(buf_p, buf_g, buf_m, buf_v, nil);
        return 0;
    }
}

static id<MTLComputePipelineState> kaze_metal_elementwise_pipeline(const char *op)
{
    if (strcmp(op, "relu") == 0) {
        return g_train.relu;
    }
    if (strcmp(op, "gelu") == 0) {
        return g_train.gelu;
    }
    if (strcmp(op, "silu") == 0) {
        return g_train.silu;
    }
    return nil;
}

int kaze_metal_elementwise(const char *op, const float *x, float *y, int64_t n)
{
    @autoreleasepool {
        size_t bytes = 0;
        int elements;
        id<MTLComputePipelineState> pipeline;
        id<MTLBuffer> buf_x = nil;
        id<MTLBuffer> buf_y = nil;
        id<MTLCommandBuffer> cmd;
        id<MTLComputeCommandEncoder> enc;

        if (op == NULL || x == NULL || y == NULL) {
            kaze_metal_set_error("elementwise: null pointer (op or tensor)");
            return -1;
        }
        if (n <= 0 || n > (int64_t)INT32_MAX) {
            kaze_metal_set_error("elementwise: bad element count %" PRId64, n);
            return -1;
        }
        if (!kaze_metal_bytes_for(n, sizeof(float), &bytes)) {
            kaze_metal_set_error("elementwise: %" PRId64 " elements do not fit in size_t", n);
            return -1;
        }
        if (!kaze_metal_train_init()) {
            return -1;
        }
        pipeline = kaze_metal_elementwise_pipeline(op);
        if (pipeline == nil) {
            kaze_metal_set_error("elementwise: unsupported op '%s' (supported: relu, gelu, silu)",
                                 op);
            return -1;
        }
        elements = (int)n;
        buf_x = kaze_msl_buffer(g_device, x, bytes);
        buf_y = kaze_msl_buffer(g_device, NULL, bytes);
        if (buf_x == nil || buf_y == nil) {
            kaze_metal_set_error("elementwise: Metal could not allocate two %zu byte shared"
                                 " buffers", bytes);
            kaze_metal_release_buffers(buf_x, buf_y, nil, nil, nil);
            return -1;
        }
        cmd = [g_queue commandBuffer];
        if (cmd == nil) {
            kaze_metal_set_error("elementwise: the Metal command queue gave no command buffer");
            kaze_metal_release_buffers(buf_x, buf_y, nil, nil, nil);
            return -1;
        }
        enc = [cmd computeCommandEncoder];
        if (enc == nil) {
            kaze_metal_set_error("elementwise: no compute encoder");
            kaze_metal_release_buffers(buf_x, buf_y, nil, nil, nil);
            return -1;
        }
        kaze_metal_encode_elementwise(pipeline, enc, buf_x, buf_y, elements);
        [enc endEncoding];
        if (!kaze_metal_submit(cmd, "elementwise: GPU dispatch failed")) {
            kaze_metal_release_buffers(buf_x, buf_y, nil, nil, nil);
            return -1;
        }
        memcpy(y, buf_y.contents, bytes);
        kaze_metal_release_buffers(buf_x, buf_y, nil, nil, nil);
        return 0;
    }
}

/* Runs before main() when the Metal module is linked, so kaze_autograd.c and
 * kaze_tensor.c can dispatch to these kernels without a compile-time #ifdef or
 * a link-order dependency. A host that does not link this file keeps a zeroed
 * hook table and stays on the portable C path. */
__attribute__((constructor))
static void kaze_metal_register_hooks(void)
{
    kaze_gpu_hooks_t hooks;

    hooks.matmul_backward = kaze_metal_matmul_backward;
    hooks.adamw = kaze_metal_adamw;
    hooks.elementwise = kaze_metal_elementwise;
    hooks.available = kaze_metal_train_available;
    kaze_gpu_register(&hooks);
}
