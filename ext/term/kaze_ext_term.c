/* kaze_ext_term.c -- raw mode, size, color. */
#include "kaze_ext_term.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static kz_kir_ext_fn g_prev = NULL;
static struct termios g_saved;
static int g_have_saved = 0;

static int term_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "term_", 5) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("memory");
    if (strcmp(name, "term_is_tty") == 0) {
        *out = kz_kir_bool(isatty(STDIN_FILENO));
        return 1;
    }
    if (strcmp(name, "term_cols") == 0 || strcmp(name, "term_rows") == 0) {
        struct winsize ws;
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 && ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) != 0) {
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(strcmp(name, "term_cols") == 0 ? ws.ws_col : ws.ws_row);
        return 1;
    }
    if (strcmp(name, "term_color") == 0) {
        const char *term = getenv("TERM");
        int color = isatty(STDOUT_FILENO) && term && strcmp(term, "dumb") != 0;
        *out = kz_kir_bool(color);
        return 1;
    }
    if (strcmp(name, "term_raw") == 0) {
        struct termios raw;
        if (!isatty(STDIN_FILENO) || tcgetattr(STDIN_FILENO, &g_saved) != 0) {
            kz_ext_recover("E_EXT_TERM_NOTTY");
            *out = kz_kir_bool(0);
            return 1;
        }
        g_have_saved = 1;
        raw = g_saved;
        raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) {
            kz_ext_recover("E_EXT_TERM_NOTTY");
            *out = kz_kir_bool(0);
            return 1;
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "term_restore") == 0) {
        if (!g_have_saved) {
            *out = kz_kir_bool(1);
            return 1;
        }
        *out = kz_kir_bool(tcsetattr(STDIN_FILENO, TCSANOW, &g_saved) == 0);
        g_have_saved = 0;
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void term_shutdown(void)
{
    if (g_have_saved) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_saved);
        g_have_saved = 0;
    }
}

void kz_ext_register_term(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "term";
    d.required_cap = "memory";
    d.dispatch = term_dispatch;
    d.shutdown = term_shutdown;
    kz_ext_register(&d);
}
