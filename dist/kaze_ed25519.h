/* kaze_ed25519.h — self-contained RFC 8032 Ed25519 verify/sign for the host CLI.
 *
 * Extracted from dist/kaze_swarm.c's existing pure-C99 Ed25519 implementation
 * (no third-party crypto dependency) with the fixed 206-byte message buffer
 * removed so Plan 30's KAZESIG1 envelope can sign/verify whole bytecode modules.
 * Included only by dist/kaze_cli.c.
 */
#ifndef KAZE_ED25519_H
#define KAZE_ED25519_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef KZ_MAYBE_UNUSED
#define KZ_MAYBE_UNUSED __attribute__((unused))
#endif

/* ---- field arithmetic: 16 limbs of 16 bits, GF(2^255 - 19) ------------ */
typedef struct { uint64_t e[16]; } kz_ed_fe;

static const kz_ed_fe kz_ed_d = {{30883,4953,19914,30187,55467,16705,2637,112,59544,30585,16505,36039,65139,11119,27886,20995}};
static const kz_ed_fe kz_ed_two_d = {{61785,9906,39828,60374,45398,33411,5274,224,53552,61171,33010,6542,64743,22239,55772,9222}};
static const kz_ed_fe kz_ed_sqrtm1 = {{41136,18958,6951,50414,58488,44335,6150,12099,55207,15867,153,11085,57099,20417,9344,11139}};
static const kz_ed_fe kz_ed_p58 = {{65533,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,4095}};
static const kz_ed_fe kz_ed_pm2 = {{65515,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,32767}};

