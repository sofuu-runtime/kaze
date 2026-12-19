// kaze_rope: LLaMA adjacent-pair rotary embedding, in place.
// p0 = [theta_base, heads, head_dim, rope_dims], p1 = [pos, 0, 0, 0].
struct Params {
    p0: vec4<f32>,
    p1: vec4<f32>,
};

@group(0) @binding(0) var<storage, read_write> v: array<f32>;
@group(0) @binding(1) var<uniform> params: Params;

@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
    let theta_base = params.p0.x;
    let heads = i32(params.p0.y);
    let head_dim = i32(params.p0.z);
    let rope_dims = i32(params.p0.w);
    let pos = params.p1.x;
    let h = i32(gid.x);
    if (h >= heads) {
        return;
    }
    let base = u32(h) * u32(head_dim);
    let theta_scale = pow(theta_base, -2.0 / f32(rope_dims));
    var theta = pos;
    let pairs = rope_dims / 2;
    for (var i: i32 = 0; i < pairs; i = i + 1) {
        let c = cos(theta);
        let s = sin(theta);
        let i0 = base + u32(2 * i);
        let x0 = v[i0];
        let x1 = v[i0 + 1u];
        v[i0] = x0 * c - x1 * s;
        v[i0 + 1u] = x0 * s + x1 * c;
        theta = theta * theta_scale;
    }
}
