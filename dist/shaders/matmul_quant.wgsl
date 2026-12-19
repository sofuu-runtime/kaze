// kaze_matmul_quant: F32 activation [M,K] times Q8_0 weight [N,K].
// Quantises each 32-element activation block to Q8_1 exactly as
// kaze_quantize_q8_1 does, then dots integer blocks against the on-disk Q8_0
// bytes and scales with the two f16 block scales. p0 = [M, N, K, 0].
struct Params {
    p0: vec4<f32>,
    p1: vec4<f32>,
};

@group(0) @binding(0) var<storage, read> x: array<f32>;
@group(0) @binding(1) var<storage, read> w: array<u32>;
@group(0) @binding(2) var<storage, read_write> outv: array<f32>;
@group(0) @binding(3) var<uniform> params: Params;

fn byte_at(off: u32) -> u32 {
    return (w[off >> 2u] >> ((off & 3u) * 8u)) & 255u;
}

fn f16_to_f32(h: u32) -> f32 {
    let sign = (h & 0x8000u) << 16u;
    let exp = (h >> 10u) & 0x1fu;
    let mant = h & 0x3ffu;
    var bits: u32 = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            var m = mant;
            var e: i32 = -1;
            loop {
                e = e + 1;
                m = m << 1u;
                if ((m & 0x400u) != 0u) {
                    break;
                }
            }
            let mm = m & 0x3ffu;
            bits = sign | (u32(127 - 15 - e) << 23u) | (mm << 13u);
        }
    } else if (exp == 31u) {
        bits = sign | (0xffu << 23u) | (mant << 13u);
    } else {
        bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
    }
    return bitcast<f32>(bits);
}

fn f32_to_f16_bits(v: f32) -> u32 {
    let u = bitcast<u32>(v);
    let sign = (u >> 16u) & 0x8000u;
    let exp = (u >> 23u) & 0xffu;
    let mant = u & 0x7fffffu;
    if (exp == 0xffu) {
        var extra: u32 = 0u;
        if (mant != 0u) {
            extra = 0x200u;
        }
        return sign | 0x7c00u | extra;
    }
    let e = i32(exp) - 127 + 15;
    if (e >= 31) {
        return sign | 0x7c00u;
    }
    if (e <= 0) {
        if (e < -10) {
            return sign;
        }
        let m = mant | 0x800000u;
        let shift = u32(14 - e);
        var half = m >> shift;
        let rem = m & ((1u << shift) - 1u);
        let halfway = 1u << (shift - 1u);
        if (rem > halfway || (rem == halfway && (half & 1u) != 0u)) {
            half = half + 1u;
        }
        return sign | half;
    }
    var out = sign | (u32(e) << 10u) | (mant >> 13u);
    let rem = mant & 0x1fffu;
    if (rem > 0x1000u || (rem == 0x1000u && (out & 1u) != 0u)) {
        out = out + 1u;
    }
    return out;
}

// Correctly-rounded division built from fma and two Newton steps, so the
// result does not depend on the backend's fast-math reciprocal. The Q8_1
// quantisation grid must match the CPU bit-for-bit or the last mantissa bit
// shifts a quantised activation and the logits drift past the 1e-4 gate.
fn rcp_exact(b: f32) -> f32 {
    var y = 1.0 / b;
    y = fma(fma(-b, y, 1.0), y, y);
    y = fma(fma(-b, y, 1.0), y, y);
    return y;
}

fn fdiv(a: f32, b: f32) -> f32 {
    let y = rcp_exact(b);
    let q = a * y;
    let r = fma(-b, q, a);
    return fma(r, y, q);
}

fn round_away(v: f32) -> i32 {
    if (v >= 0.0) {
        return i32(floor(v + 0.5));
    }
    return -i32(floor(-v + 0.5));
}

@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
    let M = i32(params.p0.x);
    let N = i32(params.p0.y);
    let K = i32(params.p0.z);
    let idx = i32(gid.x);
    if (idx >= M * N) {
        return;
    }
    let i = idx / N;
    let j = idx - i * N;
    let blocks = K / 32;
    let row_bytes = u32(blocks) * 34u;
    let wbase = u32(j) * row_bytes;
    let xbase = u32(i) * u32(K);
    var acc: f32 = 0.0;
    for (var blk: i32 = 0; blk < blocks; blk = blk + 1) {
        let xb = xbase + u32(blk) * 32u;
        var amax: f32 = 0.0;
        for (var t: i32 = 0; t < 32; t = t + 1) {
            let v = abs(x[xb + u32(t)]);
            if (v > amax) {
                amax = v;
            }
        }
        let d = fdiv(amax, 127.0);
        var id: f32 = 0.0;
        if (d != 0.0) {
            id = rcp_exact(d);
        }
        let ad = f16_to_f32(f32_to_f16_bits(d));
        let wblk = wbase + u32(blk) * 34u;
        let lo = byte_at(wblk);
        let hi = byte_at(wblk + 1u);
        let wd = f16_to_f32(lo | (hi << 8u));
        var sumi: i32 = 0;
        for (var t: i32 = 0; t < 32; t = t + 1) {
            var aq = round_away(x[xb + u32(t)] * id);
            if (aq > 127) {
                aq = 127;
            }
            if (aq < -127) {
                aq = -127;
            }
            var wq = i32(byte_at(wblk + 2u + u32(t)));
            if (wq >= 128) {
                wq = wq - 256;
            }
            sumi = sumi + wq * aq;
        }
        acc = acc + wd * ad * f32(sumi);
    }
    outv[idx] = acc;
}