KZ_MAYBE_UNUSED static void kz_ed_fe_zero(kz_ed_fe* r) { int i; for (i = 0; i < 16; i++) r->e[i] = 0; }
KZ_MAYBE_UNUSED static void kz_ed_fe_one(kz_ed_fe* r) { kz_ed_fe_zero(r); r->e[0] = 1; }
KZ_MAYBE_UNUSED static void kz_ed_fe_copy(kz_ed_fe* r, const kz_ed_fe* a) { int i; for (i = 0; i < 16; i++) r->e[i] = a->e[i]; }
KZ_MAYBE_UNUSED static int kz_ed_fe_eq(const kz_ed_fe* a, const kz_ed_fe* b) {
    int i; for (i = 0; i < 16; i++) if (a->e[i] != b->e[i]) return 0; return 1;
}
KZ_MAYBE_UNUSED static int kz_ed_fe_is_zero(const kz_ed_fe* a) {
    int i; for (i = 0; i < 16; i++) if (a->e[i] != 0) return 0; return 1;
}
KZ_MAYBE_UNUSED static uint64_t kz_ed_p_limb(int i) { return i == 15 ? 32767u : (i == 0 ? 65517u : 65535u); }
KZ_MAYBE_UNUSED static int kz_ed_fe_ge_p(const kz_ed_fe* a) {
    int i;
    for (i = 15; i >= 0; i--) {
        if (a->e[i] > kz_ed_p_limb(i)) return 1;
        if (a->e[i] < kz_ed_p_limb(i)) return 0;
    }
    return 1;
}
KZ_MAYBE_UNUSED static void kz_ed_fe_reduce(kz_ed_fe* x) {
    int i, guard;
    uint64_t carry = 1;
    guard = 0;
    while (carry != 0 && guard < 64) {
        uint64_t c = 0;
        for (i = 0; i < 16; i++) {
            uint64_t v = (x->e[i] & 0xffffffffffffULL) + c;
            x->e[i] = v & 65535u;
            c = v >> 16;
        }
        carry = c;
        if (carry != 0) x->e[0] += 38u * carry;
        guard++;
    }
    guard = 0;
    while (guard < 8) {
        if (!kz_ed_fe_ge_p(x)) break;
        {
            uint64_t borrow = 0;
            for (i = 0; i < 16; i++) {
                uint64_t pl = kz_ed_p_limb(i);
                uint64_t v = x->e[i] + 65536u - pl - borrow;
                if (x->e[i] < pl + borrow) borrow = 1; else borrow = 0;
                x->e[i] = v & 65535u;
            }
        }
        guard++;
    }
}
KZ_MAYBE_UNUSED static void kz_ed_fe_add(kz_ed_fe* r, const kz_ed_fe* a, const kz_ed_fe* b) {
    int i;
    for (i = 0; i < 16; i++) r->e[i] = a->e[i] + b->e[i];
    kz_ed_fe_reduce(r);
}
KZ_MAYBE_UNUSED static void kz_ed_fe_sub(kz_ed_fe* r, const kz_ed_fe* a, const kz_ed_fe* b) {
    uint64_t borrow = 0;
    int i;
    for (i = 0; i < 16; i++) {
        uint64_t ai = a->e[i], bi = b->e[i];
        if (ai >= bi + borrow) { r->e[i] = ai - bi - borrow; borrow = 0; }
        else { r->e[i] = ai + 65536u - bi - borrow; borrow = 1; }
    }
    if (borrow) {
        uint64_t carry = 0;
        for (i = 0; i < 16; i++) {
            uint64_t v = r->e[i] + kz_ed_p_limb(i) + carry;
            r->e[i] = v & 65535u;
            carry = v >> 16;
        }
    }
    kz_ed_fe_reduce(r);
}
KZ_MAYBE_UNUSED static void kz_ed_fe_mul(kz_ed_fe* r, const kz_ed_fe* a, const kz_ed_fe* b) {
    uint64_t t[31];
    kz_ed_fe u;
    int m, i, q;
    for (m = 0; m < 31; m++) t[m] = 0;
    for (m = 0; m < 31; m++) {
        for (i = 0; i < 16; i++) {
            int j = m - i;
            if (j >= 0 && j < 16) t[m] += a->e[i] * b->e[j];
        }
    }
    for (q = 0; q < 16; q++) u.e[q] = t[q] + (q < 15 ? 38u * t[q + 16] : 0u);
    kz_ed_fe_reduce(&u);
    kz_ed_fe_copy(r, &u);
}
KZ_MAYBE_UNUSED static void kz_ed_fe_sqr(kz_ed_fe* r, const kz_ed_fe* a) { kz_ed_fe_mul(r, a, a); }
KZ_MAYBE_UNUSED static void kz_ed_fe_pow(kz_ed_fe* r, const kz_ed_fe* a, const kz_ed_fe* e) {
    kz_ed_fe acc, base;
    int i;
    kz_ed_fe_one(&acc);
    kz_ed_fe_copy(&base, a);
    for (i = 255; i >= 0; i--) {
        uint64_t limb = e->e[i >> 4];
        kz_ed_fe_sqr(&acc, &acc);
        if ((limb >> (i & 15)) & 1u) kz_ed_fe_mul(&acc, &acc, &base);
    }
    kz_ed_fe_copy(r, &acc);
}

typedef struct { kz_ed_fe X, Y, Z, T; } kz_ed_pt;

