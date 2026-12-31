/* kaze_ext_mqtt.c -- MQTT 3.1.1 client over TCP. */
#include "kaze_ext_mqtt.h"
#include "kaze_ext_abi.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define MQTT_MAX 8
#define MQTT_TAG 0x65u

typedef struct { int fd; } MqttSock;

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_slots[MQTT_MAX];
static uint32_t g_next = 1;

static int mqtt_wait(int fd, int ev, int64_t timeout_ms)
{
    struct pollfd p;
    int rc;
    if (timeout_ms <= 0) return -1;
    p.fd = fd;
    p.events = (short)ev;
    p.revents = 0;
    rc = poll(&p, 1, (int)timeout_ms);
    return rc > 0 ? 0 : -1;
}

static int mqtt_send_all(int fd, const unsigned char *p, size_t n)
{
    size_t off = 0;
    while (off < n) {
        ssize_t w = send(fd, p + off, n - off, 0);
        if (w <= 0) return 0;
        off += (size_t)w;
    }
    return 1;
}

static int mqtt_recv_all(int fd, unsigned char *p, size_t n, int64_t timeout_ms)
{
    size_t off = 0;
    while (off < n) {
        ssize_t r;
        if (mqtt_wait(fd, POLLIN, timeout_ms) != 0) return 0;
        r = recv(fd, p + off, n - off, 0);
        if (r <= 0) return 0;
        off += (size_t)r;
    }
    return 1;
}

static int mqtt_connect_fd(const char *host, int port, int64_t timeout_ms)
{
    struct addrinfo hints, *res = NULL;
    char portbuf[16];
    int fd, flags, rc, err = 0;
    socklen_t elen = sizeof err;
    if (!host || !host[0] || port <= 0 || timeout_ms <= 0) return -1;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portbuf, sizeof portbuf, "%d", port);
    if (getaddrinfo(host, portbuf, &hints, &res) != 0 || !res) return -1;
    fd = socket(res->ai_family, SOCK_STREAM, 0);
    if (fd < 0) { freeaddrinfo(res); return -1; }
    flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    rc = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc != 0 && errno != EINPROGRESS) { close(fd); return -1; }
    if (rc != 0) {
        if (mqtt_wait(fd, POLLOUT, timeout_ms) != 0 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
            close(fd);
            return -1;
        }
    }
    fcntl(fd, F_SETFL, flags);
    return fd;
}

static int mqtt_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "mqtt_", 5) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("net");
    if (strcmp(name, "mqtt_connect") == 0 && nargs >= 4) {
        const char *host = kz_ext_cstr(args[0]);
        int port = (int)kz_ext_i64(args[1]);
        const char *cid = kz_ext_cstr(args[2]);
        int64_t timeout_ms = kz_ext_i64(args[3]);
        unsigned char pkt[512];
        unsigned char ack[4];
        size_t idn, rem, n = 0;
        int fd;
        MqttSock *s;
        int64_t h;
        if (!cid) cid = "kaze";
        idn = strlen(cid);
        if (idn > 200) {
            kz_ext_recover("E_EXT_MQTT_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        fd = mqtt_connect_fd(host, port, timeout_ms);
        if (fd < 0) {
            kz_ext_recover("E_EXT_MQTT_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        rem = 10 + 2 + idn;
        pkt[n++] = 0x10;
        pkt[n++] = (unsigned char)rem;
        pkt[n++] = 0; pkt[n++] = 4;
        pkt[n++] = 'M'; pkt[n++] = 'Q'; pkt[n++] = 'T'; pkt[n++] = 'T';
        pkt[n++] = 4; pkt[n++] = 2; pkt[n++] = 0; pkt[n++] = 60;
        pkt[n++] = (unsigned char)((idn >> 8) & 255);
        pkt[n++] = (unsigned char)(idn & 255);
        memcpy(pkt + n, cid, idn);
        n += idn;
        if (!mqtt_send_all(fd, pkt, n) || !mqtt_recv_all(fd, ack, 4, timeout_ms) ||
            ack[0] != 0x20 || ack[3] != 0) {
            close(fd);
            kz_ext_recover("E_EXT_MQTT_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        s = (MqttSock *)calloc(1, sizeof *s);
        if (!s) {
            close(fd);
            kz_ext_recover("E_EXT_MQTT_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        s->fd = fd;
        h = kz_ext_slot_put(g_slots, MQTT_MAX, &g_next, MQTT_TAG, s);
        if (!h) {
            close(fd); free(s);
            kz_ext_recover("E_EXT_MQTT_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(h);
        return 1;
    }
    if (strcmp(name, "mqtt_publish") == 0 && nargs >= 3) {
        MqttSock *s = (MqttSock *)kz_ext_slot_get(g_slots, MQTT_MAX, MQTT_TAG, kz_ext_i64(args[0]));
        const char *topic = kz_ext_cstr(args[1]);
        const char *payload = kz_ext_cstr(args[2]);
        unsigned char pkt[1024];
        size_t tn = topic ? strlen(topic) : 0;
        size_t pn = payload ? strlen(payload) : 0;
        size_t rem = 2 + tn + pn, n = 0;
        if (!s || tn == 0 || rem > 1000) {
            kz_ext_recover("E_EXT_MQTT_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        pkt[n++] = 0x30;
        pkt[n++] = (unsigned char)rem;
        pkt[n++] = (unsigned char)((tn >> 8) & 255);
        pkt[n++] = (unsigned char)(tn & 255);
        memcpy(pkt + n, topic, tn); n += tn;
        memcpy(pkt + n, payload ? payload : "", pn); n += pn;
        if (!mqtt_send_all(s->fd, pkt, n)) {
            kz_ext_recover("E_EXT_MQTT_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "mqtt_ping") == 0 && nargs >= 1) {
        MqttSock *s = (MqttSock *)kz_ext_slot_get(g_slots, MQTT_MAX, MQTT_TAG, kz_ext_i64(args[0]));
        unsigned char req[2] = { 0xC0, 0x00 };
        unsigned char resp[2];
        if (!s || !mqtt_send_all(s->fd, req, 2) || !mqtt_recv_all(s->fd, resp, 2, 2000) ||
            resp[0] != 0xD0) {
            kz_ext_recover("E_EXT_MQTT_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "mqtt_close") == 0 && nargs >= 1) {
        MqttSock *s = (MqttSock *)kz_ext_slot_close(g_slots, MQTT_MAX, MQTT_TAG, kz_ext_i64(args[0]));
        unsigned char disc[2] = { 0xE0, 0x00 };
        if (!s) { *out = kz_kir_bool(0); return 1; }
        mqtt_send_all(s->fd, disc, 2);
        close(s->fd);
        free(s);
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void mqtt_shutdown(void) {}

void kz_ext_register_mqtt(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "mqtt";
    d.required_cap = "net";
    d.dispatch = mqtt_dispatch;
    d.shutdown = mqtt_shutdown;
    kz_ext_register(&d);
}
