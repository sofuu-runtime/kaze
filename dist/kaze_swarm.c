/* kaze_swarm.c -- the swarm capability's authenticated mesh host.
 *
 * Included into an emitted program's translation unit when the program is built
 * with -DKAZE_SWARM_LINK. Without the define every swarm call site fails closed
 * with E_CAP_MISSING, so a normal build can never join a mesh silently.
 *
 * Selection is explicit and labelled, like the SITL link:
 *   KAZE_SWARM_ID          this node's id (1..255, required)
 *   KAZE_SWARM_PORT        UDP port shared by the mesh (default 14899)
 *   KAZE_SWARM_GROUP       multicast group (default 239.255.42.99)
 *   KAZE_SWARM_IF          multicast interface address (default 127.0.0.1 for
 *                          local multi-instance runs; set a LAN/radio address on hardware)
 *   KAZE_SWARM_MODE        "multicast" (default) or "unicast"
 *   KAZE_SWARM_PEER        host:port of the next hop in unicast mode
 *   KAZE_SWARM_KEY_<id>    hex Ed25519 public key of node <id> (required for
 *                          every authorized peer, including this node)
 *   KAZE_SWARM_SK_<id>     hex 32-byte Ed25519 seed for this node; without it
 *                          frames are sent unsigned and peers reject them
 *   KAZE_SWARM_LEASE_MS    liveness lease in milliseconds (default 2500)
 *   KAZE_SWARM_QUORUM      minimum live nodes including self (default 2)
 *   KAZE_SWARM_BOOT        boot generation (default 1; a peer's higher boot wins)
 *   KAZE_SWARM_DEBUG       print mesh events to stderr
 *
 * What the mesh does:
 *   - one UDP socket per node on a shared port joined to a multicast group (or a
 *     unicast peer), so 4+ vehicle processes talk with no broker;
 *   - every frame carries a header, a per-node sequence number, a boot
 *     generation, a monotonic timestamp and a position, signed with Ed25519 over
 *     the whole body. The signature is verified against the node's configured
 *     public key with a self-contained Ed25519 verifier (RFC 8032 section 5.1.7).
 *     A frame that does not verify, is truncated, malformed, from an unknown
 *     node, or is a replay of an old sequence is rejected; the auth failures
 *     raise E_KAZE_SWARM_AUTH, and nothing unauthenticated is applied to the
 *     liveness table, the pose table or the mailbox;
 *   - a monotonic liveness table keyed by node id. A peer is live only while its
 *     last *authenticated* frame is inside the lease measured on the receiver's
 *     monotonic clock; a replayed frame cannot revive a dead peer because its
 *     sequence is not newer than the highest seen. A restarted peer is accepted
 *     only with a higher boot generation;
 *   - a bounded rendezvous barrier swarm_wait_for_peers(count, timeout_ms) with a
 *     monotonic deadline; a timeout raises E_KAZE_SWARM_QUORUM_LOST;
 *   - deterministic Raft-lite leader election: among the live authorized nodes
 *     the lowest id leads; below quorum any election raises
 *     E_KAZE_SWARM_QUORUM_LOST instead of pretending to be alone. The leader is
 *     a pure function of the authenticated live set, so every node with the same
 *     view agrees.
 *
 * Nothing in this file allocates: the tables, frame buffers and signing buffers
 * are static, so it compiles with -DKAZE_NO_HEAP and -pedantic -Wall -Wextra
 * -Werror. Verification and signing are self-contained C99; no external library.
 */
#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define KZ_SW_MAX_NODES 32
#define KZ_SW_FRAME_MAX 256
#define KZ_SW_MAILBOX 8
#define KZ_SW_PAYLOAD_MAX 160
#define KZ_SW_BODY_MAX 206

#define KZ_SW_MAGIC 0x4B5A534Du /* "KZSM" */

typedef struct {
    int used;
    int id;
    int boot;
    uint32_t seq;
    double last_seen;          /* receiver monotonic ms of the last valid frame */
    double lat, lon, alt;      /* reported position */
    int distance_known;
    double dist;
    uint32_t last_delivered;
    int pending_count;
    char pending[KZ_SW_MAILBOX][KZ_SW_PAYLOAD_MAX];
    double pending_at[KZ_SW_MAILBOX];
    uint32_t pending_seq[KZ_SW_MAILBOX];
    char last_payload[KZ_SW_PAYLOAD_MAX];
} KzSwPeer;

typedef struct {
    int ready;
    int sock;
    int id;
    int boot;
    uint32_t seq;
    double started_ms;
    double last_announce_ms;
    double lease_ms;
    double ttl_ms;
    int quorum;
    int mode_unicast;
    struct sockaddr_in group;
    struct sockaddr_in peer;
    int have_peer;
    uint8_t keys[KZ_SW_MAX_NODES + 1][32];
    int key_set[KZ_SW_MAX_NODES + 1];
    uint8_t my_seed[32];
    int have_seed;
    double px, py, pz;
    KzSwPeer peers[KZ_SW_MAX_NODES];
    uint8_t buf[1024];
    uint8_t out[KZ_SW_FRAME_MAX];
    int announced;
    int rejected;
    int auth_failures;
} KzSwState;

static KzSwState kz_sw;

/* ---- monotonic time --------------------------------------------------- */
KZ_MAYBE_UNUSED static double kz_sw_now_ms(void) {
    struct timespec ts;
#if defined(CLOCK_MONOTONIC)
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
#else
    {
        struct timeval tv;
        if (gettimeofday(&tv, NULL) == 0)
            return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1e3;
    }
#endif
    return 0.0;
}

KZ_MAYBE_UNUSED static void kz_sw_fail(const char* code, const char* detail) {
    fprintf(stderr, "%s: %s\n", code, detail ? detail : "");
    KZ_EXIT(70);
}

KZ_MAYBE_UNUSED static long kz_sw_env_l(const char* name, long dflt) {
    const char* v = getenv(name);
    char* end = NULL;
    long n;
    if (v == NULL || v[0] == '\0') return dflt;
    n = strtol(v, &end, 10);
    if (end == v) return dflt;
    return n;
}

KZ_MAYBE_UNUSED static double kz_sw_arg(KzValue v, double dflt) {
    if (v.kind == KZ_VAL_NUM) return (double)v.as.number;
    if (v.kind == KZ_VAL_STR && v.as.str.data) {
        char* end = NULL;
        double d = strtod(v.as.str.data, &end);
        if (end != v.as.str.data && end && *end == '\0') return d;
    }
    return dflt;
}