KZ_MAYBE_UNUSED static void kz_ed_pt_id(kz_ed_pt* p) {
    kz_ed_fe_zero(&p->X); kz_ed_fe_one(&p->Y); kz_ed_fe_one(&p->Z); kz_ed_fe_zero(&p->T);
}
KZ_MAYBE_UNUSED static void kz_ed_pt_add(kz_ed_pt* r, const kz_ed_pt* p, const kz_ed_pt* q) {
    kz_ed_pt o;
    kz_ed_fe a, b, c, d, e, f, g, h, t1, t2;
    kz_ed_fe_sub(&t1, &p->Y, &p->X); kz_ed_fe_sub(&t2, &q->Y, &q->X); kz_ed_fe_mul(&a, &t1, &t2);
    kz_ed_fe_add(&t1, &p->Y, &p->X); kz_ed_fe_add(&t2, &q->Y, &q->X); kz_ed_fe_mul(&b, &t1, &t2);
    kz_ed_fe_mul(&t1, &p->T, &q->T); kz_ed_fe_mul(&c, &t1, &kz_ed_two_d);
    kz_ed_fe_add(&t1, &p->Z, &p->Z); kz_ed_fe_mul(&d, &t1, &q->Z);
    kz_ed_fe_sub(&e, &b, &a); kz_ed_fe_sub(&f, &d, &c); kz_ed_fe_add(&g, &d, &c); kz_ed_fe_add(&h, &b, &a);
    kz_ed_fe_mul(&o.X, &e, &f); kz_ed_fe_mul(&o.Y, &g, &h);
    kz_ed_fe_mul(&o.Z, &f, &g); kz_ed_fe_mul(&o.T, &e, &h);
    *r = o;
}
KZ_MAYBE_UNUSED static void kz_ed_pt_dbl(kz_ed_pt* r, const kz_ed_pt* p) {
    kz_ed_pt o;
    kz_ed_fe a, b, c, d, e, g, ff, h, t1, t2, zz;
    kz_ed_fe_sqr(&a, &p->X); kz_ed_fe_sqr(&b, &p->Y);
    kz_ed_fe_sqr(&t1, &p->Z); kz_ed_fe_add(&c, &t1, &t1);
    kz_ed_fe_zero(&zz); kz_ed_fe_sub(&d, &zz, &a);
    kz_ed_fe_add(&t1, &p->X, &p->Y); kz_ed_fe_sqr(&t2, &t1);
    kz_ed_fe_sub(&t1, &t2, &a); kz_ed_fe_sub(&e, &t1, &b);
    kz_ed_fe_add(&g, &d, &b); kz_ed_fe_sub(&ff, &g, &c); kz_ed_fe_sub(&h, &d, &b);
    kz_ed_fe_mul(&o.X, &e, &ff); kz_ed_fe_mul(&o.Y, &g, &h);
    kz_ed_fe_mul(&o.Z, &ff, &g); kz_ed_fe_mul(&o.T, &e, &h);
    *r = o;
}
KZ_MAYBE_UNUSED static void kz_ed_pt_smul(kz_ed_pt* r, const kz_ed_pt* p, const uint64_t limbs[16]) {
    kz_ed_pt acc, tmp;
    int i;
    kz_ed_pt_id(&acc);
    for (i = 255; i >= 0; i--) {
        uint64_t limb = limbs[i >> 4];
        kz_ed_pt_dbl(&tmp, &acc);
        acc = tmp;
        if ((limb >> (i & 15)) & 1u) { kz_ed_pt_add(&tmp, &acc, p); acc = tmp; }
    }
    *r = acc;
}
KZ_MAYBE_UNUSED static int kz_ed_pt_eq(const kz_ed_pt* p, const kz_ed_pt* q) {
    kz_ed_fe l, r;
    kz_ed_fe_mul(&l, &p->X, &q->Z); kz_ed_fe_mul(&r, &q->X, &p->Z);
    if (!kz_ed_fe_eq(&l, &r)) return 0;
    kz_ed_fe_mul(&l, &p->Y, &q->Z); kz_ed_fe_mul(&r, &q->Y, &p->Z);
    return kz_ed_fe_eq(&l, &r);
}
/* RFC 8032 requires the public key (and R) to be a full-order point: a
 * small-order encoding makes every signature verify as the identity. Clear the
 * cofactor (multiply by 8) and ask whether the result is the identity. */
KZ_MAYBE_UNUSED static int kz_ed_pt_small_order(const kz_ed_pt* p) {
    kz_ed_pt q = *p, t;
    kz_ed_fe zero;
    int i;
    for (i = 0; i < 3; i++) { kz_ed_pt_dbl(&t, &q); q = t; }
    kz_ed_fe_zero(&zero);
    if (!kz_ed_fe_eq(&q.X, &zero)) return 0;
    return kz_ed_fe_eq(&q.Y, &q.Z);
}

