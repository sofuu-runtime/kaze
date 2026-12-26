/* Regression harness for the Batch 2 kaze_swarm.c hardening fixes.
 *
 * It includes the real host layer (dist/kaze_swarm.c) in this translation
 * unit and drives kz_sw_poll() with authentic Ed25519-signed UDP frames sent
 * over loopback, so the checks run against the shipped code rather than a
 * grep of it:
 *
 *   seq == 0      a signed frame with sequence 0 is counted rejected and never
 *                 reaches the peer table (the pre-fix code applied it);
 *   NaN           a signed frame with a NaN coordinate is rejected and cannot
 *                 overwrite the live pose;
 *   pending_at    overflowing the 8-slot mailbox must shift pending_at with
 *                 the payload and pending_seq (the pre-fix code forgot it, so
 *                 expiry saw stale timestamps), and kz_swarm_take() must shift
 *                 it too.
 *
 * Delivery is awaited with select() on the receive socket (no sleeps).
 *
 * Build (from the repo root):
 *   cc -std=c99 -O2 -I dist tests/regression/swarm_hardening_harness.c \
 *      -lm -o harness
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <arpa/inet.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

/* The host layer is normally included into an emitted program; provide the
 * few language-level names it references so it compiles standalone. */
#define KZ_MAYBE_UNUSED __attribute__((unused))
#define KZ_EXIT(code) exit(code)
typedef struct {
    int kind;
    union {
        double number;
        struct { const char *data; } str;
        struct { double x, y, z; } point;
    } as;
} KzValue;
#define KZ_VAL_NUM 1
#define KZ_VAL_STR 2
#define KZ_VAL_POINT 3
static KzValue kz_num(double d) { KzValue v; memset(&v, 0, sizeof v); v.kind = KZ_VAL_NUM; v.as.number = d; return v; }
static KzValue kz_str(const char *s) { KzValue v; memset(&v, 0, sizeof v); v.kind = KZ_VAL_STR; v.as.str.data = s; return v; }
static KzValue kz_bool(int b) { return kz_num(b ? 1.0 : 0.0); }
static KzValue kz_nil(void) { KzValue v; memset(&v, 0, sizeof v); v.kind = 0; return v; }

#include "kaze_rt.h"
#include "kaze_swarm.c"

static int fails;

static void ck(int cond, const char *label)
{
    if (cond) {
        printf("PASS %s\n", label);
    } else {
        printf("FAIL %s\n", label);
        fails++;
    }
}

static int free_port(void)
{
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    bind(s, (struct sockaddr*)&a, sizeof a);
    getsockname(s, (struct sockaddr*)&a, &al);
    close(s);
    return ntohs(a.sin_port);
}

/* Derive the Ed25519 public key for a seed with the host's own primitives. */
static void derive_pub(const uint8_t seed[32], uint8_t pk[32])
{
    uint8_t h[64], ab[32];
    uint64_t a[16];
    kz_sw_pt A, base;
    kz_sw_sha512(seed, 32, h);
    memcpy(ab, h, 32);
    ab[0] &= 248u; ab[31] &= 63u; ab[31] |= 64u;
    kz_sw_scalar_bytes(ab, a);
    kz_sw_base(&base);
    kz_sw_pt_smul(&A, &base, a);
    kz_sw_encode(&A, pk);
}

static int tx_fd;
static struct sockaddr_in dst;

/* Wait for the receive socket to become readable; readiness, not a sleep. */
static void wait_readable(int fd, int timeout_ms)
{
    fd_set r;
    struct timeval tv;
    FD_ZERO(&r);
    FD_SET(fd, &r);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    (void)select(fd + 1, &r, NULL, NULL, &tv);
}

static void send_frame(const uint8_t seed[32], int node, int boot, uint32_t seq,
                       double lat, double lon, double alt, const char *payload)
{
    uint8_t f[256];
    size_t plen = strlen(payload), body = 46 + plen;
    ssize_t n;
    kz_sw_put32(f, KZ_SW_MAGIC);
    f[4] = 1; f[5] = 2; f[6] = (uint8_t)node; f[7] = (uint8_t)boot;
    kz_sw_put32(f + 8, seq);
    kz_sw_put64(f + 12, 1234);
    kz_sw_put64(f + 20, kz_sw_dbl_bits(lat));
    kz_sw_put64(f + 28, kz_sw_dbl_bits(lon));
    kz_sw_put64(f + 36, kz_sw_dbl_bits(alt));
    f[44] = (uint8_t)((plen >> 8) & 0xff);
    f[45] = (uint8_t)(plen & 0xff);
    memcpy(f + 46, payload, plen);
    kz_sw_ed25519_sign_seed(seed, f, body, f + body);
    n = sendto(tx_fd, f, body + 64, 0, (struct sockaddr*)&dst, sizeof dst);
    if (n <= 0) {
        printf("FAIL send frame\n");
        fails++;
        return;
    }
    wait_readable(kz_sw.sock, 2000);
    kz_sw_poll();
}

static KzSwPeer *peer(int id)
{
    int i;
    for (i = 0; i < KZ_SW_MAX_NODES; i++)
        if (kz_sw.peers[i].used && kz_sw.peers[i].id == id)
            return &kz_sw.peers[i];
    return NULL;
}

