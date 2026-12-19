// kaze_silu: y[i] = x[i] / (1 + exp(-x[i])). p0 = [n, 0, 0, 0].
struct Params {
    p0: vec4<f32>,
    p1: vec4<f32>,
};

@group(0) @binding(0) var<storage, read> x: array<f32>;
@group(0) @binding(1) var<storage, read_write> y: array<f32>;
@group(0) @binding(2) var<uniform> params: Params;

@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
    let n = i32(params.p0.x);
    let i = i32(gid.x);
    if (i >= n) {
        return;
    }
    let v = x[i];
    y[i] = v / (1.0 + exp(-v));
}