KZ_MAYBE_UNUSED static int kz_sw_hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
KZ_MAYBE_UNUSED static int kz_sw_from_hex(const char* hex, uint8_t* out, int n) {
    int i;
    if (hex == NULL) return 0;
    for (i = 0; i < n; i++) {
        int hi = kz_sw_hexval(hex[i * 2]);
        int lo = kz_sw_hexval(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return 0;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return hex[n * 2] == '\0';
}
KZ_MAYBE_UNUSED static void kz_sw_to_hex(const uint8_t* in, int n, char* out) {
    static const char* d = "0123456789abcdef";
    int i;
    for (i = 0; i < n; i++) { out[i * 2] = d[(in[i] >> 4) & 15]; out[i * 2 + 1] = d[in[i] & 15]; }
    out[n * 2] = '\0';
}

/* ---- field arithmetic: 16 limbs of 16 bits, GF(2^255 - 19) ------------ */
typedef struct { uint64_t e[16]; } kz_sw_fe;

static const kz_sw_fe kz_sw_d = {{30883,4953,19914,30187,55467,16705,2637,112,59544,30585,16505,36039,65139,11119,27886,20995}};
static const kz_sw_fe kz_sw_two_d = {{61785,9906,39828,60374,45398,33411,5274,224,53552,61171,33010,6542,64743,22239,55772,9222}};
static const kz_sw_fe kz_sw_sqrtm1 = {{41136,18958,6951,50414,58488,44335,6150,12099,55207,15867,153,11085,57099,20417,9344,11139}};
static const kz_sw_fe kz_sw_p58 = {{65533,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,4095}};
static const kz_sw_fe kz_sw_pm2 = {{65515,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,32767}};

KZ_MAYBE_UNUSED static void kz_sw_fe_zero(kz_sw_fe* r) { int i; for (i = 0; i < 16; i++) r->e[i] = 0; }
KZ_MAYBE_UNUSED static void kz_sw_fe_one(kz_sw_fe* r) { kz_sw_fe_zero(r); r->e[0] = 1; }
KZ_MAYBE_UNUSED static void kz_sw_fe_copy(kz_sw_fe* r, const kz_sw_fe* a) { int i; for (i = 0; i < 16; i++) r->e[i] = a->e[i]; }
KZ_MAYBE_UNUSED static int kz_sw_fe_eq(const kz_sw_fe* a, const kz_sw_fe* b) {
    int i; for (i = 0; i < 16; i++) if (a->e[i] != b->e[i]) return 0; return 1;
}
KZ_MAYBE_UNUSED static int kz_sw_fe_is_zero(const kz_sw_fe* a) {
    int i; for (i = 0; i < 16; i++) if (a->e[i] != 0) return 0; return 1;
}
KZ_MAYBE_UNUSED static uint64_t kz_sw_p_limb(int i) { return i == 15 ? 32767u : (i == 0 ? 65517u : 65535u); }
KZ_MAYBE_UNUSED static int kz_sw_fe_ge_p(const kz_sw_fe* a) {
    int i;
    for (i = 15; i >= 0; i--) {
        if (a->e[i] > kz_sw_p_limb(i)) return 1;
        if (a->e[i] < kz_sw_p_limb(i)) return 0;
    }
    return 1;
}
KZ_MAYBE_UNUSED static void kz_sw_fe_reduce(kz_sw_fe* x) {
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
        if (!kz_sw_fe_ge_p(x)) break;
        {
            uint64_t borrow = 0;
            for (i = 0; i < 16; i++) {
                uint64_t pl = kz_sw_p_limb(i);
                uint64_t v = x->e[i] + 65536u - pl - borrow;
                if (x->e[i] < pl + borrow) borrow = 1; else borrow = 0;
                x->e[i] = v & 65535u;
            }
        }
        guard++;
    }
}
KZ_MAYBE_UNUSED static void kz_sw_fe_add(kz_sw_fe* r, const kz_sw_fe* a, const kz_sw_fe* b) {
    int i;
    for (i = 0; i < 16; i++) r->e[i] = a->e[i] + b->e[i];
    kz_sw_fe_reduce(r);
}
KZ_MAYBE_UNUSED static void kz_sw_fe_sub(kz_sw_fe* r, const kz_sw_fe* a, const kz_sw_fe* b) {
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
            uint64_t v = r->e[i] + kz_sw_p_limb(i) + carry;
            r->e[i] = v & 65535u;
            carry = v >> 16;
        }
    }
    kz_sw_fe_reduce(r);
}
KZ_MAYBE_UNUSED static void kz_sw_fe_mul(kz_sw_fe* r, const kz_sw_fe* a, const kz_sw_fe* b) {
    uint64_t t[31];
    kz_sw_fe u;
    int m, i, q;
    for (m = 0; m < 31; m++) t[m] = 0;
    for (m = 0; m < 31; m++) {
        for (i = 0; i < 16; i++) {
            int j = m - i;
            if (j >= 0 && j < 16) t[m] += a->e[i] * b->e[j];
        }
    }
    for (q = 0; q < 16; q++) u.e[q] = t[q] + (q < 15 ? 38u * t[q + 16] : 0u);
    kz_sw_fe_reduce(&u);
    kz_sw_fe_copy(r, &u);
}
KZ_MAYBE_UNUSED static void kz_sw_fe_sqr(kz_sw_fe* r, const kz_sw_fe* a) { kz_sw_fe_mul(r, a, a); }
KZ_MAYBE_UNUSED static void kz_sw_fe_pow(kz_sw_fe* r, const kz_sw_fe* a, const kz_sw_fe* e) {
    kz_sw_fe acc, base;
    int i;
    kz_sw_fe_one(&acc);
    kz_sw_fe_copy(&base, a);
    for (i = 255; i >= 0; i--) {
        uint64_t limb = e->e[i >> 4];
        kz_sw_fe_sqr(&acc, &acc);
        if ((limb >> (i & 15)) & 1u) kz_sw_fe_mul(&acc, &acc, &base);
    }
    kz_sw_fe_copy(r, &acc);
}

typedef struct { kz_sw_fe X, Y, Z, T; } kz_sw_pt;