KZ_MAYBE_UNUSED static void kz_ed_base(kz_ed_pt* b) {
    static const kz_ed_fe bx = {{54554,36645,11616,51542,42930,38181,51040,26924,56412,64982,57905,49316,21502,52590,14035,8553}};
    static const kz_ed_fe by = {{26200,26214,26214,26214,26214,26214,26214,26214,26214,26214,26214,26214,26214,26214,26214,26214}};
    kz_ed_fe_copy(&b->X, &bx); kz_ed_fe_copy(&b->Y, &by);
    kz_ed_fe_one(&b->Z); kz_ed_fe_mul(&b->T, &bx, &by);
}
KZ_MAYBE_UNUSED static int kz_ed_decode(const uint8_t b[32], kz_ed_pt* out) {
    uint64_t sign = b[31] >> 7;
    kz_ed_fe y, y2, u, v, v3, v7, t, x, chk, negu, one, zero;
    int i, ok = 0;
    kz_ed_fe_zero(&y);
    for (i = 0; i < 16; i++) {
        uint64_t lo = b[i * 2], hi = b[i * 2 + 1];
        if (i == 15) hi &= 127u;
        y.e[i] = lo + hi * 256u;
    }
    if (kz_ed_fe_ge_p(&y)) return 0;
    kz_ed_fe_one(&one); kz_ed_fe_zero(&zero);
    kz_ed_fe_sqr(&y2, &y);
    kz_ed_fe_sub(&u, &y2, &one);
    kz_ed_fe_mul(&v, &kz_ed_d, &y2); kz_ed_fe_add(&v, &v, &one);
    kz_ed_fe_sqr(&v3, &v); kz_ed_fe_mul(&v3, &v3, &v);
    kz_ed_fe_sqr(&v7, &v3); kz_ed_fe_mul(&v7, &v7, &v);
    kz_ed_fe_mul(&t, &u, &v7); kz_ed_fe_pow(&t, &t, &kz_ed_p58);
    kz_ed_fe_mul(&x, &u, &v3); kz_ed_fe_mul(&x, &x, &t);
    kz_ed_fe_sqr(&chk, &x); kz_ed_fe_mul(&chk, &chk, &v);
    if (kz_ed_fe_eq(&chk, &u)) ok = 1;
    if (!ok) {
        kz_ed_fe_sub(&negu, &zero, &u);
        if (kz_ed_fe_eq(&chk, &negu)) {
            kz_ed_fe_mul(&x, &x, &kz_ed_sqrtm1);
            kz_ed_fe_sqr(&chk, &x); kz_ed_fe_mul(&chk, &chk, &v);
            if (kz_ed_fe_eq(&chk, &u)) ok = 1;
        }
    }
    if (!ok) return 0;
    if (kz_ed_fe_is_zero(&x) && sign == 1) return 0;
    if ((x.e[0] & 1u) != sign) kz_ed_fe_sub(&x, &zero, &x);
    kz_ed_fe_copy(&out->X, &x); kz_ed_fe_copy(&out->Y, &y);
    kz_ed_fe_one(&out->Z); kz_ed_fe_mul(&out->T, &x, &y);
    return 1;
}
KZ_MAYBE_UNUSED static void kz_ed_encode(const kz_ed_pt* p, uint8_t out[32]) {
    kz_ed_fe zi, z, x, y;
    int i;
    kz_ed_fe_one(&zi);
    kz_ed_fe_pow(&zi, &p->Z, &kz_ed_pm2);
    kz_ed_fe_mul(&x, &p->X, &zi);
    kz_ed_fe_mul(&y, &p->Y, &zi);
    kz_ed_fe_reduce(&y);
    kz_ed_fe_reduce(&x);
    for (i = 0; i < 16; i++) {
        out[i * 2] = (uint8_t)(y.e[i] & 255u);
        out[i * 2 + 1] = (uint8_t)((y.e[i] >> 8) & 255u);
    }
    out[31] = (uint8_t)((out[31] & 127u) | (uint8_t)((x.e[0] & 1u) << 7));
    z = x;
    (void)z;
}

