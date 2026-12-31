/* kaze_ext_serial.c -- host serial ports. */
#include "kaze_ext_serial.h"
#include "kaze_ext_abi.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define SERIAL_MAX 8
#define SERIAL_TAG 0x91u

typedef struct {
    int fd;
} Serial;

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_slots[SERIAL_MAX];
static uint32_t g_next = 1;

static speed_t baud_of(int baud)
{
    if (baud == 9600) return B9600;
    if (baud == 19200) return B19200;
    if (baud == 38400) return B38400;
    if (baud == 57600) return B57600;
    if (baud == 115200) return B115200;
    return B9600;
}

static int serial_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "serial_", 7) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("memory");
    if (strcmp(name, "serial_open") == 0 && nargs >= 2) {
        const char *path = kz_ext_cstr(args[0]);
        int baud = (int)kz_ext_i64(args[1]);
        int fd;
        struct termios tio;
        Serial *s;
        int64_t h;
        if (!path || path[0] != '/' || strstr(path, "..") != NULL) {
            kz_ext_recover("E_EXT_SERIAL_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (fd < 0 || !isatty(fd) || tcgetattr(fd, &tio) != 0) {
            if (fd >= 0) close(fd);
            kz_ext_recover("E_EXT_SERIAL_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        cfmakeraw(&tio);
        cfsetispeed(&tio, baud_of(baud));
        cfsetospeed(&tio, baud_of(baud));
        tio.c_cflag |= (CLOCAL | CREAD);
        if (tcsetattr(fd, TCSANOW, &tio) != 0) {
            close(fd);
            kz_ext_recover("E_EXT_SERIAL_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        s = (Serial *)calloc(1, sizeof *s);
        s->fd = fd;
        h = kz_ext_slot_put(g_slots, SERIAL_MAX, &g_next, SERIAL_TAG, s);
        *out = kz_kir_i64(h);
        return 1;
    }
    if (strcmp(name, "serial_write") == 0 && nargs >= 2) {
        Serial *s = (Serial *)kz_ext_slot_get(g_slots, SERIAL_MAX, SERIAL_TAG, kz_ext_i64(args[0]));
        const char *msg = kz_ext_cstr(args[1]);
        size_t n = msg ? strlen(msg) : 0;
        if (!s) { kz_ext_recover("E_EXT_SERIAL_HANDLE"); *out = kz_kir_bool(0); return 1; }
        *out = kz_kir_bool(write(s->fd, msg ? msg : "", n) == (ssize_t)n);
        return 1;
    }
    if (strcmp(name, "serial_read") == 0 && nargs >= 1) {
        Serial *s = (Serial *)kz_ext_slot_get(g_slots, SERIAL_MAX, SERIAL_TAG, kz_ext_i64(args[0]));
        char buf[1024];
        ssize_t n;
        if (!s) { kz_ext_recover("E_EXT_SERIAL_HANDLE"); *out = kz_kir_str(""); return 1; }
        n = read(s->fd, buf, sizeof buf - 1);
        if (n < 0) n = 0;
        buf[n] = 0;
        *out = kz_ext_str_n(buf, (size_t)n);
        return 1;
    }
    if (strcmp(name, "serial_close") == 0 && nargs >= 1) {
        Serial *s = (Serial *)kz_ext_slot_close(g_slots, SERIAL_MAX, SERIAL_TAG, kz_ext_i64(args[0]));
        if (s) { close(s->fd); free(s); }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void serial_shutdown(void)
{
    uint32_t i;
    for (i = 0; i < SERIAL_MAX; i++) {
        Serial *s = (Serial *)g_slots[i].ptr;
        if (!s) continue;
        close(s->fd);
        free(s);
        g_slots[i].ptr = NULL;
    }
}

void kz_ext_register_serial(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "serial";
    d.required_cap = "memory";
    d.dispatch = serial_dispatch;
    d.shutdown = serial_shutdown;
    kz_ext_register(&d);
}