int main(void)
{
    uint8_t s1[32], s2[32], s3[32], pk1[32], pk2[32], pk3[32];
    char h1[65], h2[65], h3[65], hs1[65], ps[16], peer_addr[64];
    int port = free_port(), i;
    KzSwPeer *p;

    for (i = 0; i < 32; i++) {
        s1[i] = (uint8_t)(1 + i);
        s2[i] = (uint8_t)(33 + i);
        s3[i] = (uint8_t)(65 + i);
    }
    derive_pub(s1, pk1);
    derive_pub(s2, pk2);
    derive_pub(s3, pk3);
    kz_sw_to_hex(pk1, 32, h1);
    kz_sw_to_hex(pk2, 32, h2);
    kz_sw_to_hex(pk3, 32, h3);
    kz_sw_to_hex(s1, 32, hs1);
    snprintf(ps, sizeof ps, "%d", port);
    snprintf(peer_addr, sizeof peer_addr, "127.0.0.1:%d", port);
    setenv("KAZE_SWARM_ID", "1", 1);
    setenv("KAZE_SWARM_PORT", ps, 1);
    setenv("KAZE_SWARM_MODE", "unicast", 1);
    setenv("KAZE_SWARM_PEER", peer_addr, 1);
    setenv("KAZE_SWARM_KEY_1", h1, 1);
    setenv("KAZE_SWARM_KEY_2", h2, 1);
    setenv("KAZE_SWARM_KEY_3", h3, 1);
    setenv("KAZE_SWARM_SK_1", hs1, 1);
    kz_sw_connect();

    tx_fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&dst, 0, sizeof dst);
    dst.sin_family = AF_INET;
    dst.sin_port = htons((unsigned short)port);
    inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);

    /* seq == 0 is never applied, even when signed by an authorized node. */
    {
        uint32_t rej = (uint32_t)kz_sw.rejected;
        send_frame(s3, 3, 1, 0, 47.6001, 8.5001, 15, "");
        p = peer(3);
        ck(kz_sw.rejected == (int)rej + 1, "seq=0 counted as rejected");
        ck(p == NULL || (p->last_seen == 0.0 && p->pending_count == 0 && p->lat == 0.0),
           "seq=0 never reaches the peer table");
    }

    /* NaN coordinates are rejected before the pose is applied. */
    {
        uint32_t rej;
        send_frame(s2, 2, 1, 1, 47.6, 8.5, 15, "");
        p = peer(2);
        ck(p != NULL && p->seq == 1 && p->lat == 47.6, "valid frame applied");
        rej = (uint32_t)kz_sw.rejected;
        send_frame(s2, 2, 1, 2, nan(""), 8.5, 15, "");
        ck(kz_sw.rejected == (int)rej + 1, "NaN frame counted as rejected");
        ck(p != NULL && p->seq == 1 && p->lat == 47.6,
           "NaN never overwrites the pose");
    }

    /* Mailbox overflow shifts payload, seq and pending_at together. */
    {
        double sp;
        for (i = 0; i < 8; i++) {
            char msg[8];
            snprintf(msg, sizeof msg, "T%d", i);
            send_frame(s2, 2, 1, (uint32_t)(100 + i), 47.6, 8.5, 15, msg);
        }
        p = peer(2);
        ck(p != NULL && p->pending_count == KZ_SW_MAILBOX, "mailbox filled");
        ck(p != NULL && strcmp(p->pending[0], "T0") == 0,
           "mailbox starts with T0");
        /* Give every slot a distinguishable timestamp inside the 400 ms
           expiry window, then overflow by one. */
        sp = kz_sw_now_ms() - 10.0;
        if (p != NULL)
            for (i = 0; i < KZ_SW_MAILBOX; i++) p->pending_at[i] = sp + i;
        send_frame(s2, 2, 1, 108, 47.6, 8.5, 15, "T8");
        p = peer(2);
        ck(p != NULL && p->pending_count == KZ_SW_MAILBOX,
           "mailbox stays bounded");
        ck(p != NULL && strcmp(p->pending[0], "T1") == 0,
           "overflow drops the oldest payload");
        ck(p != NULL && p->pending_seq[0] == 101,
           "overflow keeps payload and seq aligned");
        ck(p != NULL && p->pending_at[0] == sp + 1.0,
           "overflow shifts pending_at (not stale)");
        ck(p != NULL && p->pending_at[6] == sp + 7.0,
           "shifted pending_at keeps its order");
        ck(p != NULL && p->pending_at[7] >= sp + 10.0,
           "newest pending_at is the arrival time");
        ck(p != NULL && strcmp(p->pending[7], "T8") == 0 && p->pending_seq[7] == 108,
           "newest payload at the tail");
        if (p != NULL) {
            double next_at = p->pending_at[1];
            KzValue v = kz_swarm_take();
            (void)v;
            p = peer(2);
            ck(p != NULL && p->pending_at[0] == next_at,
               "take shifts pending_at too");
        }
    }

    close(tx_fd);
    printf("swarm-hardening: %s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
