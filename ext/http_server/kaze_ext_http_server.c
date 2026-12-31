/* kaze_ext_http_server.c -- bounded HTTP/1.1 server. */
#include "kaze_ext_http_server.h"
#include "kaze_ext_abi.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define HTTP_MAX 8
#define HTTP_TAG 0x61u
#define HTTP_REQ_TAG 0x62u
#define HTTP_MAX_BODY 65536
#define HTTP_MAX_HDR 8192

typedef struct {
    int fd;
    int port;
} HttpSrv;

typedef struct {
    int fd;
    char method[16];
    char path[256];
    char body[HTTP_MAX_BODY + 1];
    size_t body_n;
} HttpReq;

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_srv[HTTP_MAX];
static KzExtSlot g_req[HTTP_MAX];
static uint32_t g_next_srv = 1;
static uint32_t g_next_req = 1;

static int http_read_req(int fd, HttpReq *r)
{
    char buf[HTTP_MAX_HDR + HTTP_MAX_BODY];
    size_t n = 0;
    char *hdr_end;
    memset(r, 0, sizeof *r);
    r->fd = fd;
    while (n < sizeof buf - 1) {
        ssize_t got = recv(fd, buf + n, sizeof buf - 1 - n, 0);
        if (got <= 0) break;
        n += (size_t)got;
        buf[n] = 0;
        if (strstr(buf, "\r\n\r\n")) break;
    }
    buf[n] = 0;
    hdr_end = strstr(buf, "\r\n\r\n");
    if (!hdr_end) return 0;
    if (sscanf(buf, "%15s %255s", r->method, r->path) != 2) return 0;
    {
        const char *cl = strstr(buf, "Content-Length:");
        size_t want = 0;
        size_t have = n - (size_t)(hdr_end + 4 - buf);
        if (cl) want = (size_t)atoi(cl + 15);
        if (want > HTTP_MAX_BODY) {
            kz_ext_recover("E_EXT_HTTP_LIMIT");
            return -1;
        }
        if (have > want) have = want;
        memcpy(r->body, hdr_end + 4, have);
        r->body_n = have;
        while (r->body_n < want) {
            ssize_t got = recv(fd, r->body + r->body_n, want - r->body_n, 0);
            if (got <= 0) break;
            r->body_n += (size_t)got;
        }
        r->body[r->body_n] = 0;
    }
    return 1;
}

