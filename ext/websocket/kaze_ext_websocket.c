/* kaze_ext_websocket.c -- bounded WebSocket frames. */
#include "kaze_ext_websocket.h"
#include "kaze_ext_abi.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define WS_MAX 8
#define WS_TAG 0x71u
#define WS_MAX_FRAME 65536

typedef struct {
    int fd;
    int port;
    int client;
} WsSock;

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_slots[WS_MAX];
static uint32_t g_next = 1;

/* Compact public-domain SHA-1 for the handshake accept key. */
static void sha1(const unsigned char *msg, size_t n, unsigned char out[20])
{
    uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu, h3 = 0x10325476u, h4 = 0xC3D2E1F0u;
    unsigned char block[64];
    size_t i, off = 0;
    uint64_t bits = (uint64_t)n * 8u;
    while (off + 64 <= n) {
        uint32_t w[80], a, b, c, d, e, f, k, t;
        for (i = 0; i < 16; i++)
            w[i] = ((uint32_t)msg[off + i * 4] << 24) | ((uint32_t)msg[off + i * 4 + 1] << 16) |
                   ((uint32_t)msg[off + i * 4 + 2] << 8) | (uint32_t)msg[off + i * 4 + 3];
        for (i = 16; i < 80; i++) {
            t = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
            w[i] = (t << 1) | (t >> 31);
        }
        a = h0; b = h1; c = h2; d = h3; e = h4;
        for (i = 0; i < 80; i++) {
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            t = ((a << 5) | (a >> 27)) + f + e + k + w[i];
            e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = t;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
        off += 64;
    }
    {
        size_t rem = n - off;
        memcpy(block, msg + off, rem);
        block[rem++] = 0x80;
        if (rem > 56) {
            while (rem < 64) block[rem++] = 0;
            /* one extra block of zeros handled below by falling through after hash */
            {
                uint32_t w[80], a, b, c, d, e, f, k, t;
                for (i = 0; i < 16; i++)
                    w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
                           ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
                for (i = 16; i < 80; i++) {
                    t = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
                    w[i] = (t << 1) | (t >> 31);
                }
                a = h0; b = h1; c = h2; d = h3; e = h4;
                for (i = 0; i < 80; i++) {
                    if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
                    else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
                    else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
                    else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
                    t = ((a << 5) | (a >> 27)) + f + e + k + w[i];
                    e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = t;
                }
                h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
            }
            rem = 0;
        }
        while (rem < 56) block[rem++] = 0;
        for (i = 0; i < 8; i++) block[56 + i] = (unsigned char)(bits >> (56 - 8 * i));
        {
            uint32_t w[80], a, b, c, d, e, f, k, t;
            for (i = 0; i < 16; i++)
                w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
                       ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
            for (i = 16; i < 80; i++) {
                t = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
                w[i] = (t << 1) | (t >> 31);
            }
            a = h0; b = h1; c = h2; d = h3; e = h4;
            for (i = 0; i < 80; i++) {
                if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
                else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
                else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
                else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
                t = ((a << 5) | (a >> 27)) + f + e + k + w[i];
                e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = t;
            }
            h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
        }
    }
    out[0] = (unsigned char)(h0 >> 24); out[1] = (unsigned char)(h0 >> 16); out[2] = (unsigned char)(h0 >> 8); out[3] = (unsigned char)h0;
    out[4] = (unsigned char)(h1 >> 24); out[5] = (unsigned char)(h1 >> 16); out[6] = (unsigned char)(h1 >> 8); out[7] = (unsigned char)h1;
    out[8] = (unsigned char)(h2 >> 24); out[9] = (unsigned char)(h2 >> 16); out[10] = (unsigned char)(h2 >> 8); out[11] = (unsigned char)h2;
    out[12] = (unsigned char)(h3 >> 24); out[13] = (unsigned char)(h3 >> 16); out[14] = (unsigned char)(h3 >> 8); out[15] = (unsigned char)h3;
    out[16] = (unsigned char)(h4 >> 24); out[17] = (unsigned char)(h4 >> 16); out[18] = (unsigned char)(h4 >> 8); out[19] = (unsigned char)h4;
}

static void b64_20(const unsigned char in[20], char out[32])
{
    static const char *t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int i, j = 0;
    for (i = 0; i < 18; i += 3) {
        unsigned v = ((unsigned)in[i] << 16) | ((unsigned)in[i + 1] << 8) | in[i + 2];
        out[j++] = t[(v >> 18) & 63];
        out[j++] = t[(v >> 12) & 63];
        out[j++] = t[(v >> 6) & 63];
        out[j++] = t[v & 63];
    }
    {
        unsigned v = ((unsigned)in[18] << 16) | ((unsigned)in[19] << 8);
        out[j++] = t[(v >> 18) & 63];
        out[j++] = t[(v >> 12) & 63];
        out[j++] = t[(v >> 6) & 63];
        out[j++] = '=';
    }
    out[j] = 0;
}

static int64_t ws_put(int fd, int port, int client)
{
    WsSock *s = (WsSock *)calloc(1, sizeof *s);
    int64_t h;
    if (!s) { close(fd); return 0; }
    s->fd = fd; s->port = port; s->client = client;
    h = kz_ext_slot_put(g_slots, WS_MAX, &g_next, WS_TAG, s);
    if (!h) { close(fd); free(s); }
    return h;
}

static int ws_send_frame(int fd, const char *msg)
{
    unsigned char hdr[4];
    size_t n = msg ? strlen(msg) : 0;
    if (n > WS_MAX_FRAME) {
        kz_ext_recover("E_EXT_WS_LIMIT");
        return 0;
    }
    hdr[0] = 0x81;
    if (n < 126) {
        hdr[1] = (unsigned char)n;
        if (send(fd, hdr, 2, 0) != 2) return 0;
    } else {
        hdr[1] = 126;
        hdr[2] = (unsigned char)(n >> 8);
        hdr[3] = (unsigned char)n;
        if (send(fd, hdr, 4, 0) != 4) return 0;
    }
    return n == 0 || send(fd, msg, n, 0) == (ssize_t)n;
}

static int ws_recv_frame(int fd, char *out, size_t cap)
{
    unsigned char hdr[2];
    size_t n;
    if (recv(fd, hdr, 2, MSG_WAITALL) != 2) return -1;
    n = hdr[1] & 127u;
    if (n == 126) {
        unsigned char ext[2];
        if (recv(fd, ext, 2, MSG_WAITALL) != 2) return -1;
        n = ((size_t)ext[0] << 8) | ext[1];
    } else if (n == 127) {
        kz_ext_recover("E_EXT_WS_LIMIT");
        return -2;
    }
    if (n > WS_MAX_FRAME || n + 1 > cap) {
        kz_ext_recover("E_EXT_WS_LIMIT");
        return -2;
    }
    if (hdr[1] & 0x80) {
        unsigned char mask[4];
        size_t i;
        if (recv(fd, mask, 4, MSG_WAITALL) != 4) return -1;
        if (n && recv(fd, out, n, MSG_WAITALL) != (ssize_t)n) return -1;
        for (i = 0; i < n; i++) out[i] = (char)((unsigned char)out[i] ^ mask[i % 4]);
    } else {
        if (n && recv(fd, out, n, MSG_WAITALL) != (ssize_t)n) return -1;
    }
    out[n] = 0;
    return (int)n;
}

static int ws_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "ws_", 3) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("net");
    if (strcmp(name, "ws_bind") == 0 && nargs >= 1) {
        int port = (int)kz_ext_i64(args[0]);
        int fd, yes = 1;
        struct sockaddr_in addr;
        socklen_t alen = sizeof addr;
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { kz_ext_recover("E_EXT_WS_FAIL"); *out = kz_kir_i64(0); return 1; }
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
        memset(&addr, 0, sizeof addr);
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t)port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 4) != 0 ||
            getsockname(fd, (struct sockaddr *)&addr, &alen) != 0) {
            close(fd);
            kz_ext_recover("E_EXT_WS_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(ws_put(fd, ntohs(addr.sin_port), 0));
        return 1;
    }
    if (strcmp(name, "ws_port") == 0 && nargs >= 1) {
        WsSock *s = (WsSock *)kz_ext_slot_get(g_slots, WS_MAX, WS_TAG, kz_ext_i64(args[0]));
        *out = kz_kir_i64(s ? s->port : 0);
        return 1;
    }
    if (strcmp(name, "ws_send") == 0 && nargs >= 2) {
        WsSock *s = (WsSock *)kz_ext_slot_get(g_slots, WS_MAX, WS_TAG, kz_ext_i64(args[0]));
        if (!s) { kz_ext_recover("E_EXT_WS_HANDLE"); *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(ws_send_frame(s->fd, kz_ext_cstr(args[1])));
        return 1;
    }
    if (strcmp(name, "ws_recv") == 0 && nargs >= 1) {
        WsSock *s = (WsSock *)kz_ext_slot_get(g_slots, WS_MAX, WS_TAG, kz_ext_i64(args[0]));
        char buf[WS_MAX_FRAME + 1];
        int n;
        if (!s) { kz_ext_recover("E_EXT_WS_HANDLE"); *out = kz_kir_str(""); return 1; }
        n = ws_recv_frame(s->fd, buf, sizeof buf);
        if (n < 0) { if (n != -2) kz_ext_recover("E_EXT_WS_FAIL"); *out = kz_kir_str(""); return 1; }
        *out = kz_ext_str_n(buf, (size_t)n);
        return 1;
    }
    if (strcmp(name, "ws_roundtrip") == 0 && nargs >= 2) {
        WsSock *s = (WsSock *)kz_ext_slot_get(g_slots, WS_MAX, WS_TAG, kz_ext_i64(args[0]));
        const char *msg = kz_ext_cstr(args[1]);
        int cfd, afd;
        struct sockaddr_in addr;
        char req[256], resp[1024], payload[WS_MAX_FRAME + 1];
        const char *key = "dGhlIHNhbXBsZSBub25jZQ==";
        unsigned char digest[20];
        char accept_key[32];
        char material[128];
        if (!s) { kz_ext_recover("E_EXT_WS_HANDLE"); *out = kz_kir_str(""); return 1; }
        snprintf(material, sizeof material, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
        sha1((const unsigned char *)material, strlen(material), digest);
        b64_20(digest, accept_key);
        cfd = socket(AF_INET, SOCK_STREAM, 0);
        memset(&addr, 0, sizeof addr);
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t)s->port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (cfd < 0 || connect(cfd, (struct sockaddr *)&addr, sizeof addr) != 0) {
            if (cfd >= 0) close(cfd);
            kz_ext_recover("E_EXT_WS_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        snprintf(req, sizeof req,
                 "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n",
                 key);
        send(cfd, req, strlen(req), 0);
        afd = accept(s->fd, NULL, NULL);
        if (afd < 0) {
            close(cfd);
            kz_ext_recover("E_EXT_WS_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        recv(afd, resp, sizeof resp - 1, 0);
        snprintf(resp, sizeof resp,
                 "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n",
                 accept_key);
        send(afd, resp, strlen(resp), 0);
        recv(cfd, resp, sizeof resp - 1, 0);
        ws_send_frame(afd, msg ? msg : "");
        {
            int n = ws_recv_frame(cfd, payload, sizeof payload);
            close(cfd);
            close(afd);
            if (n < 0) { *out = kz_kir_str(""); return 1; }
            *out = kz_ext_str_n(payload, (size_t)n);
            return 1;
        }
    }
    if (strcmp(name, "ws_close") == 0 && nargs >= 1) {
        WsSock *s = (WsSock *)kz_ext_slot_close(g_slots, WS_MAX, WS_TAG, kz_ext_i64(args[0]));
        if (s) { close(s->fd); free(s); }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void ws_shutdown(void)
{
    uint32_t i;
    for (i = 0; i < WS_MAX; i++) {
        WsSock *s = (WsSock *)g_slots[i].ptr;
        if (!s) continue;
        close(s->fd);
        free(s);
        g_slots[i].ptr = NULL;
    }
}

void kz_ext_register_websocket(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "websocket";
    d.required_cap = "net";
    d.dispatch = ws_dispatch;
    d.shutdown = ws_shutdown;
    kz_ext_register(&d);
}