/* ---- SHA-512, FIPS 180-4 ---------------------------------------------- */
static const uint64_t kz_ed_k[80] = {
    0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL,0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL,0x12835b0145706fbeULL,0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL,0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,0x06ca6351e003826fULL,0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,0x53380d139d95b3dfULL,
    0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL,0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,
    0xca273eceea26619cULL,0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,0x113f9804bef90daeULL,0x1b710b35131c471bULL,
    0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL
};
#define KZ_ED_ROR(x, n) (((x) >> (n)) | ((x) << (64 - (n))))
KZ_MAYBE_UNUSED static void kz_ed_sha512(const uint8_t* msg, size_t len, uint8_t out[64]) {
    uint64_t h[8] = {
        0x6a09e667f3bcc908ULL,0xbb67ae8584caa73bULL,0x3c6ef372fe94f82bULL,0xa54ff53a5f1d36f1ULL,
        0x510e527fade682d1ULL,0x9b05688c2b3e6c1fULL,0x1f83d9abfb41bd6bULL,0x5be0cd19137e2179ULL
    };
    size_t total = ((len + 17 + 127) / 128) * 128;
    uint8_t block[128];
    size_t off;
    for (off = 0; off < total; off += 128) {
        uint64_t w[80];
        size_t i;
        uint64_t a, b, c, d, e, f, g, hh;
        for (i = 0; i < 128; i++) {
            size_t idx = off + i;
            if (idx < len) block[i] = msg[idx];
            else if (idx == len) block[i] = 0x80;
            else if (idx >= total - 16) {
                uint64_t bits_lo = (uint64_t)len * 8u;
                size_t j = idx - (total - 16);
                if (j < 8) block[i] = 0;
                else block[i] = (uint8_t)((bits_lo >> (8u * (15u - j))) & 0xffu);
            } else block[i] = 0;
        }
        for (i = 0; i < 16; i++) {
            int j;
            w[i] = 0;
            for (j = 0; j < 8; j++) w[i] = (w[i] << 8) | (uint64_t)block[i * 8 + (size_t)j];
        }
        for (i = 16; i < 80; i++) {
            uint64_t s0 = KZ_ED_ROR(w[i-15],1) ^ KZ_ED_ROR(w[i-15],8) ^ (w[i-15] >> 7);
            uint64_t s1 = KZ_ED_ROR(w[i-2],19) ^ KZ_ED_ROR(w[i-2],61) ^ (w[i-2] >> 6);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        a = h[0]; b = h[1]; c = h[2]; d = h[3]; e = h[4]; f = h[5]; g = h[6]; hh = h[7];
        for (i = 0; i < 80; i++) {
            uint64_t S1 = KZ_ED_ROR(e,14) ^ KZ_ED_ROR(e,18) ^ KZ_ED_ROR(e,41);
            uint64_t ch = (e & f) ^ ((~e) & g);
            uint64_t temp1 = hh + S1 + ch + kz_ed_k[i] + w[i];
            uint64_t S0 = KZ_ED_ROR(a,28) ^ KZ_ED_ROR(a,34) ^ KZ_ED_ROR(a,39);
            uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint64_t temp2 = S0 + maj;
            hh = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    for (off = 0; off < 8; off++) {
        int j;
        for (j = 0; j < 8; j++) out[off * 8 + (size_t)j] = (uint8_t)((h[off] >> (8 * (7 - j))) & 0xffu);
    }
}

/* ---- scalars mod L, 16 limbs of 16 bits ------------------------------- */
static const uint64_t kz_ed_l[16] = {54253,23797,25370,22546,40150,41719,63966,5342,0,0,0,0,0,0,0,4096};

KZ_MAYBE_UNUSED static int kz_ed_scalar_ge(const uint64_t x[16], const uint64_t y[16]) {
    int i;
    for (i = 15; i >= 0; i--) {
        if (x[i] > y[i]) return 1;
        if (x[i] < y[i]) return 0;
    }
    return 1;
}
KZ_MAYBE_UNUSED static void kz_ed_scalar_sub(uint64_t x[16], const uint64_t y[16]) {
    uint64_t borrow = 0;
    int i;
    for (i = 0; i < 16; i++) {
        uint64_t yi = y[i];
        if (x[i] >= yi + borrow) { x[i] = x[i] - yi - borrow; borrow = 0; }
        else { x[i] = x[i] + 65536u - yi - borrow; borrow = 1; }
    }
}
KZ_MAYBE_UNUSED static void kz_ed_scalar_bytes(const uint8_t b[32], uint64_t out[16]) {
    int i;
    for (i = 0; i < 16; i++) out[i] = (uint64_t)b[i * 2] + (uint64_t)b[i * 2 + 1] * 256u;
}
KZ_MAYBE_UNUSED static void kz_ed_scalar_to_bytes(const uint64_t in[16], uint8_t b[32]) {
    int i;
    for (i = 0; i < 16; i++) { b[i * 2] = (uint8_t)(in[i] & 255u); b[i * 2 + 1] = (uint8_t)((in[i] >> 8) & 255u); }
}
KZ_MAYBE_UNUSED static void kz_ed_scalar_hash(const uint8_t hsh[64], uint64_t out[16]) {
    int i, k;
    for (i = 0; i < 16; i++) out[i] = 0;
    for (i = 511; i >= 0; i--) {
        uint64_t c = 0;
        uint64_t bitv = (uint64_t)((hsh[i >> 3] >> (i & 7)) & 1);
        for (k = 0; k < 16; k++) {
            uint64_t v = out[k] * 2u + c;
            out[k] = v & 65535u;
            c = v >> 16;
        }
        c = bitv;
        for (k = 0; k < 16 && c; k++) {
            uint64_t v = out[k] + c;
            out[k] = v & 65535u;
            c = v >> 16;
        }
        if (kz_ed_scalar_ge(out, kz_ed_l)) kz_ed_scalar_sub(out, kz_ed_l);
    }
}
KZ_MAYBE_UNUSED static void kz_ed_scalar_add(uint64_t r[16], const uint64_t a[16], const uint64_t b[16]) {
    uint64_t c = 0;
    int i;
    for (i = 0; i < 16; i++) {
        uint64_t v = a[i] + b[i] + c;
        r[i] = v & 65535u;
        c = v >> 16;
    }
    if (c || kz_ed_scalar_ge(r, kz_ed_l)) kz_ed_scalar_sub(r, kz_ed_l);
}
KZ_MAYBE_UNUSED static void kz_ed_scalar_mul(uint64_t r[16], const uint64_t a[16], const uint64_t b[16]) {
    uint64_t acc[16];
    int i, k;
    for (k = 0; k < 16; k++) acc[k] = 0;
    for (i = 255; i >= 0; i--) {
        uint64_t c = 0;
        for (k = 0; k < 16; k++) {
            uint64_t v = acc[k] * 2u + c;
            acc[k] = v & 65535u;
            c = v >> 16;
        }
        if (c || kz_ed_scalar_ge(acc, kz_ed_l)) kz_ed_scalar_sub(acc, kz_ed_l);
        if ((b[i >> 4] >> (i & 15)) & 1u) {
            uint64_t nxt[16];
            kz_ed_scalar_add(nxt, acc, a);
            for (k = 0; k < 16; k++) acc[k] = nxt[k];
        }
    }
    for (k = 0; k < 16; k++) r[k] = acc[k];
}

/* RFC 8032 section 5.1.7 verification. Returns 1 when the 64-byte signature
 * verifies over msg under the 32-byte public key, 0 otherwise. */
KZ_MAYBE_UNUSED static int kz_ed_ed25519_public_key(const uint8_t seed[32], uint8_t pk[32]) {
    uint8_t h[64], ab[32];
    uint64_t a[16];
    kz_ed_pt base, A;
    kz_ed_sha512(seed, 32, h);
    memcpy(ab, h, 32);
    ab[0] &= 248u; ab[31] &= 63u; ab[31] |= 64u;
    kz_ed_scalar_bytes(ab, a);
    kz_ed_base(&base);
    kz_ed_pt_smul(&A, &base, a);
    kz_ed_encode(&A, pk);
    return 1;
}

KZ_MAYBE_UNUSED static int kz_ed_ed25519_verify(const uint8_t pk[32], const uint8_t* msg, size_t msglen, const uint8_t sig[64]) {
    kz_ed_pt a_dec, r_dec, base, sB, kA, rhs;
    uint64_t s[16], k[16];
    uint8_t hashbuf[64];
    uint8_t* buf = (uint8_t*)malloc(64u + (msglen ? msglen : 1u));
    if (buf == NULL) return 0;
    if (!kz_ed_decode(pk, &a_dec)) { free(buf); return 0; }
    if (!kz_ed_decode(sig, &r_dec)) { free(buf); return 0; }
    if (kz_ed_pt_small_order(&a_dec)) { free(buf); return 0; }
    if (kz_ed_pt_small_order(&r_dec)) { free(buf); return 0; }
    kz_ed_scalar_bytes(sig + 32, s);
    if (kz_ed_scalar_ge(s, kz_ed_l)) { free(buf); return 0; }
    memcpy(buf, sig, 32);
    memcpy(buf + 32, pk, 32);
    if (msglen) memcpy(buf + 64, msg, msglen);
    kz_ed_sha512(buf, 64 + msglen, hashbuf);
    free(buf);
    kz_ed_scalar_hash(hashbuf, k);
    kz_ed_base(&base);
    kz_ed_pt_smul(&sB, &base, s);
    kz_ed_pt_smul(&kA, &a_dec, k);
    kz_ed_pt_add(&rhs, &r_dec, &kA);
    return kz_ed_pt_eq(&sB, &rhs);
}

/* RFC 8032 deterministic signing with a 32-byte seed. */
KZ_MAYBE_UNUSED static void kz_ed_ed25519_sign_seed(const uint8_t seed[32], const uint8_t* msg, size_t msglen, uint8_t sig[64]) {
    uint8_t h[64], kb[64], kb2[64], pkb[32], rbytes[32], sb[32], ab[32];
    uint64_t a[16], r[16], k[16], ka[16], S[16];
    kz_ed_pt base, A, R;
    uint8_t* buf;
    size_t need = ((msglen > 32u) ? 64u : 32u) + msglen + 1u;
    buf = (uint8_t*)malloc(need);
    if (buf == NULL) {
        memset(sig, 0, 64);
        return;
    }
    kz_ed_sha512(seed, 32, h);
    memcpy(ab, h, 32);
    ab[0] &= 248u; ab[31] &= 63u; ab[31] |= 64u;
    kz_ed_scalar_bytes(ab, a);
    kz_ed_base(&base);
    kz_ed_pt_smul(&A, &base, a);
    kz_ed_encode(&A, pkb);
    memcpy(buf, h + 32, 32);
    if (msglen) memcpy(buf + 32, msg, msglen);
    kz_ed_sha512(buf, 32 + msglen, kb);
    kz_ed_scalar_hash(kb, r);
    kz_ed_pt_smul(&R, &base, r);
    kz_ed_encode(&R, rbytes);
    memcpy(buf, rbytes, 32);
    memcpy(buf + 32, pkb, 32);
    if (msglen) memcpy(buf + 64, msg, msglen);
    kz_ed_sha512(buf, 64 + msglen, kb2);
    free(buf);
    kz_ed_scalar_hash(kb2, k);
    kz_ed_scalar_mul(ka, k, a);
    kz_ed_scalar_add(S, ka, r);
    kz_ed_scalar_to_bytes(S, sb);
    memcpy(sig, rbytes, 32);
    memcpy(sig + 32, sb, 32);
}


#endif /* KAZE_ED25519_H */
