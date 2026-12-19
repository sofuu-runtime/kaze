// kaze_rms_norm: y[r,j] = x[r,j] / sqrt(mean(x[r]^2) + eps) * w[j].
// p0 = [rows, width, eps, 0]. One invocation per row; Kahan summation keeps
// the f32 reduction within the 1e-4 logit parity budget of the CPU double sum.
struct Params {
    p0: vec4<f32>,
    p1: vec4<f32>,
};

@group(0) @binding(0) var<storage, read> x: array<f32>;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var<storage, read_write> y: array<f32>;
@group(0) @binding(3) var<uniform> params: Params;

@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
    let rows = i32(params.p0.x);
    let width = i32(params.p0.y);
    let eps = params.p0.z;
    let r = i32(gid.x);
    if (r >= rows) {
        return;
    }
    let base = u32(r) * u32(width);
    var ss: f32 = 0.0;
    var comp: f32 = 0.0;
    for (var j: i32 = 0; j < width; j = j + 1) {
        let v = x[base + u32(j)];
        let prod = v * v;
        let yy = prod - comp;
        let t = ss + yy;
        comp = (t - ss) - yy;
        ss = t;
    }
    let mean = ss / f32(width) + eps;
    let inv = 1.0 / sqrt(mean);
    for (var j: i32 = 0; j < width; j = j + 1) {
        y[base + u32(j)] = x[base + u32(j)] * inv * wt[j];
    }
}
