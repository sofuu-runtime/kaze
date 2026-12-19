// kaze_silu_mul: out[i] = silu(gate[i]) * up[i] (SwiGLU). p0 = [n, 0, 0, 0].
struct Params {
    p0: vec4<f32>,
    p1: vec4<f32>,
};

@group(0) @binding(0) var<storage, read> gate: array<f32>;
@group(0) @binding(1) var<storage, read> up: array<f32>;
@group(0) @binding(2) var<storage, read_write> outv: array<f32>;
@group(0) @binding(3) var<uniform> params: Params;

@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
    let n = i32(params.p0.x);
    let i = i32(gid.x);
    if (i >= n) {
        return;
    }
    let v = gate[i];
    outv[i] = (v / (1.0 + exp(-v))) * up[i];
}