static int http_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "http_serve_", 11) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("net");
    if (strcmp(name, "http_serve_bind") == 0 && nargs >= 2) {
        const char *host = kz_ext_cstr(args[0]);
        int port = (int)kz_ext_i64(args[1]);
        int fd, yes = 1;
        struct sockaddr_in addr;
        socklen_t alen = sizeof addr;
        HttpSrv *s;
        int64_t h;
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            kz_ext_recover("E_EXT_HTTP_BIND");
            *out = kz_kir_i64(0);
            return 1;
        }
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
        memset(&addr, 0, sizeof addr);
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t)port);
        if (!host || !host[0] || strcmp(host, "127.0.0.1") == 0 || strcmp(host, "localhost") == 0)
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        else if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
            close(fd);
            kz_ext_recover("E_EXT_HTTP_BIND");
            *out = kz_kir_i64(0);
            return 1;
        }
        if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 8) != 0) {
            close(fd);
            kz_ext_recover("E_EXT_HTTP_BIND");
            *out = kz_kir_i64(0);
            return 1;
        }
        if (getsockname(fd, (struct sockaddr *)&addr, &alen) != 0) {
            close(fd);
            kz_ext_recover("E_EXT_HTTP_BIND");
            *out = kz_kir_i64(0);
            return 1;
        }
        s = (HttpSrv *)calloc(1, sizeof *s);
        s->fd = fd;
        s->port = ntohs(addr.sin_port);
        h = kz_ext_slot_put(g_srv, HTTP_MAX, &g_next_srv, HTTP_TAG, s);
        *out = kz_kir_i64(h);
        return 1;
    }
    if (strcmp(name, "http_serve_port") == 0 && nargs >= 1) {
        HttpSrv *s = (HttpSrv *)kz_ext_slot_get(g_srv, HTTP_MAX, HTTP_TAG, kz_ext_i64(args[0]));
        if (!s) {
            kz_ext_recover("E_EXT_HTTP_HANDLE");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(s->port);
        return 1;
    }
    if (strcmp(name, "http_serve_accept") == 0 && nargs >= 1) {
        HttpSrv *s = (HttpSrv *)kz_ext_slot_get(g_srv, HTTP_MAX, HTTP_TAG, kz_ext_i64(args[0]));
        int cfd;
        HttpReq *r;
        int rc;
        int64_t h;
        if (!s) {
            kz_ext_recover("E_EXT_HTTP_HANDLE");
            *out = kz_kir_i64(0);
            return 1;
        }
        cfd = accept(s->fd, NULL, NULL);
        if (cfd < 0) {
            kz_ext_recover("E_EXT_HTTP_BIND");
            *out = kz_kir_i64(0);
            return 1;
        }
        r = (HttpReq *)calloc(1, sizeof *r);
        rc = http_read_req(cfd, r);
        if (rc <= 0) {
            close(cfd);
            free(r);
            if (rc == 0) kz_ext_recover("E_EXT_HTTP_BIND");
            *out = kz_kir_i64(0);
            return 1;
        }
        h = kz_ext_slot_put(g_req, HTTP_MAX, &g_next_req, HTTP_REQ_TAG, r);
        *out = kz_kir_i64(h);
        return 1;
    }
    if ((strcmp(name, "http_serve_method") == 0 || strcmp(name, "http_serve_path") == 0 ||
         strcmp(name, "http_serve_body") == 0) && nargs >= 1) {
        HttpReq *r = (HttpReq *)kz_ext_slot_get(g_req, HTTP_MAX, HTTP_REQ_TAG, kz_ext_i64(args[0]));
        if (!r) {
            kz_ext_recover("E_EXT_HTTP_HANDLE");
            *out = kz_kir_str("");
            return 1;
        }
        if (strcmp(name, "http_serve_method") == 0) *out = kz_kir_str(r->method);
        else if (strcmp(name, "http_serve_path") == 0) *out = kz_kir_str(r->path);
        else *out = kz_ext_str_n(r->body, r->body_n);
        return 1;
    }
    if (strcmp(name, "http_serve_respond") == 0 && nargs >= 3) {
        HttpReq *r = (HttpReq *)kz_ext_slot_get(g_req, HTTP_MAX, HTTP_REQ_TAG, kz_ext_i64(args[0]));
        int status = (int)kz_ext_i64(args[1]);
        const char *body = kz_ext_cstr(args[2]);
        char hdr[256];
        size_t n = body ? strlen(body) : 0;
        if (!r) {
            kz_ext_recover("E_EXT_HTTP_HANDLE");
            *out = kz_kir_bool(0);
            return 1;
        }
        snprintf(hdr, sizeof hdr,
                 "HTTP/1.1 %d OK\r\nContent-Length: %lu\r\nConnection: close\r\n\r\n",
                 status, (unsigned long)n);
        send(r->fd, hdr, strlen(hdr), 0);
        if (n) send(r->fd, body, n, 0);
        close(r->fd);
        r->fd = -1;
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "http_serve_roundtrip") == 0 && nargs >= 2) {
        HttpSrv *s = (HttpSrv *)kz_ext_slot_get(g_srv, HTTP_MAX, HTTP_TAG, kz_ext_i64(args[0]));
        const char *path = kz_ext_cstr(args[1]);
        int cfd, afd;
        struct sockaddr_in addr;
        char req[256], resp[4096];
        ssize_t n;
        HttpReq parsed;
        if (!s) {
            kz_ext_recover("E_EXT_HTTP_HANDLE");
            *out = kz_kir_str("");
            return 1;
        }
        cfd = socket(AF_INET, SOCK_STREAM, 0);
        memset(&addr, 0, sizeof addr);
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t)s->port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (cfd < 0 || connect(cfd, (struct sockaddr *)&addr, sizeof addr) != 0) {
            if (cfd >= 0) close(cfd);
            kz_ext_recover("E_EXT_HTTP_BIND");
            *out = kz_kir_str("");
            return 1;
        }
        snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
                 path && path[0] ? path : "/");
        send(cfd, req, strlen(req), 0);
        afd = accept(s->fd, NULL, NULL);
        if (afd < 0 || http_read_req(afd, &parsed) <= 0) {
            close(cfd);
            if (afd >= 0) close(afd);
            kz_ext_recover("E_EXT_HTTP_BIND");
            *out = kz_kir_str("");
            return 1;
        }
        {
            const char *body = "ok";
            char hdr[128];
            snprintf(hdr, sizeof hdr,
                     "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n");
            send(afd, hdr, strlen(hdr), 0);
            send(afd, body, 2, 0);
            close(afd);
        }
        n = 0;
        while (n < (ssize_t)sizeof resp - 1) {
            ssize_t got = recv(cfd, resp + n, sizeof resp - 1 - (size_t)n, 0);
            if (got <= 0) break;
            n += got;
        }
        close(cfd);
        if (n < 0) n = 0;
        resp[n] = 0;
        {
            char *b = strstr(resp, "\r\n\r\n");
            *out = kz_kir_str(b ? b + 4 : "");
        }
        return 1;
    }
    if (strcmp(name, "http_serve_close") == 0 && nargs >= 1) {
        HttpSrv *s = (HttpSrv *)kz_ext_slot_close(g_srv, HTTP_MAX, HTTP_TAG, kz_ext_i64(args[0]));
        if (s) {
            close(s->fd);
            free(s);
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void http_shutdown(void)
{
    uint32_t i;
    for (i = 0; i < HTTP_MAX; i++) {
        HttpSrv *s = (HttpSrv *)g_srv[i].ptr;
        HttpReq *r = (HttpReq *)g_req[i].ptr;
        if (s) { close(s->fd); free(s); g_srv[i].ptr = NULL; }
        if (r) { if (r->fd >= 0) close(r->fd); free(r); g_req[i].ptr = NULL; }
    }
}

void kz_ext_register_http_server(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "http_server";
    d.required_cap = "net";
    d.dispatch = http_dispatch;
    d.shutdown = http_shutdown;
    kz_ext_register(&d);
}