KZ_MAYBE_UNUSED static void kz_sw_pt_id(kz_sw_pt* p) {
    kz_sw_fe_zero(&p->X); kz_sw_fe_one(&p->Y); kz_sw_fe_one(&p->Z); kz_sw_fe_zero(&p->T);
}
KZ_MAYBE_UNUSED static void kz_sw_pt_add(kz_sw_pt* r, const kz_sw_pt* p, const kz_sw_pt* q) {
    kz_sw_pt o;
    kz_sw_fe a, b, c, d, e, f, g, h, t1, t2;
    kz_sw_fe_sub(&t1, &p->Y, &p->X); kz_sw_fe_sub(&t2, &q->Y, &q->X); kz_sw_fe_mul(&a, &t1, &t2);
    kz_sw_fe_add(&t1, &p->Y, &p->X); kz_sw_fe_add(&t2, &q->Y, &q->X); kz_sw_fe_mul(&b, &t1, &t2);
    kz_sw_fe_mul(&t1, &p->T, &q->T); kz_sw_fe_mul(&c, &t1, &kz_sw_two_d);
    kz_sw_fe_add(&t1, &p->Z, &p->Z); kz_sw_fe_mul(&d, &t1, &q->Z);
    kz_sw_fe_sub(&e, &b, &a); kz_sw_fe_sub(&f, &d, &c); kz_sw_fe_add(&g, &d, &c); kz_sw_fe_add(&h, &b, &a);
    kz_sw_fe_mul(&o.X, &e, &f); kz_sw_fe_mul(&o.Y, &g, &h);
    kz_sw_fe_mul(&o.Z, &f, &g); kz_sw_fe_mul(&o.T, &e, &h);
    *r = o;
}
KZ_MAYBE_UNUSED static void kz_sw_pt_dbl(kz_sw_pt* r, const kz_sw_pt* p) {
    kz_sw_pt o;
    kz_sw_fe a, b, c, d, e, g, ff, h, t1, t2, zz;
    kz_sw_fe_sqr(&a, &p->X); kz_sw_fe_sqr(&b, &p->Y);
    kz_sw_fe_sqr(&t1, &p->Z); kz_sw_fe_add(&c, &t1, &t1);
    kz_sw_fe_zero(&zz); kz_sw_fe_sub(&d, &zz, &a);
    kz_sw_fe_add(&t1, &p->X, &p->Y); kz_sw_fe_sqr(&t2, &t1);
    kz_sw_fe_sub(&t1, &t2, &a); kz_sw_fe_sub(&e, &t1, &b);
    kz_sw_fe_add(&g, &d, &b); kz_sw_fe_sub(&ff, &g, &c); kz_sw_fe_sub(&h, &d, &b);
    kz_sw_fe_mul(&o.X, &e, &ff); kz_sw_fe_mul(&o.Y, &g, &h);
    kz_sw_fe_mul(&o.Z, &ff, &g); kz_sw_fe_mul(&o.T, &e, &h);
    *r = o;
}
KZ_MAYBE_UNUSED static void kz_sw_pt_smul(kz_sw_pt* r, const kz_sw_pt* p, const uint64_t limbs[16]) {
    kz_sw_pt acc, tmp;
    int i;
    kz_sw_pt_id(&acc);
    for (i = 255; i >= 0; i--) {
        uint64_t limb = limbs[i >> 4];
        kz_sw_pt_dbl(&tmp, &acc);
        acc = tmp;
        if ((limb >> (i & 15)) & 1u) { kz_sw_pt_add(&tmp, &acc, p); acc = tmp; }
    }
    *r = acc;
}
KZ_MAYBE_UNUSED static int kz_sw_pt_eq(const kz_sw_pt* p, const kz_sw_pt* q) {
    kz_sw_fe l, r;
    kz_sw_fe_mul(&l, &p->X, &q->Z); kz_sw_fe_mul(&r, &q->X, &p->Z);
    if (!kz_sw_fe_eq(&l, &r)) return 0;
    kz_sw_fe_mul(&l, &p->Y, &q->Z); kz_sw_fe_mul(&r, &q->Y, &p->Z);
    return kz_sw_fe_eq(&l, &r);
}
/* RFC 8032 requires the public key (and R) to be a full-order point: a
 * small-order encoding makes every signature verify as the identity. Clear the
 * cofactor (multiply by 8) and ask whether the result is the identity. */
KZ_MAYBE_UNUSED static int kz_sw_pt_small_order(const kz_sw_pt* p) {
    kz_sw_pt q = *p, t;
    kz_sw_fe zero;
    int i;
    for (i = 0; i < 3; i++) { kz_sw_pt_dbl(&t, &q); q = t; }
    kz_sw_fe_zero(&zero);
    if (!kz_sw_fe_eq(&q.X, &zero)) return 0;
    return kz_sw_fe_eq(&q.Y, &q.Z);
}

KZ_MAYBE_UNUSED static void kz_sw_base(kz_sw_pt* b) {
    static const kz_sw_fe bx = {{54554,36645,11616,51542,42930,38181,51040,26924,56412,64982,57905,49316,21502,52590,14035,8553}};
    static const kz_sw_fe by = {{26200,26214,26214,26214,26214,26214,26214,26214,26214,26214,26214,26214,26214,26214,26214,26214}};
    kz_sw_fe_copy(&b->X, &bx); kz_sw_fe_copy(&b->Y, &by);
    kz_sw_fe_one(&b->Z); kz_sw_fe_mul(&b->T, &bx, &by);
}
KZ_MAYBE_UNUSED static int kz_sw_decode(const uint8_t b[32], kz_sw_pt* out) {
    uint64_t sign = b[31] >> 7;
    kz_sw_fe y, y2, u, v, v3, v7, t, x, chk, negu, one, zero;
    int i, ok = 0;
    kz_sw_fe_zero(&y);
    for (i = 0; i < 16; i++) {
        uint64_t lo = b[i * 2], hi = b[i * 2 + 1];
        if (i == 15) hi &= 127u;
        y.e[i] = lo + hi * 256u;
    }
    if (kz_sw_fe_ge_p(&y)) return 0;
    kz_sw_fe_one(&one); kz_sw_fe_zero(&zero);
    kz_sw_fe_sqr(&y2, &y);
    kz_sw_fe_sub(&u, &y2, &one);
    kz_sw_fe_mul(&v, &kz_sw_d, &y2); kz_sw_fe_add(&v, &v, &one);
    kz_sw_fe_sqr(&v3, &v); kz_sw_fe_mul(&v3, &v3, &v);
    kz_sw_fe_sqr(&v7, &v3); kz_sw_fe_mul(&v7, &v7, &v);
    kz_sw_fe_mul(&t, &u, &v7); kz_sw_fe_pow(&t, &t, &kz_sw_p58);
    kz_sw_fe_mul(&x, &u, &v3); kz_sw_fe_mul(&x, &x, &t);
    kz_sw_fe_sqr(&chk, &x); kz_sw_fe_mul(&chk, &chk, &v);
    if (kz_sw_fe_eq(&chk, &u)) ok = 1;
    if (!ok) {
        kz_sw_fe_sub(&negu, &zero, &u);
        if (kz_sw_fe_eq(&chk, &negu)) {
            kz_sw_fe_mul(&x, &x, &kz_sw_sqrtm1);
            kz_sw_fe_sqr(&chk, &x); kz_sw_fe_mul(&chk, &chk, &v);
            if (kz_sw_fe_eq(&chk, &u)) ok = 1;
        }
    }
    if (!ok) return 0;
    if (kz_sw_fe_is_zero(&x) && sign == 1) return 0;
    if ((x.e[0] & 1u) != sign) kz_sw_fe_sub(&x, &zero, &x);
    kz_sw_fe_copy(&out->X, &x); kz_sw_fe_copy(&out->Y, &y);
    kz_sw_fe_one(&out->Z); kz_sw_fe_mul(&out->T, &x, &y);
    return 1;
}
KZ_MAYBE_UNUSED static void kz_sw_encode(const kz_sw_pt* p, uint8_t out[32]) {
    kz_sw_fe zi, z, x, y;
    int i;
    kz_sw_fe_one(&zi);
    kz_sw_fe_pow(&zi, &p->Z, &kz_sw_pm2);
    kz_sw_fe_mul(&x, &p->X, &zi);
    kz_sw_fe_mul(&y, &p->Y, &zi);
    kz_sw_fe_reduce(&y);
    kz_sw_fe_reduce(&x);
    for (i = 0; i < 16; i++) {
        out[i * 2] = (uint8_t)(y.e[i] & 255u);
        out[i * 2 + 1] = (uint8_t)((y.e[i] >> 8) & 255u);
    }
    out[31] = (uint8_t)((out[31] & 127u) | (uint8_t)((x.e[0] & 1u) << 7));
    z = x;
    (void)z;
}

