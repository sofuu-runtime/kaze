// kaze_matmul: dense F32 GEMM C[M,N] = op(A) @ op(B), row-major.
// p0 = [M, N, K, TA], p1 = [TB, 0, 0, 0].
struct Params {
    p0: vec4<f32>,
    p1: vec4<f32>,
};

@group(0) @binding(0) var<storage, read> a: array<f32>;
@group(0) @binding(1) var<storage, read> b: array<f32>;
@group(0) @binding(2) var<storage, read_write> c: array<f32>;
@group(0) @binding(3) var<uniform> params: Params;

@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
    let M = i32(params.p0.x);
    let N = i32(params.p0.y);
    let K = i32(params.p0.z);
    let TA = i32(params.p0.w);
    let TB = i32(params.p1.x);
    let idx = i32(gid.x);
    if (idx >= M * N) {
        return;
    }
    let i = idx / N;
    let j = idx - i * N;
    var acc: f32 = 0.0;
    for (var kk: i32 = 0; kk < K; kk = kk + 1) {
        var av: f32;
        if (TA != 0) {
            av = a[kk * M + i];
        } else {
            av = a[i * K + kk];
        }
        var bv: f32;
        if (TB != 0) {
            bv = b[j * K + kk];
        } else {
            bv = b[kk * N + j];
        }
        acc = acc + av * bv;
    }
    c[idx] = acc;
}