/* ---- SHA-512, FIPS 180-4 ---------------------------------------------- */
static const uint64_t kz_sw_k[80] = {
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
#define KZ_SW_ROR(x, n) (((x) >> (n)) | ((x) << (64 - (n))))
KZ_MAYBE_UNUSED static void kz_sw_sha512(const uint8_t* msg, size_t len, uint8_t out[64]) {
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
            uint64_t s0 = KZ_SW_ROR(w[i-15],1) ^ KZ_SW_ROR(w[i-15],8) ^ (w[i-15] >> 7);
            uint64_t s1 = KZ_SW_ROR(w[i-2],19) ^ KZ_SW_ROR(w[i-2],61) ^ (w[i-2] >> 6);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        a = h[0]; b = h[1]; c = h[2]; d = h[3]; e = h[4]; f = h[5]; g = h[6]; hh = h[7];
        for (i = 0; i < 80; i++) {
            uint64_t S1 = KZ_SW_ROR(e,14) ^ KZ_SW_ROR(e,18) ^ KZ_SW_ROR(e,41);
            uint64_t ch = (e & f) ^ ((~e) & g);
            uint64_t temp1 = hh + S1 + ch + kz_sw_k[i] + w[i];
            uint64_t S0 = KZ_SW_ROR(a,28) ^ KZ_SW_ROR(a,34) ^ KZ_SW_ROR(a,39);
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
static const uint64_t kz_sw_l[16] = {54253,23797,25370,22546,40150,41719,63966,5342,0,0,0,0,0,0,0,4096};

KZ_MAYBE_UNUSED static int kz_sw_scalar_ge(const uint64_t x[16], const uint64_t y[16]) {
    int i;
    for (i = 15; i >= 0; i--) {
        if (x[i] > y[i]) return 1;
        if (x[i] < y[i]) return 0;
    }
    return 1;
}
KZ_MAYBE_UNUSED static void kz_sw_scalar_sub(uint64_t x[16], const uint64_t y[16]) {
    uint64_t borrow = 0;
    int i;
    for (i = 0; i < 16; i++) {
        uint64_t yi = y[i];
        if (x[i] >= yi + borrow) { x[i] = x[i] - yi - borrow; borrow = 0; }
        else { x[i] = x[i] + 65536u - yi - borrow; borrow = 1; }
    }
}
KZ_MAYBE_UNUSED static void kz_sw_scalar_bytes(const uint8_t b[32], uint64_t out[16]) {
    int i;
    for (i = 0; i < 16; i++) out[i] = (uint64_t)b[i * 2] + (uint64_t)b[i * 2 + 1] * 256u;
}
KZ_MAYBE_UNUSED static void kz_sw_scalar_to_bytes(const uint64_t in[16], uint8_t b[32]) {
    int i;
    for (i = 0; i < 16; i++) { b[i * 2] = (uint8_t)(in[i] & 255u); b[i * 2 + 1] = (uint8_t)((in[i] >> 8) & 255u); }
}
KZ_MAYBE_UNUSED static void kz_sw_scalar_hash(const uint8_t hsh[64], uint64_t out[16]) {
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
        if (kz_sw_scalar_ge(out, kz_sw_l)) kz_sw_scalar_sub(out, kz_sw_l);
    }
}
KZ_MAYBE_UNUSED static void kz_sw_scalar_add(uint64_t r[16], const uint64_t a[16], const uint64_t b[16]) {
    uint64_t c = 0;
    int i;
    for (i = 0; i < 16; i++) {
        uint64_t v = a[i] + b[i] + c;
        r[i] = v & 65535u;
        c = v >> 16;
    }
    if (c || kz_sw_scalar_ge(r, kz_sw_l)) kz_sw_scalar_sub(r, kz_sw_l);
}
KZ_MAYBE_UNUSED static void kz_sw_scalar_mul(uint64_t r[16], const uint64_t a[16], const uint64_t b[16]) {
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
        if (c || kz_sw_scalar_ge(acc, kz_sw_l)) kz_sw_scalar_sub(acc, kz_sw_l);
        if ((b[i >> 4] >> (i & 15)) & 1u) {
            uint64_t nxt[16];
            kz_sw_scalar_add(nxt, acc, a);
            for (k = 0; k < 16; k++) acc[k] = nxt[k];
        }
    }
    for (k = 0; k < 16; k++) r[k] = acc[k];
}

/* RFC 8032 section 5.1.7 verification. Returns 1 when the 64-byte signature
 * verifies over msg under the 32-byte public key, 0 otherwise. */
KZ_MAYBE_UNUSED static int kz_sw_ed25519_verify(const uint8_t pk[32], const uint8_t* msg, size_t msglen, const uint8_t sig[64]) {
    kz_sw_pt a_dec, r_dec, base, sB, kA, rhs;
    uint64_t s[16], k[16];
    uint8_t hashbuf[64];
    uint8_t mbuf[64 + KZ_SW_BODY_MAX];
    if (msglen > KZ_SW_BODY_MAX) return 0;
    if (!kz_sw_decode(pk, &a_dec)) return 0;
    if (!kz_sw_decode(sig, &r_dec)) return 0;
    if (kz_sw_pt_small_order(&a_dec)) return 0;
    if (kz_sw_pt_small_order(&r_dec)) return 0;
    kz_sw_scalar_bytes(sig + 32, s);
    if (kz_sw_scalar_ge(s, kz_sw_l)) return 0;
    memcpy(mbuf, sig, 32);
    memcpy(mbuf + 32, pk, 32);
    if (msglen) memcpy(mbuf + 64, msg, msglen);
    kz_sw_sha512(mbuf, 64 + msglen, hashbuf);
    kz_sw_scalar_hash(hashbuf, k);
    kz_sw_base(&base);
    kz_sw_pt_smul(&sB, &base, s);
    kz_sw_pt_smul(&kA, &a_dec, k);
    kz_sw_pt_add(&rhs, &r_dec, &kA);
    return kz_sw_pt_eq(&sB, &rhs);
}

/* RFC 8032 deterministic signing with a 32-byte seed; used by the host mesh for
 * test/deployment nodes whose seed is supplied explicitly. Kaze programs never
 * hold secret keys (lib/ed25519.kaze is verification only). */
KZ_MAYBE_UNUSED static void kz_sw_ed25519_sign_seed(const uint8_t seed[32], const uint8_t* msg, size_t msglen, uint8_t sig[64]) {
    uint8_t h[64], rbuf[32 + KZ_SW_BODY_MAX], kb[64 + KZ_SW_BODY_MAX], pkb[32], rbytes[32], sb[32], ab[32];
    uint64_t a[16], r[16], k[16], ka[16], S[16];
    kz_sw_pt base, A, R;
    kz_sw_sha512(seed, 32, h);
    memcpy(ab, h, 32);
    ab[0] &= 248u; ab[31] &= 63u; ab[31] |= 64u;
    kz_sw_scalar_bytes(ab, a);
    kz_sw_base(&base);
    kz_sw_pt_smul(&A, &base, a);
    kz_sw_encode(&A, pkb);
    memcpy(rbuf, h + 32, 32);
    if (msglen) memcpy(rbuf + 32, msg, msglen);
    kz_sw_sha512(rbuf, 32 + msglen, kb);
    kz_sw_scalar_hash(kb, r);
    kz_sw_pt_smul(&R, &base, r);
    kz_sw_encode(&R, rbytes);
    memcpy(kb, rbytes, 32);
    memcpy(kb + 32, pkb, 32);
    if (msglen) memcpy(kb + 64, msg, msglen);
    kz_sw_sha512(kb, 64 + msglen, rbuf);
    kz_sw_scalar_hash(rbuf, k);
    kz_sw_scalar_mul(ka, k, a);
    kz_sw_scalar_add(S, ka, r);
    kz_sw_scalar_to_bytes(S, sb);
    memcpy(sig, rbytes, 32);
    memcpy(sig + 32, sb, 32);
}

/* ---- keys ------------------------------------------------------------- */
KZ_MAYBE_UNUSED static int kz_sw_load_key(int id, uint8_t* out) {
    char name[48];
    const char* v;
    if (id < 1 || id > KZ_SW_MAX_NODES) return 0;
    snprintf(name, sizeof name, "KAZE_SWARM_KEY_%d", id);
    v = getenv(name);
    if (v == NULL || v[0] == '\0') return 0;
    return kz_sw_from_hex(v, out, 32);
}
KZ_MAYBE_UNUSED static int kz_sw_key_for(int id) {
    if (id < 1 || id > KZ_SW_MAX_NODES) return 0;
    if (!kz_sw.key_set[id]) {
        uint8_t k[32];
        if (kz_sw_load_key(id, k)) {
            memcpy(kz_sw.keys[id], k, 32);
            kz_sw.key_set[id] = 1;
        }
    }
    return kz_sw.key_set[id];
}
KZ_MAYBE_UNUSED static int kz_sw_authorized(int id) {
    return kz_sw_key_for(id) == 1;
}
KZ_MAYBE_UNUSED static int kz_sw_load_seed(int id, uint8_t out[32]) {
    char name[64];
    const char* v;
    if (id < 1 || id > 255) return 0;
    snprintf(name, sizeof name, "KAZE_SWARM_SK_%d", id);
    v = getenv(name);
    if (v == NULL || v[0] == '\0') return 0;
    return kz_sw_from_hex(v, out, 32);
}

/* ---- frame codec ------------------------------------------------------
 * magic(4 BE) | version(1) | type(1) | node_id(1) | boot(1) |
 * seq(4 BE) | timestamp_ms(8 BE, sender monotonic ms) |
 * lat(8) lon(8) alt(8) BE doubles |
 * payload_len(2 BE) | payload(0..160) | signature(64) over everything before.
 */
KZ_MAYBE_UNUSED static void kz_sw_put32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xff); p[1] = (uint8_t)((v >> 16) & 0xff);
    p[2] = (uint8_t)((v >> 8) & 0xff); p[3] = (uint8_t)(v & 0xff);
}
KZ_MAYBE_UNUSED static uint32_t kz_sw_get32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
KZ_MAYBE_UNUSED static void kz_sw_put64(uint8_t* p, uint64_t v) {
    int i; for (i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (56 - 8 * i)) & 0xff);
}
KZ_MAYBE_UNUSED static uint64_t kz_sw_get64(const uint8_t* p) {
    uint64_t v = 0; int i; for (i = 0; i < 8; i++) v = (v << 8) | (uint64_t)p[i]; return v;
}
KZ_MAYBE_UNUSED static uint64_t kz_sw_dbl_bits(double d) {
    union { double d; uint64_t u; } u;
    u.d = d;
    return u.u;
}
KZ_MAYBE_UNUSED static double kz_sw_bits_dbl(uint64_t u) {
    union { double d; uint64_t u; } x;
    x.u = u;
    return x.d;
}
KZ_MAYBE_UNUSED static int kz_sw_peer_slot(int id) {
    int i;
    for (i = 0; i < KZ_SW_MAX_NODES; i++)
        if (kz_sw.peers[i].used && kz_sw.peers[i].id == id) return i;
    for (i = 0; i < KZ_SW_MAX_NODES; i++)
        if (!kz_sw.peers[i].used) {
            memset(&kz_sw.peers[i], 0, sizeof kz_sw.peers[i]);
            kz_sw.peers[i].used = 1;
            kz_sw.peers[i].id = id;
            return i;
        }
    return -1;
}

KZ_MAYBE_UNUSED static void kz_sw_connect(void) {
    const char* group;
    const char* mode;
    int port, flags;
    struct sockaddr_in bindaddr;
    if (kz_sw.ready) return;
    kz_sw.id = (int)kz_sw_env_l("KAZE_SWARM_ID", 0);
    if (kz_sw.id < 1 || kz_sw.id > KZ_SW_MAX_NODES)
        kz_sw_fail("E_KAZE_SWARM_AUTH", "KAZE_SWARM_ID must name this node (1..32); a swarm call without a node identity is refused");
    if (!kz_sw_key_for(kz_sw.id))
        kz_sw_fail("E_KAZE_SWARM_AUTH", "no KAZE_SWARM_KEY_<id> public key is configured for this node; an unauthenticated node may not join the mesh");
    kz_sw.have_seed = kz_sw_load_seed(kz_sw.id, kz_sw.my_seed);
    port = (int)kz_sw_env_l("KAZE_SWARM_PORT", 14899);
    if (port < 1 || port > 65535)
        kz_sw_fail("E_KAZE_SWARM_AUTH", "KAZE_SWARM_PORT is outside 1..65535");
    group = getenv("KAZE_SWARM_GROUP");
    if (group == NULL || group[0] == '\0') group = "239.255.42.99";
    mode = getenv("KAZE_SWARM_MODE");
    kz_sw.mode_unicast = (mode != NULL && strcmp(mode, "unicast") == 0) ? 1 : 0;
    kz_sw.lease_ms = (double)kz_sw_env_l("KAZE_SWARM_LEASE_MS", 2500);
    kz_sw.ttl_ms = (double)kz_sw_env_l("KAZE_SWARM_TTL_MS", 10000);
    kz_sw.quorum = (int)kz_sw_env_l("KAZE_SWARM_QUORUM", 2);
    if (kz_sw.quorum < 1) kz_sw.quorum = 1;
    if (kz_sw.lease_ms < 50.0) kz_sw.lease_ms = 50.0;
    {
        const char* pos = getenv("KAZE_SWARM_POS");
        if (pos != NULL) (void)sscanf(pos, "%lf,%lf,%lf", &kz_sw.px, &kz_sw.py, &kz_sw.pz);
    }
    memset(&kz_sw.group, 0, sizeof kz_sw.group);
    kz_sw.group.sin_family = AF_INET;
    kz_sw.group.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, group, &kz_sw.group.sin_addr) != 1)
        kz_sw_fail("E_KAZE_SWARM_AUTH", "KAZE_SWARM_GROUP is not an IPv4 address");
    kz_sw.sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (kz_sw.sock < 0) kz_sw_fail("E_KAZE_SWARM_AUTH", "cannot open a UDP socket for the swarm mesh");
    {
        int one = 1;
        (void)setsockopt(kz_sw.sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
        (void)setsockopt(kz_sw.sock, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
    }
    memset(&bindaddr, 0, sizeof bindaddr);
    bindaddr.sin_family = AF_INET;
    bindaddr.sin_addr.s_addr = htonl(INADDR_ANY);
    bindaddr.sin_port = htons((unsigned short)port);
    if (bind(kz_sw.sock, (struct sockaddr*)&bindaddr, sizeof bindaddr) != 0) {
        close(kz_sw.sock);
        kz_sw.sock = -1;
        kz_sw_fail("E_KAZE_SWARM_AUTH", "cannot bind the swarm UDP port; another process may own it");
    }
    if (!kz_sw.mode_unicast) {
        struct ip_mreq mreq;
        struct in_addr ifaddr;
        const char* iface = getenv("KAZE_SWARM_IF");
        if (iface == NULL || iface[0] == '\0') iface = "127.0.0.1";
        if (inet_pton(AF_INET, iface, &ifaddr) != 1) ifaddr.s_addr = htonl(INADDR_ANY);
        memset(&mreq, 0, sizeof mreq);
        mreq.imr_multiaddr = kz_sw.group.sin_addr;
        mreq.imr_interface = ifaddr;
        (void)setsockopt(kz_sw.sock, IPPROTO_IP, IP_MULTICAST_IF, &ifaddr, sizeof ifaddr);
        if (setsockopt(kz_sw.sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) != 0)
            kz_sw_fail("E_KAZE_SWARM_AUTH", "cannot join the swarm multicast group");
        {
            unsigned char loop = 1;
            (void)setsockopt(kz_sw.sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);
        }
    } else {
        const char* p = getenv("KAZE_SWARM_PEER");
        if (p != NULL && p[0] != '\0') {
            char ph[128];
            const char* colon = strrchr(p, ':');
            if (colon != NULL && colon > p) {
                size_t n = (size_t)(colon - p);
                if (n >= sizeof ph) n = sizeof ph - 1;
                memcpy(ph, p, n); ph[n] = '\0';
                char *endp = NULL;
                long pval = strtol(colon + 1, &endp, 10);
                if (endp == colon + 1 || *endp != '\0' || pval < 1 || pval > 65535) {
                    kz_sw_fail("E_KAZE_SWARM_AUTH", "KAZE_SWARM_PEER port must be 1..65535");
                }
                kz_sw.peer.sin_family = AF_INET;
                kz_sw.peer.sin_port = htons((unsigned short)pval);
                if (inet_pton(AF_INET, ph, &kz_sw.peer.sin_addr) == 1) kz_sw.have_peer = 1;
            }
        }
        if (!kz_sw.have_peer) {
            kz_sw_fail("E_KAZE_SWARM_AUTH", "KAZE_SWARM_MODE=unicast needs KAZE_SWARM_PEER=host:port");
        }
    }
    flags = fcntl(kz_sw.sock, F_GETFL, 0);
    if (flags >= 0) (void)fcntl(kz_sw.sock, F_SETFL, flags | O_NONBLOCK);
    kz_sw.ready = 1;
    kz_sw.started_ms = kz_sw_now_ms();
    kz_sw.last_announce_ms = 0.0;
    kz_sw.seq = 0;
    kz_sw.boot = (int)kz_sw_env_l("KAZE_SWARM_BOOT", 1) & 0xff;
    if (kz_sw.boot == 0) kz_sw.boot = 1;
    kz_sw.announced = 1;
    fprintf(stderr, "kaze-swarm: node %d on udp:%s:%d (%s mesh; authenticated)\n", kz_sw.id,
            group, port, kz_sw.mode_unicast ? "unicast" : "multicast");
}

/* Send a frame. Returns 1 when written, 0 on a socket error. */
KZ_MAYBE_UNUSED static int kz_sw_send_frame(int type, double lat, double lon, double alt, const char* payload) {
    size_t plen = payload ? strlen(payload) : 0;
    size_t body;
    uint8_t* frame = kz_sw.out;
    struct sockaddr_in dst;
    ssize_t n;
    if (plen > KZ_SW_PAYLOAD_MAX) plen = KZ_SW_PAYLOAD_MAX;
    if (!kz_sw.have_seed) {
        /* Receivers verify every frame; an unsigned one can only be rejected.
         * Fail closed instead of sending zeros and reporting success. */
        if (getenv("KAZE_SWARM_DEBUG") != NULL)
            fprintf(stderr, "kaze-swarm: send refused: no signing seed for node %d\n", kz_sw.id);
        return 0;
    }
    kz_sw.seq++;
    kz_sw_put32(frame, KZ_SW_MAGIC);
    frame[4] = 1;
    frame[5] = (uint8_t)type;
    frame[6] = (uint8_t)kz_sw.id;
    frame[7] = (uint8_t)kz_sw.boot;
    kz_sw_put32(frame + 8, kz_sw.seq);
    kz_sw_put64(frame + 12, (uint64_t)(kz_sw_now_ms() - kz_sw.started_ms));
    kz_sw_put64(frame + 20, kz_sw_dbl_bits(lat));
    kz_sw_put64(frame + 28, kz_sw_dbl_bits(lon));
    kz_sw_put64(frame + 36, kz_sw_dbl_bits(alt));
    frame[44] = (uint8_t)((plen >> 8) & 0xff);
    frame[45] = (uint8_t)(plen & 0xff);
    if (plen) memcpy(frame + 46, payload, plen);
    body = 46 + plen;
    if (kz_sw.have_seed) {
        kz_sw_ed25519_sign_seed(kz_sw.my_seed, frame, body, frame + body);
    } else {
        memset(frame + body, 0, 64);
    }
    dst = kz_sw.mode_unicast ? kz_sw.peer : kz_sw.group;
    n = sendto(kz_sw.sock, frame, body + 64, 0, (struct sockaddr*)&dst, sizeof dst);
    if (n < 0) {
        if (getenv("KAZE_SWARM_DEBUG") != NULL)
            fprintf(stderr, "kaze-swarm: send failed: %s\n", strerror(errno));
        return 0;
    }
    return 1;
}

/* Drop queued messages older than 400 ms: a leg barrier must not complete on a
   stale sync left in the mailbox from the previous corner. */
KZ_MAYBE_UNUSED static void kz_sw_expire(double now) {
    int i, k;
    for (i = 0; i < KZ_SW_MAX_NODES; i++) {
        KzSwPeer* p = &kz_sw.peers[i];
        int keep = 0;
        for (k = 0; k < p->pending_count; k++) {
            if (now - p->pending_at[k] <= 400.0) {
                if (keep != k) {
                    memcpy(p->pending[keep], p->pending[k], KZ_SW_PAYLOAD_MAX);
                    p->pending_seq[keep] = p->pending_seq[k];
                    p->pending_at[keep] = p->pending_at[k];
                }
                keep++;
            }
        }
        p->pending_count = keep;
    }
}

/* Receive and authenticate every pending datagram without blocking. */
KZ_MAYBE_UNUSED static void kz_sw_poll(void) {
    int guard = 0;
    kz_sw_expire(kz_sw_now_ms());
    for (;;) {
        ssize_t n;
        uint8_t* b = kz_sw.buf;
        uint32_t magic, seq;
        int id, boot, type;
        size_t plen, body;
        double now = kz_sw_now_ms();
        n = recvfrom(kz_sw.sock, b, sizeof kz_sw.buf, 0, NULL, NULL);
        if (n <= 0) break;
        if (guard++ > 256) break;
        if (n < 46 + 64) { kz_sw.auth_failures++; kz_sw.rejected++; continue; }
        magic = kz_sw_get32(b);
        if (magic != KZ_SW_MAGIC || b[4] != 1) { kz_sw.auth_failures++; kz_sw.rejected++; continue; }
        type = b[5]; id = b[6]; boot = b[7];
        seq = kz_sw_get32(b + 8);
        plen = ((size_t)b[44] << 8) | (size_t)b[45];
        if (plen > KZ_SW_PAYLOAD_MAX) { kz_sw.auth_failures++; kz_sw.rejected++; continue; }
        body = 46 + plen;
        if ((size_t)n < body + 64) { kz_sw.auth_failures++; kz_sw.rejected++; continue; }
        if (id == kz_sw.id) continue;
        if (id < 1 || id > KZ_SW_MAX_NODES) { kz_sw.auth_failures++; kz_sw.rejected++; continue; }
        if (getenv("KAZE_SWARM_DEBUG") != NULL)
            fprintf(stderr, "kaze-swarm: recv type=%d from %d seq=%u plen=%zu\n", type, id, (unsigned)seq, plen);
        if (!kz_sw_authorized(id)) {
            kz_sw.auth_failures++;
            kz_sw.rejected++;
            fprintf(stderr, "E_KAZE_SWARM_AUTH: frame from node %d rejected: no configured public key\n", id);
            continue;
        }
        if (!kz_sw_ed25519_verify(kz_sw.keys[id], b, body, b + body)) {
            kz_sw.auth_failures++;
            kz_sw.rejected++;
            if (getenv("KAZE_SWARM_DEBUG") != NULL)
                fprintf(stderr, "E_KAZE_SWARM_AUTH: frame from node %d rejected: signature does not verify\n", id);
            continue;
        }
        {
            int slot = kz_sw_peer_slot(id);
            KzSwPeer* p;
            double lat, lon, alt;
            if (seq == 0) { kz_sw.rejected++; continue; }
            lat = kz_sw_bits_dbl(kz_sw_get64(b + 20));
            lon = kz_sw_bits_dbl(kz_sw_get64(b + 28));
            alt = kz_sw_bits_dbl(kz_sw_get64(b + 36));
            if (!isfinite(lat) || !isfinite(lon) || !isfinite(alt)) {
                kz_sw.rejected++;
                continue;
            }
            if (slot < 0) { kz_sw.rejected++; continue; }
            p = &kz_sw.peers[slot];
            if (p->boot != 0) {
                uint8_t delta = (uint8_t)((boot - p->boot) & 0xff);
                if (delta >= 128) continue; /* stale boot generation (wrap-safe) */
                if (delta > 0) { p->boot = boot; p->seq = 0; p->pending_count = 0; }
            } else {
                p->boot = boot;
            }
            if (p->seq != 0 && seq <= p->seq) continue; /* replay or out-of-order old frame dropped */
            p->seq = seq;
            p->last_seen = now;
            p->lat = lat;
            p->lon = lon;
            p->alt = alt;
            if (plen > 0) {
                char text[KZ_SW_PAYLOAD_MAX + 1];
                char* colon;
                int target;
                int has_numeric_target = 0;
                memcpy(text, b + 46, plen);
                text[plen] = '\0';
                colon = strchr(text, ':');
                target = 0;
                if (colon != NULL && colon > text) {
                    char* endp = NULL;
                    long tv = strtol(text, &endp, 10);
                    if (endp == colon && tv >= 0 && tv <= KZ_SW_MAX_NODES) {
                        target = (int)tv;
                        has_numeric_target = 1;
                    }
                }
                if (has_numeric_target) {
                    memcpy(p->last_payload, colon + 1, strlen(colon + 1) + 1);
                } else {
                    memcpy(p->last_payload, text, plen + 1);
                }
                if (target == 0 || target == kz_sw.id) {
                    const char* msg = has_numeric_target ? (colon + 1) : text;
                    size_t mlen = strlen(msg) + 1;
                    if (p->pending_count < KZ_SW_MAILBOX) {
                        int k = p->pending_count;
                        memcpy(p->pending[k], msg, mlen);
                        p->pending_seq[k] = seq;
                        p->pending_at[k] = now;
                        p->pending_count++;
                    } else {
                        int k;
                        for (k = 1; k < KZ_SW_MAILBOX; k++) {
                            memcpy(p->pending[k - 1], p->pending[k], KZ_SW_PAYLOAD_MAX);
                            p->pending_seq[k - 1] = p->pending_seq[k];
                            p->pending_at[k - 1] = p->pending_at[k];
                        }
                        memcpy(p->pending[KZ_SW_MAILBOX - 1], msg, mlen);
                        p->pending_seq[KZ_SW_MAILBOX - 1] = seq;
                        p->pending_at[KZ_SW_MAILBOX - 1] = now;
                        p->pending_count = KZ_SW_MAILBOX;
                    }
                }
            }
            (void)type;
        }
    }
}

KZ_MAYBE_UNUSED static void kz_sw_heartbeat(void) {
    double now = kz_sw_now_ms();
    if (now - kz_sw.last_announce_ms >= 50.0) {
        (void)kz_sw_send_frame(1, kz_sw.px, kz_sw.py, kz_sw.pz, "");
        kz_sw.last_announce_ms = now;
    }
}

KZ_MAYBE_UNUSED static int kz_sw_live_count(void) {
    double now = kz_sw_now_ms();
    int i, n = 1; /* self */
    for (i = 0; i < KZ_SW_MAX_NODES; i++) {
        if (kz_sw.peers[i].used && now - kz_sw.peers[i].last_seen <= kz_sw.lease_ms) n++;
    }
    return n;
}

KZ_MAYBE_UNUSED static int kz_sw_elect(void) {
    double now = kz_sw_now_ms();
    int i, live = 1, lowest = kz_sw.id;
    for (i = 0; i < KZ_SW_MAX_NODES; i++) {
        if (kz_sw.peers[i].used && now - kz_sw.peers[i].last_seen <= kz_sw.lease_ms) {
            live++;
            if (kz_sw.peers[i].id < lowest) lowest = kz_sw.peers[i].id;
        }
    }
    if (live < kz_sw.quorum) return -1;
    return lowest;
}

KZ_MAYBE_UNUSED static double kz_sw_haversine(double alat, double alon, double blat, double blon) {
    double lat1 = alat * (M_PI / 180.0), lon1 = alon * (M_PI / 180.0);
    double lat2 = blat * (M_PI / 180.0), lon2 = blon * (M_PI / 180.0);
    double dlat = lat2 - lat1, dlon = lon2 - lon1;
    double s1 = sin(dlat / 2.0), s2 = sin(dlon / 2.0);
    double hv = s1 * s1 + cos(lat1) * cos(lat2) * s2 * s2;
    if (hv > 1.0) hv = 1.0;
    return 2.0 * 6371008.8 * asin(sqrt(hv));
}

KZ_MAYBE_UNUSED static double kz_sw_min_dist(double lat, double lon, double alt) {
    double now = kz_sw_now_ms();
    double best = 1e18;
    int i;
    for (i = 0; i < KZ_SW_MAX_NODES; i++) {
        KzSwPeer* p = &kz_sw.peers[i];
        if (!p->used || now - p->last_seen > kz_sw.lease_ms) continue;
        {
            double ground = kz_sw_haversine(lat, lon, p->lat, p->lon);
            double dz = p->alt - alt;
            double d = sqrt(ground * ground + dz * dz);
            if (d < best) best = d;
            if (getenv("KAZE_SWARM_DEBUG") != NULL)
                fprintf(stderr, "kaze-swarm: min_distance to %d at %.6f,%.6f,%.1f = %.2f m\n",
                        p->id, p->lat, p->lon, p->alt, d);
        }
    }
    if (best > 1e17) return 1e9;
    return best;
}

/* The program-facing operation table. */
KZ_MAYBE_UNUSED static KzValue kz_swarm_call(const char* op, int n, KzValue* args) {
    if (!kz_sw.ready) kz_sw_connect();
    kz_sw_poll();
    if (strcmp(op, "start") == 0) {
        kz_sw_heartbeat();
        return kz_bool(true);
    }
    if (strcmp(op, "id") == 0) return kz_num((double)kz_sw.id);
    if (strcmp(op, "poll") == 0) {
        kz_sw_poll();
        kz_sw_heartbeat();
        return kz_num((double)kz_sw_live_count());
    }
    if (strcmp(op, "peer_count") == 0) {
        return kz_num((double)(kz_sw_live_count() - 1));
    }
    if (strcmp(op, "wait_for_peers") == 0) {
        int want = (n > 0) ? (int)kz_sw_arg(args[0], 0.0) : 0;
        double timeout_ms = (n > 1) ? kz_sw_arg(args[1], 1000.0) : 1000.0;
        double deadline;
        if (timeout_ms < 0.0) timeout_ms = 0.0;
        deadline = kz_sw_now_ms() + timeout_ms;
        for (;;) {
            int live_others;
            kz_sw_poll();
            kz_sw_heartbeat();
            live_others = kz_sw_live_count() - 1;
            if (live_others >= want) return kz_bool(true);
            if (kz_sw_now_ms() >= deadline) {
                char msg[192];
                snprintf(msg, sizeof msg,
                         "swarm.wait_for_peers(%d): only %d authenticated peer(s) live within %.0f ms; quorum not reached",
                         want, live_others, timeout_ms);
                kz_sw_fail("E_KAZE_SWARM_QUORUM_LOST", msg);
            }
            usleep(1000);
        }
    }
    if (strcmp(op, "announce") == 0) {
        if (n > 0) kz_sw.px = kz_sw_arg(args[0], kz_sw.px);
        if (n > 1) kz_sw.py = kz_sw_arg(args[1], kz_sw.py);
        if (n > 2) kz_sw.pz = kz_sw_arg(args[2], kz_sw.pz);
        (void)kz_sw_send_frame(1, kz_sw.px, kz_sw.py, kz_sw.pz, "");
        kz_sw.last_announce_ms = kz_sw_now_ms();
        return kz_bool(true);
    }
    if (strcmp(op, "min_distance") == 0) {
        double lat = (n > 0) ? kz_sw_arg(args[0], kz_sw.px) : kz_sw.px;
        double lon = (n > 1) ? kz_sw_arg(args[1], kz_sw.py) : kz_sw.py;
        double alt = (n > 2) ? kz_sw_arg(args[2], kz_sw.pz) : kz_sw.pz;
        return kz_num(kz_sw_min_dist(lat, lon, alt));
    }
    if (strcmp(op, "elect_leader") == 0) {
        int leader = kz_sw_elect();
        if (leader < 0) {
            char msg[160];
            snprintf(msg, sizeof msg, "swarm.elect_leader: %d live node(s), quorum needs %d", kz_sw_live_count(), kz_sw.quorum);
            kz_sw_fail("E_KAZE_SWARM_QUORUM_LOST", msg);
        }
        return kz_num((double)leader);
    }
    if (strcmp(op, "leader") == 0) {
        int leader = kz_sw_elect();
        if (leader < 0) return kz_num(0.0);
        return kz_num((double)leader);
    }
    if (strcmp(op, "is_leader") == 0) {
        int leader = kz_sw_elect();
        if (leader < 0) return kz_bool(false);
        return kz_bool(leader == kz_sw.id);
    }
    if (strcmp(op, "send") == 0) {
        int to = (n > 0) ? (int)kz_sw_arg(args[0], 0.0) : 0;
        const char* payload = (n > 1 && args[1].kind == KZ_VAL_STR && args[1].as.str.data) ? args[1].as.str.data : "";
        char text[KZ_SW_PAYLOAD_MAX + 1];
        size_t plen = strlen(payload);
        if (plen > KZ_SW_PAYLOAD_MAX - 16) plen = KZ_SW_PAYLOAD_MAX - 16;
        snprintf(text, sizeof text, "%d:%.*s", to, (int)plen, payload);
        if (n > 2 && args[2].kind == KZ_VAL_POINT) {
            kz_sw.px = (double)args[2].as.point.x;
            kz_sw.py = (double)args[2].as.point.y;
            kz_sw.pz = (double)args[2].as.point.z;
        }
        return kz_bool(kz_sw_send_frame(2, kz_sw.px, kz_sw.py, kz_sw.pz, text) == 1);
    }
    if (strcmp(op, "wait") == 0) {
        double timeout_ms = (n > 0) ? kz_sw_arg(args[0], 1000.0) : 1000.0;
        double deadline;
        if (timeout_ms < 0.0) timeout_ms = 0.0;
        deadline = kz_sw_now_ms() + timeout_ms;
        for (;;) {
            int i;
            kz_sw_poll();
            kz_sw_expire(kz_sw_now_ms());
            kz_sw_heartbeat();
            for (i = 0; i < KZ_SW_MAX_NODES; i++) {
                if (kz_sw.peers[i].pending_count > 0) {
                    int k;
                    KzValue out = kz_str(kz_sw.peers[i].pending[0]);
                    for (k = 1; k < kz_sw.peers[i].pending_count; k++) {
                        memcpy(kz_sw.peers[i].pending[k - 1], kz_sw.peers[i].pending[k], KZ_SW_PAYLOAD_MAX);
                        kz_sw.peers[i].pending_seq[k - 1] = kz_sw.peers[i].pending_seq[k];
                        kz_sw.peers[i].pending_at[k - 1] = kz_sw.peers[i].pending_at[k];
                    }
                    kz_sw.peers[i].pending_count--;
                    return out;
                }
            }
            if (kz_sw_now_ms() >= deadline) return kz_str("");
            usleep(1000);
        }
    }
    if (strcmp(op, "last") == 0) {
        int to = (n > 0) ? (int)kz_sw_arg(args[0], 0.0) : 0;
        int i;
        for (i = 0; i < KZ_SW_MAX_NODES; i++) {
            if (kz_sw.peers[i].used && (to == 0 || kz_sw.peers[i].id == to)) {
                return kz_str(kz_sw.peers[i].last_payload);
            }
        }
        return kz_str("");
    }
    fprintf(stderr, "E_KAZE_CAP_OP: the swarm host does not implement swarm.%s\n", op);
    KZ_EXIT(70);
    return kz_nil();
}

/* Consume the first queued message so a wait loop drains its mailbox. */
KZ_MAYBE_UNUSED static KzValue kz_swarm_take(void) {
    int i;
    kz_sw_poll();
    kz_sw_expire(kz_sw_now_ms());
    for (i = 0; i < KZ_SW_MAX_NODES; i++) {
        if (kz_sw.peers[i].pending_count > 0) {
            int k;
            KzValue out = kz_str(kz_sw.peers[i].pending[0]);
            for (k = 1; k < kz_sw.peers[i].pending_count; k++) {
                memcpy(kz_sw.peers[i].pending[k - 1], kz_sw.peers[i].pending[k], KZ_SW_PAYLOAD_MAX);
                kz_sw.peers[i].pending_seq[k - 1] = kz_sw.peers[i].pending_seq[k];
                kz_sw.peers[i].pending_at[k - 1] = kz_sw.peers[i].pending_at[k];
            }
            kz_sw.peers[i].pending_count--;
            return out;
        }
    }
    return kz_str("");
}
