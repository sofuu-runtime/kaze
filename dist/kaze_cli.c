/* kaze_cli.c -- the unified Kaze command-line driver.
 *
 * This is the user-facing `kaze` executable.  It owns process creation, the
 * multi-file module loader, automatic subsystem linking, and the command
 * surface; the pure-Kaze compiler is linked into the same binary and called
 * in a forked child for each compilation.  A child is used for two reasons:
 * the compiler's generated entry point owns a single arena, and a compiler
 * trap must not take the driver (or an LSP session) down with it.  The child
 * is created with fork(), never with exec() of a sibling `kaze` binary, so a
 * copied executable works with no ./bin directory beside it.
 *
 * Exit codes:
 *   0   success
 *   1   compile/check/verify diagnostic
 *   2   CLI usage or setup error
 *   70  runtime trap (a program's own exit status is passed through)
 *
 * The runtime sources are embedded at build time (dist/kaze_embedded_rt.h).
 * Pre-built static archives in <prefix>/lib/kaze, when present, are preferred
 * for speed; otherwise the needed C files are materialised from the embedded
 * copies in a temporary directory.
 */
#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
/* _POSIX_C_SOURCE alone does not expose mkdtemp on Darwin. */
char *mkdtemp(char *);
#endif

#include "kaze_embedded_rt.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#ifndef KAZE_VERSION
#define KAZE_VERSION "1.0"
#endif

/* The two library entry points.  They are generated C `main` functions whose
 * names are remapped with -Dmain=... by scripts/build-cli.sh. */
extern int kaze_compiler_main(int argc, char **argv);
#include "kaze_embed.h"
#include "kaze_bc_verify.h"
#include "kaze_kir_verify.h"
#include "kaze_kir_bc.h"
#include "kaze_ed25519.h"
#if KAZE_HAVE_VERIFIER
extern int kaze_verify_main(int argc, char **argv);
#endif

#define KAZE_EXIT_OK 0
#define KAZE_EXIT_DIAG 1
#define KAZE_EXIT_USAGE 2
#define KAZE_EXIT_TRAP 70

/* ------------------------------------------------------------------ */
/* small utilities                                                     */
/* ------------------------------------------------------------------ */

static char *native_tool_path(void);
static int g_verbose = 0;
static int g_keep_temps = 0;
static int g_in_child = 0;

static void die_oom(void) {
    fputs("kaze: out of memory\n", stderr);
    _exit(KAZE_EXIT_TRAP);
}

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (p == NULL) die_oom();
    return p;
}

static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (q == NULL) die_oom();
    return q;
}

static char *xstrdup(const char *s) {
    size_t n = s ? strlen(s) : 0;
    char *p = (char *)xmalloc(n + 1);
    if (n) memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static char *xasprintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) die_oom();
    char *p = (char *)xmalloc((size_t)n + 1);
    va_start(ap, fmt);
    vsnprintf(p, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return p;
}

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Buf;

static void buf_init(Buf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void buf_reserve(Buf *b, size_t extra) {
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < need) cap *= 2;
    b->data = (char *)xrealloc(b->data, cap);
    b->cap = cap;
}

static void buf_append(Buf *b, const void *p, size_t n) {
    buf_reserve(b, n);
    if (n) memcpy(b->data + b->len, p, n);
    b->len += n;
    b->data[b->len] = 0;
}

static void buf_appends(Buf *b, const char *s) {
    if (s != NULL) buf_append(b, s, strlen(s));
}

static void buf_appendc(Buf *b, char c) {
    buf_append(b, &c, 1);
}

static void buf_free(Buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

typedef struct {
    char **items;
    size_t len;
    size_t cap;
} StrVec;

static void vec_init(StrVec *v) {
    v->items = NULL;
    v->len = 0;
    v->cap = 0;
}

static void svec_push(StrVec *v, const char *s) {
    if (v->len + 1 > v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 8;
        v->items = (char **)xrealloc(v->items, cap * sizeof(char *));
        v->cap = cap;
    }
    /* A NULL push is the argv terminator, not an empty argument. Storing ""
     * here left execvp reading past the end of the vector for a NULL, which
     * only survived because the following heap word was often zero; the ASan
     * build's extra flags moved the allocation and made execvp fail EFAULT. */
    v->items[v->len++] = s ? xstrdup(s) : NULL;
}

static void vec_push_owned(StrVec *v, char *s) {
    if (v->len + 1 > v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 8;
        v->items = (char **)xrealloc(v->items, cap * sizeof(char *));
        v->cap = cap;
    }
    v->items[v->len++] = s;
}

static int vec_has(const StrVec *v, const char *s) {
    size_t i;
    for (i = 0; i < v->len; i++) {
        if (strcmp(v->items[i], s) == 0) return 1;
    }
    return 0;
}

static void vec_free(StrVec *v) {
    size_t i;
    for (i = 0; i < v->len; i++) free(v->items[i]);
    free(v->items);
    v->items = NULL;
    v->len = 0;
    v->cap = 0;
}

/* ------------------------------------------------------------------ */
/* temporary files and cleanup                                         */
/* ------------------------------------------------------------------ */

#define MAX_TRACKED 8192
static char *g_tracked_paths[MAX_TRACKED];
static int g_tracked_path_count = 0;
static char *g_tracked_dirs[MAX_TRACKED];
static int g_tracked_dir_count = 0;

static void track_path(const char *p) {
    if (p == NULL || p[0] == 0) return;
    if (g_tracked_path_count < MAX_TRACKED) {
        g_tracked_paths[g_tracked_path_count++] = xstrdup(p);
    }
}

static void track_dir(const char *p) {
    if (p == NULL || p[0] == 0) return;
    if (g_tracked_dir_count < MAX_TRACKED) {
        g_tracked_dirs[g_tracked_dir_count++] = xstrdup(p);
    }
}

static char *path_join(const char *a, const char *b);

/* Remove a directory tree without assuming the host has `rm -r`.  Build
 * scratch directories contain an `include/`, a `src/`, generated C and the
 * program itself, so a bare rmdir is not enough. */
static void remove_tree(const char *path) {
    struct stat st;
    DIR *dir;
    struct dirent *ent;
    if (path == NULL || lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        unlink(path);
        return;
    }
    dir = opendir(path);
    if (dir != NULL) {
        while ((ent = readdir(dir)) != NULL) {
            char *child;
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            child = path_join(path, ent->d_name);
            remove_tree(child);
            free(child);
        }
        closedir(dir);
    }
    rmdir(path);
}

static void cleanup_temps(void) {
    int i;
    if (g_in_child || g_keep_temps) return;
    for (i = 0; i < g_tracked_path_count; i++) {
        unlink(g_tracked_paths[i]);
        free(g_tracked_paths[i]);
    }
    g_tracked_path_count = 0;
    for (i = g_tracked_dir_count - 1; i >= 0; i--) {
        remove_tree(g_tracked_dirs[i]);
        free(g_tracked_dirs[i]);
    }
    g_tracked_dir_count = 0;
}

static void cleanup_signal(int sig) {
    int i;
    g_keep_temps = 0;
    g_in_child = 0;
    for (i = 0; i < g_tracked_path_count; i++) unlink(g_tracked_paths[i]);
    for (i = g_tracked_dir_count - 1; i >= 0; i--) remove_tree(g_tracked_dirs[i]);
    _exit(128 + sig);
}

static void install_cleanup(void) {
    struct sigaction sa;
    atexit(cleanup_temps);
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = cleanup_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}

static const char *temp_root(void) {
    const char *t = getenv("TMPDIR");
    if (t != NULL && t[0] != 0) return t;
    return "/tmp";
}

static char *make_temp_dir(const char *prefix) {
    const char *root = temp_root();
    size_t n = strlen(root) + strlen(prefix) + 16;
    char *tpl = (char *)xmalloc(n);
    snprintf(tpl, n, "%s/%sXXXXXX", root, prefix);
    if (mkdtemp(tpl) == NULL) {
        fprintf(stderr, "kaze: cannot create a temporary directory under %s: %s\n",
                root, strerror(errno));
        free(tpl);
        return NULL;
    }
    track_dir(tpl);
    return tpl;
}

/* Write every byte through an already-open descriptor. Used where the name was
 * created with mkstemp: closing and reopening by name would discard the O_EXCL
 * protection mkstemp just established. */
static int write_fd_all(int fd, const void *data, size_t len) {
    const char *p = (const char *)data;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int write_file_raw(const char *path, const void *data, size_t len, int mode) {
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) return -1;
    if (len && fwrite(data, 1, len, fp) != len) {
        fclose(fp);
        return -1;
    }
    if (fclose(fp) != 0) return -1;
    chmod(path, (mode_t)mode);
    return 0;
}

static int write_tracked(const char *path, const void *data, size_t len, int mode) {
    int rc = write_file_raw(path, data, len, mode);
    if (rc == 0) track_path(path);
    return rc;
}

static int read_file(const char *path, Buf *out) {
    FILE *fp = fopen(path, "rb");
    char chunk[8192];
    size_t n;
    if (fp == NULL) return -1;
    while ((n = fread(chunk, 1, sizeof chunk, fp)) > 0) buf_append(out, chunk, n);
    if (ferror(fp)) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    return 0;
}

static int path_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static int is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int is_regular(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static char *path_join(const char *a, const char *b) {
    if (a == NULL || a[0] == 0) return xstrdup(b);
    size_t na = strlen(a);
    size_t nb = strlen(b);
    int slash = (a[na - 1] != '/');
    char *p = (char *)xmalloc(na + nb + 2);
    memcpy(p, a, na);
    size_t o = na;
    if (slash) p[o++] = '/';
    memcpy(p + o, b, nb);
    p[o + nb] = 0;
    return p;
}

static char *path_dirname(const char *p) {
    const char *slash = strrchr(p, '/');
    if (slash == NULL) return xstrdup(".");
    if (slash == p) return xstrdup("/");
    size_t n = (size_t)(slash - p);
    char *out = (char *)xmalloc(n + 1);
    memcpy(out, p, n);
    out[n] = 0;
    return out;
}

static const char *path_basename(const char *p) {
    const char *slash = strrchr(p, '/');
    return slash ? slash + 1 : p;
}

static char *canonical_path(const char *p) {
    char buf[PATH_MAX];
    if (realpath(p, buf) != NULL) return xstrdup(buf);
    return NULL;
}

static int mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    size_t n;
    size_t i;
    if (path == NULL || path[0] == 0) return -1;
    n = strlen(path);
    if (n >= sizeof tmp) return -1;
    memcpy(tmp, path, n + 1);
    while (n > 1 && tmp[n - 1] == '/') tmp[--n] = 0;
    for (i = 1; i < n; i++) {
        if (tmp[i] == '/') {
            char save = tmp[i];
            tmp[i] = 0;
            if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return -1;
            tmp[i] = save;
        }
    }
    if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* process helpers                                                     */
/* ------------------------------------------------------------------ */

static int wait_status(pid_t pid) {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return KAZE_EXIT_TRAP;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return KAZE_EXIT_TRAP;
}

static int run_child(char *const argv[]) {
    pid_t pid;
    fflush(NULL);
    pid = fork();
    if (pid < 0) return KAZE_EXIT_TRAP;
    if (pid == 0) {
        execvp(argv[0], argv);
        fprintf(stderr, "kaze: cannot run %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    return wait_status(pid);
}

/* Read a child's stdout+stderr into out.  Only the verifier-less build
 * uses it, so keep strict compilers quiet when the verifier is embedded. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((unused))
#endif
static int capture_child(char *const argv[], const char *cwd, Buf *out) {
    int fds[2];
    pid_t pid;
    if (pipe(fds) != 0) return KAZE_EXIT_TRAP;
    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return KAZE_EXIT_TRAP;
    }
    if (pid == 0) {
        if (cwd != NULL && chdir(cwd) != 0) _exit(127);
        close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) < 0 || dup2(fds[1], STDERR_FILENO) < 0) _exit(70);
        close(fds[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(fds[1]);
    for (;;) {
        char chunk[8192];
        ssize_t n = read(fds[0], chunk, sizeof chunk);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        buf_append(out, chunk, (size_t)n);
    }
    close(fds[0]);
    return wait_status(pid);
}

typedef enum { ENTRY_COMPILER = 0, ENTRY_VERIFIER = 1 } EntryKind;

static int capture_entry(EntryKind kind, char *const argv[], Buf *out) {
    int fds[2];
    pid_t pid;
    if (pipe(fds) != 0) return KAZE_EXIT_TRAP;
    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return KAZE_EXIT_TRAP;
    }
    if (pid == 0) {
        int rc;
        g_in_child = 1;
        close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) < 0 || dup2(fds[1], STDERR_FILENO) < 0) _exit(70);
        close(fds[1]);
        if (kind == ENTRY_VERIFIER) {
#if KAZE_HAVE_VERIFIER
            int argc = 0;
            while (argv[argc] != NULL) argc++;
            rc = kaze_verify_main(argc, (char **)argv);
#else
            rc = 2;
#endif
        } else {
            int argc = 0;
            while (argv[argc] != NULL) argc++;
            rc = kaze_compiler_main(argc, (char **)argv);
        }
        fflush(NULL);
        _exit(rc);
    }
    close(fds[1]);
    for (;;) {
        char chunk[8192];
        ssize_t n = read(fds[0], chunk, sizeof chunk);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        buf_append(out, chunk, (size_t)n);
    }
    close(fds[0]);
    return wait_status(pid);
}

static int run_compiler(char *const argv[], Buf *out) {
    return capture_entry(ENTRY_COMPILER, argv, out);
}

static int run_program_capture(const char *path, char *const argv[], const char *cwd, Buf *out) {
    int fds[2];
    pid_t pid;
    if (pipe(fds) != 0) return KAZE_EXIT_TRAP;
    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return KAZE_EXIT_TRAP;
    }
    if (pid == 0) {
        if (cwd != NULL && chdir(cwd) != 0) _exit(127);
        close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) < 0 || dup2(fds[1], STDERR_FILENO) < 0) _exit(70);
        close(fds[1]);
        execv(path, argv);
        _exit(127);
    }
    close(fds[1]);
    for (;;) {
        char chunk[8192];
        ssize_t n = read(fds[0], chunk, sizeof chunk);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        buf_append(out, chunk, (size_t)n);
    }
    close(fds[0]);
    return wait_status(pid);
}

/* ------------------------------------------------------------------ */
/* installation layout                                                 */
/* ------------------------------------------------------------------ */

static char *g_self_path = NULL;
static char *g_exe_dir = NULL;
static char *g_prefix_dir = NULL;

static char *find_self_path(const char *argv0) {
#if defined(__APPLE__)
    char small[PATH_MAX];
    uint32_t size = (uint32_t)sizeof small;
    if (_NSGetExecutablePath(small, &size) == 0) {
        char *r = canonical_path(small);
        if (r != NULL) return r;
    }
#elif defined(__linux__)
    char buf[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n > 0) {
        buf[n] = 0;
        return xstrdup(buf);
    }
#endif
    if (argv0 != NULL && strchr(argv0, '/') != NULL) {
        char *r = canonical_path(argv0);
        if (r != NULL) return r;
    }
    {
        const char *path = getenv("PATH");
        if (path != NULL && argv0 != NULL) {
            const char *p = path;
            while (*p) {
                const char *colon = strchr(p, ':');
                size_t n = colon ? (size_t)(colon - p) : strlen(p);
                if (n > 0) {
                    char *cand = (char *)xmalloc(n + 1 + strlen(argv0) + 1);
                    memcpy(cand, p, n);
                    cand[n] = '/';
                    strcpy(cand + n + 1, argv0);
                    if (access(cand, X_OK) == 0) {
                        char *r = canonical_path(cand);
                        free(cand);
                        if (r != NULL) return r;
                    }
                    free(cand);
                }
                if (!colon) break;
                p = colon + 1;
            }
        }
    }
    return xstrdup(argv0 ? argv0 : "kaze");
}

static void init_paths(const char *argv0) {
    g_self_path = find_self_path(argv0);
    g_exe_dir = path_dirname(g_self_path);
    g_prefix_dir = path_dirname(g_exe_dir);
}

/* An auto-discovered stdlib is only used when the Plan 19 ML modules are
 * present.  An older install can leave share/kaze/std behind with only the
 * original modules; preferring it would keep `std/nn` broken after an
 * upgrade.  An explicit KAZE_STD_DIR is always trusted as the developer's
 * override. */
static int std_dir_has_core(const char *dir) {
    static const char *core[] = {
        "nn.kaze", "optim.kaze", "data.kaze", "json.kaze", "ml.kaze"
    };
    int i;
    for (i = 0; i < (int)(sizeof core / sizeof core[0]); i++) {
        char *path = path_join(dir, core[i]);
        int ok = is_regular(path);
        free(path);
        if (!ok) return 0;
    }
    return 1;
}

/* The stdlib directory.  Search order is explicit, then installed, then a
 * source checkout (bin/kaze -> ../lib).  When none is usable the caller
 * materialises the stdlib embedded in this executable. */
static char *find_std_dir(void) {
    const char *env = getenv("KAZE_STD_DIR");
    char *cand;
    if (env != NULL && env[0] != 0 && is_dir(env)) return xstrdup(env);
    cand = path_join(g_prefix_dir, "share/kaze/std");
    if (is_dir(cand) && std_dir_has_core(cand)) return cand;
    free(cand);
    cand = path_join(g_exe_dir, "../share/kaze/std");
    if (is_dir(cand) && std_dir_has_core(cand)) return cand;
    free(cand);
    cand = path_join(g_exe_dir, "../lib");
    if (is_dir(cand) && std_dir_has_core(cand)) return cand;
    free(cand);
    cand = path_join(g_prefix_dir, "lib");
    if (is_dir(cand) && std_dir_has_core(cand)) return cand;
    free(cand);
    return NULL;
}

/* The directory holding libkaze_*.a, when the tree was installed. */
static char *find_lib_dir(void) {
    const char *env = getenv("KAZE_LIB_DIR");
    char *cand;
    if (env != NULL && env[0] != 0) return xstrdup(env);
    cand = path_join(g_prefix_dir, "lib/kaze");
    if (is_dir(cand)) return cand;
    free(cand);
    cand = path_join(g_exe_dir, "../lib/kaze");
    if (is_dir(cand)) return cand;
    free(cand);
    cand = path_join(g_exe_dir, "../dist/lib");
    if (is_dir(cand)) return cand;
    free(cand);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* embedded runtime                                                    */
/* ------------------------------------------------------------------ */

static const struct kaze_embedded_blob *embedded_find(const char *name) {
    int i;
    for (i = 0; i < KAZE_EMBEDDED_BLOB_COUNT; i++) {
        if (strcmp(kaze_embedded_blobs[i].name, name) == 0) return &kaze_embedded_blobs[i];
    }
    return NULL;
}

static int embedded_write(const char *dir, const char *name) {
    const struct kaze_embedded_blob *b = embedded_find(name);
    char *path;
    int rc;
    if (b == NULL) return -1;
    path = path_join(dir, name);
    rc = write_tracked(path, b->data, (size_t)b->size, 0644);
    free(path);
    return rc;
}

static int embedded_write_suffix(const char *dir, const char *suffix) {
    int i;
    for (i = 0; i < KAZE_EMBEDDED_BLOB_COUNT; i++) {
        const char *name = kaze_embedded_blobs[i].name;
        size_t nl = strlen(name);
        size_t sl = strlen(suffix);
        if (nl >= sl && strcmp(name + nl - sl, suffix) == 0) {
            if (embedded_write(dir, name) != 0) return -1;
        }
    }
    return 0;
}

/* Extract the embedded stdlib into a tracked temp directory.  The compiler is
 * handed the path through KAZE_STD_DIR, so every verb (check, run, build,
 * compile, verify, test, fmt, lsp) resolves std/ identically.  The directory
 * is registered with cleanup_temps and removed on normal exit or a signal. */
static char *materialize_embedded_std(void) {
#ifdef KAZE_EMBEDDED_STD_COUNT
    char *dir = make_temp_dir("kaze-std-");
    int i;
    if (dir == NULL) return NULL;
    for (i = 0; i < KAZE_EMBEDDED_STD_COUNT; i++) {
        const struct kaze_embedded_blob *b = &kaze_embedded_std_blobs[i];
        char *path = path_join(dir, b->name);
        int rc;
        if (path == NULL) return NULL;
        rc = write_tracked(path, b->data, (size_t)b->size, 0644);
        free(path);
        if (rc != 0) {
            fprintf(stderr, "kaze: cannot materialise embedded stdlib %s: %s\n",
                    b->name, strerror(errno));
            return NULL;
        }
    }
    return dir;
#else
    return NULL;
#endif
}

/* ------------------------------------------------------------------ */
/* multi-file module loader                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    char *file;
    int line;
} LineOrigin;

typedef struct {
    Buf text;
    LineOrigin *map;
    size_t map_len;
    size_t map_cap;
} BundlePart;

typedef struct {
    BundlePart *parts;
    size_t parts_len;
    size_t parts_cap;
    StrVec needs;
    StrVec seen;
    StrVec stack;
    int used_imports;
    int failed;
    char error[2048];
    const char *std_dir;
} Bundler;

typedef struct {
    Buf text;
    LineOrigin *map;
    size_t map_len;
    char *path;
    int bundled;
} BundledSource;

static void bundle_part_init(BundlePart *p) {
    buf_init(&p->text);
    p->map = NULL;
    p->map_len = 0;
    p->map_cap = 0;
}

static void bundle_part_free(BundlePart *p) {
    buf_free(&p->text);
    free(p->map);
    p->map = NULL;
    p->map_len = 0;
    p->map_cap = 0;
}

static void bundle_part_line(BundlePart *p, const char *file, int line, const char *text, size_t len) {
    if (p->map_len + 1 > p->map_cap) {
        size_t cap = p->map_cap ? p->map_cap * 2 : 64;
        p->map = (LineOrigin *)xrealloc(p->map, cap * sizeof(LineOrigin));
        p->map_cap = cap;
    }
    p->map[p->map_len].file = xstrdup(file);
    p->map[p->map_len].line = line;
    p->map_len++;
    buf_append(&p->text, text, len);
}

static void bundle_error(Bundler *b, const char *fmt, ...) {
    va_list ap;
    if (b->failed) return;
    b->failed = 1;
    va_start(ap, fmt);
    vsnprintf(b->error, sizeof b->error, fmt, ap);
    va_end(ap);
}

static int bundle_add_part(Bundler *b, BundlePart *p) {
    if (b->parts_len + 1 > b->parts_cap) {
        size_t cap = b->parts_cap ? b->parts_cap * 2 : 4;
        b->parts = (BundlePart *)xrealloc(b->parts, cap * sizeof(BundlePart));
        b->parts_cap = cap;
    }
    b->parts[b->parts_len++] = *p;
    bundle_part_init(p);
    return 0;
}

/* Strip a trailing CR and surrounding whitespace for header inspection. */
static void trim_span(const char *s, size_t n, size_t *a, size_t *b) {
    size_t x = 0;
    size_t y = n;
    while (x < y && (s[x] == ' ' || s[x] == '\t')) x++;
    while (y > x && (s[y - 1] == ' ' || s[y - 1] == '\t' || s[y - 1] == '\r')) y--;
    *a = x;
    *b = y;
}

static int parse_use_line(const char *line, size_t n, char **target) {
    size_t a, z, i;
    trim_span(line, n, &a, &z);
    if (z < a + 4) return 0;
    if (strncmp(line + a, "use", 3) != 0) return 0;
    if (!(line[a + 3] == ' ' || line[a + 3] == '\t')) return 0;
    i = a + 3;
    while (i < z && (line[i] == ' ' || line[i] == '\t')) i++;
    if (i >= z || line[i] != '"') return 0;
    i++;
    size_t start = i;
    while (i < z && line[i] != '"') i++;
    if (i >= z) return 0;
    *target = (char *)xmalloc(i - start + 1);
    memcpy(*target, line + start, i - start);
    (*target)[i - start] = 0;
    return 1;
}

/* Parse "needs: a, b" and append names.  Returns 1 when the line is a needs
 * declaration, even when it names nothing. */
static int parse_needs_line(const char *line, size_t n, StrVec *needs) {
    size_t a, z, i;
    trim_span(line, n, &a, &z);
    if (z < a + 6) return 0;
    if (strncmp(line + a, "needs:", 6) != 0) return 0;
    i = a + 6;
    while (i < z) {
        while (i < z && (line[i] == ' ' || line[i] == '\t' || line[i] == ',')) i++;
        size_t start = i;
        while (i < z && line[i] != ',' && line[i] != '#' && line[i] != ' ' && line[i] != '\t') i++;
        if (i > start) {
            char *name = (char *)xmalloc(i - start + 1);
            memcpy(name, line + start, i - start);
            name[i - start] = 0;
            if (!vec_has(needs, name)) vec_push_owned(needs, name);
            else free(name);
        }
        if (i < z && line[i] == '#') break;
    }
    return 1;
}

static int has_kaze_suffix(const char *p) {
    size_t n = strlen(p);
    return n >= 5 && strcmp(p + n - 5, ".kaze") == 0;
}

static int try_use_candidate(const char *importer_dir, const char *cwd, const char *std_dir,
                             const char *target, char **out) {
    char *cand = NULL;
    if (target[0] == '/') {
        cand = xstrdup(target);
    } else if (strncmp(target, "std/", 4) == 0 && std_dir != NULL) {
        cand = path_join(std_dir, target + 4);
    } else if (strncmp(target, "std/", 4) == 0) {
        return 0;
    } else {
        cand = path_join(importer_dir, target);
    }
    if (cand != NULL) {
        if (is_regular(cand)) {
            *out = cand;
            return 1;
        }
        if (!has_kaze_suffix(cand)) {
            char *with_ext = xasprintf("%s.kaze", cand);
            if (is_regular(with_ext)) {
                free(cand);
                *out = with_ext;
                return 1;
            }
            free(with_ext);
        }
        free(cand);
    }
    if (target[0] != '/' && strncmp(target, "std/", 4) != 0) {
        cand = path_join(cwd, target);
        if (is_regular(cand)) {
            *out = cand;
            return 1;
        }
        if (!has_kaze_suffix(cand)) {
            char *with_ext = xasprintf("%s.kaze", cand);
            if (is_regular(with_ext)) {
                free(cand);
                *out = with_ext;
                return 1;
            }
            free(with_ext);
        }
        free(cand);
        if (std_dir != NULL) {
            cand = path_join(std_dir, target);
            if (is_regular(cand)) {
                *out = cand;
                return 1;
            }
            if (!has_kaze_suffix(cand)) {
                char *with_ext = xasprintf("%s.kaze", cand);
                if (is_regular(with_ext)) {
                    free(cand);
                    *out = with_ext;
                    return 1;
                }
                free(with_ext);
            }
            free(cand);
        }
    }
    return 0;
}

static int bundle_collect_file(Bundler *b, const char *path, const char *cwd, int depth);

static int bundle_collect_entry(Bundler *b, const char *path, const char *cwd) {
    return bundle_collect_file(b, path, cwd, 0);
}

static int bundle_collect_file(Bundler *b, const char *path, const char *cwd, int depth) {
    char *real = canonical_path(path);
    char *dir;
    Buf src;
    size_t pos = 0;
    int lineno = 0;
    BundlePart part;
    if (real == NULL) {
        bundle_error(b, "E_KAZE_IO: cannot read '%s': %s", path, strerror(errno));
        return -1;
    }
    if (depth > 128) {
        bundle_error(b, "E_KAZE_IMPORT: import nesting is deeper than 128 files at '%s'", real);
        free(real);
        return -1;
    }
    if (vec_has(&b->stack, real)) {
        Buf chain;
        size_t i;
        buf_init(&chain);
        for (i = 0; i < b->stack.len; i++) {
            buf_appends(&chain, b->stack.items[i]);
            buf_appends(&chain, " -> ");
        }
        buf_appends(&chain, real);
        bundle_error(b, "E_KAZE_IMPORT: import cycle: %s", chain.data ? chain.data : real);
        buf_free(&chain);
        free(real);
        return -1;
    }
    if (vec_has(&b->seen, real)) {
        free(real);
        return 0;
    }
    svec_push(&b->seen, real);
    svec_push(&b->stack, real);
    dir = path_dirname(real);
    buf_init(&src);
    if (read_file(real, &src) != 0) {
        bundle_error(b, "E_KAZE_IO: cannot read '%s': %s", real, strerror(errno));
        buf_free(&src);
        free(dir);
        free(real);
        return -1;
    }
    bundle_part_init(&part);
    while (pos < src.len) {
        size_t start = pos;
        size_t end;
        char *target = NULL;
        while (pos < src.len && src.data[pos] != '\n') pos++;
        end = pos;
        if (pos < src.len) pos++;
        lineno++;
        if (parse_use_line(src.data + start, end - start, &target)) {
            char *resolved = NULL;
            if (!try_use_candidate(dir, cwd, b->std_dir, target, &resolved)) {
                bundle_error(b, "E_KAZE_IO: %s:%d: cannot resolve '%s'", real, lineno, target);
                free(target);
                break;
            }
            b->used_imports = 1;
            free(target);
            if (bundle_collect_file(b, resolved, cwd, depth + 1) != 0) {
                free(resolved);
                break;
            }
            free(resolved);
            continue;
        }
        if (parse_needs_line(src.data + start, end - start, &b->needs)) {
            continue;
        }
        bundle_part_line(&part, real, lineno, src.data + start, end - start);
        buf_appendc(&part.text, '\n');
    }
    bundle_add_part(b, &part);
    /* pop the stack */
    if (b->stack.len > 0) {
        free(b->stack.items[b->stack.len - 1]);
        b->stack.len--;
    }
    free(dir);
    buf_free(&src);
    free(real);
    return b->failed ? -1 : 0;
}

static void bundled_source_init(BundledSource *bs) {
    buf_init(&bs->text);
    bs->map = NULL;
    bs->map_len = 0;
    bs->path = NULL;
    bs->bundled = 0;
}

static void bundled_source_free(BundledSource *bs) {
    buf_free(&bs->text);
    free(bs->map);
    bs->map = NULL;
    bs->map_len = 0;
    free(bs->path);
    bs->path = NULL;
    bs->bundled = 0;
}

static void bundled_add_line(BundledSource *bs, const char *file, int line,
                             const char *text, size_t len) {
    bs->map = (LineOrigin *)xrealloc(bs->map, (bs->map_len + 1) * sizeof(LineOrigin));
    bs->map[bs->map_len].file = xstrdup(file);
    bs->map[bs->map_len].line = line;
    bs->map_len++;
    buf_append(&bs->text, text, len);
}

/* Build a single source file for a program that uses modules.  When the file
 * has no `use` line, *bundled is 0 and the caller passes the original path to
 * the compiler (preserving line numbers exactly). */
static int bundle_source(const char *path, BundledSource *out, const char *std_dir, char *err, size_t errcap) {
    Bundler b;
    Buf src;
    size_t pos = 0;
    int lineno = 0;
    int has_use = 0;
    BundledSource result;
    bundled_source_init(&result);
    memset(&b, 0, sizeof b);
    vec_init(&b.needs);
    vec_init(&b.seen);
    vec_init(&b.stack);
    b.std_dir = std_dir;
    buf_init(&src);
    if (read_file(path, &src) != 0) {
        snprintf(err, errcap, "cannot read '%s': %s", path, strerror(errno));
        buf_free(&src);
        return -1;
    }
    /* A quick scan decides whether the loader is needed at all. */
    while (pos < src.len) {
        size_t start = pos;
        size_t end;
        char *target = NULL;
        while (pos < src.len && src.data[pos] != '\n') pos++;
        end = pos;
        if (pos < src.len) pos++;
        lineno++;
        if (parse_use_line(src.data + start, end - start, &target)) {
            has_use = 1;
            free(target);
            break;
        }
        (void)lineno;
    }
    buf_free(&src);
    if (!has_use) {
        out->path = xstrdup(path);
        out->bundled = 0;
        return 0;
    }
    {
        char *cwd = getcwd(NULL, 0);
        if (cwd == NULL) cwd = xstrdup(".");
        if (bundle_collect_entry(&b, path, cwd) != 0) {
            snprintf(err, errcap, "%s", b.error[0] ? b.error : "module loader failed");
            free(cwd);
            vec_free(&b.needs);
            vec_free(&b.seen);
            vec_free(&b.stack);
            return -1;
        }
        free(cwd);
    }
    if (b.failed) {
        snprintf(err, errcap, "%s", b.error[0] ? b.error : "module loader failed");
        vec_free(&b.needs);
        vec_free(&b.seen);
        vec_free(&b.stack);
        return -1;
    }
    /* needs first, mapped to the root file */
    if (b.needs.len > 0) {
        Buf line;
        size_t i;
        buf_init(&line);
        buf_appends(&line, "needs: ");
        for (i = 0; i < b.needs.len; i++) {
            if (i > 0) buf_appends(&line, ", ");
            buf_appends(&line, b.needs.items[i]);
        }
        buf_appendc(&line, '\n');
        bundled_add_line(&result, path, 1, line.data, line.len);
        buf_free(&line);
        bundled_add_line(&result, path, 1, "\n", 1);
    }
    {
        size_t i;
        for (i = 0; i < b.parts_len; i++) {
            size_t j;
            BundlePart *p = &b.parts[i];
            size_t line_start = 0;
            size_t map_i = 0;
            buf_append(&result.text, p->text.data ? p->text.data : "", p->text.len);
            for (j = 0; j < p->map_len; j++) {
                result.map = (LineOrigin *)xrealloc(result.map, (result.map_len + 1) * sizeof(LineOrigin));
                result.map[result.map_len].file = xstrdup(p->map[j].file);
                result.map[result.map_len].line = p->map[j].line;
                result.map_len++;
            }
            (void)line_start;
            (void)map_i;
            if (p->text.len == 0 || p->text.data[p->text.len - 1] != '\n') {
                buf_appendc(&result.text, '\n');
                result.map = (LineOrigin *)xrealloc(result.map, (result.map_len + 1) * sizeof(LineOrigin));
                result.map[result.map_len].file = xstrdup(path);
                result.map[result.map_len].line = 1;
                result.map_len++;
            }
            buf_appendc(&result.text, '\n');
            result.map = (LineOrigin *)xrealloc(result.map, (result.map_len + 1) * sizeof(LineOrigin));
            result.map[result.map_len].file = xstrdup(path);
            result.map[result.map_len].line = 1;
            result.map_len++;
        }
    }
    result.bundled = 1;
    *out = result;
    for (size_t i = 0; i < b.parts_len; i++) bundle_part_free(&b.parts[i]);
    free(b.parts);
    vec_free(&b.needs);
    vec_free(&b.seen);
    vec_free(&b.stack);
    return 0;
}

/* Write the bundled source to a tracked temporary file and return it. */
static char *materialize_bundle(BundledSource *bs, const char *dir) {
    char *path;
    if (bs->bundled == 0) return xstrdup(bs->path);
    path = xasprintf("%s/bundle-%ld.kaze", dir, (long)getpid());
    if (write_tracked(path, bs->text.data ? bs->text.data : "", bs->text.len, 0644) != 0) {
        free(path);
        return NULL;
    }
    return path;
}

/* ------------------------------------------------------------------ */
/* diagnostics                                                         */
/* ------------------------------------------------------------------ */

typedef struct {
    int line;
    char code[96];
    char *message;
    char *file;
} Diag;

typedef struct {
    Diag *items;
    size_t len;
    size_t cap;
} DiagVec;

static void diagvec_free(DiagVec *d) {
    size_t i;
    for (i = 0; i < d->len; i++) {
        free(d->items[i].message);
        free(d->items[i].file);
    }
    free(d->items);
    d->items = NULL;
    d->len = 0;
    d->cap = 0;
}

static void diagsvec_push(DiagVec *d, int line, const char *code, const char *msg) {
    if (d->len + 1 > d->cap) {
        size_t cap = d->cap ? d->cap * 2 : 8;
        d->items = (Diag *)xrealloc(d->items, cap * sizeof(Diag));
        d->cap = cap;
    }
    d->items[d->len].line = line;
    snprintf(d->items[d->len].code, sizeof d->items[d->len].code, "%s", code);
    d->items[d->len].message = xstrdup(msg);
    d->items[d->len].file = NULL;
    d->len++;
}

static int has_diagnostics(const char *text) {
    return text != NULL && strstr(text, "E_KAZE_") != NULL;
}

/* Parse the compiler's two stable one-line diagnostic forms:
 *     E_KAZE_... at line N: message          (the legacy one-file spelling)
 *     path.kaze:N: E_KAZE_...: message       (the module loader's spelling)
 * Keeping both in one parser is what lets `check --json` report a diagnostic
 * on an imported module without the driver knowing anything about modules.
 */
static void parse_diagnostics(const char *text, DiagVec *out) {
    const char *p = text;
    while (p != NULL && *p != 0) {
        const char *end = strchr(p, '\n');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        const char *s = p;
        const char *line_at = NULL;
        const char *code_at = NULL;
        char *file = NULL;
        char code[96];
        int line = 0;
        const char *msg = NULL;

        if (n > 2 && (s[0] == 'E' || s[0] == 'W') && s[1] == '_') {
            line_at = strstr(s, " at line ");
            if (line_at != NULL && line_at < p + n) {
                size_t cn = (size_t)(line_at - s);
                if (cn < sizeof code) {
                    memcpy(code, s, cn);
                    code[cn] = 0;
                    code_at = s;
                    line = atoi(line_at + 9);
                    msg = strchr(line_at + 9, ':');
                    if (msg != NULL) {
                        msg++;
                        while (*msg == ':' || *msg == ' ') msg++;
                    } else {
                        msg = line_at + 9;
                    }
                }
            }
        } else {
            /* Locate the `: E_CODE:` / `: W_CODE:` marker in the line. */
            const char *q;
            const char *marker = NULL;
            for (q = s; q + 4 < p + n; q++) {
                if (q[0] == ':' && q[1] == ' ' && (q[2] == 'E' || q[2] == 'W') && q[3] == '_') {
                    marker = q;
                    code_at = q + 2;
                    break;
                }
            }
            if (code_at != NULL) {
                const char *prev = NULL;
                const char *code_end = code_at;
                size_t cn;
                for (q = s; q < marker; q++) {
                    if (*q == ':') prev = q;
                }
                if (prev != NULL) {
                    line = atoi(prev + 1);
                    file = (char *)xmalloc((size_t)(prev - s) + 1);
                    memcpy(file, s, (size_t)(prev - s));
                    file[prev - s] = 0;
                }
                while (code_end < p + n && *code_end != ':' && *code_end != ' ') code_end++;
                cn = (size_t)(code_end - code_at);
                if (cn < sizeof code) {
                    memcpy(code, code_at, cn);
                    code[cn] = 0;
                    msg = code_end;
                    if (*msg == ':') msg++;
                    while (*msg == ':' || *msg == ' ') msg++;
                } else {
                    code_at = NULL;
                }
            }
        }

        if (code_at != NULL && msg != NULL) {
            size_t mn = (size_t)(p + n - msg);
            char *copy = (char *)xmalloc(mn + 1);
            memcpy(copy, msg, mn);
            copy[mn] = 0;
            diagsvec_push(out, line, code, copy);
            free(copy);
            if (file != NULL) {
                out->items[out->len - 1].file = file;
                file = NULL;
            }
        }
        free(file);
        if (end == NULL) break;
        p = end + 1;
    }
}

static void json_escape_fp(FILE *fp, const char *s) {
    const unsigned char *p = (const unsigned char *)(s ? s : "");
    fputc('"', fp);
    for (; *p != 0; p++) {
        unsigned char c = *p;
        switch (c) {
            case '"': fputs("\\\"", fp); break;
            case '\\': fputs("\\\\", fp); break;
            case '\n': fputs("\\n", fp); break;
            case '\r': fputs("\\r", fp); break;
            case '\t': fputs("\\t", fp); break;
            default:
                if (c < 0x20) fprintf(fp, "\\u%04x", c);
                else fputc(c, fp);
                break;
        }
    }
    fputc('"', fp);
}

/* ------------------------------------------------------------------ */
/* compiler invocations                                                */
/* ------------------------------------------------------------------ */

static int compiler_emit_c(const char *source, Buf *out) {
    char *argv[5];
    int rc;
    argv[0] = (char *)"kaze";
    argv[1] = (char *)"emit-c";
    argv[2] = (char *)source;
    argv[3] = NULL;
    buf_init(out);
    rc = run_compiler(argv, out);
    return rc;
}

static int compiler_emit_test_c(const char *source, Buf *out) {
    char *argv[5];
    int rc;
    argv[0] = (char *)"kaze";
    argv[1] = (char *)"test-c";
    argv[2] = (char *)source;
    argv[3] = NULL;
    buf_init(out);
    rc = run_compiler(argv, out);
    return rc;
}

static int compiler_check_opts(const char *source, const char *backend,
                               const char *target, Buf *out) {
    char *argv[6];
    int n = 0;
    int rc;
    argv[n++] = (char *)"kaze";
    argv[n++] = (char *)"check";
    argv[n++] = (char *)source;
    if (backend != NULL || target != NULL) {
        /* The compiler reads these positionally: backend, then target. */
        argv[n++] = (char *)(backend != NULL ? backend : "");
        argv[n++] = (char *)(target != NULL ? target : "");
    }
    argv[n] = NULL;
    buf_init(out);
    rc = run_compiler(argv, out);
    return rc;
}

static int compiler_check(const char *source, Buf *out) {
    return compiler_check_opts(source, NULL, NULL, out);
}

/* Refuse an unsupported backend/target pair before a build or run starts.
 * Returns 1 when the check named E_KAZE_BACKEND_UNSUPPORTED (and printed it). */
static int upfront_refusal(const char *source, const char *backend, const char *target) {
    Buf diag;
    int refused;
    (void)compiler_check_opts(source, backend, target, &diag);
    refused = diag.data != NULL && strstr(diag.data, "E_KAZE_BACKEND_UNSUPPORTED") != NULL;
    if (refused) fwrite(diag.data, 1, diag.len, stderr);
    buf_free(&diag);
    return refused;
}

/* Ask the compiler for the module's semantic AST hash.  The cache uses this
 * instead of the source bytes so a comment or whitespace edit reuses the
 * object (and, for Phase 16, the proof certificate). */
static int compiler_ast_hash(const char *source, char *out, size_t cap) {
    char *argv[5];
    Buf b;
    int rc;
    size_t i;
    if (cap > 0) out[0] = 0;
    argv[0] = (char *)"kaze";
    argv[1] = (char *)"ast-hash";
    argv[2] = (char *)source;
    argv[3] = NULL;
    buf_init(&b);
    rc = run_compiler(argv, &b);
    if (rc == 0 && b.data != NULL && strncmp(b.data, "module ", 7) == 0) {
        i = 7;
        while (i < b.len && b.data[i] != 0 && !isspace((unsigned char)b.data[i]) &&
               i - 7 + 1 < cap) {
            out[i - 7] = b.data[i];
            i++;
        }
        out[i - 7] = 0;
        rc = out[0] != 0 ? 0 : 1;
    } else {
        rc = 1;
    }
    buf_free(&b);
    return rc;
}

/* ------------------------------------------------------------------ */
/* feature scan and build pipeline                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    int tensor;
    int http;
    int parallel;
    int sitl;
    int metal;
    int blas;
    int bit;
    int ioq;
    int swarm;
    int gpu;
} Features;

static void detect_features_merge(const char *c, Features *f) {
    if (c == NULL) return;
    if (strstr(c, "kaze_tensor.h") != NULL) f->tensor = 1;
    if (strstr(c, "kaze_http.h") != NULL) f->http = 1;
    if (strstr(c, "Multicore Parallel Runtime") != NULL ||
        strstr(c, "kz_parallel_map") != NULL ||
        strstr(c, "kz_num_workers") != NULL) f->parallel = 1;
    if (strstr(c, "kaze_metal.h") != NULL) f->metal = 1;
    if (strstr(c, "kaze_blas.h") != NULL) f->blas = 1;
    if (strstr(c, "kaze_bitfield.h") != NULL) f->bit = 1;
    if (strstr(c, "kaze_ioq.h") != NULL) f->ioq = 1;
    if (strstr(c, "Swarm Mesh Host") != NULL || strstr(c, "kz_swarm_call(") != NULL) f->swarm = 1;
    if (strstr(c, "kaze_gpu.h") != NULL || strstr(c, "kaze_gpu_hooks") != NULL) f->gpu = 1;
}

static void detect_features(const char *c, Features *f) {
    memset(f, 0, sizeof *f);
    detect_features_merge(c, f);
}

typedef struct {
    int release;
    int debug;
    int asan;
    int strict;
    int sitl;
    int swarm;
    int metal;
    int blas;
    const char *backend;
    const char *target;
    const char *gpu;
    const char *cc;
    const char *output;
    int tests;
} BuildOpts;

static void build_opts_init(BuildOpts *o) {
    memset(o, 0, sizeof *o);
    o->backend = "c99";
    o->target = "native";
    o->gpu = NULL;
    o->cc = NULL;
}

static int is_wasm_target(const BuildOpts *o) {
    const char *t = o != NULL ? o->target : NULL;
    if (t == NULL) return 0;
    return strcmp(t, "wasm32") == 0 || strncmp(t, "wasm32-", 7) == 0;
}

static const char *compiler_cc(const BuildOpts *o) {
    const char *cc = o->cc;
    if (cc != NULL && cc[0] != 0) return cc;
    if (is_wasm_target(o)) {
        /* A wasm link is an Emscripten link; the host cc cannot produce it. */
        cc = getenv("KAZE_WASM_CC");
        if (cc != NULL && cc[0] != 0) return cc;
        return "emcc";
    }
    cc = getenv("KAZE_CC");
    if (cc != NULL && cc[0] != 0) return cc;
    return "cc";
}

static char *default_output_name(const char *source) {
    const char *base = path_basename(source);
    size_t n = strlen(base);
    if (n > 5 && strcmp(base + n - 5, ".kaze") == 0) n -= 5;
    if (n == 0) n = 1;
    char *out = (char *)xmalloc(n + 1);
    memcpy(out, base, n);
    out[n] = 0;
    if (strcmp(out, ".") == 0 || strcmp(out, "..") == 0) {
        free(out);
        out = xstrdup("a.out");
    }
    return out;
}

static void argv_push(StrVec *v, const char *s) {
    svec_push(v, s);
}

static void argv_push_owned(StrVec *v, char *s) {
    vec_push_owned(v, s);
}

static int archives_ready(const char *libdir, Features *f, int want_sitl, const BuildOpts *opts) {
    char *rt;
    char *tensor;
    char *sitl;
    int ok = 1;
    /* Prebuilt archives are host objects; a wasm link compiles the embedded
     * sources with the wasm flags instead. */
    if (is_wasm_target(opts)) return 0;
    if (libdir == NULL) return 0;
    /* A named Phase 18 GPU backend compiles its own translation unit with
     * KAZE_HAVE_* from the embedded sources; a prebuilt archive never carries
     * that define. (f->gpu == 1 means the emitted C itself references the
     * hook table, which the archive does carry.) */
    if (f->gpu == 2) return 0;
    rt = path_join(libdir, "libkaze_rt.a");
    if (!is_regular(rt)) ok = 0;
    free(rt);
    if (f->tensor) {
        tensor = path_join(libdir, "libkaze_tensor.a");
        if (!is_regular(tensor)) ok = 0;
        free(tensor);
    }
    if (want_sitl) {
        sitl = path_join(libdir, "libkaze_sitl.a");
        if (!is_regular(sitl)) ok = 0;
        free(sitl);
    }
    if (f->blas) {
        char *blas = path_join(libdir, "libkaze_blas.a");
        if (!is_regular(blas)) ok = 0;
        free(blas);
    }
    return ok;
}

/* Write every runtime source named by the features into src_dir. */
static int materialize_sources(const char *src_dir, Features *f, int want_sitl) {
    static const char *rt_src[] = { "kaze_rt.c", "kaze_fs.c", "kaze_wasm.c", NULL };
    static const char *tensor_src[] = {
        "kaze_tensor.c", "kaze_quant.c", "kaze_gguf.c", "kaze_llama.c",
        "kaze_tokenizer.c", "kaze_autograd.c",
        "kaze_gemm_avx2.c", "kaze_dataset.c", "kaze_safetensors.c",
        "kaze_image.c", "kaze_gpu.c", "kaze_wgpu.c", "kaze_vulkan.c", NULL
    };
    static const char *sitl_src[] = { "kaze_mavlink.c", NULL };
    static const char *blas_src[] = { "kaze_blas.c", NULL };
    static const char *bit_src[] = { "kaze_bitfield.c", NULL };
    static const char *ioq_src[] = { "kaze_ioq.c", NULL };
    const char **lists[6];
    int nlists = 0;
    int i, j;
    lists[nlists++] = rt_src;
    if (f->tensor) lists[nlists++] = tensor_src;
    if (want_sitl) lists[nlists++] = sitl_src;
    if (f->blas) lists[nlists++] = blas_src;
    if (f->bit) lists[nlists++] = bit_src;
    if (f->ioq) lists[nlists++] = ioq_src;
    for (i = 0; i < nlists; i++) {
        for (j = 0; lists[i][j] != NULL; j++) {
            if (embedded_write(src_dir, lists[i][j]) != 0) return -1;
        }
    }
    return 0;
}

static void print_argv(const StrVec *v) {
    size_t i;
    fputs("kaze: command:", stderr);
    for (i = 0; i < v->len && v->items[i] != NULL; i++) fprintf(stderr, " %s", v->items[i]);
    fputc('\n', stderr);
}

static int metal_supported(void);

typedef enum {
    KAZE_GPU_BACKEND_NONE = 0,
    KAZE_GPU_BACKEND_METAL,
    KAZE_GPU_BACKEND_WGPU,
    KAZE_GPU_BACKEND_VULKAN
} GpuBackend;

/* The requested GPU backend, from --gpu=<name> (more specific) or KAZE_GPU.
 * KAZE_GPU=1|on|true|yes keeps the pre-Phase-18 generic semantics: the
 * platform backend (Metal on Apple hosts, Vulkan on Linux), with WGPU linked
 * too so the named selection can still happen at run time. KAZE_GPU=cpu and
 * unset/0 select the CPU path. */
static GpuBackend gpu_requested_kind(const Features *f, const BuildOpts *opts) {
    const char *want = opts->gpu;
    if (opts->metal) return KAZE_GPU_BACKEND_METAL;
    if (f->metal) return KAZE_GPU_BACKEND_METAL;
    if (want == NULL || want[0] == 0) want = getenv("KAZE_GPU");
    if (want == NULL || want[0] == 0) return KAZE_GPU_BACKEND_NONE;
    if (strcmp(want, "metal") == 0) return KAZE_GPU_BACKEND_METAL;
    if (strcmp(want, "wgpu") == 0) return KAZE_GPU_BACKEND_WGPU;
    if (strcmp(want, "vulkan") == 0) return KAZE_GPU_BACKEND_VULKAN;
    if (strcmp(want, "cpu") == 0 || (want[0] == '0' && want[1] == 0)) return KAZE_GPU_BACKEND_NONE;
    /* Generic KAZE_GPU=1/on/true/yes: link every backend that can build on
     * this host, so the generic request keeps its old meaning and a named
     * selection still reaches the matching backend. */
    return KAZE_GPU_BACKEND_METAL;
}

static int gpu_generic_on(void) {
    const char *on = getenv("KAZE_GPU");
    if (on == NULL || on[0] == 0 || (on[0] == '0' && on[1] == 0)) return 0;
    if (strcmp(on, "cpu") == 0 || strcmp(on, "metal") == 0 ||
        strcmp(on, "wgpu") == 0 || strcmp(on, "vulkan") == 0) return 0;
    return 1;
}

static int host_has_vulkan(void) {
#if defined(__APPLE__)
    return access("/opt/homebrew/include/vulkan/vulkan.h", R_OK) == 0 ||
           access("/usr/local/include/vulkan/vulkan.h", R_OK) == 0 ||
           access("/usr/include/vulkan/vulkan.h", R_OK) == 0;
#else
    return access("/usr/include/vulkan/vulkan.h", R_OK) == 0 ||
           access("/usr/local/include/vulkan/vulkan.h", R_OK) == 0;
#endif
}

static int host_has_wgpu(void) {
#if defined(__APPLE__)
    return access("/opt/homebrew/opt/wgpu-native/include/webgpu.h", R_OK) == 0 ||
           access("/opt/homebrew/include/webgpu.h", R_OK) == 0 ||
           access("/usr/local/include/webgpu.h", R_OK) == 0;
#else
    return access("/usr/local/include/webgpu.h", R_OK) == 0 ||
           access("/usr/include/webgpu.h", R_OK) == 0;
#endif
}

/* The Phase 18 backend set the compiler/linker must carry for this build.
 * Metal keeps its Phase 19 policy (linked whenever it can be built, which is
 * why --gpu=metal and generic KAZE_GPU=1 both work). Vulkan and WGPU are
 * linked only when selected by name, by unit feature detection, or by a
 * generic KAZE_GPU request on a host that can build them. */
static void gpu_link_set(const Features *f, const BuildOpts *opts,
                         int *want_metal, int *want_wgpu, int *want_vulkan) {
    GpuBackend k = gpu_requested_kind(f, opts);
    int generic = gpu_generic_on();
    *want_metal = metal_supported() && (k == KAZE_GPU_BACKEND_METAL || f->metal || opts->metal);
    /* A generic KAZE_GPU=1 keeps the Phase 19 meaning (Metal on Apple hosts;
     * Vulkan on hosts that cannot build Metal). Named requests link exactly
     * one backend so its constructor fills the hook table unambiguously. */
    if (generic && !metal_supported()) {
        *want_vulkan = host_has_vulkan();
    }
    if (f->gpu == 1) {
        /* The emitted program refers to the hook table directly and can use
         * whichever backend the host can build. */
        *want_wgpu = host_has_wgpu();
        *want_vulkan = host_has_vulkan();
    } else {
        *want_wgpu = k == KAZE_GPU_BACKEND_WGPU && host_has_wgpu();
        *want_vulkan = (k == KAZE_GPU_BACKEND_VULKAN || *want_vulkan) && host_has_vulkan();
    }
}

static void push_cc_compile_flags(StrVec *args, const char *cc, const BuildOpts *opts,
                                  const char *inc_dir, int want_sitl, int want_metal, int want_swarm) {
    argv_push(args, cc);
    argv_push(args, "-std=c99");
    if (opts->asan) {
        argv_push(args, "-O1");
        argv_push(args, "-g");
        argv_push(args, "-fsanitize=address,undefined");
        argv_push(args, "-fno-omit-frame-pointer");
    } else if (opts->debug) {
        argv_push(args, "-O0");
        argv_push(args, "-g");
    } else if (opts->release) {
        argv_push(args, "-O3");
    } else {
        argv_push(args, "-O2");
    }
    argv_push(args, opts->strict ? "-Wall" : "-w");
    if (opts->strict) {
        argv_push(args, "-Wextra");
        argv_push(args, "-Werror");
        argv_push(args, "-pedantic");
    }
    argv_push_owned(args, xasprintf("-I%s", inc_dir));
    if (is_wasm_target(opts)) {
        const char *mem = getenv("KAZE_WASM_MEMORY_BYTES");
        const char *pool = getenv("KAZE_WASM_POOL_BYTES");
        unsigned long long mem_bytes = 64ull * 1024ull * 1024ull;
        unsigned long long pool_bytes = 32ull * 1024ull * 1024ull;
        if (mem != NULL && mem[0] != 0) mem_bytes = strtoull(mem, NULL, 10);
        if (pool != NULL && pool[0] != 0) pool_bytes = strtoull(pool, NULL, 10);
        /* -DKAZE_NO_HEAP: the arena comes from kaze_wasm.c's static pool.
         * -DKAZE_WASM lets the runtime pick JS-friendly paths. */
        argv_push(args, "-DKAZE_NO_HEAP");
        argv_push(args, "-DKAZE_WASM");
        /* wasm32 has 32-bit pointers, so the runtime would pick f32; a browser
         * CPU has f64, and the compiler stores every Kaze number in kaze_float_t. */
        argv_push(args, "-DKAZE_USE_DOUBLE");
        /* No POSIX signals in a WebAssembly reactor. */
        argv_push(args, "-DKAZE_NO_SIGNALS");
        argv_push(args, "-D_POSIX_C_SOURCE=200809L");
        argv_push(args, "-sSTANDALONE_WASM=1");
        argv_push(args, "-sALLOW_MEMORY_GROWTH=0");
        argv_push(args, "-sERROR_ON_UNDEFINED_SYMBOLS=1");
        argv_push_owned(args, xasprintf("-sINITIAL_MEMORY=%llu", mem_bytes));
        argv_push(args, "-sSTACK_SIZE=1048576");
        argv_push_owned(args, xasprintf("-DKAZE_STATIC_POOL_BYTES=%llu", pool_bytes));
    }
    if (opts->debug || opts->asan) argv_push(args, "-g");
    if (want_sitl) argv_push(args, "-DKAZE_SITL_LINK");
    if (want_swarm) argv_push(args, "-DKAZE_SWARM_LINK");
    if (want_metal || opts->metal) argv_push(args, "-DKAZE_GPU_METAL");
}

/* The Metal training kernels are Objective-C over the Metal framework, so the
 * GPU opt-in only means anything on a host that can build them. */
static int metal_supported(void) {
#if defined(__APPLE__)
    return 1;
#else
    return 0;
#endif
}

/* KAZE_GPU=1 opts a run into the Metal kernels. The module has to be linked for
 * the hook table to be filled, so a requested run counts as a request for the
 * Metal runtime wherever it can be built. */
static int metal_requested(const Features *f, const BuildOpts *opts) {
    int want_metal = 0, want_wgpu = 0, want_vulkan = 0;
    gpu_link_set(f, opts, &want_metal, &want_wgpu, &want_vulkan);
    return want_metal;
}

static void push_runtime_libs(StrVec *args, const char *libdir, const char *src_dir,
                              Features *features, int want_sitl, int use_archives,
                              const BuildOpts *opts) {
    size_t i;
    int wasm = is_wasm_target(opts);
    if (use_archives) {
        argv_push_owned(args, xasprintf("-L%s", libdir));
        if (features->tensor) argv_push(args, "-lkaze_tensor");
        if (want_sitl) argv_push(args, "-lkaze_sitl");
        argv_push(args, "-lkaze_rt");
        if (features->blas) argv_push(args, "-lkaze_blas");
    } else {
        static const char *rt_src[] = { "kaze_rt.c", "kaze_fs.c", NULL };
        static const char *tensor_src[] = {
            "kaze_tensor.c", "kaze_quant.c", "kaze_gguf.c", "kaze_llama.c",
            "kaze_tokenizer.c", "kaze_autograd.c",
        "kaze_gemm_avx2.c", "kaze_dataset.c", "kaze_safetensors.c",
        "kaze_image.c", "kaze_gpu.c", "kaze_wgpu.c", "kaze_vulkan.c", NULL
        };
        if (features->tensor) {
            for (i = 0; tensor_src[i] != NULL; i++) {
                argv_push_owned(args, path_join(src_dir, tensor_src[i]));
            }
        }
        if (want_sitl) argv_push_owned(args, path_join(src_dir, "kaze_mavlink.c"));
        if (features->blas) argv_push_owned(args, path_join(src_dir, "kaze_blas.c"));
        if (features->bit) argv_push_owned(args, path_join(src_dir, "kaze_bitfield.c"));
        if (features->ioq) argv_push_owned(args, path_join(src_dir, "kaze_ioq.c"));
        for (i = 0; rt_src[i] != NULL; i++) {
            argv_push_owned(args, path_join(src_dir, rt_src[i]));
        }
        if (wasm) argv_push_owned(args, path_join(src_dir, "kaze_wasm.c"));
    }
    argv_push(args, "-lm");
    if (!wasm) {
    if (features->http) argv_push(args, "-lcurl");
    if (features->parallel || features->tensor || features->ioq) argv_push(args, "-pthread");
    }
    if (!wasm) {
        int want_metal = 0, want_wgpu = 0, want_vulkan = 0;
        gpu_link_set(features, opts, &want_metal, &want_wgpu, &want_vulkan);
        if (want_wgpu) {
            argv_push(args, "-DKAZE_HAVE_WGPU");
#if defined(__APPLE__)
            argv_push(args, "-I/opt/homebrew/opt/wgpu-native/include");
            argv_push(args, "-L/opt/homebrew/opt/wgpu-native/lib");
            argv_push(args, "-Wl,-rpath,/opt/homebrew/opt/wgpu-native/lib");
#else
            argv_push(args, "-I/usr/local/include");
            argv_push(args, "-L/usr/local/lib");
#endif
            argv_push(args, "-lwgpu_native");
        }
        if (want_vulkan) {
            argv_push(args, "-DKAZE_HAVE_VULKAN");
#if defined(__APPLE__)
            argv_push(args, "-I/opt/homebrew/include");
            argv_push(args, "-L/opt/homebrew/lib");
            argv_push(args, "-Wl,-rpath,/opt/homebrew/lib");
#else
            argv_push(args, "-I/usr/include");
            argv_push(args, "-L/usr/lib");
#endif
            argv_push(args, "-lvulkan");
        }
        if (want_metal) {
            argv_push(args, "-framework");
            argv_push(args, "Metal");
            argv_push(args, "-framework");
            argv_push(args, "Foundation");
            argv_push(args, "-framework");
            argv_push(args, "MetalPerformanceShaders");
        }
        if (features->blas) {
#if defined(__APPLE__)
        argv_push(args, "-framework");
        argv_push(args, "Accelerate");
#endif
    }
    }
}

static int prepare_include_dir(const char *tmpdir, int want_sitl, int want_metal, int want_swarm, char **inc_out) {
    char *inc_dir = path_join(tmpdir, "include");
    if (mkdir_p(inc_dir) != 0) {
        fprintf(stderr, "kaze: cannot create %s\n", inc_dir);
        free(inc_dir);
        return -1;
    }
    if (embedded_write_suffix(inc_dir, ".h") != 0) {
        fprintf(stderr, "kaze: cannot materialise the embedded runtime headers\n");
        free(inc_dir);
        return -1;
    }
    if (want_metal) {
        if (embedded_write(inc_dir, "kaze_metal.h") != 0 ||
            embedded_write(tmpdir, "kaze_metal.m") != 0) {
            fprintf(stderr, "kaze: cannot materialise the Metal runtime\n");
            free(inc_dir);
            return -1;
        }
    }
    /* The emitted program textually includes the SITL host when
     * -DKAZE_SITL_LINK is set; keep the fragment beside the headers. */
    /* The dataset and checkpoint builtins are backed by two extra C modules.
     * They are materialised beside the headers so a generated program that uses
     * them links; a build that does not uses neither. */
    if (embedded_write(inc_dir, "kaze_dataset.c") != 0 ||
        embedded_write(inc_dir, "kaze_safetensors.c") != 0 ||
        embedded_write(inc_dir, "kaze_fs.c") != 0) {
        fprintf(stderr, "kaze: cannot materialise the dataset runtime\n");
        free(inc_dir);
        return -1;
    }
    if (want_sitl && embedded_write(inc_dir, "kaze_sitl_client.c") != 0) {
        fprintf(stderr, "kaze: cannot materialise the SITL client\n");
        free(inc_dir);
        return -1;
    }
    if (want_swarm && embedded_write(inc_dir, "kaze_swarm.c") != 0) {
        fprintf(stderr, "kaze: cannot materialise the swarm runtime\n");
        free(inc_dir);
        return -1;
    }
    *inc_out = inc_dir;
    return 0;
}

/* Compile and link input C/object files into an executable.  Returns 0 on success. */
static int link_program_inputs(const StrVec *inputs, const char *tmpdir, const char *ready_inc_dir,
                               const BuildOpts *opts, Features *features, const char *output) {
    char *inc_dir = ready_inc_dir ? xstrdup(ready_inc_dir) : NULL;
    char *src_dir = path_join(tmpdir, "src");
    char *libdir = find_lib_dir();
    int use_archives;
    int want_sitl = opts->sitl || getenv("KAZE_SITL") != NULL;
    int want_swarm = opts->swarm || getenv("KAZE_SWARM") != NULL;
    /* KAZE_GPU=1 opts a run into the Metal kernels; the module has to be
     * linked for the hook table to be filled, so it is treated as a request
     * for the Metal runtime on the hosts that can build it. */
    int want_metal = metal_requested(features, opts);
    const char *cc = compiler_cc(opts);
    StrVec args;
    size_t i;
    int rc;
    char *gpu_input = NULL;
    /* GPU backend translation units live inside the tensor closure. The
     * archives are only used when they were built with the selected backends,
     * which the stock archive was not; selecting a backend therefore builds
     * from the embedded sources so the backend's -D flags reach its unit. */
    {
        int gm = 0, gw = 0, gv = 0;
        gpu_link_set(features, opts, &gm, &gw, &gv);
        if (gw || gv) {
            /* force source path below */
        }
    }

    if (inc_dir == NULL) {
        if (prepare_include_dir(tmpdir, want_sitl, want_metal, want_swarm, &inc_dir) != 0) {
            free(src_dir);
            free(libdir);
            return KAZE_EXIT_USAGE;
        }
    } else if (want_metal) {
        char *metal_m = path_join(tmpdir, "kaze_metal.m");
        if (!is_regular(metal_m)) {
            /* If Metal was discovered during unit generation after prepare_include_dir,
             * materialize kaze_metal.m before linking. */
            (void)embedded_write(inc_dir, "kaze_metal.h");
            (void)embedded_write(tmpdir, "kaze_metal.m");
        }
        free(metal_m);
    }

    /* The Metal kernels live in an Objective-C translation unit that is not part
     * of any archive, because only a run that opted into the GPU needs it. */
    if (want_metal) {
        char *metal_m = path_join(tmpdir, "kaze_metal.m");
        if (is_regular(metal_m)) {
            gpu_input = metal_m;
        } else {
            free(metal_m);
        }
    }

    use_archives = archives_ready(libdir, features, want_sitl, opts);
    if (!use_archives) {
        if (mkdir_p(src_dir) != 0 || materialize_sources(src_dir, features, want_sitl) != 0) {
            fprintf(stderr, "kaze: cannot materialise the embedded runtime sources\n");
            free(inc_dir);
            free(src_dir);
            free(libdir);
            return KAZE_EXIT_USAGE;
        }
    }

    vec_init(&args);
    push_cc_compile_flags(&args, cc, opts, inc_dir, want_sitl, features->metal, want_swarm);
    for (i = 0; i < inputs->len; i++) argv_push(&args, inputs->items[i]);
    if (gpu_input != NULL) argv_push(&args, gpu_input);
    push_runtime_libs(&args, libdir, src_dir, features, want_sitl, use_archives, opts);
    argv_push(&args, "-o");
    argv_push(&args, output);
    argv_push(&args, NULL);

    if (g_verbose) print_argv(&args);
    rc = run_child(args.items);
    if (rc != 0 && use_archives) {
        /* A stale archive must not stop a source checkout from building. */
        fprintf(stderr, "kaze: prebuilt runtime archive did not link; retrying from embedded sources\n");
        vec_free(&args);
        if (mkdir_p(src_dir) != 0 || materialize_sources(src_dir, features, want_sitl) != 0) {
            fprintf(stderr, "kaze: cannot materialise the embedded runtime sources\n");
            free(inc_dir); free(src_dir); free(libdir);
            return KAZE_EXIT_USAGE;
        }
        vec_init(&args);
        push_cc_compile_flags(&args, cc, opts, inc_dir, want_sitl, features->metal, want_swarm);
        for (i = 0; i < inputs->len; i++) argv_push(&args, inputs->items[i]);
        if (gpu_input != NULL) argv_push(&args, gpu_input);
        push_runtime_libs(&args, libdir, src_dir, features, want_sitl, 0, opts);
        argv_push(&args, "-o");
        argv_push(&args, output);
        argv_push(&args, NULL);
        if (g_verbose) print_argv(&args);
        rc = run_child(args.items);
    }
    vec_free(&args);
    free(inc_dir);
    free(src_dir);
    free(libdir);
    if (rc == 127) {
        fprintf(stderr, "kaze: cannot run the C compiler '%s'.\n", cc);
        fprintf(stderr, "  install a C99 compiler or set KAZE_CC=/path/to/cc\n");
        return KAZE_EXIT_USAGE;
    }
    return rc;
}

/* -- FNV-1a cache keys and multi-module incremental builds --------- */

typedef struct {
    int nmods;
    int compiled;
    int cached;
    int used_cache;
} BuildStats;

typedef struct {
    char *tag;
    char *path;
    char *deps;
    char *iface;
    char *flags;
} ModUnit;

static uint64_t fnv1a_bytes(uint64_t h, const void *data, size_t n) {
    const unsigned char *p = (const unsigned char *)data;
    size_t i;
    for (i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t fnv1a_str(uint64_t h, const char *s) {
    if (s == NULL) s = "";
    return fnv1a_bytes(h, s, strlen(s) + 1);
}

static uint64_t fnv1a_file(uint64_t h, const char *path) {
    Buf b;
    buf_init(&b);
    if (read_file(path, &b) == 0 && b.data != NULL) {
        h = fnv1a_bytes(h, b.data, b.len);
    }
    buf_free(&b);
    return h;
}

static int split_tabs_exact(char *line, char **out, int max_fields) {
    int n = 0;
    char *p = line;
    if (line == NULL || *line == 0) return 0;
    while (n < max_fields) {
        char *tab = strchr(p, '\t');
        out[n++] = p;
        if (tab == NULL) break;
        *tab = 0;
        p = tab + 1;
    }
    return n;
}

static int mod_flag_has(const char *flags, const char *flag) {
    const char *p;
    size_t fl;
    if (flags == NULL || flag == NULL) return 0;
    fl = strlen(flag);
    p = flags;
    while ((p = strstr(p, flag)) != NULL) {
        int left_ok = (p == flags || p[-1] == ',');
        int right_ok = (p[fl] == 0 || p[fl] == ',');
        if (left_ok && right_ok) return 1;
        p += fl;
    }
    return 0;
}

static int find_mod_by_tag(const ModUnit *mods, int nmods, const char *tag) {
    int i;
    for (i = 0; i < nmods; i++) {
        if (strcmp(mods[i].tag, tag) == 0) return i;
    }
    return -1;
}

static void free_mod_units(ModUnit *mods, int nmods) {
    int i;
    if (mods == NULL) return;
    for (i = 0; i < nmods; i++) {
        free(mods[i].tag);
        free(mods[i].path);
        free(mods[i].deps);
        free(mods[i].iface);
        free(mods[i].flags);
    }
    free(mods);
}

static int load_module_manifest(const char *source, ModUnit **out_mods, int *out_nmods) {
    char *av[4];
    Buf out;
    ModUnit *mods = NULL;
    int nmods = 0;
    int cap = 0;
    int rc;
    char *p;

    *out_mods = NULL;
    *out_nmods = 0;
    av[0] = (char *)"kaze";
    av[1] = (char *)"module-manifest";
    av[2] = (char *)source;
    av[3] = NULL;
    buf_init(&out);
    rc = run_compiler(av, &out);
    if (rc != 0 || out.data == NULL) {
        if (out.data != NULL && out.len > 0) fwrite(out.data, 1, out.len, stderr);
        buf_free(&out);
        return -1;
    }
    p = out.data;
    while (p != NULL && *p != 0) {
        char *nl = strchr(p, '\n');
        char *f[8];
        int nf;
        if (nl != NULL) *nl = 0;
        {
            size_t ln = strlen(p);
            if (ln > 0 && p[ln - 1] == '\r') p[ln - 1] = 0;
        }
        nf = split_tabs_exact(p, f, 8);
        if (nf > 0 && strcmp(f[0], "E") == 0) {
            fprintf(stderr, "kaze: %s\n", nf > 1 ? f[1] : p);
            free_mod_units(mods, nmods);
            buf_free(&out);
            return -1;
        }
        if (nf >= 6 && strcmp(f[0], "M") == 0) {
            if (nmods == cap) {
                cap = cap ? cap * 2 : 8;
                mods = (ModUnit *)xrealloc(mods, (size_t)cap * sizeof *mods);
            }
            mods[nmods].tag = xstrdup(f[1]);
            mods[nmods].path = xstrdup(f[2]);
            mods[nmods].deps = xstrdup(f[3]);
            mods[nmods].iface = xstrdup(f[4]);
            mods[nmods].flags = xstrdup(f[5]);
            nmods++;
        }
        if (nl == NULL) break;
        p = nl + 1;
    }
    buf_free(&out);
    *out_mods = mods;
    *out_nmods = nmods;
    return nmods > 0 ? 0 : -1;
}

static int build_source_single(const char *source, const BuildOpts *opts, const char *tmpdir,
                               const char *output) {
    Buf c;
    char *program_c;
    Features features;
    StrVec inputs;
    int rc;

    if ((opts->tests ? compiler_emit_test_c(source, &c) : compiler_emit_c(source, &c)) != 0) {
        fputs("kaze: the compiler did not emit C\n", stderr);
        buf_free(&c);
        return KAZE_EXIT_DIAG;
    }
    if (c.len == 0) {
        fputs("kaze: the compiler produced no output\n", stderr);
        buf_free(&c);
        return KAZE_EXIT_DIAG;
    }
    program_c = xasprintf("%s/program-%ld.c", tmpdir, (long)getpid());
    if (write_tracked(program_c, c.data, c.len, 0644) != 0) {
        fprintf(stderr, "kaze: cannot write %s: %s\n", program_c, strerror(errno));
        buf_free(&c);
        free(program_c);
        return KAZE_EXIT_USAGE;
    }
    detect_features(c.data, &features);
    if (opts->sitl || getenv("KAZE_SITL") != NULL) features.sitl = 1;
    if (opts->swarm || getenv("KAZE_SWARM") != NULL) features.swarm = 1;
    if (opts->metal) features.metal = 1;
    if (opts->blas || getenv("KAZE_BLAS") != NULL) features.blas = 1;
    {
        const char *gk = opts->gpu != NULL ? opts->gpu : getenv("KAZE_GPU");
        if (gk != NULL && (strcmp(gk, "wgpu") == 0 || strcmp(gk, "vulkan") == 0))
            features.gpu = 2;
    }
    buf_free(&c);

    vec_init(&inputs);
    argv_push(&inputs, program_c);
    rc = link_program_inputs(&inputs, tmpdir, NULL, opts, &features, output);
    vec_free(&inputs);
    free(program_c);
    if (rc != 0) {
        fprintf(stderr, "kaze: the emitted C did not build (backend %s)\n", opts->backend ? opts->backend : "c99");
        if (!g_keep_temps) fprintf(stderr, "kaze: re-run with --keep-temps to inspect the C and the compiler command\n");
        return rc == KAZE_EXIT_USAGE ? KAZE_EXIT_USAGE : KAZE_EXIT_DIAG;
    }
    return 0;
}

static int build_source_cached(const char *source, const BuildOpts *opts, const char *tmpdir,
                               const char *output, BuildStats *stats) {
    ModUnit *mods = NULL;
    int nmods = 0;
    char *entry_dir;
    char *cache_dir;
    char *inc_dir = NULL;
    char *opts_sig;
    const char *cc = compiler_cc(opts);
    int want_sitl = opts->sitl || getenv("KAZE_SITL") != NULL;
    int want_swarm = opts->swarm || getenv("KAZE_SWARM") != NULL;
    uint64_t compiler_id = 1469598103934665603ULL;
    Features features;
    StrVec inputs;
    int i, rc;
    int compiled = 0, cached = 0;

    if (load_module_manifest(source, &mods, &nmods) != 0) {
        return build_source_single(source, opts, tmpdir, output);
    }

    entry_dir = path_dirname(source);
    cache_dir = path_join(entry_dir, ".kaze-cache");
    if (mkdir_p(cache_dir) != 0) {
        free(cache_dir);
        cache_dir = path_join(tmpdir, "cache");
        if (mkdir_p(cache_dir) != 0) {
            free(entry_dir);
            free(cache_dir);
            free_mod_units(mods, nmods);
            return build_source_single(source, opts, tmpdir, output);
        }
    }
    free(entry_dir);

    /* Materialise headers (and optional metal/sitl files) once for all units. */
    if (prepare_include_dir(tmpdir, want_sitl, embedded_find("kaze_metal.h") != NULL, want_swarm, &inc_dir) != 0) {
        free(cache_dir);
        free_mod_units(mods, nmods);
        return KAZE_EXIT_USAGE;
    }

    if (g_self_path != NULL && is_regular(g_self_path)) {
        compiler_id = fnv1a_file(compiler_id, g_self_path);
    } else {
        compiler_id = fnv1a_str(compiler_id, KAZE_VERSION);
    }
    opts_sig = xasprintf("%s|rel=%d|dbg=%d|asan=%d|strict=%d|sitl=%d|metal=%d|blas=%d|swarm=%d|gpu=%s",
                         cc, opts->release, opts->debug, opts->asan, opts->strict,
                         want_sitl, opts->metal, opts->blas, want_swarm,
                         opts->gpu != NULL ? opts->gpu : "");

    memset(&features, 0, sizeof features);
    if (want_sitl) features.sitl = 1;
    if (want_swarm) features.swarm = 1;
    if (opts->metal) features.metal = 1;
    if (opts->blas || getenv("KAZE_BLAS") != NULL) features.blas = 1;
    {
        const char *gk = opts->gpu != NULL ? opts->gpu : getenv("KAZE_GPU");
        if (gk != NULL && (strcmp(gk, "wgpu") == 0 || strcmp(gk, "vulkan") == 0))
            features.gpu = 2;
    }

    vec_init(&inputs);
    for (i = 0; i < nmods; i++) {
        ModUnit *m = &mods[i];
        uint64_t key = 1469598103934665603ULL;
        char keytext[32];
        char *obj_path;
        char *key_path;
        char *iface_path;
        char *c_path;
        int fresh = 0;

        if (mod_flag_has(m->flags, "http")) features.http = 1;
        if (mod_flag_has(m->flags, "tensor")) features.tensor = 1;
        if (mod_flag_has(m->flags, "parallel")) features.parallel = 1;

        {
            char ast[32];
            if (compiler_ast_hash(m->path, ast, sizeof ast) == 0)
                key = fnv1a_str(key, ast);
            else
                key = fnv1a_file(key, m->path);
        }
        key = fnv1a_bytes(key, &compiler_id, sizeof compiler_id);
        key = fnv1a_str(key, opts_sig);
        key = fnv1a_str(key, m->flags);
        key = fnv1a_str(key, "c99");
        {
            char *deps_copy = xstrdup(m->deps);
            char *dp = deps_copy;
            while (*dp != 0) {
                char *comma = strchr(dp, ',');
                int di;
                if (comma != NULL) *comma = 0;
                di = find_mod_by_tag(mods, nmods, dp);
                if (di >= 0) {
                    key = fnv1a_str(key, mods[di].iface);
                    key = fnv1a_str(key, mods[di].tag);
                }
                if (comma == NULL) break;
                dp = comma + 1;
            }
            free(deps_copy);
        }
        snprintf(keytext, sizeof keytext, "%016llx", (unsigned long long)key);

        obj_path = xasprintf("%s/%s.o", cache_dir, m->tag);
        key_path = xasprintf("%s/%s.key", cache_dir, m->tag);
        iface_path = xasprintf("%s/%s.kziface", cache_dir, m->tag);
        c_path = xasprintf("%s/%s.c", cache_dir, m->tag);

        if (is_regular(obj_path) && is_regular(c_path)) {
            Buf kb;
            buf_init(&kb);
            if (read_file(key_path, &kb) == 0 && kb.data != NULL) {
                size_t kn = kb.len;
                while (kn > 0 && (kb.data[kn - 1] == '\n' || kb.data[kn - 1] == '\r')) kb.data[--kn] = 0;
                if (strcmp(kb.data, keytext) == 0) fresh = 1;
            }
            buf_free(&kb);
        }

        if (fresh) {
            Buf cb;
            buf_init(&cb);
            if (read_file(c_path, &cb) == 0 && cb.data != NULL) detect_features_merge(cb.data, &features);
            buf_free(&cb);
            cached++;
        } else {
            char *uav[5];
            Buf unit_c;
            Features unit_feat;
            StrVec ccmd;
            int urc;

            uav[0] = (char *)"kaze";
            uav[1] = (char *)"emit-c-unit";
            uav[2] = (char *)source;
            uav[3] = m->tag;
            uav[4] = NULL;
            buf_init(&unit_c);
            urc = run_compiler(uav, &unit_c);
            if (urc != 0 || unit_c.len == 0) {
                if (unit_c.data != NULL && unit_c.len > 0) fwrite(unit_c.data, 1, unit_c.len, stderr);
                else fprintf(stderr, "kaze: %s did not emit C\n", m->path);
                buf_free(&unit_c);
                free(obj_path); free(key_path); free(iface_path); free(c_path);
                free(opts_sig); free(inc_dir); free(cache_dir);
                vec_free(&inputs);
                free_mod_units(mods, nmods);
                return KAZE_EXIT_DIAG;
            }
            if (write_file_raw(c_path, unit_c.data, unit_c.len, 0644) != 0) {
                fprintf(stderr, "kaze: cannot write %s: %s\n", c_path, strerror(errno));
                buf_free(&unit_c);
                free(obj_path); free(key_path); free(iface_path); free(c_path);
                free(opts_sig); free(inc_dir); free(cache_dir);
                vec_free(&inputs);
                free_mod_units(mods, nmods);
                return KAZE_EXIT_USAGE;
            }
            detect_features(unit_c.data, &unit_feat);
            detect_features_merge(unit_c.data, &features);
            buf_free(&unit_c);

            vec_init(&ccmd);
            push_cc_compile_flags(&ccmd, cc, opts, inc_dir, want_sitl, unit_feat.metal, want_swarm);
            argv_push(&ccmd, "-c");
            argv_push(&ccmd, c_path);
            argv_push(&ccmd, "-o");
            argv_push(&ccmd, obj_path);
            argv_push(&ccmd, NULL);
            if (g_verbose) print_argv(&ccmd);
            urc = run_child(ccmd.items);
            vec_free(&ccmd);
            if (urc != 0) {
                fprintf(stderr, "kaze: the emitted C did not compile (%s)\n", m->path);
                free(obj_path); free(key_path); free(iface_path); free(c_path);
                free(opts_sig); free(inc_dir); free(cache_dir);
                vec_free(&inputs);
                free_mod_units(mods, nmods);
                return urc == 127 ? KAZE_EXIT_USAGE : KAZE_EXIT_DIAG;
            }
            {
                char *kline = xasprintf("%s\n", keytext);
                char *iline = xasprintf("%s\n", m->iface);
                (void)write_file_raw(key_path, kline, strlen(kline), 0644);
                (void)write_file_raw(iface_path, iline, strlen(iline), 0644);
                free(kline);
                free(iline);
            }
            compiled++;
        }
        argv_push_owned(&inputs, obj_path);
        free(key_path);
        free(iface_path);
        free(c_path);
    }

    rc = link_program_inputs(&inputs, tmpdir, inc_dir, opts, &features, output);
    vec_free(&inputs);
    free(opts_sig);
    free(inc_dir);
    free(cache_dir);
    free_mod_units(mods, nmods);
    if (rc != 0) {
        fprintf(stderr, "kaze: the emitted C did not build (backend %s)\n", opts->backend ? opts->backend : "c99");
        if (!g_keep_temps) fprintf(stderr, "kaze: re-run with --keep-temps to inspect the C and the compiler command\n");
        return rc == KAZE_EXIT_USAGE ? KAZE_EXIT_USAGE : KAZE_EXIT_DIAG;
    }
    if (stats != NULL) {
        stats->nmods = nmods;
        stats->compiled = compiled;
        stats->cached = cached;
        stats->used_cache = 1;
    }
    return 0;
}

/* Build source -> output.  Returns 0, 1 (diagnostic) or 2 (setup). */
static int build_source_ex(const char *source, const BuildOpts *opts, const char *tmpdir,
                           const char *output, int allow_cache, BuildStats *stats) {
    Buf diag;
    int rc;
    if (stats != NULL) memset(stats, 0, sizeof *stats);

    /* The checker is part of compilation: refuse a program with a hard
     * diagnostic rather than compiling whatever the parser recovered. The
     * compiler resolves imports itself, so the entry path goes in unchanged.
     * This is a separate front-end pass; merging it into emission would mean
     * threading the emitted C through the builder, which is a refactor rather
     * than a one-line swap. */
    buf_init(&diag);
    rc = compiler_check(source, &diag);
    if (rc != 0 || has_diagnostics(diag.data)) {
        fwrite(diag.data, 1, diag.len, stdout);
        buf_free(&diag);
        return KAZE_EXIT_DIAG;
    }
    buf_free(&diag);

    if (allow_cache && getenv("KAZE_NO_CACHE") == NULL) {
        return build_source_cached(source, opts, tmpdir, output, stats);
    }
    return build_source_single(source, opts, tmpdir, output);
}

static int build_source(const char *source, const BuildOpts *opts, const char *tmpdir,
                        const char *output) {
    return build_source_ex(source, opts, tmpdir, output, 0, NULL);
}

/* ------------------------------------------------------------------ */
/* Plan 30: verified direct bytecode addon                           */
/* ------------------------------------------------------------------ */

static const char *const kz_bc_opcodes[72] = {
    "Const", "LoadLocal", "StoreLocal", "NewArr", "GetIndex", "Len", "Pop",
    "Add", "Sub", "Mul", "Div", "Mod", "Neg", "CmpLt", "CmpLe", "CmpGt",
    "CmpGe", "CmpEq", "CmpNe", "Not", "Jmp", "JmpIfFalse", "CallCap",
    "PolicyStop", "Ret", "RetUnit", "FuelTick", "Trap", "Halt", "JmpIfTrue",
    "GetField", "Jeq", "Jne", "VecNew", "VecDist", "VecBearing",
    "VecBearingBetween", "Sin", "Cos", "Atan2", "Sqrt", "DegToRad",
    "RadToDeg", "VecSlantDist", "TryBegin", "TryEnd", "LinkLost",
    "CallRoutine", "NewMap", "Character", "Code", "Slice", "Floor", "NumsNew",
    "NumsReserve", "NumsAdd", "NumsAt", "NumsLen", "VbufNew", "VbufAdd",
    "VbufList", "VbufLen", "VbufClear", "VbufAt", "VbufReserve", "VbufSet",
    "BufNew", "BufAdd", "BufText", "BufLen", "BufClear", "NumsSet"
};

static const char *const kz_bc_tags[5] = {
    "action", "check", "filter", "when", "every"
};

static const char *kz_bc_op_name(long op)
{
    if (op >= 0 && op < 72) return kz_bc_opcodes[op];
    return "unknown";
}

static int kz_bc_op_number(const char *name)
{
    int i;
    for (i = 0; i < 72; i++) {
        if (strcmp(kz_bc_opcodes[i], name) == 0) return i;
    }
    return -1;
}

static int kz_bc_has_imm(int op)
{
    return op == 0 || op == 20 || op == 21 || op == 22 || op == 26 || op == 27 ||
           op == 29 || op == 31 || op == 32 || op == 44 || op == 46 || op == 47;
}

static int kz_bc_is_jump(int op)
{
    return op == 20 || op == 21 || op == 29 || op == 31 || op == 32 || op == 44;
}

static int kz_bc_fixed_argc(int op)
{
    switch (op) {
    case 49: case 50: case 52: case 57: case 60: case 61: case 62:
    case 68: case 69: case 70:
        return 1;
    case 54: case 55: case 56: case 59: case 63: case 64: case 67:
        return 2;
    case 51: case 65: case 71:
        return 3;
    case 53: case 58: case 66:
        return 0;
    default:
        return -1;
    }
}

typedef struct {
    int kind; /* 0 num, 1 text, 2 bool */
    double num;
    char *text;
    size_t text_len;
    int bval;
} BcConst;

typedef struct {
    char *family;
    char *op;
    unsigned char argc;
} BcCap;

typedef struct {
    unsigned char tag;
    double period;
    unsigned int line;
    unsigned char slots;
    unsigned int bound;
    char *name;
    char *origin;
    char **params;
    size_t nparams;
    unsigned int *code;
    size_t ncode;
} BcItem;

typedef struct {
    unsigned int version;
    char *root;
    char **needs;
    size_t nneeds;
    BcConst *consts;
    size_t nconsts;
    BcCap *caps;
    size_t ncaps;
    BcItem *items;
    size_t nitems;
} BcModule;

static void bc_module_init(BcModule *m)
{
    memset(m, 0, sizeof *m);
    m->version = 5;
    m->root = xstrdup("");
}

static void bc_module_free(BcModule *m)
{
    size_t i, j;
    if (m == NULL) return;
    free(m->root);
    for (i = 0; i < m->nneeds; i++) free(m->needs[i]);
    free(m->needs);
    for (i = 0; i < m->nconsts; i++) free(m->consts[i].text);
    free(m->consts);
    for (i = 0; i < m->ncaps; i++) {
        free(m->caps[i].family);
        free(m->caps[i].op);
    }
    free(m->caps);
    for (i = 0; i < m->nitems; i++) {
        BcItem *it = &m->items[i];
        free(it->name);
        free(it->origin);
        for (j = 0; j < it->nparams; j++) free(it->params[j]);
        free(it->params);
        free(it->code);
    }
    free(m->items);
    memset(m, 0, sizeof *m);
}

/* ── module reader ─────────────────────────────────────────────────────── */

typedef struct {
    const unsigned char *p;
    size_t len;
    size_t at;
    int bad;
} BcRead;

static int bc_r_u8(BcRead *r, unsigned int *v)
{
    if (r->bad || r->at >= r->len) { r->bad = 1; return 0; }
    *v = r->p[r->at++];
    return 1;
}

static int bc_r_u16(BcRead *r, unsigned int *v)
{
    if (r->bad || r->len - r->at < 2u) { r->bad = 1; return 0; }
    *v = (unsigned int)r->p[r->at] | ((unsigned int)r->p[r->at + 1] << 8);
    r->at += 2u;
    return 1;
}

static int bc_r_u32(BcRead *r, unsigned int *v)
{
    if (r->bad || r->len - r->at < 4u) { r->bad = 1; return 0; }
    *v = (unsigned int)r->p[r->at] | ((unsigned int)r->p[r->at + 1] << 8) |
         ((unsigned int)r->p[r->at + 2] << 16) | ((unsigned int)r->p[r->at + 3] << 24);
    r->at += 4u;
    return 1;
}

static int bc_r_f64(BcRead *r, double *v)
{
    uint64_t bits = 0;
    int i;
    if (r->bad || r->len - r->at < 8u) { r->bad = 1; return 0; }
    for (i = 0; i < 8; i++) bits |= (uint64_t)r->p[r->at + (size_t)i] << (8 * i);
    r->at += 8u;
    memcpy(v, &bits, sizeof *v);
    return 1;
}

static int bc_r_text(BcRead *r, char **out, size_t *out_len)
{
    unsigned int n;
    if (!bc_r_u32(r, &n)) return 0;
    if ((size_t)n > r->len - r->at) { r->bad = 1; return 0; }
    *out = (char *)xmalloc((size_t)n + 1);
    if (n > 0) memcpy(*out, r->p + r->at, n);
    (*out)[n] = 0;
    if (out_len != NULL) *out_len = (size_t)n;
    r->at += n;
    return 1;
}

static int bc_parse_module(const unsigned char *data, size_t len, BcModule *m,
                            char *err, size_t errcap)
{
    static const unsigned char magic[8] = { 'K', 'A', 'Z', 'E', 'B', 'C', '1', 0 };
    BcRead r;
    unsigned int i, j;
    memset(m, 0, sizeof *m);
    if (len < 10u || memcmp(data, magic, 8) != 0) {
        snprintf(err, errcap, "not a Kaze module: the magic number does not match");
        return 0;
    }
    r.p = data;
    r.len = len;
    r.at = 8u;
    r.bad = 0;
    if (!bc_r_u16(&r, &i)) { snprintf(err, errcap, "truncated module header"); return 0; }
    m->version = i;
    if (i != 1u && i != 2u && i != 4u && i != 5u) {
        snprintf(err, errcap, "unsupported Kaze bytecode version %u", i);
        return 0;
    }
    if (m->version >= 4u) {
        if (!bc_r_text(&r, &m->root, NULL)) { snprintf(err, errcap, "truncated module root origin"); return 0; }
    } else {
        m->root = xstrdup("");
    }
    if (!bc_r_u32(&r, &i) || i > 65536u) { snprintf(err, errcap, "truncated needs table"); return 0; }
    m->nneeds = i;
    if (i > 0) {
        m->needs = (char **)xmalloc(i * sizeof(char *));
        for (j = 0; j < i; j++) {
            if (!bc_r_text(&r, &m->needs[j], NULL)) { snprintf(err, errcap, "truncated needs entry"); return 0; }
        }
    }
    if (!bc_r_u32(&r, &i) || i > 1000000u) { snprintf(err, errcap, "truncated constant table"); return 0; }
    m->nconsts = i;
    if (i > 0) {
        m->consts = (BcConst *)xmalloc(i * sizeof(BcConst));
        memset(m->consts, 0, i * sizeof(BcConst));
        for (j = 0; j < i; j++) {
            unsigned int kind;
            if (!bc_r_u8(&r, &kind)) { snprintf(err, errcap, "truncated constant table"); return 0; }
            m->consts[j].kind = (int)kind;
            if (kind == 0u) {
                if (!bc_r_f64(&r, &m->consts[j].num)) { snprintf(err, errcap, "truncated number constant"); return 0; }
            } else if (kind == 1u) {
                if (!bc_r_text(&r, &m->consts[j].text, &m->consts[j].text_len)) { snprintf(err, errcap, "truncated text constant"); return 0; }
            } else if (kind == 2u) {
                unsigned int bv;
                if (!bc_r_u8(&r, &bv)) { snprintf(err, errcap, "truncated bool constant"); return 0; }
                m->consts[j].bval = (int)bv;
            } else {
                snprintf(err, errcap, "unknown constant kind %u", kind);
                return 0;
            }
        }
    }
    if (!bc_r_u32(&r, &i) || i > 1000000u) { snprintf(err, errcap, "truncated capability table"); return 0; }
    m->ncaps = i;
    if (i > 0) {
        m->caps = (BcCap *)xmalloc(i * sizeof(BcCap));
        memset(m->caps, 0, i * sizeof(BcCap));
        for (j = 0; j < i; j++) {
            unsigned int argc;
            if (!bc_r_text(&r, &m->caps[j].family, NULL) ||
                !bc_r_text(&r, &m->caps[j].op, NULL) ||
                !bc_r_u8(&r, &argc)) {
                snprintf(err, errcap, "truncated capability table");
                return 0;
            }
            m->caps[j].argc = (unsigned char)argc;
        }
    }
    if (!bc_r_u32(&r, &i) || i > 1000000u) { snprintf(err, errcap, "truncated item table"); return 0; }
    m->nitems = i;
    if (i > 0) {
        m->items = (BcItem *)xmalloc(i * sizeof(BcItem));
        memset(m->items, 0, i * sizeof(BcItem));
        for (j = 0; j < i; j++) {
            BcItem *it = &m->items[j];
            unsigned int v;
            if (!bc_r_u8(&r, &v)) { snprintf(err, errcap, "truncated item header"); return 0; }
            it->tag = (unsigned char)v;
            if (!bc_r_f64(&r, &it->period) || !bc_r_u32(&r, &it->line)) { snprintf(err, errcap, "truncated item header"); return 0; }
            if (!bc_r_u8(&r, &v)) { snprintf(err, errcap, "truncated item header"); return 0; }
            it->slots = (unsigned char)v;
            if (m->version >= 5u) {
                if (!bc_r_u16(&r, &it->bound)) { snprintf(err, errcap, "truncated item header"); return 0; }
            }
            if (!bc_r_text(&r, &it->name, NULL)) { snprintf(err, errcap, "truncated item name"); return 0; }
            if (m->version >= 4u) {
                if (!bc_r_text(&r, &it->origin, NULL)) { snprintf(err, errcap, "truncated item origin"); return 0; }
            } else {
                it->origin = xstrdup("");
            }
            if (!bc_r_u32(&r, &v) || v > 255u) { snprintf(err, errcap, "invalid item parameter count"); return 0; }
            it->nparams = v;
            if (it->nparams > 0) {
                size_t k;
                it->params = (char **)xmalloc(it->nparams * sizeof(char *));
                for (k = 0; k < it->nparams; k++) {
                    if (!bc_r_text(&r, &it->params[k], NULL)) { snprintf(err, errcap, "truncated item parameter"); return 0; }
                }
            }
            if (!bc_r_u32(&r, &v) || v > 67108864u) { snprintf(err, errcap, "invalid item code length"); return 0; }
            it->ncode = v;
            if ((size_t)v > (r.len - r.at) / 4u) { snprintf(err, errcap, "truncated item code"); return 0; }
            if (v > 0) {
                size_t k;
                it->code = (unsigned int *)xmalloc((size_t)v * sizeof(unsigned int));
                for (k = 0; k < v; k++) {
                    if (!bc_r_u32(&r, &it->code[k])) { snprintf(err, errcap, "truncated item code"); return 0; }
                }
            }
            if (m->version == 2u) {
                unsigned int nlm;
                if (!bc_r_u32(&r, &nlm)) { snprintf(err, errcap, "truncated line map"); return 0; }
                if ((size_t)nlm > (r.len - r.at) / 4u) { snprintf(err, errcap, "truncated line map"); return 0; }
                r.at += (size_t)nlm * 4u;
            }
        }
    }
    if (r.at != r.len) {
        snprintf(err, errcap, "unexpected trailing bytes after the last table");
        return 0;
    }
    return 1;
}

/* ── module writer (format 5) ─────────────────────────────────────────── */

static void bc_w_u16(Buf *b, unsigned int v)
{
    buf_appendc(b, (char)(v & 0xffu));
    buf_appendc(b, (char)((v >> 8) & 0xffu));
}

static void bc_w_u32(Buf *b, unsigned int v)
{
    buf_appendc(b, (char)(v & 0xffu));
    buf_appendc(b, (char)((v >> 8) & 0xffu));
    buf_appendc(b, (char)((v >> 16) & 0xffu));
    buf_appendc(b, (char)((v >> 24) & 0xffu));
}

static void bc_w_f64(Buf *b, double d)
{
    uint64_t bits = 0;
    int i;
    memcpy(&bits, &d, sizeof bits);
    for (i = 0; i < 8; i++) buf_appendc(b, (char)((bits >> (8 * i)) & 0xffu));
}

static void bc_w_text(Buf *b, const char *s, size_t n)
{
    bc_w_u32(b, (unsigned int)n);
    buf_append(b, s != NULL ? s : "", n);
}

static void bc_serialize_module(const BcModule *m, Buf *out)
{
    static const char magic[8] = { 'K', 'A', 'Z', 'E', 'B', 'C', '1', 0 };
    size_t i, j;
    buf_append(out, magic, 8);
    bc_w_u16(out, 5u);
    bc_w_text(out, "", 0);
    bc_w_u32(out, (unsigned int)m->nneeds);
    for (i = 0; i < m->nneeds; i++) bc_w_text(out, m->needs[i], strlen(m->needs[i]));
    bc_w_u32(out, (unsigned int)m->nconsts);
    for (i = 0; i < m->nconsts; i++) {
        const BcConst *c = &m->consts[i];
        buf_appendc(out, (char)c->kind);
        if (c->kind == 0) bc_w_f64(out, c->num);
        else if (c->kind == 1) bc_w_text(out, c->text, c->text_len);
        else buf_appendc(out, (char)(c->bval ? 1 : 0));
    }
    bc_w_u32(out, (unsigned int)m->ncaps);
    for (i = 0; i < m->ncaps; i++) {
        bc_w_text(out, m->caps[i].family, strlen(m->caps[i].family));
        bc_w_text(out, m->caps[i].op, strlen(m->caps[i].op));
        buf_appendc(out, (char)m->caps[i].argc);
    }
    bc_w_u32(out, (unsigned int)m->nitems);
    for (i = 0; i < m->nitems; i++) {
        const BcItem *it = &m->items[i];
        buf_appendc(out, (char)it->tag);
        bc_w_f64(out, it->period);
        bc_w_u32(out, it->line);
        buf_appendc(out, (char)it->slots);
        bc_w_u16(out, it->bound);
        bc_w_text(out, it->name, strlen(it->name));
        bc_w_text(out, it->origin != NULL ? it->origin : "", it->origin != NULL ? strlen(it->origin) : 0u);
        bc_w_u32(out, (unsigned int)it->nparams);
        for (j = 0; j < it->nparams; j++) bc_w_text(out, it->params[j], strlen(it->params[j]));
        bc_w_u32(out, (unsigned int)it->ncode);
        for (j = 0; j < it->ncode; j++) bc_w_u32(out, it->code[j]);
    }
}

/* ── kazebc file I/O (raw binary or hex text) ─────────────────────────── */

static int bc_hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int bc_read_module_file(const char *path, unsigned char **out, size_t *out_len,
                                char *err, size_t errcap)
{
    Buf raw;
    size_t i;
    int all_hex = 1;
    buf_init(&raw);
    if (read_file(path, &raw) != 0) {
        snprintf(err, errcap, "cannot read %s", path);
        buf_free(&raw);
        return 0;
    }
    if (raw.len >= 8 &&
        (memcmp(raw.data, "KAZEBC1\0", 8) == 0 ||
         memcmp(raw.data, "KAZESIG1", 8) == 0)) {
        *out = (unsigned char *)xmalloc(raw.len ? raw.len : 1);
        memcpy(*out, raw.data, raw.len);
        *out_len = raw.len;
        buf_free(&raw);
        return 1;
    }
    for (i = 0; i < raw.len; i++) {
        unsigned char c = (unsigned char)raw.data[i];
        if (!isspace(c) && bc_hexval(c) < 0) { all_hex = 0; break; }
    }
    if (!all_hex) {
        *out = (unsigned char *)xmalloc(raw.len ? raw.len : 1);
        memcpy(*out, raw.data, raw.len);
        *out_len = raw.len;
        buf_free(&raw);
        return 1;
    }
    {
        size_t nhex = 0;
        unsigned char *buf = (unsigned char *)xmalloc(raw.len / 2u + 1u);
        for (i = 0; i < raw.len; i++) {
            int c = (unsigned char)raw.data[i];
            int h;
            if (isspace(c)) continue;
            h = bc_hexval(c);
            if (h < 0) { free(buf); buf_free(&raw); snprintf(err, errcap, "invalid hex byte in %s", path); return 0; }
            if ((nhex & 1u) == 0) buf[nhex / 2u] = (unsigned char)(h << 4);
            else buf[nhex / 2u] = (unsigned char)(buf[nhex / 2u] | (unsigned char)h);
            nhex++;
        }
        if ((nhex & 1u) != 0) { free(buf); buf_free(&raw); snprintf(err, errcap, "odd-length hex in %s", path); return 0; }
        *out = buf;
        *out_len = nhex / 2u;
    }
    buf_free(&raw);
    return 1;
}

/* ── assembler ─────────────────────────────────────────────────────────── */

typedef struct {
    char *name;
    unsigned int offset;
} AsmLabel;

typedef struct {
    unsigned int imm_at;
    char *label;
    int line;
} AsmFixup;

typedef struct {
    BcModule *mod;
    BcItem *item;
    unsigned int *code;
    size_t ncode;
    size_t cap;
    AsmLabel *labels;
    size_t nlabels;
    size_t lcap;
    AsmFixup *fixups;
    size_t nfixups;
    size_t fcap;
    char *err;
    size_t errcap;
    int err_line;
} AsmCtx;

static void asm_set_err(AsmCtx *c, int line, const char *msg)
{
    if (c->err_line == 0) {
        c->err_line = line;
        snprintf(c->err, c->errcap, "%s", msg);
    }
}

static void asm_code_push(AsmCtx *c, unsigned int w)
{
    if (c->ncode + 1 > c->cap) {
        c->cap = c->cap ? c->cap * 2 : 64;
        c->code = (unsigned int *)xrealloc(c->code, c->cap * sizeof(unsigned int));
    }
    c->code[c->ncode++] = w;
}

static char *asm_trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}

static void asm_strip_comment(char *s)
{
    int in_str = 0;
    size_t i;
    for (i = 0; s[i] != 0; i++) {
        if (in_str) {
            if (s[i] == '\\' && s[i + 1] != 0) { i++; continue; }
            if (s[i] == '"') in_str = 0;
        } else {
            if (s[i] == '"') in_str = 1;
            else if (s[i] == '#') { s[i] = 0; return; }
        }
    }
}

static int asm_next_word(const char **pp, char *out, size_t cap, int keep_quotes)
{
    const char *p = *pp;
    size_t n = 0;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == 0) { *pp = p; return 0; }
    if (*p == '"') {
        if (keep_quotes) {
            out[n++] = *p;
            p++;
            while (*p != 0 && n + 2 < cap) {
                if (*p == '\\' && p[1] != 0) {
                    out[n++] = *p++;
                    out[n++] = *p++;
                    continue;
                }
                out[n++] = *p++;
                if (out[n - 1] == '"') break;
            }
        } else {
            p++;
            while (*p != 0 && *p != '"' && n + 1 < cap) {
                if (*p == '\\' && p[1] != 0) {
                    p++;
                    switch (*p) {
                    case 'n': out[n++] = '\n'; break;
                    case 't': out[n++] = '\t'; break;
                    case 'r': out[n++] = '\r'; break;
                    case '"': out[n++] = '"'; break;
                    case '\\': out[n++] = '\\'; break;
                    default: out[n++] = *p; break;
                    }
                    p++;
                } else {
                    out[n++] = *p++;
                }
            }
            if (*p == '"') p++;
        }
    } else {
        while (*p != 0 && *p != ' ' && *p != '\t' && n + 1 < cap) out[n++] = *p++;
    }
    out[n] = 0;
    *pp = p;
    return n > 0;
}

static int asm_parse_int_text(const char *s, long *out)
{
    char *end = NULL;
    long v;
    if (s == NULL || s[0] == 0) return 0;
    v = strtol(s, &end, 10);
    if (end == s || *end != 0) return 0;
    *out = v;
    return 1;
}

static const char *asm_advance_literal(const char *p)
{
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '"') {
        p++;
        while (*p != 0) {
            if (*p == '\\' && p[1] != 0) { p += 2; continue; }
            if (*p == '"') { p++; break; }
            p++;
        }
    } else {
        while (*p != 0 && *p != ' ' && *p != '\t') p++;
    }
    return p;
}

/* Decode a quoted .kazeasm string literal (the surrounding quotes must be
 * present). Mirrors bc_print_kaze_string: \\ \" \n \t \r, anything else is
 * kept verbatim. */
static char *asm_unquote_string(const char *word, size_t *out_len)
{
    size_t i, n = strlen(word);
    char *out = (char *)xmalloc(n);
    size_t o = 0;
    for (i = 1; i + 1 < n; i++) {
        if (word[i] == '\\' && i + 2 < n) {
            i++;
            if (word[i] == 'n') out[o++] = '\n';
            else if (word[i] == 't') out[o++] = '\t';
            else if (word[i] == 'r') out[o++] = '\r';
            else if (word[i] == '"') out[o++] = '"';
            else if (word[i] == '\\') out[o++] = '\\';
            else out[o++] = word[i];
        } else {
            out[o++] = word[i];
        }
    }
    out[o] = 0;
    if (out_len != NULL) *out_len = o;
    return out;
}

static int asm_parse_literal(AsmCtx *c, const char *p, int line,
                              BcConst *lit)
{
    char word[8192];
    const char *cur = p;
    memset(lit, 0, sizeof *lit);
    if (!asm_next_word(&cur, word, sizeof word, 1)) {
        asm_set_err(c, line, "expected a constant literal");
        return 0;
    }
    if (word[0] == '"') {
        size_t n = strlen(word);
        size_t o = 0;
        char *out;
        if (n < 2 || word[n - 1] != '"') {
            asm_set_err(c, line, "unterminated string literal");
            return 0;
        }
        out = asm_unquote_string(word, &o);
        lit->kind = 1;
        lit->text = out;
        lit->text_len = o;
        return 1;
    }
    if (strcmp(word, "true") == 0) { lit->kind = 2; lit->bval = 1; return 1; }
    if (strcmp(word, "false") == 0) { lit->kind = 2; lit->bval = 0; return 1; }
    {
        char *end = NULL;
        double d = strtod(word, &end);
        if (end == word || *end != 0) {
            asm_set_err(c, line, "constant literal is not a number, true/false or a quoted string");
            return 0;
        }
        lit->kind = 0;
        lit->num = d;
        return 1;
    }
}

static int bc_module_add_const(BcModule *m, const BcConst *lit)
{
    size_t i;
    for (i = 0; i < m->nconsts; i++) {
        BcConst *c = &m->consts[i];
        if (c->kind != lit->kind) continue;
        if (lit->kind == 0 && memcmp(&c->num, &lit->num, sizeof(double)) == 0) return (int)i;
        if (lit->kind == 1 && c->text_len == lit->text_len &&
            (lit->text_len == 0 || memcmp(c->text, lit->text, lit->text_len) == 0)) return (int)i;
        if (lit->kind == 2 && c->bval == lit->bval) return (int)i;
    }
    m->consts = (BcConst *)xrealloc(m->consts, (m->nconsts + 1) * sizeof(BcConst));
    m->consts[m->nconsts] = *lit;
    if (lit->kind == 1) {
        m->consts[m->nconsts].text = (char *)xmalloc(lit->text_len + 1);
        memcpy(m->consts[m->nconsts].text, lit->text, lit->text_len);
        m->consts[m->nconsts].text[lit->text_len] = 0;
    } else {
        m->consts[m->nconsts].text = NULL;
    }
    m->nconsts++;
    return (int)(m->nconsts - 1);
}

static int bc_module_add_cap(BcModule *m, const char *family, const char *op, int argc)
{
    size_t i;
    for (i = 0; i < m->ncaps; i++) {
        if (strcmp(m->caps[i].family, family) == 0 &&
            strcmp(m->caps[i].op, op) == 0 &&
            (int)m->caps[i].argc == argc) return (int)i;
    }
    m->caps = (BcCap *)xrealloc(m->caps, (m->ncaps + 1) * sizeof(BcCap));
    m->caps[m->ncaps].family = xstrdup(family);
    m->caps[m->ncaps].op = xstrdup(op);
    m->caps[m->ncaps].argc = (unsigned char)argc;
    m->ncaps++;
    return (int)(m->ncaps - 1);
}

/* Mirrors compiler/ast.kaze family_of_word for needs matching. */
static const char *bc_canon_family(const char *w)
{
    if (strcmp(w, "drone") == 0) return "drone";
    if (strcmp(w, "rover") == 0) return "rover";
    if (strcmp(w, "sensor") == 0) return "sensor";
    if (strcmp(w, "device") == 0) return "device";
    if (strcmp(w, "memory") == 0) return "memory";
    if (strcmp(w, "policy") == 0) return "policy";
    if (strcmp(w, "log") == 0) return "log";
    if (strcmp(w, "alert") == 0) return "alert";
    if (strcmp(w, "ai") == 0) return "ai";
    if (strcmp(w, "tool") == 0) return "tool";
    if (strcmp(w, "swarm") == 0) return "swarm";
    if (strcmp(w, "storage") == 0) return "storage";
    if (strcmp(w, "media") == 0) return "media";
    if (strcmp(w, "net") == 0) return "net";
    if (strcmp(w, "proc") == 0) return "proc";
    if (strcmp(w, "fs") == 0) return "memory";
    if (strcmp(w, "regs") == 0) return "regs";
    if (strcmp(w, "tools") == 0) return "tool";
    if (strcmp(w, "agent") == 0 || strcmp(w, "model") == 0 || strcmp(w, "llm") == 0) return "ai";
    if (strcmp(w, "lidar") == 0 || strcmp(w, "camera") == 0 ||
        strcmp(w, "thermostat") == 0 || strcmp(w, "probe") == 0) return "sensor";
    if (strcmp(w, "fan") == 0 || strcmp(w, "mister") == 0 || strcmp(w, "pump") == 0 ||
        strcmp(w, "relay") == 0 || strcmp(w, "valve") == 0 || strcmp(w, "motor") == 0 ||
        strcmp(w, "light") == 0) return "device";
    return "device";
}

static int bc_module_need_declared(const BcModule *m, const char *family)
{
    size_t i;
    for (i = 0; i < m->nneeds; i++) {
        if (strcmp(bc_canon_family(m->needs[i]), family) == 0) return 1;
    }
    return 0;
}

static void asm_add_label(AsmCtx *c, const char *name, int line)
{
    size_t i;
    for (i = 0; i < c->nlabels; i++) {
        if (strcmp(c->labels[i].name, name) == 0) {
            asm_set_err(c, line, "duplicate label '@'");
            return;
        }
    }
    if (c->nlabels + 1 > c->lcap) {
        c->lcap = c->lcap ? c->lcap * 2 : 16;
        c->labels = (AsmLabel *)xrealloc(c->labels, c->lcap * sizeof(AsmLabel));
    }
    c->labels[c->nlabels].name = xstrdup(name);
    c->labels[c->nlabels].offset = (unsigned int)c->ncode;
    c->nlabels++;
}

static unsigned int asm_find_label(AsmCtx *c, const char *name, int *found)
{
    size_t i;
    for (i = 0; i < c->nlabels; i++) {
        if (strcmp(c->labels[i].name, name) == 0) { *found = 1; return c->labels[i].offset; }
    }
    *found = 0;
    return 0;
}

static void asm_add_fixup(AsmCtx *c, unsigned int imm_at, const char *label, int line)
{
    if (c->nfixups + 1 > c->fcap) {
        c->fcap = c->fcap ? c->fcap * 2 : 16;
        c->fixups = (AsmFixup *)xrealloc(c->fixups, c->fcap * sizeof(AsmFixup));
    }
    c->fixups[c->nfixups].imm_at = imm_at;
    c->fixups[c->nfixups].label = xstrdup(label);
    c->fixups[c->nfixups].line = line;
    c->nfixups++;
}

static void asm_clear_item_state(AsmCtx *c)
{
    size_t i;
    for (i = 0; i < c->nlabels; i++) free(c->labels[i].name);
    for (i = 0; i < c->nfixups; i++) free(c->fixups[i].label);
    c->nlabels = 0;
    c->nfixups = 0;
    c->ncode = 0;
}

static int asm_finish_item(AsmCtx *c)
{
    size_t i;
    if (c->item == NULL) return 1;
    for (i = 0; i < c->nfixups; i++) {
        int found = 0;
        unsigned int target = asm_find_label(c, c->fixups[i].label, &found);
        long long rel;
        if (!found) {
            char msg[256];
            snprintf(msg, sizeof msg, "undefined label '@%s'", c->fixups[i].label);
            asm_set_err(c, c->fixups[i].line, msg);
            return 0;
        }
        rel = (long long)target - (long long)(c->fixups[i].imm_at + 1u);
        if (rel < -2147483647LL || rel > 2147483647LL) {
            asm_set_err(c, c->fixups[i].line, "jump displacement does not fit in 32 bits");
            return 0;
        }
        c->code[c->fixups[i].imm_at] = (unsigned int)(int)rel;
    }
    c->item->code = (unsigned int *)xmalloc((c->ncode ? c->ncode : 1) * sizeof(unsigned int));
    if (c->ncode > 0) memcpy(c->item->code, c->code, c->ncode * sizeof(unsigned int));
    c->item->ncode = c->ncode;
    asm_clear_item_state(c);
    return 1;
}

static int asm_start_item(AsmCtx *c, const char *kind, char *rest, int line)
{
    int tag = -1;
    int i;
    char *lp, *rp;
    char *name;
    char *params_text;
    BcItem *it;
    if (!asm_finish_item(c)) return 0;
    for (i = 0; i < 5; i++) {
        if (strcmp(kz_bc_tags[i], kind) == 0) tag = i;
    }
    if (tag < 0) {
        asm_set_err(c, line, "unknown item kind");
        return 0;
    }
    lp = strchr(rest, '(');
    if (lp == NULL) {
        asm_set_err(c, line, "item header needs a parameter list, such as 'action main():'");
        return 0;
    }
    *lp = 0;
    name = asm_trim(rest);
    if (name[0] == 0) {
        asm_set_err(c, line, "item header needs a name");
        return 0;
    }
    rp = strchr(lp + 1, ')');
    if (rp == NULL) {
        asm_set_err(c, line, "item header needs a closing ')'");
        return 0;
    }
    *rp = 0;
    params_text = lp + 1;
    c->mod->items = (BcItem *)xrealloc(c->mod->items, (c->mod->nitems + 1) * sizeof(BcItem));
    it = &c->mod->items[c->mod->nitems];
    memset(it, 0, sizeof *it);
    it->tag = (unsigned char)tag;
    it->period = 0.0;
    it->line = (unsigned int)line;
    it->slots = 0;
    it->bound = 0;
    it->name = xstrdup(name);
    it->origin = xstrdup("");
    c->mod->nitems++;
    /* Parameter list: names, or a single integer N meaning N unnamed params. */
    {
        char *pt = asm_trim(params_text);
        if (pt[0] != 0) {
            long count = 0;
            if (strchr(pt, ',') == NULL && asm_parse_int_text(pt, &count) && count >= 0 && count <= 255) {
                long k;
                it->nparams = (size_t)count;
                if (it->nparams > 0) {
                    it->params = (char **)xmalloc(it->nparams * sizeof(char *));
                    for (k = 0; k < count; k++) {
                        char nb[32];
                        snprintf(nb, sizeof nb, "p%ld", k);
                        it->params[k] = xstrdup(nb);
                    }
                }
            } else {
                char *copy = xstrdup(pt);
                char *p = copy;
                size_t cap = 0;
                it->params = NULL;
                while (*p != 0) {
                    char *comma = strchr(p, ',');
                    char *part;
                    if (comma != NULL) *comma = 0;
                    part = asm_trim(p);
                    if (part[0] != 0) {
                        if (it->nparams + 1 > cap) {
                            cap = cap ? cap * 2 : 8;
                            it->params = (char **)xrealloc(it->params, cap * sizeof(char *));
                        }
                        it->params[it->nparams++] = xstrdup(part);
                    }
                    if (comma == NULL) break;
                    p = comma + 1;
                }
                free(copy);
            }
        }
    }
    c->item = it;
    asm_clear_item_state(c);
    return 1;
}

static int asm_emit_instruction(AsmCtx *c, const char *opname, const char *rest, int line)
{
    int op = kz_bc_op_number(opname);
    const char *p = rest;
    char tok[8192];
    int a = 0;
    int has_imm;
    unsigned int imm = 0;
    char label[8192] = "";
    if (op < 0) {
        char msg[256];
        snprintf(msg, sizeof msg, "unknown opcode '%s'", opname);
        asm_set_err(c, line, msg);
        return 0;
    }
    if (c->item == NULL) {
        asm_set_err(c, line, "instruction outside of an item");
        return 0;
    }
    has_imm = kz_bc_has_imm(op);
    if (op == 0) {
        BcConst lit;
        if (!asm_parse_literal(c, p, line, &lit)) return 0;
        imm = (unsigned int)bc_module_add_const(c->mod, &lit);
        if (lit.text != NULL) free(lit.text);
        p = asm_advance_literal(p);
        while (*p == ' ' || *p == '\t') p++;
        if (*p != 0) { asm_set_err(c, line, "unexpected text after Const literal"); return 0; }
    } else if (op == 22) {
        const char *family;
        const char *dot;
        char fam[256], verb[256];
        long argc = 0;
        if (!asm_next_word(&p, tok, sizeof tok, 0)) { asm_set_err(c, line, "CallCap needs '<family>.<op> <argc>'"); return 0; }
        dot = strchr(tok, '.');
        if (dot == NULL || dot == tok || dot[1] == 0) { asm_set_err(c, line, "CallCap needs '<family>.<op>'"); return 0; }
        {
            size_t fn = (size_t)(dot - tok);
            if (fn >= sizeof fam) fn = sizeof fam - 1;
            memcpy(fam, tok, fn); fam[fn] = 0;
            snprintf(verb, sizeof verb, "%s", dot + 1);
        }
        if (!asm_next_word(&p, tok, sizeof tok, 0) || !asm_parse_int_text(tok, &argc) ||
            argc < 0 || argc > 255) {
            asm_set_err(c, line, "CallCap needs an argument count 0..255");
            return 0;
        }
        family = bc_canon_family(fam);
        if (strcmp(family, "host") != 0 && !bc_module_need_declared(c->mod, family)) {
            char msg[256];
            snprintf(msg, sizeof msg, "E_CAP_UNDECLARED: capability '%s' is not declared in needs:", family);
            asm_set_err(c, line, msg);
            return 0;
        }
        a = (int)argc;
        imm = (unsigned int)bc_module_add_cap(c->mod, family, verb, (int)argc);
    } else if (kz_bc_is_jump(op)) {
        char *lbl;
        if (!asm_next_word(&p, tok, sizeof tok, 0) || tok[0] != '@' || tok[1] == 0) {
            asm_set_err(c, line, "a jump needs a label such as @done");
            return 0;
        }
        lbl = xstrdup(tok + 1);
        if (op == 44) {
            char slot_tok[64];
            if (asm_next_word(&p, slot_tok, sizeof slot_tok, 0)) {
                long slot;
                if (!asm_parse_int_text(slot_tok, &slot) || slot < 0 || slot > 255) {
                    free(lbl);
                    asm_set_err(c, line, "TryBegin slot must be 0..255");
                    return 0;
                }
                a = (int)slot;
            } else {
                a = 255;
            }
        }
        snprintf(label, sizeof label, "%s", lbl);
        free(lbl);
    } else if (op == 46) {
        long ms = 0;
        if (!asm_next_word(&p, tok, sizeof tok, 0) || !asm_parse_int_text(tok, &ms) || ms <= 0 || ms > 4294967295L) {
            asm_set_err(c, line, "LinkLost needs a positive millisecond window");
            return 0;
        }
        imm = (unsigned int)ms;
    } else if (op == 26) {
        long ln = 0;
        if (!asm_next_word(&p, tok, sizeof tok, 0) || !asm_parse_int_text(tok, &ln) || ln < 0) {
            asm_set_err(c, line, "FuelTick needs a non-negative line number");
            return 0;
        }
        imm = (unsigned int)ln;
    } else if (op == 27) {
        BcConst lit;
        if (!asm_parse_literal(c, p, line, &lit)) return 0;
        imm = (unsigned int)bc_module_add_const(c->mod, &lit);
        if (lit.text != NULL) free(lit.text);
        p = asm_advance_literal(p);
    } else if (op == 47) {
        long target = 0, argc = 0;
        if (!asm_next_word(&p, tok, sizeof tok, 0) || !asm_parse_int_text(tok, &target) || target < 0) {
            asm_set_err(c, line, "CallRoutine needs a target item index and argument count");
            return 0;
        }
        if (!asm_next_word(&p, tok, sizeof tok, 0) || !asm_parse_int_text(tok, &argc) || argc < 0 || argc > 255) {
            asm_set_err(c, line, "CallRoutine needs an argument count 0..255");
            return 0;
        }
        a = (int)argc;
        imm = (unsigned int)target;
    } else if (op == 1 || op == 2 || op == 3 || op == 33 || op == 48) {
        long v = 0;
        if (!asm_next_word(&p, tok, sizeof tok, 0) || !asm_parse_int_text(tok, &v) || v < 0 || v > 255) {
            asm_set_err(c, line, "this opcode needs an operand 0..255");
            return 0;
        }
        a = (int)v;
    } else {
        int want = kz_bc_fixed_argc(op);
        if (want >= 0) {
            a = want;
            if (asm_next_word(&p, tok, sizeof tok, 0)) {
                long v = 0;
                if (!asm_parse_int_text(tok, &v) || v != want) {
                    asm_set_err(c, line, "explicit operand does not match the opcode's fixed argument count");
                    return 0;
                }
            }
        }
    }
    while (*p == ' ' || *p == '\t') p++;
    if (op != 0 && *p != 0 && op != 22) {
        asm_set_err(c, line, "unexpected text after instruction");
        return 0;
    }
    asm_code_push(c, (unsigned int)(op + (a * 256)));
    if (has_imm) {
        unsigned int imm_at = (unsigned int)c->ncode;
        asm_code_push(c, imm);
        if (label[0] != 0) asm_add_fixup(c, imm_at, label, line);
    }
    return 1;
}

static int kz_asm_parse(const char *src, size_t srclen, BcModule *mod,
                         char *err, size_t errcap, int *errline)
{
    AsmCtx c;
    size_t pos = 0;
    int lineno = 0;
    int ok = 1;
    memset(&c, 0, sizeof c);
    c.mod = mod;
    c.err = err;
    c.errcap = errcap;
    c.err_line = 0;
    while (pos <= srclen && ok) {
        size_t start = pos;
        size_t end = pos;
        char *linebuf;
        char *line;
        while (end < srclen && src[end] != '\n') end++;
        lineno++;
        linebuf = (char *)xmalloc(end - start + 1);
        memcpy(linebuf, src + start, end - start);
        linebuf[end - start] = 0;
        asm_strip_comment(linebuf);
        line = asm_trim(linebuf);
        if (line[0] != 0) {
            if (strncmp(line, "format", 6) == 0 && (line[6] == ' ' || line[6] == '\t')) {
                long v = 0;
                if (!asm_parse_int_text(asm_trim(line + 6), &v) || v != 1) {
                    asm_set_err(&c, lineno, "only 'format 1' is supported");
                    ok = 0;
                }
            } else if (strncmp(line, "needs:", 6) == 0) {
                char *copy = xstrdup(line + 6);
                char *p = copy;
                while (*p != 0) {
                    char *comma = strchr(p, ',');
                    char *part;
                    if (comma != NULL) *comma = 0;
                    part = asm_trim(p);
                    if (part[0] != 0) {
                        mod->needs = (char **)xrealloc(mod->needs, (mod->nneeds + 1) * sizeof(char *));
                        mod->needs[mod->nneeds++] = xstrdup(part);
                    }
                    if (comma == NULL) break;
                    p = comma + 1;
                }
                free(copy);
            } else if (line[0] == '@') {
                size_t n = strlen(line);
                char *lbl;
                if (c.item == NULL) {
                    asm_set_err(&c, lineno, "label outside of an item");
                    ok = 0;
                } else if (n < 2 || line[n - 1] != ':') {
                    asm_set_err(&c, lineno, "a label line must end with ':' (e.g. '@done:')");
                    ok = 0;
                } else {
                    line[n - 1] = 0;
                    lbl = asm_trim(line + 1);
                    if (lbl[0] == 0) { asm_set_err(&c, lineno, "empty label name"); ok = 0; }
                    else { c.item ? asm_add_label(&c, lbl, lineno) : (void)0; if (c.err_line != 0) ok = 0; }
                }
            } else {
                /* Item kind or directive or instruction */
                char kind[64];
                const char *after;
                size_t i = 0;
                while (line[i] != 0 && line[i] != ' ' && line[i] != '\t' && i + 1 < sizeof kind) { kind[i] = line[i]; i++; }
                kind[i] = 0;
                after = line + i;
                while (*after == ' ' || *after == '\t') after++;
                if (strcmp(kind, "action") == 0 || strcmp(kind, "check") == 0 ||
                    strcmp(kind, "filter") == 0 || strcmp(kind, "when") == 0 ||
                    strcmp(kind, "every") == 0) {
                    char *hdr = xstrdup(after);
                    ok = asm_start_item(&c, kind, hdr, lineno);
                    free(hdr);
                } else if (c.item != NULL && strcmp(kind, "locals") == 0) {
                    long v = 0;
                    if (!asm_parse_int_text(asm_trim((char *)after), &v) || v < 0 || v > 255) {
                        asm_set_err(&c, lineno, "locals needs 0..255");
                        ok = 0;
                    } else c.item->slots = (unsigned char)v;
                } else if (c.item != NULL && strcmp(kind, "bound") == 0) {
                    long v = 0;
                    if (!asm_parse_int_text(asm_trim((char *)after), &v) || v < 0 || v > 65535) {
                        asm_set_err(&c, lineno, "bound needs a non-negative integer");
                        ok = 0;
                    } else c.item->bound = (unsigned int)v;
                } else if (c.item != NULL && strcmp(kind, "period") == 0) {
                    char *ts = asm_trim((char *)after);
                    char *end = NULL;
                    double d = strtod(ts, &end);
                    if (end == ts || *end != 0) {
                        asm_set_err(&c, lineno, "period needs a number");
                        ok = 0;
                    } else c.item->period = d;
                } else if (c.item != NULL && strcmp(kind, "line") == 0) {
                    long v = 0;
                    if (!asm_parse_int_text(asm_trim((char *)after), &v) || v < 0) {
                        asm_set_err(&c, lineno, "line needs a non-negative integer");
                        ok = 0;
                    } else c.item->line = (unsigned int)v;
                } else if (c.item != NULL && strcmp(kind, "origin") == 0) {
                    char *ts = asm_trim((char *)after);
                    if (ts[0] == '"') {
                        size_t q = strlen(ts);
                        if (q >= 2 && ts[q - 1] == '"') {
                            free(c.item->origin);
                            c.item->origin = asm_unquote_string(ts, NULL);
                        } else { asm_set_err(&c, lineno, "unterminated origin string"); ok = 0; }
                    } else {
                        free(c.item->origin);
                        c.item->origin = xstrdup(ts);
                    }
                } else {
                    ok = asm_emit_instruction(&c, kind, after, lineno);
                }
            }
        }
        free(linebuf);
        if (end >= srclen) break;
        pos = end + 1;
    }
    if (ok) ok = asm_finish_item(&c);
    if (c.err_line != 0) {
        *errline = c.err_line;
        ok = 0;
    } else {
        *errline = 0;
    }
    if (c.code != NULL) free(c.code);
    {
        size_t i;
        for (i = 0; i < c.nlabels; i++) free(c.labels[i].name);
        for (i = 0; i < c.nfixups; i++) free(c.fixups[i].label);
        free(c.labels);
        free(c.fixups);
    }
    return ok;
}
/* ── disassembler ─────────────────────────────────────────────────────── */

static void bc_format_number(double v, char *buf, size_t cap)
{
    if (isnan(v)) { snprintf(buf, cap, "NaN"); return; }
    if (isinf(v)) { snprintf(buf, cap, v > 0 ? "inf" : "-inf"); return; }
    if (floor(v) == v && fabs(v) < 1e17) { snprintf(buf, cap, "%.0f", v); return; }
    {
        int prec;
        for (prec = 15; prec <= 17; prec++) {
            snprintf(buf, cap, "%.*g", prec, v);
            if (strtod(buf, NULL) == v) return;
        }
    }
}

static void bc_print_kaze_string(FILE *fp, const char *s, size_t n)
{
    size_t i;
    fputc('"', fp);
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\\') fputs("\\\\", fp);
        else if (c == '"') fputs("\\\"", fp);
        else if (c == '\n') fputs("\\n", fp);
        else if (c == '\t') fputs("\\t", fp);
        else if (c == '\r') fputs("\\r", fp);
        else fputc((int)c, fp);
    }
    fputc('"', fp);
}

static void bc_print_const(FILE *fp, const BcConst *c)
{
    if (c->kind == 0) {
        char buf[64];
        bc_format_number(c->num, buf, sizeof buf);
        fputs(buf, fp);
    } else if (c->kind == 1) {
        bc_print_kaze_string(fp, c->text != NULL ? c->text : "", c->text_len);
    } else {
        fputs(c->bval ? "true" : "false", fp);
    }
}

static int bc_label_in(const unsigned int *lbls, size_t n, unsigned int off)
{
    size_t i;
    for (i = 0; i < n; i++) if (lbls[i] == off) return 1;
    return 0;
}

static int kz_disasm_item(FILE *fp, const BcModule *m, const BcItem *it)
{
    unsigned int *targets = NULL;
    size_t ntargets = 0, tcap = 0;
    size_t pc;
    size_t i;
    for (pc = 0; pc < it->ncode; ) {
        unsigned int w = it->code[pc];
        int op = (int)(w & 0xffu);
        if (op > 71) {
            fprintf(stderr, "E_KAZE_BADCODE: unknown opcode %d in item '%s'\n", op, it->name != NULL ? it->name : "?");
            free(targets);
            return 0;
        }
        if (kz_bc_is_jump(op)) {
            if (pc + 1 >= it->ncode) {
                fprintf(stderr, "E_KAZE_BADCODE: truncated jump in item '%s'\n", it->name != NULL ? it->name : "?");
                free(targets);
                return 0;
            }
            {
                long long target = (long long)(pc + 2) + (long long)(int)it->code[pc + 1];
                if (target >= 0 && target < (long long)it->ncode &&
                    (long long)(unsigned int)target == target) {
                    unsigned int t = (unsigned int)target;
                    if (!bc_label_in(targets, ntargets, t)) {
                        if (ntargets + 1 > tcap) {
                            tcap = tcap ? tcap * 2 : 16;
                            targets = (unsigned int *)xrealloc(targets, tcap * sizeof(unsigned int));
                        }
                        targets[ntargets++] = t;
                    }
                }
            }
        }
        pc += kz_bc_has_imm(op) ? 2u : 1u;
    }
    fprintf(fp, "%s %s(", kz_bc_tags[it->tag < 5 ? it->tag : 0], it->name != NULL ? it->name : "");
    for (i = 0; i < it->nparams; i++) {
        if (i > 0) fputs(", ", fp);
        fputs(it->params[i] != NULL ? it->params[i] : "", fp);
    }
    fputs("):\n", fp);
    if (it->slots != 0) fprintf(fp, "    locals %u\n", (unsigned)it->slots);
    if (it->bound != 0) fprintf(fp, "    bound %u\n", (unsigned)it->bound);
    if (it->period != 0.0) {
        char buf[64];
        bc_format_number(it->period, buf, sizeof buf);
        fprintf(fp, "    period %s\n", buf);
    }
    if (it->line != 0) fprintf(fp, "    line %u\n", (unsigned)it->line);
    if (it->origin != NULL && it->origin[0] != 0) {
        fputs("    origin ", fp);
        bc_print_kaze_string(fp, it->origin, strlen(it->origin));
        fputc('\n', fp);
    }
    for (pc = 0; pc < it->ncode; ) {
        unsigned int w = it->code[pc];
        int op = (int)(w & 0xffu);
        unsigned int a = (w >> 8) & 0xffu;
        unsigned int imm = (kz_bc_has_imm(op) && pc + 1 < it->ncode) ? it->code[pc + 1] : 0;
        if (bc_label_in(targets, ntargets, (unsigned int)pc)) fprintf(fp, "@L%u:\n", (unsigned int)pc);
        fprintf(fp, "    %s", kz_bc_op_name(op));
        switch (op) {
        case 0:
            if (imm < m->nconsts) { fputc(' ', fp); bc_print_const(fp, &m->consts[imm]); }
            else fprintf(fp, " #%u", imm);
            break;
        case 1: case 2: case 3: case 33: case 48:
            fprintf(fp, " %u", a);
            break;
        case 20: case 21: case 29: case 31: case 32: {
            long long target = (long long)(pc + 2) + (long long)(int)imm;
            if (target >= 0 && target < (long long)it->ncode) fprintf(fp, " @L%lld", target);
            else fprintf(fp, " @%lld", target);
            break;
        }
        case 44: {
            long long target = (long long)(pc + 2) + (long long)(int)imm;
            if (target >= 0 && target < (long long)it->ncode) fprintf(fp, " @L%lld", target);
            else fprintf(fp, " @%lld", target);
            if (a != 255u) fprintf(fp, " %u", a);
            break;
        }
        case 22:
            if (imm < m->ncaps) fprintf(fp, " %s.%s %u", m->caps[imm].family, m->caps[imm].op, a);
            else fprintf(fp, " #%u %u", imm, a);
            break;
        case 26: case 46:
            fprintf(fp, " %u", imm);
            break;
        case 27:
            if (imm < m->nconsts) { fputc(' ', fp); bc_print_const(fp, &m->consts[imm]); }
            else fprintf(fp, " %u", imm);
            break;
        case 47:
            fprintf(fp, " %u %u", imm, a);
            break;
        default:
            break;
        }
        fputc('\n', fp);
        pc += kz_bc_has_imm(op) ? 2u : 1u;
    }
    fputc('\n', fp);
    free(targets);
    return 1;
}

static int kz_disasm_module(FILE *fp, const BcModule *m)
{
    size_t i;
    fputs("format 1\n", fp);
    if (m->nneeds > 0) {
        fputs("needs: ", fp);
        for (i = 0; i < m->nneeds; i++) {
            if (i > 0) fputs(", ", fp);
            fputs(m->needs[i], fp);
        }
        fputc('\n', fp);
    }
    for (i = 0; i < m->nitems; i++) {
        if (!kz_disasm_item(fp, m, &m->items[i])) return 0;
    }
    return 1;
}

/* ── shared helpers for the bytecode commands ─────────────────────────── */

static void kz_bc_print_diag_text(FILE *fp, const char *file, const kz_verify_diag_t *d)
{
    if (d->item_index == KZ_VERIFY_NO_ITEM)
        fprintf(fp, "%s%s%s at offset %u: %s\n", file ? file : "", file ? ": " : "", d->code, d->offset, d->message);
    else if (!d->has_opcode)
        fprintf(fp, "%s%s%s at item %u offset %u (line %u): %s\n", file ? file : "", file ? ": " : "", d->code, d->item_index, d->offset, d->line, d->message);
    else
        fprintf(fp, "%s%s%s at item %u offset %u (opcode %s, line %u): %s\n", file ? file : "", file ? ": " : "", d->code, d->item_index, d->offset, kz_bc_op_name(d->opcode), d->line, d->message);
}

static void kz_bc_print_diag_json(FILE *fp, const kz_verify_diag_t *d)
{
    fputs("{\"ok\":false,\"code\":", fp);
    json_escape_fp(fp, d->code);
    if (d->item_index == KZ_VERIFY_NO_ITEM) fputs(",\"item\":null", fp);
    else fprintf(fp, ",\"item\":%u", d->item_index);
    fprintf(fp, ",\"offset\":%u,\"opcode\":", d->offset);
    if (!d->has_opcode) fputs("null", fp);
    else json_escape_fp(fp, kz_bc_op_name(d->opcode));
    fprintf(fp, ",\"line\":%u,\"message\":", d->line);
    json_escape_fp(fp, d->message);
    fputs("}\n", fp);
}

static void bc_caps_push(char ***caps, size_t *n, size_t *cap, const char *spec)
{
    char buf[256];
    const char *eq = strchr(spec, '=');
    size_t len = eq != NULL ? (size_t)(eq - spec) : strlen(spec);
    if (len >= sizeof buf) len = sizeof buf - 1;
    memcpy(buf, spec, len);
    buf[len] = 0;
    if (buf[0] == 0) return;
    if (*n + 1 > *cap) {
        *cap = *cap ? *cap * 2 : 8;
        *caps = (char **)xrealloc(*caps, *cap * sizeof(char *));
    }
    (*caps)[(*n)++] = xstrdup(buf);
}

static void bc_caps_free(char **caps, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) free(caps[i]);
    free(caps);
}

/* Parse a 32-byte key given either as 64 hex characters or as a file path
 * holding 64 hex characters (whitespace ignored). */
static int bc_parse_key32(const char *spec, unsigned char out[32], char *err, size_t errcap)
{
    char text[512];
    size_t n = 0, i;
    const char *s = spec;
    if (s == NULL || s[0] == 0) {
        snprintf(err, errcap, "a 32-byte key is required");
        return 0;
    }
    if (strlen(s) == 64) {
        snprintf(text, sizeof text, "%s", s);
        n = 64;
    } else {
        Buf b;
        buf_init(&b);
        if (read_file(s, &b) != 0) {
            buf_free(&b);
            snprintf(err, errcap, "key is neither 64 hex characters nor a readable file: %s", s);
            return 0;
        }
        for (i = 0; i < b.len && n + 1 < sizeof text; i++) {
            unsigned char c = (unsigned char)b.data[i];
            if (isspace(c)) continue;
            text[n++] = (char)c;
        }
        buf_free(&b);
        text[n] = 0;
    }
    if (n != 64) {
        snprintf(err, errcap, "the Ed25519 key must be exactly 64 hexadecimal characters");
        return 0;
    }
    for (i = 0; i < 32; i++) {
        int hi = bc_hexval((unsigned char)text[i * 2]);
        int lo = bc_hexval((unsigned char)text[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            snprintf(err, errcap, "the Ed25519 key contains a non-hex character");
            return 0;
        }
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return 1;
}

/* ── VM host side (log) for run-bc ────────────────────────────────────── */

static void bc_vm_print_log(const char *args_json)
{
    const char *p = args_json != NULL ? args_json : "";
    while (*p != 0 && isspace((unsigned char)*p)) p++;
    if (*p == '[') p++;
    while (*p != 0 && isspace((unsigned char)*p)) p++;
    if (*p == '"') {
        const char *start = p;
        size_t len, i;
        if (*p == '"') p++;
        while (*p != 0) {
            if (*p == '\\' && p[1] != 0) { p += 2; continue; }
            if (*p == '"') { p++; break; }
            p++;
        }
        len = (size_t)(p - start);
        /* decode the JSON string in a plain buffer */
        {
            Buf out;
            buf_init(&out);
            for (i = 1; i + 1 < len; i++) {
                char c = start[i];
                if (c == '\\' && i + 2 < len) {
                    i++;
                    if (start[i] == 'n') buf_appendc(&out, '\n');
                    else if (start[i] == 't') buf_appendc(&out, '\t');
                    else if (start[i] == 'r') buf_appendc(&out, '\r');
                    else buf_appendc(&out, start[i]);
                } else {
                    buf_appendc(&out, c);
                }
            }
            printf("[info] %s\n", out.data != NULL ? out.data : "");
            buf_free(&out);
        }
    } else if (*p == 't') {
        puts("[info] true");
    } else if (*p == 'f') {
        puts("[info] false");
    } else if (*p == 'n') {
        puts("[info] nil");
    } else if (*p == '[') {
        puts("[info] list");
    } else if (*p == '{') {
        puts("[info] record");
    } else {
        char buf[64];
        bc_format_number(strtod(p, NULL), buf, sizeof buf);
        printf("[info] %s\n", buf);
    }
}

static kz_cap_status_t bc_vm_cap(void *ctx, const char *family, const char *verb,
                                 const char *args_json, char *out_json, size_t out_cap,
                                 size_t *out_len, char *out_err, size_t err_cap)
{
    (void)ctx;
    if (family != NULL && strcmp(family, "log") == 0) {
        bc_vm_print_log(args_json);
        if (out_cap < 5u) {
            snprintf(out_err, err_cap, "E_KAZE_MEMORY: capability result buffer too small");
            return KZ_CAP_FAILED;
        }
        strcpy(out_json, "null");
        *out_len = 4u;
        return KZ_CAP_OK;
    }
    snprintf(out_err, err_cap, "E_CAP_MISSING: no host backend for %s.%s",
             family != NULL ? family : "?", verb != NULL ? verb : "?");
    return KZ_CAP_FAILED;
}

/* ── commands ─────────────────────────────────────────────────────────── */

static int cmd_emit_kir_bc(int argc, char **argv)
{
    const char *src = NULL;
    const char *out_path = NULL;
    int i;
    char *av[4];
    Buf kir;
    uint8_t *bc = NULL;
    size_t bc_len = 0;
    char err[512];
    FILE *fp;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "kaze emit-kir-bc: unknown option %s\n", argv[i]);
            return 2;
        } else if (src == NULL) {
            src = argv[i];
        } else {
            fprintf(stderr, "kaze emit-kir-bc: unexpected argument %s\n", argv[i]);
            return 2;
        }
    }
    if (src == NULL) {
        fputs("usage: kaze emit-kir-bc <file.kaze> [-o <out.kazebc2>]\n", stderr);
        return 2;
    }
    av[0] = (char *)"kaze";
    av[1] = (char *)"emit-kir";
    av[2] = (char *)src;
    av[3] = NULL;
    buf_init(&kir);
    if (run_compiler(av, &kir) != 0) {
        if (kir.len > 0) fwrite(kir.data, 1, kir.len, stderr);
        buf_free(&kir);
        return 1;
    }
    err[0] = '\0';
    if (!kz_bc2_encode_kir(kir.data, kir.len, &bc, &bc_len, err, sizeof err)) {
        fprintf(stderr, "%s\n", err[0] ? err : "E_KAZE_BADCODE: encode failed");
        buf_free(&kir);
        return 1;
    }
    buf_free(&kir);
    if (out_path != NULL) {
        fp = fopen(out_path, "wb");
        if (!fp) {
            free(bc);
            fprintf(stderr, "kaze emit-kir-bc: cannot write %s\n", out_path);
            return 1;
        }
        if (fwrite(bc, 1, bc_len, fp) != bc_len) {
            fclose(fp);
            free(bc);
            fprintf(stderr, "kaze emit-kir-bc: short write to %s\n", out_path);
            return 1;
        }
        fclose(fp);
    } else {
        size_t k;
        for (k = 0; k < bc_len; k++) printf("%02x", (unsigned)bc[k]);
        fputc('\n', stdout);
    }
    free(bc);
    return 0;
}

static int cmd_run_kir_bc(int argc, char **argv)
{
    const char *file = NULL;
    uint64_t fuel = 0;
    int i, rc = 0, p_argc = 1;
    char *p_argv[128];
    Buf raw;
    char err[512];

    p_argv[0] = (char *)"kaze-bc2";
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--fuel") == 0 && i + 1 < argc) {
            fuel = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--arg") == 0 && i + 1 < argc) {
            if (p_argc + 2 < 128) {
                p_argv[p_argc++] = argv[i];
                p_argv[p_argc++] = argv[++i];
            } else {
                i++;
            }
        } else if (file == NULL && argv[i][0] != '-') {
            file = argv[i];
        } else if (file == NULL && argv[i][0] == '-') {
            fprintf(stderr, "kaze run-kir-bc: unknown option %s\n", argv[i]);
            return 2;
        } else if (p_argc + 1 < 128) {
            p_argv[p_argc++] = argv[i];
        }
    }
    if (file == NULL) {
        fputs("usage: kaze run-kir-bc <file.kazebc2> [--fuel N] [--arg k=v ...] [args...]\n", stderr);
        return 2;
    }
    buf_init(&raw);
    if (read_file(file, &raw) != 0) {
        buf_free(&raw);
        fprintf(stderr, "kaze run-kir-bc: cannot read %s\n", file);
        return 1;
    }
    err[0] = '\0';
    if (!kz_bc2_run_args((const uint8_t *)raw.data, raw.len, fuel, p_argc, p_argv, &rc, err, sizeof err)) {
        buf_free(&raw);
        fprintf(stderr, "%s\n", err[0] ? err : "E_KAZE_BADCODE: execution failed");
        return 1;
    }
    buf_free(&raw);
    return rc;
}

static int cmd_verify_kir(int argc, char **argv)
{
    const char *file = NULL;
    int json = 0;
    int i;
    Buf raw;
    kz_kir_diag_t diag;
    int ok;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) json = 1;
        else if (argv[i][0] == '-') {
            fprintf(stderr, "kaze verify-kir: unknown option %s\n", argv[i]);
            return 2;
        } else if (file == NULL) {
            file = argv[i];
        } else {
            fprintf(stderr, "kaze verify-kir: unexpected argument %s\n", argv[i]);
            return 2;
        }
    }
    if (file == NULL) {
        fputs("usage: kaze verify-kir <file.kir> [--json]\n", stderr);
        return 2;
    }
    buf_init(&raw);
    if (read_file(file, &raw) != 0) {
        buf_free(&raw);
        fprintf(stderr, "kaze verify-kir: cannot read %s\n", file);
        return 1;
    }
    memset(&diag, 0, sizeof diag);
    ok = kz_kir_verify(raw.data, raw.len, &diag);
    buf_free(&raw);
    if (json) {
        if (ok) {
            printf("{\"ok\":true}\n");
        } else {
            printf("{\"ok\":false,\"code\":\"%s\",\"rule\":%u,\"line\":%u,\"func\":\"%s\",\"message\":",
                   diag.code, (unsigned)diag.rule, (unsigned)diag.line, diag.func);
            json_escape_fp(stdout, diag.message);
            printf("}\n");
        }
    } else if (ok) {
        printf("verify-kir: ok\n");
    } else {
        fprintf(stderr, "%s (rule %u, line %u%s%s): %s\n",
                diag.code, (unsigned)diag.rule, (unsigned)diag.line,
                diag.func[0] ? ", func " : "", diag.func, diag.message);
    }
    return ok ? 0 : 1;
}

static int cmd_verify_bc(int argc, char **argv)
{
    const char *file = NULL;
    int json = 0;
    int strict_caps = 0;
    char **caps = NULL;
    size_t ncaps = 0, capcap = 0;
    int i;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) json = 1;
        else if (strcmp(argv[i], "--strict-caps") == 0) strict_caps = 1;
        else if (strcmp(argv[i], "--cap") == 0 && i + 1 < argc) bc_caps_push(&caps, &ncaps, &capcap, argv[++i]);
        else if (strncmp(argv[i], "--cap=", 6) == 0) bc_caps_push(&caps, &ncaps, &capcap, argv[i] + 6);
        else if (argv[i][0] == '-' && argv[i][1] != 0) {
            fprintf(stderr, "kaze verify-bc: unknown option %s\n", argv[i]);
            bc_caps_free(caps, ncaps);
            return KAZE_EXIT_USAGE;
        } else if (file == NULL) {
            file = argv[i];
        } else {
            fprintf(stderr, "kaze verify-bc: unexpected argument %s\n", argv[i]);
            bc_caps_free(caps, ncaps);
            return KAZE_EXIT_USAGE;
        }
    }
    if (file == NULL) {
        fputs("usage: kaze verify-bc <file.kazebc> [--json] [--cap <family>]... [--strict-caps]\n", stderr);
        bc_caps_free(caps, ncaps);
        return KAZE_EXIT_USAGE;
    }
    {
        unsigned char *data = NULL;
        size_t dlen = 0;
        char err[256];
        kz_verify_diag_t diag;
        int enforce = strict_caps || ncaps > 0;
        int ok;
        if (!bc_read_module_file(file, &data, &dlen, err, sizeof err)) {
            if (json) {
                fputs("{\"ok\":false,\"code\":\"E_KAZE_IO\",\"message\":", stdout);
                json_escape_fp(stdout, err);
                fputs("}\n", stdout);
            } else {
                fprintf(stderr, "E_KAZE_IO: %s\n", err);
            }
            bc_caps_free(caps, ncaps);
            return KAZE_EXIT_DIAG;
        }
        {
            static const char *const no_caps[1] = { NULL };
            const char *const *gptr = (caps != NULL) ? (const char *const *)caps : no_caps;
            ok = kz_vm_verify(data, dlen, enforce ? gptr : NULL, enforce ? ncaps : 0, &diag);
        }
        if (json) {
            if (ok) {
                unsigned int ver = 0;
                BcModule mod;
                int have = 0;
                size_t j;
                if (dlen >= 10u) ver = (unsigned int)data[8] | ((unsigned int)data[9] << 8);
                if (bc_parse_module(data, dlen, &mod, err, sizeof err)) have = 1;
                printf("{\"ok\":true,\"version\":%u,\"bytes\":%lu,\"needs\":[", ver, (unsigned long)dlen);
                if (have) {
                    for (j = 0; j < mod.nneeds; j++) {
                        if (j > 0) fputc(',', stdout);
                        json_escape_fp(stdout, mod.needs[j]);
                    }
                    bc_module_free(&mod);
                }
                printf("]}\n");
            } else {
                kz_bc_print_diag_json(stdout, &diag);
            }
        } else if (ok) {
            BcModule mod;
            int have = bc_parse_module(data, dlen, &mod, err, sizeof err);
            printf("verify-bc: ok (%lu bytes)", (unsigned long)dlen);
            if (have && mod.nneeds > 0) {
                size_t j;
                fputs("; needs: ", stdout);
                for (j = 0; j < mod.nneeds; j++) {
                    if (j > 0) fputs(", ", stdout);
                    fputs(mod.needs[j], stdout);
                }
            }
            if (have) bc_module_free(&mod);
            fputc('\n', stdout);
        } else {
            kz_bc_print_diag_text(stderr, file, &diag);
        }
        free(data);
        bc_caps_free(caps, ncaps);
        return ok ? KAZE_EXIT_OK : KAZE_EXIT_DIAG;
    }
}

static int cmd_asm(int argc, char **argv)
{
    const char *in = NULL, *outpath = NULL;
    int json = 0;
    int i;
    Buf src;
    BcModule mod;
    Buf bc;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) json = 1;
        else if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--out") == 0) && i + 1 < argc) outpath = argv[++i];
        else if (strncmp(argv[i], "--out=", 6) == 0) outpath = argv[i] + 6;
        else if (argv[i][0] == '-' && argv[i][1] != 0) {
            fprintf(stderr, "kaze asm: unknown option %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        } else if (in == NULL) in = argv[i];
        else {
            fprintf(stderr, "kaze asm: unexpected argument %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        }
    }
    if (in == NULL) {
        fputs("usage: kaze asm <file.kazeasm> [-o <out.kazebc>] [--json]\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    buf_init(&src);
    if (read_file(in, &src) != 0) {
        if (json) { fputs("{\"ok\":false,\"code\":\"E_KAZE_IO\",\"message\":", stdout); json_escape_fp(stdout, "cannot read input"); fputs("}\n", stdout); }
        else fprintf(stderr, "E_KAZE_IO: cannot read %s\n", in);
        buf_free(&src);
        return KAZE_EXIT_DIAG;
    }
    bc_module_init(&mod);
    {
        char err[512];
        int errline = 0;
        if (!kz_asm_parse(src.data != NULL ? src.data : "", src.len, &mod, err, sizeof err, &errline)) {
            if (json) {
                fputs("{\"ok\":false,\"code\":\"E_KAZE_BADCODE\",\"line\":", stdout);
                printf("%d,\"message\":", errline);
                json_escape_fp(stdout, err);
                fputs("}\n", stdout);
            } else {
                fprintf(stderr, "E_KAZE_BADCODE: %s (assembler line %d)\n", err, errline);
            }
            bc_module_free(&mod);
            buf_free(&src);
            return KAZE_EXIT_DIAG;
        }
    }
    buf_free(&src);
    if (outpath == NULL) {
        size_t n = strlen(in);
        char *derived;
        if (in[0] != 0 && n > 8 && strcmp(in + n - 8, ".kazeasm") == 0) derived = xasprintf("%.*s.kazebc", (int)(n - 8), in);
        else derived = xasprintf("%s.kazebc", in);
        outpath = derived;
    }
    buf_init(&bc);
    bc_serialize_module(&mod, &bc);
    {
        kz_verify_diag_t diag;
        if (!kz_vm_verify((const uint8_t *)bc.data, bc.len, NULL, 0, &diag)) {
            if (json) kz_bc_print_diag_json(stdout, &diag);
            else kz_bc_print_diag_text(stderr, outpath, &diag);
            buf_free(&bc);
            bc_module_free(&mod);
            return KAZE_EXIT_DIAG;
        }
    }
    if (write_file_raw(outpath, bc.data != NULL ? bc.data : "", bc.len, 0644) != 0) {
        fprintf(stderr, "kaze asm: cannot write %s: %s\n", outpath, strerror(errno));
        buf_free(&bc);
        bc_module_free(&mod);
        return KAZE_EXIT_USAGE;
    }
    if (json) {
        printf("{\"ok\":true,\"bytes\":%lu,\"out\":", (unsigned long)bc.len);
        json_escape_fp(stdout, outpath);
        fputs("}\n", stdout);
    } else {
        printf("kaze asm: wrote %s (%lu bytes)\n", outpath, (unsigned long)bc.len);
    }
    buf_free(&bc);
    bc_module_free(&mod);
    return KAZE_EXIT_OK;
}

static int cmd_disasm(int argc, char **argv)
{
    const char *file = NULL;
    int i;
    unsigned char *data = NULL;
    size_t dlen = 0;
    char err[256];
    BcModule mod;
    for (i = 0; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] != 0) {
            fprintf(stderr, "kaze disasm: unknown option %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        }
        if (file == NULL) file = argv[i];
        else {
            fprintf(stderr, "kaze disasm: unexpected argument %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        }
    }
    if (file == NULL) {
        fputs("usage: kaze disasm <file.kazebc>\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    if (!bc_read_module_file(file, &data, &dlen, err, sizeof err)) {
        fprintf(stderr, "E_KAZE_IO: %s\n", err);
        return KAZE_EXIT_DIAG;
    }
    if (!bc_parse_module(data, dlen, &mod, err, sizeof err)) {
        fprintf(stderr, "E_KAZE_BADCODE: %s\n", err);
        free(data);
        return KAZE_EXIT_DIAG;
    }
    {
        int ok = kz_disasm_module(stdout, &mod);
        bc_module_free(&mod);
        free(data);
        return ok ? KAZE_EXIT_OK : KAZE_EXIT_DIAG;
    }
}

static int cmd_sign_bc(int argc, char **argv)
{
    const char *in = NULL, *key = NULL, *outpath = NULL;
    int i;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--key") == 0 && i + 1 < argc) key = argv[++i];
        else if (strncmp(argv[i], "--key=", 6) == 0) key = argv[i] + 6;
        else if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--out") == 0) && i + 1 < argc) outpath = argv[++i];
        else if (strncmp(argv[i], "--out=", 6) == 0) outpath = argv[i] + 6;
        else if (argv[i][0] == '-' && argv[i][1] != 0) {
            fprintf(stderr, "kaze sign-bc: unknown option %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        } else if (in == NULL) in = argv[i];
        else {
            fprintf(stderr, "kaze sign-bc: unexpected argument %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        }
    }
    if (in == NULL || key == NULL || outpath == NULL) {
        fputs("usage: kaze sign-bc <in.kazebc> --key <priv-seed-hex> -o <out.kazebc.sig>\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    {
        unsigned char *data = NULL;
        size_t dlen = 0;
        char err[512];
        unsigned char seed[32], pk[32], sig[64];
        Buf env;
        if (!bc_read_module_file(in, &data, &dlen, err, sizeof err)) {
            fprintf(stderr, "E_KAZE_IO: %s\n", err);
            return KAZE_EXIT_DIAG;
        }
        if (!bc_parse_key32(key, seed, err, sizeof err)) {
            fprintf(stderr, "E_KAZE_PARAM: %s\n", err);
            free(data);
            return KAZE_EXIT_USAGE;
        }
        kz_ed_ed25519_public_key(seed, pk);
        buf_init(&env);
        buf_append(&env, "KAZESIG1", 8);
        buf_append(&env, pk, 32);
        bc_w_u32(&env, (unsigned int)dlen);
        {
            int k;
            for (k = 0; k < 64; k++) buf_appendc(&env, 0);
        }
        buf_append(&env, data, dlen);
        {
            unsigned char *msg = (unsigned char *)xmalloc(44u + dlen + 1u);
            memcpy(msg, env.data, 44u);
            if (dlen > 0) memcpy(msg + 44u, data, dlen);
            kz_ed_ed25519_sign_seed(seed, msg, 44u + dlen, sig);
            free(msg);
        }
        memcpy(env.data + 44u, sig, 64u);
        if (write_file_raw(outpath, env.data, env.len, 0644) != 0) {
            fprintf(stderr, "kaze sign-bc: cannot write %s: %s\n", outpath, strerror(errno));
            buf_free(&env);
            free(data);
            return KAZE_EXIT_USAGE;
        }
        printf("kaze sign-bc: wrote %s (%lu bytes)\n", outpath, (unsigned long)env.len);
        buf_free(&env);
        free(data);
        return KAZE_EXIT_OK;
    }
}

static void kz_bc_print_result(const char *json)
{
    if (json == NULL) return;
    while (*json != 0 && isspace((unsigned char)*json)) json++;
    if (*json == '"') {
        const char *start = json;
        size_t len, i;
        json++;
        while (*json != 0) {
            if (*json == '\\' && json[1] != 0) { json += 2; continue; }
            if (*json == '"') { json++; break; }
            json++;
        }
        len = (size_t)(json - start);
        for (i = 1; i + 1 < len; i++) {
            char c = start[i];
            if (c == '\\' && i + 2 < len) {
                i++;
                if (start[i] == 'n') fputc('\n', stdout);
                else if (start[i] == 't') fputc('\t', stdout);
                else if (start[i] == 'r') fputc('\r', stdout);
                else fputc((unsigned char)start[i], stdout);
            } else {
                fputc((unsigned char)c, stdout);
            }
        }
        fputc('\n', stdout);
    } else if (*json == 't') {
        puts("true");
    } else if (*json == 'f') {
        puts("false");
    } else if (*json == 'n' || *json == '[' || *json == '{') {
        /* C99 main prints nothing for nothing/list/point/record */
    } else {
        char buf[64];
        bc_format_number(strtod(json, NULL), buf, sizeof buf);
        printf("%s\n", buf);
    }
}

static int cmd_run_bc(int argc, char **argv)
{
    const char *file = NULL;
    const char *entry = NULL;
    const char *require_sig = NULL;
    int json_err = 0;
    int i;
    char **caps = NULL;
    size_t ncaps = 0, capcap = 0;
    char **named_args = NULL;
    size_t nnamed = 0, namedcap = 0;
    char **posargs = NULL;
    size_t npos = 0, poscap = 0;
    uint64_t fuel = 1000000u;
    size_t arena_bytes = (size_t)16 * 1024u * 1024u;

    for (i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--json-err") == 0) json_err = 1;
        else if (strcmp(a, "--cap") == 0 && i + 1 < argc) bc_caps_push(&caps, &ncaps, &capcap, argv[++i]);
        else if (strncmp(a, "--cap=", 6) == 0) bc_caps_push(&caps, &ncaps, &capcap, a + 6);
        else if (strcmp(a, "--fuel") == 0 && i + 1 < argc) fuel = (uint64_t)strtoull(argv[++i], NULL, 10);
        else if (strncmp(a, "--fuel=", 7) == 0) fuel = (uint64_t)strtoull(a + 7, NULL, 10);
        else if (strcmp(a, "--arena-mb") == 0 && i + 1 < argc) arena_bytes = (size_t)strtoull(argv[++i], NULL, 10) * 1024u * 1024u;
        else if (strncmp(a, "--arena-mb=", 11) == 0) arena_bytes = (size_t)strtoull(a + 11, NULL, 10) * 1024u * 1024u;
        else if (strcmp(a, "--require-sig") == 0 && i + 1 < argc) require_sig = argv[++i];
        else if (strncmp(a, "--require-sig=", 14) == 0) require_sig = a + 14;
        else if (strcmp(a, "--entry") == 0 && i + 1 < argc) entry = argv[++i];
        else if (strncmp(a, "--entry=", 8) == 0) entry = a + 8;
        else if (strcmp(a, "--arg") == 0 && i + 1 < argc) {
            const char *kv = argv[++i];
            if (named_args == NULL || nnamed + 1 > namedcap) { namedcap = namedcap ? namedcap * 2 : 8; named_args = (char **)xrealloc(named_args, namedcap * sizeof(char *)); }
            named_args[nnamed++] = xstrdup(kv);
        } else if (strncmp(a, "--arg=", 6) == 0) {
            const char *kv = a + 6;
            if (named_args == NULL || nnamed + 1 > namedcap) { namedcap = namedcap ? namedcap * 2 : 8; named_args = (char **)xrealloc(named_args, namedcap * sizeof(char *)); }
            named_args[nnamed++] = xstrdup(kv);
        } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
            i++;
        } else if (a[0] == '-' && a[1] != 0) {
            fprintf(stderr, "kaze run-bc: unknown option %s\n", a);
            bc_caps_free(caps, ncaps);
            return KAZE_EXIT_USAGE;
        } else if (file == NULL) {
            file = a;
        } else {
            if (posargs == NULL || npos + 1 > poscap) { poscap = poscap ? poscap * 2 : 8; posargs = (char **)xrealloc(posargs, poscap * sizeof(char *)); }
            posargs[npos++] = xstrdup(a);
        }
    }
    if (file == NULL) {
        fputs("usage: kaze run-bc <file.kazebc> [--cap <family>]... [--fuel N] [--arena-mb M] [--require-sig <pub>] [--json-err] [--entry NAME] [--arg name=value]...\n", stderr);
        bc_caps_free(caps, ncaps);
        return KAZE_EXIT_USAGE;
    }
    {
        unsigned char *data = NULL;
        size_t dlen = 0;
        char err[512];
        const unsigned char *payload = NULL;
        size_t payload_len = 0;
        int ok;
        kz_verify_diag_t diag;
        kz_vm_t *vm;
        size_t idx = (size_t)-1;

        if (!bc_read_module_file(file, &data, &dlen, err, sizeof err)) {
            if (json_err) {
                fputs("{\"ok\":false,\"code\":\"E_KAZE_IO\",\"line\":0,\"message\":", stderr);
                json_escape_fp(stderr, err);
                fputs("}\n", stderr);
            } else fprintf(stderr, "E_KAZE_IO: %s\n", err);
            bc_caps_free(caps, ncaps);
            return KAZE_EXIT_DIAG;
        }
        if (dlen >= 8u && memcmp(data, "KAZESIG1", 8) == 0) {
            unsigned int plen = 0;
            if (dlen < 108u) {
                err[0] = 0;
                snprintf(err, sizeof err, "truncated KAZESIG1 envelope");
                ok = 0;
            } else {
                plen = (unsigned int)data[40] | ((unsigned int)data[41] << 8) |
                       ((unsigned int)data[42] << 16) | ((unsigned int)data[43] << 24);
                if ((size_t)plen != dlen - 108u) {
                    snprintf(err, sizeof err, "KAZESIG1 payload length does not match the file size");
                    ok = 0;
                } else if (require_sig == NULL) {
                    snprintf(err, sizeof err, "a signed module needs --require-sig <pub>");
                    ok = 0;
                } else {
                    unsigned char pub[32];
                    if (!bc_parse_key32(require_sig, pub, err, sizeof err)) {
                        ok = 0;
                    } else if (memcmp(data + 8, pub, 32) != 0) {
                        snprintf(err, sizeof err, "the KAZESIG1 key id does not match the pinned public key");
                        ok = 0;
                    } else {
                        unsigned char *msg = (unsigned char *)xmalloc(44u + (size_t)plen + 1u);
                        memcpy(msg, data, 44u);
                        if (plen > 0) memcpy(msg + 44u, data + 108u, plen);
                        if (!kz_ed_ed25519_verify(pub, msg, 44u + (size_t)plen, data + 44u)) {
                            snprintf(err, sizeof err, "the KAZESIG1 signature does not verify with the pinned public key");
                            ok = 0;
                        } else {
                            ok = 1;
                        }
                        free(msg);
                    }
                }
            }
            if (!ok) {
                char msg[512];
                snprintf(msg, sizeof msg, "E_KAZE_BADCODE: %s", err);
                if (json_err) {
                    fputs("{\"ok\":false,\"code\":\"E_KAZE_BADCODE\",\"line\":0,\"message\":", stderr);
                    json_escape_fp(stderr, err);
                    fputs("}\n", stderr);
                } else {
                    fprintf(stderr, "%s\n", msg);
                }
                free(data);
                bc_caps_free(caps, ncaps);
                return KAZE_EXIT_DIAG;
            }
            payload = data + 108u;
            payload_len = (size_t)plen;
        } else {
            if (require_sig != NULL) {
                const char *msg = "--require-sig needs a KAZESIG1 envelope";
                if (json_err) {
                    fputs("{\"ok\":false,\"code\":\"E_KAZE_BADCODE\",\"line\":0,\"message\":", stderr);
                    json_escape_fp(stderr, msg);
                    fputs("}\n", stderr);
                } else fprintf(stderr, "E_KAZE_BADCODE: %s\n", msg);
                free(data);
                bc_caps_free(caps, ncaps);
                return KAZE_EXIT_DIAG;
            }
            payload = data;
            payload_len = dlen;
        }
        {
            /* run-bc always enforces zero ambient grants: an empty grant list is
             * still a non-NULL list, so every declared need must be granted. */
            static const char *const no_caps[1] = { NULL };
            const char *const *gptr = (caps != NULL) ? (const char *const *)caps : no_caps;
            if (!kz_vm_verify(payload, payload_len, gptr, ncaps, &diag)) {
                if (json_err) kz_bc_print_diag_json(stderr, &diag);
                else kz_bc_print_diag_text(stderr, file, &diag);
                free(data);
                bc_caps_free(caps, ncaps);
                return KAZE_EXIT_DIAG;
            }
        }
        vm = kz_vm_create(payload, payload_len, arena_bytes, fuel);
        if (vm == NULL) {
            const char *le = kz_vm_last_error();
            if (json_err) {
                fputs("{\"ok\":false,\"code\":\"E_KAZE_BADCODE\",\"line\":0,\"message\":", stderr);
                json_escape_fp(stderr, le != NULL ? le : "");
                fputs("}\n", stderr);
            } else {
                fprintf(stderr, "%s\n", le != NULL && le[0] != 0 ? le : "E_KAZE_BADCODE: cannot create the VM");
            }
            free(data);
            bc_caps_free(caps, ncaps);
            return KAZE_EXIT_DIAG;
        }
        {
            kz_host_cbs_t cbs;
            memset(&cbs, 0, sizeof cbs);
            cbs.cap_dispatch = bc_vm_cap;
            (void)kz_vm_set_host(vm, &cbs);
        }
        if (entry != NULL) {
            size_t j;
            for (j = 0; j < kz_vm_item_count(vm); j++) {
                if (strcmp(kz_vm_item_name(vm, j), entry) == 0) { idx = j; break; }
            }
            if (idx == (size_t)-1) {
                fprintf(stderr, "E_KAZE_ENTRY: no such routine '%s'\n", entry);
                kz_vm_destroy(vm);
                free(data);
                bc_caps_free(caps, ncaps);
                return KAZE_EXIT_DIAG;
            }
        } else {
            size_t j;
            for (j = 0; j < kz_vm_item_count(vm); j++) {
                if (strcmp(kz_vm_item_name(vm, j), "main") == 0) { idx = j; break; }
            }
            if (idx == (size_t)-1 && kz_vm_item_count(vm) == 1) idx = 0;
        }
        if (idx == (size_t)-1) {
            printf("Kaze module loaded (no main entry)\n");
            kz_vm_destroy(vm);
            free(data);
            bc_caps_free(caps, ncaps);
            return KAZE_EXIT_OK;
        }
        {
            char argsbuf[65536];
            size_t at = 0;
            size_t np = kz_vm_item_param_count(vm, idx);
            size_t pi;
            int pos_used = 0;
            argsbuf[at++] = '[';
            for (pi = 0; pi < np; pi++) {
                const char *pname = kz_vm_item_param_name(vm, idx, pi);
                const char *val = NULL;
                size_t ni;
                for (ni = 0; ni < nnamed; ni++) {
                    const char *eq = strchr(named_args[ni], '=');
                    if (eq != NULL && (size_t)(eq - named_args[ni]) == strlen(pname) &&
                        strncmp(named_args[ni], pname, strlen(pname)) == 0) {
                        val = eq + 1;
                        break;
                    }
                }
                if (val == NULL) {
                    char up[128], envn[160];
                    size_t k;
                    for (k = 0; pname[k] != 0 && k + 1 < sizeof up; k++) up[k] = (char)toupper((unsigned char)pname[k]);
                    up[k] = 0;
                    snprintf(envn, sizeof envn, "AGENT_%s", up);
                    val = getenv(envn);
                    if (val == NULL) {
                        snprintf(envn, sizeof envn, "SOFUU_%s", up);
                        val = getenv(envn);
                    }
                }
                if (val == NULL && (size_t)pos_used < npos) val = posargs[pos_used];
                if (val == NULL) {
                    fprintf(stderr, "E_KAZE_PARAM: parameter '%s' of '%s' has no value; provide --arg %s=<value>, the environment variable AGENT_%s, or \"%s\" in the config file\n",
                            pname, kz_vm_item_name(vm, idx), pname, pname, pname);
                    kz_vm_destroy(vm);
                    free(data);
                    bc_caps_free(caps, ncaps);
                    return 2;
                }
                pos_used++;
                if (pi > 0) argsbuf[at++] = ',';
                {
                    int is_num = 0;
                    if (strcmp(val, "true") == 0 || strcmp(val, "false") == 0 || strcmp(val, "null") == 0) is_num = 1;
                    if (!is_num) {
                        const char *vp = val;
                        if (*vp == '-') vp++;
                        if (*vp >= '0' && *vp <= '9') {
                            char *endv = NULL;
                            (void)strtod(val, &endv);
                            if (endv != NULL && *endv == 0) is_num = 1;
                        }
                    }
                    if (is_num) {
                        size_t vn = strlen(val);
                        if (at + vn + 4 < sizeof argsbuf) { memcpy(argsbuf + at, val, vn); at += vn; }
                    } else {
                        argsbuf[at++] = '"';
                        {
                            const unsigned char *vp = (const unsigned char *)val;
                            for (; *vp != 0; vp++) {
                                if (at + 8 >= sizeof argsbuf) break;
                                if (*vp == '"') { argsbuf[at++] = '\\'; argsbuf[at++] = '"'; }
                                else if (*vp == '\\') { argsbuf[at++] = '\\'; argsbuf[at++] = '\\'; }
                                else if (*vp == '\n') { argsbuf[at++] = '\\'; argsbuf[at++] = 'n'; }
                                else if (*vp == '\t') { argsbuf[at++] = '\\'; argsbuf[at++] = 't'; }
                                else if (*vp == '\r') { argsbuf[at++] = '\\'; argsbuf[at++] = 'r'; }
                                else argsbuf[at++] = (char)*vp;
                            }
                        }
                        argsbuf[at++] = '"';
                    }
                }
            }
            argsbuf[at++] = ']';
            argsbuf[at] = 0;
            if (!kz_vm_start(vm, idx, argsbuf)) {
                const char *code = kz_vm_error_code(vm);
                const char *msg = kz_vm_error_message(vm);
                if (json_err) {
                    fputs("{\"ok\":false,\"code\":", stderr);
                    json_escape_fp(stderr, code != NULL ? code : "E_KAZE_PARAM");
                    fprintf(stderr, ",\"line\":%d,\"message\":", kz_vm_error_line(vm));
                    json_escape_fp(stderr, msg != NULL ? msg : "");
                    fputs("}\n", stderr);
                } else {
                    fprintf(stderr, "%s: %s\n", code != NULL ? code : "E_KAZE_PARAM", msg != NULL ? msg : "");
                }
                kz_vm_destroy(vm);
                free(data);
                bc_caps_free(caps, ncaps);
                return 2;
            }
        }
        {
            kz_slice_status_t st = KZ_SLICE_YIELD;
            int guard_i;
            const char *fam = NULL, *verb = NULL, *cargs = NULL;
            for (guard_i = 0; guard_i < 1000000; guard_i++) {
                st = kz_vm_step_slice(vm, 100000, &fam, &verb, &cargs);
                if (st == KZ_SLICE_CAP_REQ) {
                    char out_json[64];
                    size_t out_len = 0;
                    char out_err[512];
                    kz_cap_status_t cs = bc_vm_cap(NULL, fam, verb, cargs, out_json, sizeof out_json,
                                                   &out_len, out_err, sizeof out_err);
                    if (cs == KZ_CAP_OK) (void)kz_vm_supply_cap_result(vm, out_json, NULL);
                    else (void)kz_vm_supply_cap_result(vm, NULL, out_err);
                    continue;
                }
                if (st != KZ_SLICE_YIELD) break;
            }
            if (st == KZ_SLICE_DONE) {
                const char *vj = kz_vm_value_json(vm);
                kz_bc_print_result(vj);
                kz_vm_destroy(vm);
                free(data);
                bc_caps_free(caps, ncaps);
                return KAZE_EXIT_OK;
            }
            {
                const char *code = kz_vm_error_code(vm);
                const char *msg = kz_vm_error_message(vm);
                int ln = kz_vm_error_line(vm);
                char norm[64];
                snprintf(norm, sizeof norm, "%s", code != NULL ? code : "E_KAZE_TRAP");
                if (code != NULL && strcmp(code, "E_KAZE_TRAP") == 0 && msg != NULL && strncmp(msg, "E_KAZE_", 7) == 0) {
                    const char *colon = strchr(msg, ':');
                    if (colon != NULL && (size_t)(colon - msg) < sizeof norm) {
                        memcpy(norm, msg, (size_t)(colon - msg));
                        norm[colon - msg] = 0;
                    }
                }
                if (json_err) {
                    fputs("{\"ok\":false,\"code\":", stderr);
                    json_escape_fp(stderr, norm);
                    fprintf(stderr, ",\"line\":%d,\"message\":", ln);
                    json_escape_fp(stderr, msg != NULL ? msg : "");
                    fputs("}\n", stderr);
                } else if (code != NULL && strcmp(code, "E_KAZE_TRAP") == 0 && msg != NULL && strncmp(msg, "E_KAZE_", 7) == 0) {
                    fprintf(stderr, "%s\n", msg);
                } else {
                    fprintf(stderr, "%s: %s\n", norm, msg != NULL ? msg : "");
                }
                kz_vm_destroy(vm);
                free(data);
                bc_caps_free(caps, ncaps);
                return 70;
            }
        }
    }
}

static int wasm_magic_ok(const char *path)
{
    unsigned char head[4];
    FILE *fp = fopen(path, "rb");
    size_t n;
    if (fp == NULL) return 0;
    n = fread(head, 1, sizeof head, fp);
    fclose(fp);
    return n == 4 && head[0] == 0x00 && head[1] == 'a' && head[2] == 's' && head[3] == 'm';
}

static size_t wasm_parse_mb(const char *s)
{
    unsigned long long mb = strtoull(s, NULL, 10);
    if (mb > (unsigned long long)(SIZE_MAX / (1024u * 1024u)))
        mb = (unsigned long long)(SIZE_MAX / (1024u * 1024u));
    return (size_t)mb * 1024u * 1024u;
}

static int cmd_run_wasm(int argc, char **argv)
{
    const char *file = NULL;
    uint64_t fuel = 1000000u;
    size_t max_mem = (size_t)256 * 1024u * 1024u;
    int i;
    for (i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--fuel") == 0 && i + 1 < argc) fuel = (uint64_t)strtoull(argv[++i], NULL, 10);
        else if (strncmp(a, "--fuel=", 7) == 0) fuel = (uint64_t)strtoull(a + 7, NULL, 10);
        else if (strcmp(a, "--max-mem-mb") == 0 && i + 1 < argc) max_mem = wasm_parse_mb(argv[++i]);
        else if (strncmp(a, "--max-mem-mb=", 14) == 0) max_mem = wasm_parse_mb(a + 14);
        else if (strcmp(a, "--cap") == 0 && i + 1 < argc) i++;
        else if (strncmp(a, "--cap=", 6) == 0) { /* no ambient WASI caps are granted */ }
        else if (a[0] == '-' && a[1] != 0) {
            fprintf(stderr, "kaze run-wasm: unknown option %s\n", a);
            return KAZE_EXIT_USAGE;
        } else if (file == NULL) file = a;
        else {
            fprintf(stderr, "kaze run-wasm: unexpected argument %s\n", a);
            return KAZE_EXIT_USAGE;
        }
    }
    if (file == NULL) {
        fputs("usage: kaze run-wasm <file.wasm> [--fuel N] [--max-mem-mb M] [--cap <family>]\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    if (!is_regular(file)) {
        fprintf(stderr, "kaze run-wasm: no such file: %s\n", file);
        return KAZE_EXIT_USAGE;
    }
    if (!wasm_magic_ok(file)) {
        fprintf(stderr, "E_KAZE_BADCODE: %s is not a WebAssembly module (missing \\0asm header)\n", file);
        return 1;
    }
    {
        const char *engine = getenv("KAZE_WASMTIME");
        char fuelopt[128];
        pid_t pid;
        int status = 0;
        if (engine == NULL || engine[0] == 0) engine = "wasmtime";
        snprintf(fuelopt, sizeof fuelopt, "fuel=%llu,max-memory-size=%llu",
                 (unsigned long long)fuel, (unsigned long long)max_mem);
        fflush(NULL);
        pid = fork();
        if (pid < 0) {
            fprintf(stderr, "kaze run-wasm: fork failed: %s\n", strerror(errno));
            return KAZE_EXIT_USAGE;
        }
        if (pid == 0) {
            char *av[12];
            int n = 0;
            av[n++] = (char *)engine;
            av[n++] = (char *)"run";
            av[n++] = (char *)"-W";
            av[n++] = fuelopt;
            av[n++] = (char *)"-S";
            av[n++] = (char *)"cli=n";
            av[n++] = (char *)"-S";
            av[n++] = (char *)"inherit-env=n";
            av[n++] = (char *)file;
            av[n] = NULL;
            execvp(engine, av);
            if (errno == ENOENT)
                fprintf(stderr, "E_KAZE_HOST: the wasm engine '%s' is not installed\n", engine);
            else
                fprintf(stderr, "E_KAZE_HOST: cannot run '%s': %s\n", engine, strerror(errno));
            _exit(127);
        }
        if (waitpid(pid, &status, 0) < 0) {
            fprintf(stderr, "kaze run-wasm: wait failed: %s\n", strerror(errno));
            return KAZE_EXIT_USAGE;
        }
        if (WIFEXITED(status)) return WEXITSTATUS(status);
        return KAZE_EXIT_TRAP;
    }
}

/* ------------------------------------------------------------------ */
/* Plan 37 developer-experience commands                               */
/* ------------------------------------------------------------------ */

static char *ext_sdk_root(void);
static int ext_pkg_exists(const char *pkg);
static int cmd_check(int argc, char **argv);

static void caps_merge_env(const char *extra) {
    const char *cur;
    char buf[512];
    if (extra == NULL || extra[0] == 0) return;
    cur = getenv("KAZE_CAPS");
    if (cur == NULL || cur[0] == 0) {
        setenv("KAZE_CAPS", extra, 1);
        return;
    }
    snprintf(buf, sizeof buf, "%s,%s", cur, extra);
    setenv("KAZE_CAPS", buf, 1);
}

static int cmd_explain(int argc, char **argv) {
    const char *code;
    FILE *fp;
    char line[1024];
    int found = 0;
    if (argc < 1) {
        fputs("usage: kaze explain <CODE>\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    code = argv[0];
    fp = fopen("ERROR_CODES-KAZE.md", "r");
    if (fp == NULL) {
        char *sdk = ext_sdk_root();
        if (sdk != NULL) {
            char *path = path_join(sdk, "ERROR_CODES-KAZE.md");
            fp = fopen(path, "r");
            free(path);
            free(sdk);
        }
    }
    if (fp != NULL) {
        while (fgets(line, sizeof line, fp)) {
            if (strstr(line, code) != NULL) {
                fputs(line, stdout);
                found = 1;
            }
        }
        fclose(fp);
    }
    if (!found) {
        printf("%s\n", code);
        if (strcmp(code, "E_CAP_UNDECLARED") == 0)
            puts("fix: add the missing family to the needs: line");
        else if (strcmp(code, "E_CAP_MISSING") == 0)
            puts("fix: grant the family with KAZE_CAPS or kaze run --cap");
        else if (strncmp(code, "E_EXT_", 6) == 0)
            puts("fix: the extension failed closed; check the capability grant and system library");
        else
            puts("fix: read the diagnostic text and the matching catalogue entry");
        return found ? KAZE_EXIT_OK : KAZE_EXIT_OK;
    }
    printf("fix: read the catalogue row above and correct the named source line\n");
    return KAZE_EXIT_OK;
}

static int cmd_doc(int argc, char **argv) {
    char path[PATH_MAX];
    Buf src;
    size_t i = 0;
    const char *mod = argc >= 1 ? argv[0] : "json";
    if (strchr(mod, '/') || strchr(mod, '.')) snprintf(path, sizeof path, "%s", mod);
    else snprintf(path, sizeof path, "lib/%s.kaze", mod);
    if (!is_regular(path)) {
        char *sdk = ext_sdk_root();
        if (sdk != NULL) {
            char *alt = path_join(sdk, path);
            snprintf(path, sizeof path, "%s", alt);
            free(alt);
            free(sdk);
        }
    }
    buf_init(&src);
    if (read_file(path, &src) != 0) {
        fprintf(stderr, "kaze doc: cannot read %s\n", path);
        buf_free(&src);
        return KAZE_EXIT_USAGE;
    }
    buf_appendc(&src, 0);
    printf("# %s\n", path);
    while (i < src.len) {
        char line[1024];
        size_t n = 0;
        while (i < src.len && src.data[i] != '\n' && n + 1 < sizeof line) line[n++] = src.data[i++];
        while (i < src.len && src.data[i] != '\n') i++;
        if (i < src.len) i++;
        line[n] = 0;
        if (line[0] == '#' || strncmp(line, "action ", 7) == 0 || strncmp(line, "needs", 5) == 0)
            printf("%s\n", line);
    }
    buf_free(&src);
    return KAZE_EXIT_OK;
}

static int cmd_tree(int argc, char **argv) {
    Buf src;
    size_t i = 0;
    if (argc < 1 || !is_regular(argv[0])) {
        fputs("usage: kaze tree <file.kaze>\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    buf_init(&src);
    if (read_file(argv[0], &src) != 0) {
        buf_free(&src);
        return KAZE_EXIT_USAGE;
    }
    buf_appendc(&src, 0);
    printf("%s\n", argv[0]);
    while (i < src.len) {
        char line[1024];
        size_t n = 0;
        char *p;
        while (i < src.len && src.data[i] != '\n' && n + 1 < sizeof line) line[n++] = src.data[i++];
        while (i < src.len && src.data[i] != '\n') i++;
        if (i < src.len) i++;
        line[n] = 0;
        p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "use ", 4) == 0) printf("  use %s\n", p + 4);
        if (strncmp(p, "needs", 5) == 0) printf("  %s\n", p);
    }
    buf_free(&src);
    return KAZE_EXIT_OK;
}

static int cmd_add(int argc, char **argv) {
    const char *name;
    char manifest[PATH_MAX];
    char *sdk, *pkg, *toml;
    FILE *fp;
    Buf src;
    if (argc < 1) {
        fputs("usage: kaze add <ext-name>\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    name = argv[0];
    if (!is_regular("kaze.toml")) {
        fputs("kaze add: no kaze.toml in the current directory\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    snprintf(manifest, sizeof manifest, "kaze.toml");
    buf_init(&src);
    if (read_file(manifest, &src) != 0) {
        buf_free(&src);
        return KAZE_EXIT_USAGE;
    }
    buf_appendc(&src, 0);
    if (strstr(src.data, name) && strstr(src.data, "[extensions.")) {
        char needle[96];
        snprintf(needle, sizeof needle, "[extensions.%s]", name);
        if (strstr(src.data, needle)) {
            printf("kaze add: [extensions.%s] already present\n", name);
            buf_free(&src);
            return KAZE_EXIT_OK;
        }
    }
    sdk = ext_sdk_root();
    pkg = sdk ? path_join(sdk, "ext") : NULL;
    toml = pkg ? path_join(pkg, name) : NULL;
    fp = fopen(manifest, "a");
    if (fp == NULL) {
        buf_free(&src);
        free(sdk); free(pkg); free(toml);
        return KAZE_EXIT_USAGE;
    }
    fprintf(fp, "\n[extensions.%s]\n", name);
    if (toml && is_dir(toml)) fprintf(fp, "path = \"%s\"\n", toml);
    else fprintf(fp, "path = \"ext/%s\"\n", name);
    fprintf(fp, "targets = [\"native\"]\n");
    fclose(fp);
    printf("kaze add: wrote [extensions.%s]\n", name);
    buf_free(&src);
    free(sdk); free(pkg); free(toml);
    return KAZE_EXIT_OK;
}

static int cli_have_cmd(const char *name) {
    char cmd[256];
    snprintf(cmd, sizeof cmd, "command -v %s >/dev/null 2>&1", name);
    return system(cmd) == 0;
}

static void cli_list_kaze(const char *dir, const char *suffix) {
    DIR *d = opendir(dir);
    struct dirent *ent;
    if (d == NULL) return;
    while ((ent = readdir(d)) != NULL) {
        size_t n = strlen(ent->d_name);
        size_t s = strlen(suffix);
        if (n > s && strcmp(ent->d_name + (n - s), suffix) == 0)
            printf("%s\n", ent->d_name);
    }
    closedir(d);
}

static int cmd_doctor(int argc, char **argv) {
    char *sdk = ext_sdk_root();
    (void)argc; (void)argv;
    printf("kaze: %s\n", g_self_path ? g_self_path : "(unknown)");
    printf("sdk: %s\n", sdk ? sdk : "(unknown)");
    printf("cc: %s\n", cli_have_cmd("cc") ? "yes" : "no");
    {
        int have_qbe = cli_have_cmd("qbe");
        if (!have_qbe && g_exe_dir != NULL) {
            char *native = path_join(g_exe_dir, "kaze-native");
            if (native != NULL && is_regular(native)) have_qbe = 1;
            free(native);
        }
        printf("qbe: %s\n", have_qbe ? (cli_have_cmd("qbe") ? "yes" : "embedded") : "no");
    }
    printf("pkg-config: %s\n", cli_have_cmd("pkg-config") ? "yes" : "no");
    printf("liblz4: %s\n", ext_pkg_exists("liblz4") ? "yes" : "no");
    printf("libbrotli: %s\n", ext_pkg_exists("libbrotlidec") ? "yes" : "no");
    printf("liblzma: %s\n", ext_pkg_exists("liblzma") ? "yes" : "no");
    printf("libtiff: %s\n", ext_pkg_exists("libtiff-4") ? "yes" : "no");
    printf("sqlite3: %s\n", ext_pkg_exists("sqlite3") ? "yes" : "no");
    printf("openssl: %s\n", ext_pkg_exists("openssl") ? "yes" : "no");
    free(sdk);
    return KAZE_EXIT_OK;
}

static int cmd_std(int argc, char **argv) {
    char *std = find_std_dir();
    (void)argc; (void)argv;
    if (std == NULL) {
        fputs("kaze std: stdlib directory not found\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    cli_list_kaze(std, ".kaze");
    free(std);
    return KAZE_EXIT_OK;
}

static int cmd_ext(int argc, char **argv) {
    char *sdk = ext_sdk_root();
    char *dir;
    DIR *d;
    struct dirent *ent;
    (void)argc; (void)argv;
    if (sdk == NULL) {
        fputs("kaze ext: SDK root not found\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    dir = path_join(sdk, "ext");
    d = opendir(dir);
    if (d != NULL) {
        while ((ent = readdir(d)) != NULL) {
            char toml[PATH_MAX];
            if (ent->d_name[0] == '.') continue;
            snprintf(toml, sizeof toml, "%s/%s/kaze.toml", dir, ent->d_name);
            if (is_regular(toml)) printf("%s\n", ent->d_name);
        }
        closedir(d);
    }
    free(dir);
    free(sdk);
    return KAZE_EXIT_OK;
}

static int cmd_search(int argc, char **argv) {
    const char *term;
    char *sdk, *std, *extdir;
    DIR *d;
    struct dirent *ent;
    if (argc < 1) {
        fputs("usage: kaze search <term>\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    term = argv[0];
    std = find_std_dir();
    sdk = ext_sdk_root();
    if (std != NULL) {
        d = opendir(std);
        if (d != NULL) {
            while ((ent = readdir(d)) != NULL) {
                char path[PATH_MAX];
                Buf src;
                if (!strstr(ent->d_name, ".kaze")) continue;
                if (strstr(ent->d_name, term)) printf("lib/%s\n", ent->d_name);
                snprintf(path, sizeof path, "%s/%s", std, ent->d_name);
                buf_init(&src);
                if (read_file(path, &src) == 0 && src.data && strstr(src.data, term))
                    printf("lib/%s\n", ent->d_name);
                buf_free(&src);
            }
            closedir(d);
        }
        free(std);
    }
    if (sdk != NULL) {
        extdir = path_join(sdk, "ext");
        d = opendir(extdir);
        if (d != NULL) {
            while ((ent = readdir(d)) != NULL) {
                if (ent->d_name[0] == '.') continue;
                if (strstr(ent->d_name, term)) printf("ext/%s\n", ent->d_name);
            }
            closedir(d);
        }
        free(extdir);
        free(sdk);
    }
    return KAZE_EXIT_OK;
}

static void expand_walk(const char *path, int depth) {
    Buf src;
    size_t i = 0;
    char *dir;
    if (depth > 8) return;
    buf_init(&src);
    if (read_file(path, &src) != 0) { buf_free(&src); return; }
    buf_appendc(&src, 0);
    printf("# ---- %s ----\n", path);
    fwrite(src.data, 1, src.len, stdout);
    if (src.len == 0 || src.data[src.len - 1] != '\n') fputc('\n', stdout);
    dir = path_dirname(path);
    while (i < src.len) {
        char line[1024];
        size_t n = 0;
        char *p;
        while (i < src.len && src.data[i] != '\n' && n + 1 < sizeof line) line[n++] = src.data[i++];
        while (i < src.len && src.data[i] != '\n') i++;
        if (i < src.len) i++;
        line[n] = 0;
        p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "use ", 4) == 0) {
            char spec[PATH_MAX];
            char *q = p + 4;
            size_t k = 0;
            while (*q == ' ' || *q == '\t') q++;
            if (*q == '"') q++;
            while (*q && *q != '"' && k + 1 < sizeof spec) spec[k++] = *q++;
            spec[k] = 0;
            if (spec[0]) {
                char *joined = path_join(dir, spec);
                expand_walk(joined, depth + 1);
                free(joined);
            }
        }
    }
    free(dir);
    buf_free(&src);
}

static int cmd_expand(int argc, char **argv) {
    if (argc < 1 || !is_regular(argv[0])) {
        fputs("usage: kaze expand <file.kaze>\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    expand_walk(argv[0], 0);
    return KAZE_EXIT_OK;
}

static int cmd_caps(int argc, char **argv) {
    (void)argc; (void)argv;
    puts("memory");
    puts("log");
    puts("storage");
    puts("media");
    puts("net");
    puts("proc");
    puts("fs");
    puts("regs");
    return KAZE_EXIT_OK;
}

static int cmd_clean(int argc, char **argv) {
    DIR *d;
    struct dirent *ent;
    (void)argc; (void)argv;
    if (is_dir(".kaze-cache")) {
        if (system("rm -rf .kaze-cache") != 0) return KAZE_EXIT_USAGE;
        puts("removed .kaze-cache");
    }
    d = opendir(".");
    if (d != NULL) {
        while ((ent = readdir(d)) != NULL) {
            size_t n = strlen(ent->d_name);
            if (n > 7 && strcmp(ent->d_name + (n - 7), ".kaze.c") == 0) {
                unlink(ent->d_name);
                printf("removed %s\n", ent->d_name);
            }
        }
        closedir(d);
    }
    return KAZE_EXIT_OK;
}

static int cmd_lint(int argc, char **argv) {
    char *av[4];
    if (argc < 1) {
        fputs("usage: kaze lint <file.kaze>\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    av[0] = (char *)"--strict";
    av[1] = argv[0];
    av[2] = NULL;
    return cmd_check(2, av);
}

static int cmd_graph(int argc, char **argv) {
    Buf src;
    size_t i = 0;
    if (argc < 1 || !is_regular(argv[0])) {
        fputs("usage: kaze graph <file.kaze>\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    buf_init(&src);
    if (read_file(argv[0], &src) != 0) {
        buf_free(&src);
        return KAZE_EXIT_USAGE;
    }
    buf_appendc(&src, 0);
    while (i < src.len) {
        char line[1024];
        size_t n = 0;
        char *p;
        while (i < src.len && src.data[i] != '\n' && n + 1 < sizeof line) line[n++] = src.data[i++];
        while (i < src.len && src.data[i] != '\n') i++;
        if (i < src.len) i++;
        line[n] = 0;
        p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "use ", 4) == 0) printf("%s -> %s\n", argv[0], p + 4);
    }
    buf_free(&src);
    return KAZE_EXIT_OK;
}

static int cmd_env(int argc, char **argv) {
    extern char **environ;
    char **ep;
    (void)argc; (void)argv;
    for (ep = environ; ep && *ep; ep++) {
        if (strncmp(*ep, "KAZE_", 5) == 0) {
            const char *eq = strchr(*ep, '=');
            char name[128];
            size_t n = eq ? (size_t)(eq - *ep) : strlen(*ep);
            if (n >= sizeof name) n = sizeof name - 1;
            memcpy(name, *ep, n);
            name[n] = 0;
            if (strstr(name, "KEY") || strstr(name, "SECRET") || strstr(name, "TOKEN") || strstr(name, "PASS"))
                printf("%s=<redacted>\n", name);
            else
                printf("%s\n", *ep);
        }
    }
    return KAZE_EXIT_OK;
}

static int cmd_which(int argc, char **argv) {
    char *sdk = ext_sdk_root();
    (void)argc; (void)argv;
    printf("%s\n", g_self_path ? g_self_path : "kaze");
    printf("sdk %s\n", sdk ? sdk : "(unknown)");
    free(sdk);
    return KAZE_EXIT_OK;
}

static int cmd_completions(int argc, char **argv) {
    const char *shell = argc >= 1 ? argv[0] : "zsh";
    const char *cmds = "check run build test init doctor std ext search expand caps clean lint graph env which completions explain doc tree add repl version help";
    if (strcmp(shell, "bash") == 0) {
        printf("complete -W \"%s\" kaze\n", cmds);
        return KAZE_EXIT_OK;
    }
    if (strcmp(shell, "zsh") == 0) {
        printf("#compdef kaze\n_arguments '1:command:(%s)'\n", cmds);
        return KAZE_EXIT_OK;
    }
    fputs("usage: kaze completions bash|zsh\n", stderr);
    return KAZE_EXIT_USAGE;
}

static int cmd_fmt_toml(const char *path) {
    Buf src;
    buf_init(&src);
    if (read_file(path, &src) != 0) {
        buf_free(&src);
        return KAZE_EXIT_USAGE;
    }
    /* Canonical form keeps the file as written but guarantees a trailing newline
     * and strips trailing spaces. Full key reordering stays conservative so a
     * hand-edited manifest is never silently rewritten into a different package. */
    while (src.len > 0 && (src.data[src.len - 1] == ' ' || src.data[src.len - 1] == '\t'))
        src.len--;
    if (src.len == 0 || src.data[src.len - 1] != '\n') buf_appendc(&src, '\n');
    if (write_file_raw(path, src.data, src.len, 0644) != 0) {
        buf_free(&src);
        return KAZE_EXIT_USAGE;
    }
    printf("kaze fmt: wrote %s\n", path);
    buf_free(&src);
    return KAZE_EXIT_OK;
}

/* ------------------------------------------------------------------ */
/* commands                                                            */
/* ------------------------------------------------------------------ */

static void usage(FILE *fp) {
    fputs(
        "USAGE: kaze <command> [options] [args...]\n"
        "\n"
        "PROJECT & EXECUTION:\n"
        "  init [name]              Scaffold a new project (kaze.toml + src/main.kaze + tests/)\n"
        "  run <file.kaze> [-- ...] Compile and run immediately\n"
        "    --timeout <sec>          Kill the child after the deadline (exit 124)\n"
        "  build <file.kaze>        Build an executable artifact\n"
        "    -o <path>                Output binary path (default: stripped file stem)\n"
        "    --release                Optimise (-O3)\n"
        "    --backend=<c99|native|kir> Select the emitter (kir uses unified KIR1 -> C99)\n"
        "    --target=<triple>        Cross-target (native, wasm32 for Emscripten)\n"
        "    --asan                   Build with AddressSanitizer + UBSan\n"
        "    --debug, -g              Debug symbols, -O0\n"
        "  test [filter]            Discover and execute tests/**/*_test.kaze suites\n"
        "    --json                   Emit one JSON object per suite plus a summary\n"
        "\n"
        "STATIC ANALYSIS & FORMATTING:\n"
        "  check <file.kaze>        Verify syntax, types, units, contracts, capabilities (exit 0/1)\n"
        "    --json                   Emit machine-readable JSON diagnostics\n"
        "    --holes                  Emit typed-hole synthesis contexts as JSON and exit 1\n"
        "  verify <file.kaze>       Run the Phase 16 formal proof & obligation verifier\n"
        "  fmt [options] <paths...> Format .kaze files deterministically\n"
        "    -w, --write              Modify files in place\n"
        "    --check                  Exit 1 when a file is not formatted\n"
        "    --preserve-lines         Rewrite legacy spelling without re-flowing lines\n"
        "\n"
        "TOOLCHAIN & INTEROP:\n"
        "  emit-c <file.kaze>       Print generated ANSI C99 source\n"
        "  emit-ir <file.kaze>      Print the shared unboxed scalar IR\n"
        "  emit-kir <file.kaze>     Print unified Typed SSA + Effects KIR1 (Plan 35)\n"
        "  emit-kir-c <file.kaze>   Encode KIR1 -> ANSI C99 against dist/kaze_kir_rt.c\n"
        "  emit-kir-qbe <file.kaze> Encode KIR1 -> QBE SSA against dist/kaze_kir_rt.c\n"
        "  emit-kir-bc <file.kaze>  Encode KIR1 -> binary KAZEBC2 format 6 (-o <out>)\n"
        "  run-kir-bc <file>        Verify and run a KAZEBC2 format-6 module\n"
        "  verify-kir <file.kir>    Verify KIR1 invariants statically (--json)\n"
        "  emit-qbe <file.kaze>     Print QBE SSA for --backend=native\n"
        "  compile <file.kaze>      Emit a compact Kaze bytecode module (hex)\n"
        "  verify-bc <file.kazebc>  Verify bytecode statically before execution (no opcode runs)\n"
        "    --json                   Emit one JSON diagnostic object\n"
        "    --cap <family>          Grant a capability family (repeatable)\n"
        "    --strict-caps           Fail unless every needed capability is granted\n"
        "  asm <file.kazeasm>       Assemble mnemonic bytecode to a verified .kazebc (-o <out>)\n"
        "  disasm <file.kazebc>     Print canonical .kazeasm for a bytecode module\n"
        "  run-bc <file.kazebc>     Verify and run bytecode in the portable VM\n"
        "    --cap <family>          Grant a capability family (repeatable)\n"
        "    --fuel N                 VM fuel limit (default 1000000)\n"
        "    --arena-mb M            VM arena in MiB (default 16)\n"
        "    --require-sig <pub>     Require and verify a KAZESIG1 signed envelope\n"
        "    --json-err              Emit errors as one JSON object\n"
        "  sign-bc <in.kazebc>      Wrap a module in an Ed25519 KAZESIG1 envelope\n"
        "    --key <seed-hex> -o <out.kazebc.sig>\n"
        "  run-wasm <file.wasm>     Run a sandboxed pure-compute wasm32 module (needs wasmtime)\n"
        "  to-machine <file.kaze>   Convert human syntax -> canonical S-expression form\n"
        "  to-human <file.kaze>     Convert machine S-expression -> canonical human syntax\n"
        "  patch <target> <patch>   Splice one top-level item into an existing source\n"
        "  ast-hash <file.kaze>     Print the semantic AST hash (comments ignored)\n"
        "  lsp [--dap]              Start the Language Server Protocol or Debug Adapter daemon\n"
        "  repl                     Start the interactive expression REPL\n"
        "  pkg <subcmd>             Package manager (init, add, lock, verify, build)\n"
        "  explain <CODE>           Print the catalogue entry and a one-line fix\n"
        "  doc [module]             Print comments and signatures from lib/ or a path\n"
        "  tree <file.kaze>         Print the use graph and merged needs:\n"
        "  add <ext-name>           Write [extensions.<name>] into ./kaze.toml\n"
        "  doctor                   Report compiler, backends, cc, QBE, and opt-in system libs\n"
        "  std                      List lib/*.kaze modules\n"
        "  ext                      List ext/* packages\n"
        "  search <term>            Search lib/ and ext/ names and first-line comments\n"
        "  expand <file.kaze>       Print the flattened use graph source\n"
        "  caps                     Print known capability families\n"
        "  clean                    Remove .kaze-cache and local *.kaze.c leftovers\n"
        "  lint <file.kaze>         Run check --strict\n"
        "  graph <file.kaze>        Print use edges, one per line\n"
        "  env                      Print KAZE_* names; secret-looking values are redacted\n"
        "  which                    Print the resolved kaze binary and SDK root\n"
        "  completions bash|zsh     Print a completion script\n"
        "  version                  Print the Kaze version, target and backend status\n"
        "\n"
        "GLOBAL:\n"
        "  --verbose                Show the C compiler command line\n"
        "  --keep-temps             Keep temporary build directories\n"
        "  -h, --help               This message\n",
        fp);
}

static int is_known_command(const char *s) {
    static const char *cmds[] = {
        "init", "run", "build", "test", "check", "verify", "fmt",
        "emit-c", "emit-ir", "emit-kir", "emit-kir-c", "emit-kir-qbe", "emit-kir-bc", "emit-kir-bc-text", "run-kir-bc", "verify-kir", "emit-qbe", "compile", "to-machine", "to-human",
        "verify-bc", "asm", "disasm", "run-bc", "sign-bc", "run-wasm",
        "patch", "ast-hash",
        "module-manifest", "emit-c-unit", "emit-ir-c",
        "lsp", "repl", "pkg", "version", "surface", "help",
        "explain", "doc", "tree", "add",
        "doctor", "std", "ext", "search", "expand", "caps", "clean",
        "lint", "graph", "env", "which", "completions", NULL
    };
    int i;
    for (i = 0; cmds[i] != NULL; i++) if (strcmp(s, cmds[i]) == 0) return 1;
    return 0;
}

static int cmd_version(void) {
    const char *triple = "unknown";
#if defined(__APPLE__) && defined(__aarch64__)
    triple = "aarch64-apple-darwin";
#elif defined(__APPLE__) && defined(__x86_64__)
    triple = "x86_64-apple-darwin";
#elif defined(__linux__) && defined(__aarch64__)
    triple = "aarch64-unknown-linux-gnu";
#elif defined(__linux__) && defined(__x86_64__)
    triple = "x86_64-unknown-linux-gnu";
#elif defined(__linux__) && defined(__arm__)
    triple = "armv7-unknown-linux-gnueabihf";
#endif
    printf("kaze %s\n", KAZE_VERSION);
    printf("target: %s\n", triple);
    {
        char *native = native_tool_path();
        int have_native = access(native, X_OK) == 0;
        printf("backend: c99 (%s)%s\n", compiler_cc(&(BuildOpts){0}),
               have_native ? "; native (QBE 1.2)" : "");
        free(native);
    }
    printf("runtime: embedded\n");
#if KAZE_HAVE_VERIFIER
    printf("verifier: embedded\n");
#else
    printf("verifier: external\n");
#endif
    return KAZE_EXIT_OK;
}

static int cmd_emit_c(int argc, char **argv) {
    const char *source = NULL;
    const char *output = NULL;
    int i;
    Buf c;
    int rc = KAZE_EXIT_OK;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) output = argv[++i];
        else if (argv[i][0] == '-' && argv[i][1] != 0) {
            fprintf(stderr, "kaze emit-c: unknown option %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        } else if (source == NULL) source = argv[i];
        else {
            fprintf(stderr, "kaze emit-c: unexpected argument %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        }
    }
    if (source == NULL) {
        fputs("usage: kaze emit-c <file.kaze> [-o out.c]\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    if (!is_regular(source)) {
        fprintf(stderr, "kaze: no such file: %s\n", source);
        return KAZE_EXIT_USAGE;
    }
    /* Emit from the entry file directly: the compiler resolves the module DAG
     * and mangles every imported symbol. Text-bundling first would hide that
     * machinery from the only command that is supposed to expose it. */
    if (compiler_emit_c(source, &c) != 0) {
        fputs("kaze: the compiler did not emit C\n", stderr);
        buf_free(&c);
        return KAZE_EXIT_DIAG;
    }
    if (output != NULL) {
        if (write_file_raw(output, c.data, c.len, 0644) != 0) {
            fprintf(stderr, "kaze: cannot write %s: %s\n", output, strerror(errno));
            rc = KAZE_EXIT_USAGE;
        }
    } else {
        fwrite(c.data, 1, c.len, stdout);
    }
    buf_free(&c);
    return rc;
}

/* Forward a command to the compiler entry unchanged. The module manifest and
 * per-unit emitter are compiler features that make up the host build's public
 * surface; a unified binary that hides them breaks `kaze-host build`. */
static int cmd_passthrough(const char *command, int argc, char **argv) {
    char **av = (char **)xmalloc(((size_t)argc + 3) * sizeof *av);
    Buf out;
    int i;
    int rc;
    av[0] = (char *)"kaze";
    av[1] = (char *)command;
    for (i = 0; i < argc; i++) av[i + 2] = argv[i];
    av[argc + 2] = NULL;
    buf_init(&out);
    rc = run_compiler(av, &out);
    if (out.len > 0) fwrite(out.data, 1, out.len, stdout);
    buf_free(&out);
    free(av);
    return rc;
}

static int cmd_compile_like(const char *command, int argc, char **argv) {
    const char *source = NULL;
    const char *machine_format = NULL;
    int i;
    Buf out;
    int compiler_rc;
    if (argc < 1) {
        fprintf(stderr, "usage: kaze %s <file.kaze>\n", command);
        return KAZE_EXIT_USAGE;
    }
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--format=1") == 0 || strcmp(argv[i], "--format=2") == 0) {
            if (strcmp(command, "to-machine") != 0) {
                fprintf(stderr, "kaze %s: unknown option %s\n", command, argv[i]);
                return KAZE_EXIT_USAGE;
            }
            machine_format = argv[i];
        } else if (argv[i][0] == '-' && argv[i][1] != 0) {
            fprintf(stderr, "kaze %s: unknown option %s\n", command, argv[i]);
            return KAZE_EXIT_USAGE;
        } else if (source == NULL) source = argv[i];
        else {
            fprintf(stderr, "kaze %s: unexpected argument %s\n", command, argv[i]);
            return KAZE_EXIT_USAGE;
        }
    }
    if (!is_regular(source)) {
        fprintf(stderr, "kaze: no such file: %s\n", source);
        return KAZE_EXIT_USAGE;
    }
    /* Every compile-like command, including IR and QBE, resolves imports in
     * the compiler now. Passing the source path keeps the entry location (and
     * therefore per-file diagnostics and mangled module names) intact. */
    {
        char *av[6];
        int ai = 0;
        av[ai++] = (char *)"kaze";
        av[ai++] = (char *)command;
        av[ai++] = (char *)source;
        /* The compiler reads flags through its named-argument layer; a bare
         * `--format=1` would be skipped as a positional option. */
        if (machine_format != NULL && strcmp(machine_format, "--format=1") == 0)
            av[ai++] = (char *)"--extra=--format=1";
        av[ai] = NULL;
        buf_init(&out);
        compiler_rc = run_compiler(av, &out);
    }
    fwrite(out.data ? out.data : "", 1, out.len, stdout);
    if (compiler_rc != 0 && (out.data == NULL || out.len == 0)) {
        buf_free(&out);
        return compiler_rc == KAZE_EXIT_USAGE ? KAZE_EXIT_USAGE : KAZE_EXIT_DIAG;
    }
    /* emit-qbe carries lowering diagnostics in the output stream (there is no
     * separate stderr channel through the embedded compiler). A caller that
     * treats any output as IL must also see a failing status. */
    if ((strcmp(command, "emit-qbe") == 0 || strcmp(command, "to-human") == 0) &&
        compiler_rc != 0) {
        buf_free(&out);
        return compiler_rc == KAZE_EXIT_USAGE ? KAZE_EXIT_USAGE : KAZE_EXIT_DIAG;
    }
    if (strcmp(command, "compile") == 0) {
        if (out.data != NULL && strncmp(out.data, "compile:", 8) == 0 &&
            (strstr(out.data, "diagnostic") != NULL || strstr(out.data, "E_KAZE") != NULL ||
             strstr(out.data, "could not") != NULL || strstr(out.data, "not defined") != NULL)) {
            buf_free(&out);
            return KAZE_EXIT_DIAG;
        }
    }
    buf_free(&out);
    return KAZE_EXIT_OK;
}


/* ------------------------------------------------------------------ */
/* kaze patch: splice one top-level item into an existing source       */
/* ------------------------------------------------------------------ */

typedef struct {
    size_t start;
    size_t end;
    char kind[32];
    char name[256];
} PatchSpan;

static int patch_is_machine(const char *src) {
    const char *p = src;
    while (*p != 0 && isspace((unsigned char)*p)) p++;
    return *p == '(';
}

static void patch_copy_quoted(const char **pp, char *out, size_t cap) {
    const char *p = *pp;
    size_t n = 0;
    if (*p == '"') p++;
    while (*p != 0 && *p != '"') {
        if (*p == '\\' && p[1] != 0) p++;
        if (n + 1 < cap) out[n++] = *p;
        p++;
    }
    if (*p == '"') p++;
    out[n] = 0;
    *pp = p;
}

static void patch_copy_atom(const char **pp, char *out, size_t cap) {
    const char *p = *pp;
    size_t n = 0;
    while (*p != 0 && !isspace((unsigned char)*p) && *p != '(' && *p != ')' && *p != ':') {
        if (n + 1 < cap) out[n++] = *p;
        p++;
    }
    out[n] = 0;
    *pp = p;
}

static int patch_decl_word(const char *word) {
    static const char *words[] = {
        "action", "routine", "func", "check", "filter", "fiber",
        "record", "test", "when", "every", "use", "needs", "tasks", NULL
    };
    int i;
    for (i = 0; words[i] != NULL; i++) {
        if (strcmp(word, words[i]) == 0) return 1;
    }
    return 0;
}

static void patch_parse_human_head(const char *line, PatchSpan *it) {
    const char *p = line;
    char word[64];
    it->kind[0] = 0;
    it->name[0] = 0;
    if (strncmp(p, "pub ", 4) == 0) p += 4;
    patch_copy_atom(&p, word, sizeof word);
    if (!patch_decl_word(word)) return;
    snprintf(it->kind, sizeof it->kind, "%s", word);
    while (*p == ' ' || *p == '\t') p++;
    if (strcmp(word, "test") == 0) {
        patch_copy_quoted(&p, it->name, sizeof it->name);
    } else if (strcmp(word, "when") != 0 && strcmp(word, "every") != 0 &&
               strcmp(word, "use") != 0 && strcmp(word, "needs") != 0 &&
               strcmp(word, "tasks") != 0) {
        patch_copy_atom(&p, it->name, sizeof it->name);
    }
}

static int patch_collect_human(const char *src, PatchSpan *out, int max, int *count_out) {
    size_t n = strlen(src);
    size_t pos = 0;
    size_t item_start = 0;
    int have = 0;
    PatchSpan cur;
    int count = 0;
    memset(&cur, 0, sizeof cur);
    while (pos < n) {
        size_t line_start = pos;
        const char *nl = strchr(src + pos, '\n');
        size_t line_end = nl ? (size_t)(nl - src) : n;
        if (line_start < line_end && src[line_start] != ' ' && src[line_start] != '\t') {
            if (src[line_start] == '#') {
                if (have && count < max) {
                    cur.end = line_start;
                    out[count++] = cur;
                    have = 0;
                }
            } else {
                PatchSpan head;
                patch_parse_human_head(src + line_start, &head);
                if (head.kind[0] != 0) {
                    if (have && count < max) {
                        cur.end = line_start;
                        out[count++] = cur;
                    }
                    cur = head;
                    cur.start = line_start;
                    item_start = line_start;
                    have = 1;
                }
            }
        }
        pos = nl ? line_end + 1 : n;
    }
    if (have && count < max) {
        cur.end = n;
        cur.start = item_start;
        out[count++] = cur;
    }
    *count_out = count;
    return 0;
}

static void patch_skip_machine_ws(const char *s, size_t *pos, size_t end) {
    for (;;) {
        while (*pos < end && isspace((unsigned char)s[*pos])) (*pos)++;
        if (*pos < end && s[*pos] == ';') {
            while (*pos < end && s[*pos] != '\n') (*pos)++;
            continue;
        }
        break;
    }
}

static int patch_scan_form(const char *s, size_t *pos, size_t end, size_t *start, size_t *stop) {
    size_t p = *pos;
    int depth = 0;
    int in_string = 0;
    patch_skip_machine_ws(s, &p, end);
    if (p >= end || s[p] != '(') return 0;
    *start = p;
    while (p < end) {
        char c = s[p];
        if (in_string) {
            if (c == '\\' && p + 1 < end) p++;
            else if (c == '"') in_string = 0;
        } else if (c == '"') {
            in_string = 1;
        } else if (c == '(') {
            depth++;
        } else if (c == ')') {
            depth--;
            if (depth == 0) {
                *stop = p + 1;
                *pos = p + 1;
                return 1;
            }
        } else if (c == ';') {
            while (p < end && s[p] != '\n') p++;
        }
        p++;
    }
    return 0;
}

static void patch_parse_machine_head(const char *s, size_t start, size_t stop, PatchSpan *it) {
    size_t p = start + 1;
    char word[64];
    it->kind[0] = 0;
    it->name[0] = 0;
    patch_skip_machine_ws(s, &p, stop);
    {
        const char *q = s + p;
        patch_copy_atom(&q, word, sizeof word);
        p = (size_t)(q - s);
    }
    if (strcmp(word, "pub") == 0) {
        patch_skip_machine_ws(s, &p, stop);
        {
            const char *q = s + p;
            patch_copy_atom(&q, word, sizeof word);
            p = (size_t)(q - s);
        }
    }
    if (word[0] == 0) return;
    snprintf(it->kind, sizeof it->kind, "%s", word);
    patch_skip_machine_ws(s, &p, stop);
    if (p >= stop || s[p] == ')') return;
    if (s[p] == '"') {
        const char *q = s + p;
        patch_copy_quoted(&q, it->name, sizeof it->name);
    } else {
        const char *q = s + p;
        patch_copy_atom(&q, it->name, sizeof it->name);
    }
}

static int patch_collect_machine(const char *src, PatchSpan *out, int max,
                                 int *count_out, size_t *insert_out, int *wrapped_out) {
    size_t n = strlen(src);
    size_t pos = 0, start = 0, stop = 0;
    size_t p;
    int count = 0;
    int wrapped = 0;
    if (!patch_scan_form(src, &pos, n, &start, &stop)) {
        *count_out = 0;
        *insert_out = n;
        *wrapped_out = 0;
        return 0;
    }
    /* A `(kaze 2 ...)` wrapper contributes its direct children; a bare form is
     * itself the item. */
    p = start + 1;
    patch_skip_machine_ws(src, &p, stop);
    {
        const char *q = src + p;
        char head[64];
        patch_copy_atom(&q, head, sizeof head);
        if (strcmp(head, "kaze") == 0) wrapped = 1;
    }
    if (wrapped) {
        p = start + 1;
        patch_skip_machine_ws(src, &p, stop);
        {
            const char *q = src + p;
            char head[64];
            patch_copy_atom(&q, head, sizeof head);
            p = (size_t)(q - src);
        }
        patch_skip_machine_ws(src, &p, stop);
        {
            const char *q = src + p;
            char head[64];
            patch_copy_atom(&q, head, sizeof head);
            p = (size_t)(q - src);
        }
        while (p + 1 < stop) {
            size_t cs = 0, ce = 0;
            PatchSpan item;
            patch_skip_machine_ws(src, &p, stop);
            if (p >= stop || src[p] == ')') break;
            if (!patch_scan_form(src, &p, stop, &cs, &ce)) break;
            patch_parse_machine_head(src, cs, ce, &item);
            item.start = cs;
            item.end = ce;
            if (item.kind[0] != 0 && count < max) out[count++] = item;
        }
        *insert_out = stop - 1;
    } else {
        p = 0;
        while (p < n) {
            size_t cs = 0, ce = 0;
            PatchSpan item;
            patch_skip_machine_ws(src, &p, n);
            if (p >= n) break;
            if (!patch_scan_form(src, &p, n, &cs, &ce)) break;
            patch_parse_machine_head(src, cs, ce, &item);
            item.start = cs;
            item.end = ce;
            if (item.kind[0] != 0 && count < max) out[count++] = item;
        }
        *insert_out = n;
    }
    *count_out = count;
    *wrapped_out = wrapped;
    return 0;
}

typedef struct {
    size_t start;
    size_t end;
    char *text;
} PatchEdit;

static int patch_find_target(const PatchSpan *target, int nt, const PatchSpan *item) {
    int i;
    for (i = 0; i < nt; i++) {
        if (strcmp(target[i].kind, item->kind) != 0) continue;
        if (item->name[0] == 0) return i;
        if (strcmp(target[i].name, item->name) == 0) return i;
    }
    return -1;
}

static char *patch_apply(const char *src, PatchEdit *edits, int nedits, const char *append,
                         size_t append_len) {
    size_t srclen = strlen(src);
    size_t total = srclen + append_len + 8;
    char *out;
    size_t last = 0, w = 0;
    int i;
    for (i = 0; i < nedits; i++) total += strlen(edits[i].text) + 8;
    out = (char *)xmalloc(total);
    for (i = 0; i < nedits; i++) {
        int j;
        for (j = i + 1; j < nedits; j++) {
            if (edits[j].start < edits[i].start) {
                PatchEdit tmp = edits[i];
                edits[i] = edits[j];
                edits[j] = tmp;
            }
        }
    }
    for (i = 0; i < nedits; i++) {
        size_t n;
        if (edits[i].start < last) continue;
        n = edits[i].start - last;
        memcpy(out + w, src + last, n);
        w += n;
        n = strlen(edits[i].text);
        memcpy(out + w, edits[i].text, n);
        w += n;
        last = edits[i].end;
    }
    memcpy(out + w, src + last, srclen - last);
    w += srclen - last;
    if (append_len > 0) {
        memcpy(out + w, append, append_len);
        w += append_len;
    }
    out[w] = 0;
    return out;
}

static int cmd_patch(int argc, char **argv) {
    const char *target = NULL;
    const char *patch = NULL;
    Buf tb, pb, canon;
    char *target_src;
    char *patch_src;
    char *canon_src;
    int target_machine;
    int patch_machine;
    int i;
    PatchSpan target_items[128];
    PatchSpan patch_items[128];
    int nt = 0, np = 0;
    size_t insert_at = 0;
    size_t ignored_insert = 0;
    int wrapped = 0;
    PatchEdit edits[128];
    int nedits = 0;
    int used[128];
    char *append = NULL;
    size_t append_len = 0;
    char *result;
    char *tmp;
    Buf diag;
    int rc;

    for (i = 0; i < argc; i++) {
        if (argv[i][0] == '-') {
            fprintf(stderr, "kaze patch: unknown option %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        }
        if (target == NULL) target = argv[i];
        else if (patch == NULL) patch = argv[i];
        else {
            fprintf(stderr, "kaze patch: unexpected argument %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        }
    }
    if (target == NULL || patch == NULL) {
        fputs("usage: kaze patch <target.kaze> <patch.kaze>\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    if (!is_regular(target) || !is_regular(patch)) {
        fprintf(stderr, "kaze: no such file: %s\n", !is_regular(target) ? target : patch);
        return KAZE_EXIT_USAGE;
    }
    buf_init(&tb);
    buf_init(&pb);
    buf_init(&canon);
    if (read_file(target, &tb) != 0 || read_file(patch, &pb) != 0) {
        fprintf(stderr, "kaze patch: cannot read %s\n", target);
        buf_free(&tb); buf_free(&pb); buf_free(&canon);
        return KAZE_EXIT_USAGE;
    }
    target_src = tb.data != NULL ? tb.data : (char *)"";
    patch_src = pb.data != NULL ? pb.data : (char *)"";
    target_machine = patch_is_machine(target_src);
    patch_machine = patch_is_machine(patch_src);

    /* Canonicalise the patch into the target's syntax so the spliced text is
     * exactly what `fmt` / `to-machine` would write. */
    {
        char *av[6];
        int ai = 0;
        av[ai++] = (char *)"kaze";
        if (target_machine) {
            av[ai++] = (char *)"to-machine";
        } else if (patch_machine) {
            av[ai++] = (char *)"to-human";
        } else {
            av[ai++] = (char *)"fmt";
        }
        av[ai++] = (char *)patch;
        av[ai] = NULL;
        rc = run_compiler(av, &canon);
    }
    if (rc != 0 || canon.len == 0) {
        fputs("kaze patch: the patch fragment did not parse\n", stderr);
        if (canon.data != NULL) fwrite(canon.data, 1, canon.len, stderr);
        buf_free(&tb); buf_free(&pb); buf_free(&canon);
        return KAZE_EXIT_DIAG;
    }
    canon_src = canon.data;

    if (target_machine) {
        patch_collect_machine(target_src, target_items, 128, &nt, &insert_at, &wrapped);
        patch_collect_machine(canon_src, patch_items, 128, &np, &ignored_insert, &wrapped);
    } else {
        patch_collect_human(target_src, target_items, 128, &nt);
        patch_collect_human(canon_src, patch_items, 128, &np);
        insert_at = strlen(target_src);
    }
    memset(used, 0, sizeof used);
    for (i = 0; i < np; i++) {
        int hit = patch_find_target(target_items, nt, &patch_items[i]);
        if (hit >= 0 && !used[hit]) {
            size_t n = patch_items[i].end - patch_items[i].start;
            size_t target_n = target_items[hit].end - target_items[hit].start;
            size_t tail = 0, text_tail = 0;
            char *text;
            if (!target_machine) {
                while (target_n > 0 && target_src[target_items[hit].start + target_n - 1] == '\n') {
                    target_n--;
                    tail++;
                }
                {
                    size_t scan = n;
                    while (scan > 0 && canon_src[patch_items[i].start + scan - 1] == '\n') {
                        scan--;
                        text_tail++;
                    }
                }
            }
            text = (char *)xmalloc(n + tail + 2);
            memcpy(text, canon_src + patch_items[i].start, n);
            n -= text_tail;
            if (!target_machine && tail == 0) tail = 1;
            {
                size_t k;
                for (k = 0; k < tail; k++) text[n++] = '\n';
            }
            text[n] = 0;
            edits[nedits].start = target_items[hit].start;
            edits[nedits].end = target_items[hit].end;
            edits[nedits].text = text;
            nedits++;
            used[hit] = 1;
        } else {
            size_t n = patch_items[i].end - patch_items[i].start;
            size_t need = append_len + n + 4;
            append = (char *)xrealloc(append, need);
            if (append_len == 0) {
                size_t slen = strlen(target_src);
                if (slen == 0 || target_src[slen - 1] != '\n') append[append_len++] = '\n';
                else if (slen < 2 || target_src[slen - 2] != '\n') append[append_len++] = '\n';
            }
            memcpy(append + append_len, canon_src + patch_items[i].start, n);
            append_len += n;
            append[append_len++] = '\n';
        }
    }
    if (nedits == 0 && append_len == 0) {
        fputs("kaze patch: the patch contains no top-level item\n", stderr);
        buf_free(&tb); buf_free(&pb); buf_free(&canon);
        return KAZE_EXIT_USAGE;
    }
    /* Appending to a machine source goes just before the root close. */
    if (append_len > 0 && target_machine) {
        size_t n = strlen(target_src);
        size_t extra = 0;
        size_t before = insert_at;
        char *joined;
        if (append_len > 0 && append[append_len - 1] == '\n') append_len--;
        if (append_len > 0 && append[0] != '\n') extra = 1;
        joined = (char *)xmalloc(n + append_len + extra + 2);
        memcpy(joined, target_src, before);
        if (extra) joined[before++] = '\n';
        memcpy(joined + before, append, append_len);
        memcpy(joined + before + append_len, target_src + insert_at, n - insert_at);
        joined[n + append_len + extra] = 0;
        result = patch_apply(joined, edits, nedits, NULL, 0);
        free(joined);
    } else {
        result = patch_apply(target_src, edits, nedits, append, append_len);
    }

    /* mkstemp creates the file exclusively and unpredictably in the target's
     * own directory, so a same-directory rename can still install it. The old
     * "<target>.patch.<pid>.kaze" name was both guessable and opened with
     * fopen, which follows a pre-planted symlink. */
    tmp = xasprintf("%s.patch.XXXXXX", target);
    {
        struct stat st;
        mode_t mode = 0644;
        int tfd = mkstemp(tmp);
        int wrote;
        if (tfd < 0) {
            fprintf(stderr, "kaze patch: cannot create a temporary beside %s: %s\n",
                    target, strerror(errno));
            free(tmp); free(result); buf_free(&tb); buf_free(&pb); buf_free(&canon);
            return KAZE_EXIT_USAGE;
        }
        if (stat(target, &st) == 0) mode = st.st_mode & 07777;
        (void)fchmod(tfd, mode);
        wrote = write_fd_all(tfd, result, strlen(result));
        if (close(tfd) != 0) wrote = -1;
        if (wrote != 0) {
            fprintf(stderr, "kaze patch: cannot write %s: %s\n", tmp, strerror(errno));
            unlink(tmp);
            free(tmp); free(result); buf_free(&tb); buf_free(&pb); buf_free(&canon);
            return KAZE_EXIT_USAGE;
        }
    }
    if (getenv("KAZE_PATCH_DEBUG") != NULL) fprintf(stderr, "--- patched ---\n%s--- end ---\n", result);
    buf_init(&diag);
    rc = compiler_check(tmp, &diag);
    if (rc != 0) {
        fputs("kaze patch: the patched source does not check:\n", stderr);
        if (diag.data != NULL) fwrite(diag.data, 1, diag.len, stderr);
        if (getenv("KAZE_PATCH_KEEP") == NULL) unlink(tmp);
        free(tmp); free(result); buf_free(&diag);
        buf_free(&tb); buf_free(&pb); buf_free(&canon);
        return KAZE_EXIT_DIAG;
    }
    if (rename(tmp, target) != 0) {
        fprintf(stderr, "kaze patch: cannot replace %s: %s\n", target, strerror(errno));
        if (getenv("KAZE_PATCH_KEEP") == NULL) unlink(tmp);
        free(tmp); free(result); buf_free(&diag);
        buf_free(&tb); buf_free(&pb); buf_free(&canon);
        return KAZE_EXIT_USAGE;
    }
    printf("patched %s: %d item(s)\n", target, np);
    free(tmp); free(result); buf_free(&diag);
    buf_free(&tb); buf_free(&pb); buf_free(&canon);
    return KAZE_EXIT_OK;
}

static void kz_compiler_fingerprint_hex(char out_hex[65]);
static int  kz_store_key_for_file(const char *kind, const char *file, const char *compiler_hex,
                                  const char *flags, char out_hex[65], int *cacheable_out);
static int  kz_store_hit_kind(const char *store_dir, const char *key_hex, const char *kind, Buf *cached_out);
static void kz_store_put_kind(const char *store_dir, const char *key_hex, const char *kind,
                              const char *file, const Buf *out_buf);
static void kz_emit_routines_json(FILE *fp, const char *file);

static void kz_sha256_bytes_hex(const void *data, size_t len, char out_hex[65]);
static int  kz_svec_has(const StrVec *v, const char *s);

static void kz_write_sanitized_diag(FILE *fp, const char *data, size_t len) {
    size_t i = 0;
    while (i < len) {
        unsigned char b = (unsigned char)data[i];
        if (b == 0x1bu) {
            fputs("\\x1b", fp); i++;
        } else if (b < 0x20u && b != '\n' && b != '\t') {
            fprintf(fp, "\\x%02x", (unsigned)b); i++;
        } else if (b == 0x7fu) {
            fputs("\\x7f", fp); i++;
        } else if (b == 0xd8u && i + 1 < len && (unsigned char)data[i + 1] == 0x9cu) {
            fputs("\\u061c", fp); i += 2;
        } else if (b == 0xe2u && i + 2 < len &&
                   (unsigned char)data[i + 1] == 0x80u &&
                   (((unsigned char)data[i + 2] >= 0x8bu && (unsigned char)data[i + 2] <= 0x8fu) ||
                    ((unsigned char)data[i + 2] >= 0xaau && (unsigned char)data[i + 2] <= 0xaeu))) {
            fprintf(fp, "\\u20%02x", (unsigned)((unsigned char)data[i + 2] - 0x80u)); i += 3;
        } else if (b == 0xe2u && i + 2 < len &&
                   (unsigned char)data[i + 1] == 0x81u &&
                   (unsigned char)data[i + 2] >= 0xa6u && (unsigned char)data[i + 2] <= 0xa9u) {
            fprintf(fp, "\\u20%02x", (unsigned)((unsigned char)data[i + 2] - 0x40u)); i += 3;
        } else if (b == 0xefu && i + 2 < len &&
                   (unsigned char)data[i + 1] == 0xbbu && (unsigned char)data[i + 2] == 0xbfu) {
            fputs("\\ufeff", fp); i += 3;
        } else {
            fputc((int)b, fp); i++;
        }
    }
}

static int kz_read_once_fd_check(const char *path, char **out_buf, size_t *out_len, char out_hex[65]) {
    int flags = O_RDONLY;
    int fd;
    struct stat st;
    char *buf;
    size_t got = 0;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;
    fd = open(path, flags);
    if (fd < 0) return -1;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -2;
    }
    if ((uint64_t)st.st_size > 4194304ULL) {
        close(fd);
        return -3; /* E_KAZE_LIMIT */
    }
    buf = (char *)xmalloc((size_t)st.st_size + 1u);
    while (got < (size_t)st.st_size) {
        ssize_t r = read(fd, buf + got, (size_t)st.st_size - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    buf[got] = '\0';
    if (out_hex != NULL) {
        kz_sha256_bytes_hex(buf, got, out_hex);
    }
    if (out_buf != NULL) *out_buf = buf;
    else free(buf);
    if (out_len != NULL) *out_len = got;
    return 0;
}

static void kz_emit_boundaries_manifest(FILE *fp, const char *path, const char *src, const char *sha_hex, int json) {
    static const char *const irrev[] = { "drone.arm", "drone.takeoff", "drone.land", "drone.rtl", "drone.disarm", "device.pulse", "device.fire", NULL };
    StrVec needs, filters, declass, irrev_hits;
    const char *p;
    size_t i;
    vec_init(&needs); vec_init(&filters); vec_init(&declass); vec_init(&irrev_hits);
    p = src;
    while (p && *p) {
        const char *eol = strchr(p, '\n');
        const char *ls = p;
        size_t ln = eol ? (size_t)(eol - ls) : strlen(ls);
        while (ln > 0 && (*ls == ' ' || *ls == '\t')) { ls++; ln--; }
        if (strncmp(ls, "needs:", 6) == 0 || strncmp(ls, "needs ", 6) == 0) {
            char tmp[256];
            size_t cl = ln - 6;
            if (cl >= sizeof tmp) cl = sizeof tmp - 1;
            memcpy(tmp, ls + 6, cl); tmp[cl] = '\0';
            {
                char *tok = strtok(tmp, ", \t\r");
                while (tok) {
                    if (!kz_svec_has(&needs, tok)) svec_push(&needs, xstrdup(tok));
                    tok = strtok(NULL, ", \t\r");
                }
            }
        }
        if (strncmp(ls, "filter ", 7) == 0 || strncmp(ls, "pub filter ", 11) == 0) {
            const char *np = strstr(ls, "filter ") + 7;
            const char *ne = np;
            while (*ne && (isalnum((unsigned char)*ne) || *ne == '_')) ne++;
            if (ne > np) {
                char nm[128];
                size_t nl = (size_t)(ne - np);
                if (nl >= sizeof nm) nl = sizeof nm - 1;
                memcpy(nm, np, nl); nm[nl] = '\0';
                if (!kz_svec_has(&filters, nm)) svec_push(&filters, xstrdup(nm));
            }
        }
        {
            const char *dh = strstr(ls, "declassify_for_wire(");
            if (dh != NULL && (!eol || dh < eol)) {
                svec_push(&declass, xasprintf("%.*s", (int)(ln < 80 ? ln : 80), ls));
            }
        }
        for (i = 0; irrev[i] != NULL; i++) {
            const char *hit = strstr(ls, irrev[i]);
            if (hit != NULL && (!eol || hit < eol) && !kz_svec_has(&irrev_hits, irrev[i])) {
                svec_push(&irrev_hits, xstrdup(irrev[i]));
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    if (json) {
        fputs("{\"file\":", fp); json_escape_fp(fp, path);
        fputs(",\"sha256\":", fp); json_escape_fp(fp, sha_hex);
        fputs(",\"needs\":[", fp);
        for (i = 0; i < needs.len; i++) { if (i) fputc(',', fp); json_escape_fp(fp, needs.items[i]); }
        fputs("],\"validators\":[", fp);
        for (i = 0; i < filters.len; i++) { if (i) fputc(',', fp); json_escape_fp(fp, filters.items[i]); }
        fputs("],\"declassify_for_wire\":[", fp);
        for (i = 0; i < declass.len; i++) { if (i) fputc(',', fp); json_escape_fp(fp, declass.items[i]); }
        fputs("],\"irreversible_ops\":[", fp);
        for (i = 0; i < irrev_hits.len; i++) { if (i) fputc(',', fp); json_escape_fp(fp, irrev_hits.items[i]); }
        fputs("],\"lock_present\":", fp);
        fputs(is_regular("kaze.lock") ? "true" : "false", fp);
        fputs("}\n", fp);
    } else {
        fprintf(fp, "kaze audit: %s (sha256=%s)\n", path, sha_hex);
        fprintf(fp, "  needs (%zu):", needs.len);
        for (i = 0; i < needs.len; i++) fprintf(fp, " %s", needs.items[i]);
        fputc('\n', fp);
        fprintf(fp, "  validators/filters (%zu):", filters.len);
        for (i = 0; i < filters.len; i++) fprintf(fp, " %s", filters.items[i]);
        fputc('\n', fp);
        fprintf(fp, "  declassify_for_wire (%zu):\n", declass.len);
        for (i = 0; i < declass.len; i++) fprintf(fp, "    - %s\n", declass.items[i]);
        fprintf(fp, "  irreversible_ops (%zu):", irrev_hits.len);
        for (i = 0; i < irrev_hits.len; i++) fprintf(fp, " %s", irrev_hits.items[i]);
        fputc('\n', fp);
        fprintf(fp, "  kaze.lock: %s\n", is_regular("kaze.lock") ? "present" : "absent");
    }
    vec_free(&needs); vec_free(&filters); vec_free(&declass); vec_free(&irrev_hits);
}

static int cmd_audit(int argc, char **argv) {
    const char *file = NULL;
    int json = 0, i;
    char *src = NULL;
    size_t slen = 0;
    char sha[65];
    int rrc;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) json = 1;
        else if (argv[i][0] == '-' && argv[i][1] != 0) {
            fprintf(stderr, "kaze audit: unknown option %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        } else if (file == NULL) file = argv[i];
        else {
            fprintf(stderr, "kaze audit: unexpected argument %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        }
    }
    if (file == NULL) {
        fputs("usage: kaze audit [--json] <file.kaze>\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    if (file[0] == '-') {
        fprintf(stderr, "E_KAZE_LIMIT: refusing filename starting with '-'\n");
        return KAZE_EXIT_DIAG;
    }
    rrc = kz_read_once_fd_check(file, &src, &slen, sha);
    if (rrc == -3) {
        fprintf(stderr, "E_KAZE_LIMIT: %s exceeds 4 MiB limit\n", file);
        return KAZE_EXIT_DIAG;
    }
    if (rrc != 0) {
        fprintf(stderr, "kaze audit: cannot safely open regular file %s (symlinks refused)\n", file);
        return KAZE_EXIT_DIAG;
    }
    kz_emit_boundaries_manifest(stdout, file, src, sha, json);
    free(src);
    return KAZE_EXIT_OK;
}

static int cmd_migrate(int argc, char **argv) {
    int edition2 = 0;
    const char *path = NULL;
    int i;
    char *src = NULL;
    size_t len = 0;
    char sha[65];
    int hints = 0;
    int lineno = 1;
    const char *p;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--edition=2027") == 0 || strcmp(argv[i], "--edition=2") == 0) edition2 = 1;
        else if (argv[i][0] == '-' && argv[i][1] != 0) {
            fprintf(stderr, "kaze migrate: unknown option %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        } else {
            path = argv[i];
        }
    }
    if (!edition2 || path == NULL || !is_regular(path)) {
        fputs("usage: kaze migrate --edition=2027 <file.kaze>\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    if (kz_read_once_fd_check(path, &src, &len, sha) != 0 || src == NULL) {
        free(src);
        return KAZE_EXIT_DIAG;
    }
    p = src;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t ll = eol ? (size_t)(eol - p) : strlen(p);
        char line[2048];
        size_t cp = ll < sizeof(line) - 1 ? ll : sizeof(line) - 1;
        memcpy(line, p, cp);
        line[cp] = '\0';
        if (strstr(line, ": num") || strstr(line, "-> num")) {
            printf("%s:%d: hint[edition-2027]: replace 'num' with explicit 'i64' or 'f64'\n", path, lineno);
            hints++;
        }
        if (strstr(line, " << ") || strstr(line, " >> ") || strstr(line, " | ") || strstr(line, " & ")) {
            printf("%s:%d: hint[edition-2027]: consider exact i64_shl/i64_shr/i64_or/i64_and (shift range 0..63)\n", path, lineno);
            hints++;
        }
        if (strstr(line, "otherwise 0") && (strstr(line, "sensor.") || strstr(line, "device.") || strstr(line, "http.") || strstr(line, "file_"))) {
            printf("%s:%d: hint[edition-2027]: avoid bare 'otherwise 0' on external read; return Result<T, Fault> or use try/otherwise\n", path, lineno);
            hints++;
        }
        if ((strstr(line, "if is_ok(") || strstr(line, "if is_some(")) && !strstr(line, "else")) {
            printf("%s:%d: hint[edition-2027]: ensure complementary variant is handled in an else branch (E_KAZE_NON_EXHAUSTIVE)\n", path, lineno);
            hints++;
        }
        if (!eol) break;
        p = eol + 1;
        lineno++;
    }
    printf("migrate: %d hint(s) for edition 2027 in %s\n", hints, path);
    free(src);
    return KAZE_EXIT_OK;
}

static int cmd_check(int argc, char **argv) {
    int json = 0;
    int holes = 0;
    int strict_faults = 0;
    int strict_taint = 0;
    int strict_fails = 0;
    int edition_2027 = 0;
    int no_cache = 0;
    int show_ast_hash = 0;
    int show_boundaries = 0;
    char compiler_hex[65];
    const char *store_dir = ".kaze-cache/store";
    const char *backend = NULL;
    const char *target = NULL;
    StrVec files;
    int i;
    int any_bad = 0;
    int first = 1;
    vec_init(&files);
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) json = 1;
        else if (strcmp(argv[i], "--holes") == 0) holes = 1;
        else if (strcmp(argv[i], "--strict") == 0) {
            strict_faults = 1;
            strict_taint = 1;
            strict_fails = 1;
        }
        else if (strcmp(argv[i], "--strict-faults") == 0) strict_faults = 1;
        else if (strcmp(argv[i], "--strict-taint") == 0) strict_taint = 1;
        else if (strcmp(argv[i], "--taint=error") == 0) strict_taint = 1;
        else if (strcmp(argv[i], "--strict-fails") == 0) strict_fails = 1;
        else if (strcmp(argv[i], "--experimental-effect-gates") == 0) setenv("KAZE_EXP_EFFECT_GATES", "1", 1);
        else if (strcmp(argv[i], "--edition=2027") == 0 || strcmp(argv[i], "--edition=2") == 0) edition_2027 = 1;
        else if (strcmp(argv[i], "--ast-hash") == 0) show_ast_hash = 1;
        else if (strcmp(argv[i], "--show-boundaries") == 0) show_boundaries = 1;
        else if (strcmp(argv[i], "--no-cache") == 0 || strcmp(argv[i], "--fresh") == 0) no_cache = 1;
        else if (strncmp(argv[i], "--backend=", 10) == 0) backend = argv[i] + 10;
        else if (strcmp(argv[i], "--backend") == 0 && i + 1 < argc) backend = argv[++i];
        else if (strncmp(argv[i], "--target=", 9) == 0) target = argv[i] + 9;
        else if (strcmp(argv[i], "--target") == 0 && i + 1 < argc) target = argv[++i];
        else if (argv[i][0] == '-' && argv[i][1] != 0) {
            fprintf(stderr, "kaze check: unknown option %s\n", argv[i]);
            vec_free(&files);
            return KAZE_EXIT_USAGE;
        } else {
            svec_push(&files, argv[i]);
        }
    }
    if (files.len == 0) {
        fputs("usage: kaze check [--json] [--holes] [--no-cache] [--strict] [--strict-faults] [--strict-taint] [--strict-fails] [--backend=c99|native|bytecode] [--target=native|wasm32] <file.kaze>...\n", stderr);
        vec_free(&files);
        return KAZE_EXIT_USAGE;
    }
    kz_compiler_fingerprint_hex(compiler_hex);
    /* The checker reads the opt-in strictness flags from the environment
     * (the compiler runs in a child process), so a flag reaches it without
     * changing its positional argument contract. */
    if (strict_faults) setenv("KAZE_STRICT_FAULTS", "1", 1);
    if (strict_taint) setenv("KAZE_STRICT_TAINT", "1", 1);
    if (strict_fails) setenv("KAZE_STRICT_FAILS", "1", 1);
    if (edition_2027) setenv("KAZE_EDITION_2027", "1", 1);
    if (backend != NULL && strcmp(backend, "c99") != 0 && strcmp(backend, "native") != 0 &&
        strcmp(backend, "bytecode") != 0) {
        fprintf(stderr, "kaze check: unknown backend '%s' (expected c99, native or bytecode)\n", backend);
        vec_free(&files);
        return KAZE_EXIT_USAGE;
    }
    /* A missing path is a setup error, not a clean program.  Without this the
     * compiler's own check command reports "check: ok" for a file it never
     * opened, which hides typos in scripts and editor integrations. */
    for (i = 0; i < (int)files.len; i++) {
        char *rsrc = NULL;
        size_t rlen = 0;
        char rsha[65];
        int rrc;
        if (!is_regular(files.items[i])) {
            fprintf(stderr, "kaze: no such file: %s\n", files.items[i]);
            vec_free(&files);
            return KAZE_EXIT_USAGE;
        }
        rrc = kz_read_once_fd_check(files.items[i], show_boundaries ? &rsrc : NULL, &rlen, rsha);
        if (rrc == -3) {
            fprintf(stderr, "%s:1: E_KAZE_LIMIT: source file exceeds 4 MiB ceiling\n", files.items[i]);
            free(rsrc);
            vec_free(&files);
            return KAZE_EXIT_DIAG;
        }
        if (show_boundaries && rrc == 0 && rsrc != NULL) {
            kz_emit_boundaries_manifest(stdout, files.items[i], rsrc, rsha, json);
            free(rsrc);
            vec_free(&files);
            return KAZE_EXIT_OK;
        }
        free(rsrc);
    }
    if (show_ast_hash) {
        for (i = 0; i < (int)files.len; i++) {
            char ah[64];
            if (compiler_ast_hash(files.items[i], ah, sizeof ah) == 0) {
                printf("%s  %s\n", ah, files.items[i]);
            } else {
                any_bad = 1;
            }
        }
        vec_free(&files);
        return any_bad ? KAZE_EXIT_DIAG : KAZE_EXIT_OK;
    }
    if (holes) {
        for (i = 0; i < (int)files.len; i++) {
            char *av[4];
            Buf out;
            int rc;
            av[0] = (char *)"kaze";
            av[1] = (char *)"holes";
            av[2] = files.items[i];
            av[3] = NULL;
            buf_init(&out);
            rc = run_compiler(av, &out);
            if (out.data != NULL) fwrite(out.data, 1, out.len, stdout);
            if (rc != 0) any_bad = 1;
            buf_free(&out);
        }
        vec_free(&files);
        return any_bad ? KAZE_EXIT_DIAG : KAZE_EXIT_OK;
    }
    if (json) fputs("{\"files\":[", stdout);
    for (i = 0; i < (int)files.len; i++) {
        Buf out;
        DiagVec diags;
        int bad = 0;
        char ckey[65];
        int c_ok = 0, c_have = 0, c_hit = 0;
        char cflags[256];
        memset(&diags, 0, sizeof diags);
        buf_init(&out);
        snprintf(cflags, sizeof cflags, "sf=%d|st=%d|sfail=%d|be=%s|tg=%s",
                 strict_faults, strict_taint, strict_fails,
                 backend ? backend : "", target ? target : "");
        if (!no_cache && kz_store_key_for_file("check-v1", files.items[i], compiler_hex, cflags, ckey, &c_ok) == 0) {
            c_have = 1;
            if (kz_store_hit_kind(store_dir, ckey, "check", &out)) {
                c_hit = 1;
                bad = 0;
            }
        }
        if (!c_hit) {
            /* The compiler loads imports itself now, so checking the original file
             * keeps every diagnostic on its real path and line. Bundling here would
             * flatten `as`/`from` imports and mangle the line numbers again. */
            if (compiler_check_opts(files.items[i], backend, target, &out) != 0) bad = 1;
            else bad = has_diagnostics(out.data) ? 1 : 0;
            if (!bad && !no_cache && c_have) {
                kz_store_put_kind(store_dir, ckey, "check", files.items[i], &out);
            }
        }
        if (bad) parse_diagnostics(out.data, &diags);
        if (!json) {
            if (out.len) kz_write_sanitized_diag(stdout, out.data, out.len);
        }
        if (json) {
            size_t d, dlim = diags.len < 256 ? diags.len : 256;
            if (!first) fputs(",", stdout);
            first = 0;
            fputs("{\"file\":", stdout);
            json_escape_fp(stdout, files.items[i]);
            fputs(",\"cached\":", stdout);
            fputs(c_hit ? "true" : "false", stdout);
            fputs(",\"diagnostics\":[", stdout);
            for (d = 0; d < dlim; d++) {
                const char *file = diags.items[d].file != NULL
                                       ? diags.items[d].file
                                       : files.items[i];
                int line = diags.items[d].line;
                if (d > 0) fputc(',', stdout);
                fputs("{\"file\":", stdout);
                json_escape_fp(stdout, file);
                printf(",\"line\":%d,\"severity\":\"error\",\"code\":", line);
                json_escape_fp(stdout, diags.items[d].code);
                fputs(",\"message\":", stdout);
                json_escape_fp(stdout, diags.items[d].message);
                fputc('}', stdout);
            }
            fputs("],\"routines\":", stdout);
            kz_emit_routines_json(stdout, files.items[i]);
            fputc('}', stdout);
        }
        if (bad) any_bad = 1;
        diagvec_free(&diags);
        buf_free(&out);
    }
    if (json) puts(any_bad ? "],\"ok\":false}" : "],\"ok\":true}");
    vec_free(&files);
    return any_bad ? KAZE_EXIT_DIAG : KAZE_EXIT_OK;
}

/* Directory walk for fmt/test. */
static void collect_kaze_files(const char *path, StrVec *out, int skip_hw) {
    struct dirent *ent;
    DIR *dir;
    if (is_regular(path)) {
        /* An explicit path is a file the caller named, even when it has no
         * .kaze suffix (the formatter round-trip gate feeds one back in). */
        svec_push(out, path);
        return;
    }
    if (!is_dir(path)) return;
    dir = opendir(path);
    if (dir == NULL) return;
    while ((ent = readdir(dir)) != NULL) {
        char *child;
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (strcmp(ent->d_name, ".git") == 0) continue;
        if (skip_hw && (strcmp(ent->d_name, "hw") == 0 || strcmp(ent->d_name, "http") == 0 ||
                        strcmp(ent->d_name, "fixtures") == 0 || strcmp(ent->d_name, "parity") == 0))
            continue;
        child = path_join(path, ent->d_name);
        if (!is_dir(child) && !has_kaze_suffix(child)) {
            free(child);
            continue;
        }
        collect_kaze_files(child, out, skip_hw);
        free(child);
    }
    closedir(dir);
}

static int cmd_fmt(int argc, char **argv) {
    int write_in_place = 0;
    int check = 0;
    int preserve_lines = 0;
    StrVec paths;
    StrVec files;
    int i;
    int bad = 0;
    vec_init(&paths);
    vec_init(&files);
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-w") == 0 || strcmp(argv[i], "--write") == 0 || strcmp(argv[i], "--migrate") == 0) write_in_place = 1;
        else if (strcmp(argv[i], "--toml") == 0 && i + 1 < argc) {
            vec_free(&paths);
            vec_free(&files);
            return cmd_fmt_toml(argv[++i]);
        }
        else if (strcmp(argv[i], "--check") == 0) check = 1;
        else if (strcmp(argv[i], "--preserve-lines") == 0) preserve_lines = 1;
        else if (argv[i][0] == '-' && argv[i][1] != 0) {
            fprintf(stderr, "kaze fmt: unknown option %s\n", argv[i]);
            vec_free(&paths);
            vec_free(&files);
            return KAZE_EXIT_USAGE;
        } else svec_push(&paths, argv[i]);
    }
    if (paths.len == 0) {
        fputs("usage: kaze fmt [-w|--migrate|--check|--preserve-lines] <paths...>\n", stderr);
        vec_free(&paths);
        vec_free(&files);
        return KAZE_EXIT_USAGE;
    }
    for (i = 0; i < (int)paths.len; i++) {
        if (!is_regular(paths.items[i]) && !is_dir(paths.items[i])) {
            fprintf(stderr, "kaze fmt: no such file or directory: %s\n", paths.items[i]);
            vec_free(&paths);
            vec_free(&files);
            return KAZE_EXIT_USAGE;
        }
        collect_kaze_files(paths.items[i], &files, 0);
    }
    if (files.len == 0) {
        fprintf(stderr, "kaze fmt: no .kaze files under %s\n", paths.items[0]);
        vec_free(&paths);
        vec_free(&files);
        return KAZE_EXIT_USAGE;
    }
    for (i = 0; i < (int)files.len; i++) {
        char *av[5];
        Buf out;
        Buf original;
        av[0] = (char *)"kaze";
        /* --preserve-lines rewrites only the legacy spelling of a clause and
         * leaves every line where it was, which the strict diagnostic fixtures
         * need because they assert exact source lines. */
        av[1] = preserve_lines ? (char *)"migrate" : (char *)"fmt";
        av[2] = files.items[i];
        av[3] = NULL;
        buf_init(&out);
        if (run_compiler(av, &out) != 0) {
            if (out.data != NULL && out.len > 0) fwrite(out.data, 1, out.len, stderr);
            fputs("kaze fmt: the compiler failed\n", stderr);
            buf_free(&out);
            bad = 1;
            continue;
        }
        buf_init(&original);
        read_file(files.items[i], &original);
        if (write_in_place) {
            if (out.len != original.len || memcmp(out.data, original.data, out.len) != 0) {
                if (write_file_raw(files.items[i], out.data, out.len, 0644) != 0) {
                    fprintf(stderr, "kaze fmt: cannot write %s: %s\n", files.items[i], strerror(errno));
                    bad = 1;
                }
            }
        } else if (check) {
            if (out.len != original.len || memcmp(out.data, original.data, out.len) != 0) {
                fprintf(stderr, "%s: not formatted\n", files.items[i]);
                bad = 1;
            }
        } else {
            fwrite(out.data, 1, out.len, stdout);
        }
        buf_free(&out);
        buf_free(&original);
    }
    vec_free(&paths);
    vec_free(&files);
    return bad ? KAZE_EXIT_DIAG : KAZE_EXIT_OK;
}

/* Plan 32 K-EXP-1: Proof-carrying capability certificates (kaze-cert-v1). */
static void kz_exp_hex_enc(const uint8_t *in, size_t n, char *out) {
    static const char hx[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) {
        out[i * 2u] = hx[(in[i] >> 4) & 0xfu];
        out[i * 2u + 1u] = hx[in[i] & 0xfu];
    }
    out[n * 2u] = '\0';
}
static int kz_exp_hex_dec(const char *hex, uint8_t *out, size_t want) {
    size_t i;
    if (hex == NULL || strlen(hex) != want * 2u) return -1;
    for (i = 0; i < want; i++) {
        unsigned hi = 0, lo = 0;
        char c1 = hex[i * 2u], c2 = hex[i * 2u + 1u];
        if (c1 >= '0' && c1 <= '9') hi = (unsigned)(c1 - '0');
        else if (c1 >= 'a' && c1 <= 'f') hi = (unsigned)(c1 - 'a' + 10);
        else if (c1 >= 'A' && c1 <= 'F') hi = (unsigned)(c1 - 'A' + 10);
        else return -1;
        if (c2 >= '0' && c2 <= '9') lo = (unsigned)(c2 - '0');
        else if (c2 >= 'a' && c2 <= 'f') lo = (unsigned)(c2 - 'a' + 10);
        else if (c2 >= 'A' && c2 <= 'F') lo = (unsigned)(c2 - 'A' + 10);
        else return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}
static int kz_exp_json_field(const char *json, const char *key, char *out, size_t cap) {
    char pat[128];
    const char *p;
    size_t bi = 0;
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    p = strstr(json, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p && *p != '"' && bi + 1 < cap) out[bi++] = *p++;
    out[bi] = '\0';
    return 0;
}
static int kz_exp_emit_cert(const char *source, const char *out_path, const char *key_hex, const char *compiler_hex) {
    char *src = NULL;
    size_t slen = 0;
    char sha[65], bc_sha[65], proof_sha[65], man_buf[4096];
    char payload[12288];
    int plen, check_rc;
    FILE *fp;
    if (kz_read_once_fd_check(source, &src, &slen, sha) != 0 || src == NULL) {
        free(src);
        return KAZE_EXIT_DIAG;
    }
    /* Run the real compiler checker — never emit check_ok:true without checking. */
    {
        char *cav[4];
        Buf cout;
        cav[0] = (char *)"kaze";
        cav[1] = (char *)"check";
        cav[2] = (char *)source;
        cav[3] = NULL;
        buf_init(&cout);
        check_rc = run_compiler(cav, &cout);
        buf_free(&cout);
        if (check_rc != 0) {
            free(src);
            fprintf(stderr, "E_KAZE_CERT_CHECK_FAILED: refusing to emit certificate for failing source %s\n", source);
            return KAZE_EXIT_DIAG;
        }
    }
    /* Hash compiled bytecode when compilable to .kazebc. */
    bc_sha[0] = '\0';
    {
        char *bav[4];
        Buf bout;
        bav[0] = (char *)"kaze";
        bav[1] = (char *)"compile";
        bav[2] = (char *)source;
        bav[3] = NULL;
        buf_init(&bout);
        if (run_compiler(bav, &bout) == 0 && bout.data != NULL && bout.len > 0) {
            kz_sha256_bytes_hex(bout.data, bout.len, bc_sha);
        }
        buf_free(&bout);
    }
    /* Collect real boundary manifest (needs, validators, declassify_for_wire, irreversible_ops). */
    man_buf[0] = '\0';
    {
        FILE *mp = tmpfile();
        if (mp != NULL) {
            size_t mn;
            kz_emit_boundaries_manifest(mp, source, src, sha, 1);
            fflush(mp);
            fseek(mp, 0, SEEK_SET);
            mn = fread(man_buf, 1, sizeof(man_buf) - 1, mp);
            while (mn > 0 && (man_buf[mn - 1] == '\n' || man_buf[mn - 1] == '\r')) mn--;
            man_buf[mn] = '\0';
            fclose(mp);
        }
    }
    /* Hash deterministic proof digest over source + boundaries + bytecode. */
    {
        char dig_in[8192];
        int dn = snprintf(dig_in, sizeof dig_in, "%s|%s|%s", sha, bc_sha, man_buf);
        kz_sha256_bytes_hex(dig_in, dn > 0 ? (size_t)dn : 0u, proof_sha);
    }
    plen = snprintf(payload, sizeof payload,
                    "{\"schema\":\"kaze-cert-v1\",\"source_sha256\":\"%s\",\"compiler_sha256\":\"%s\",\"bytecode_sha256\":\"%s\",\"proof_sha256\":\"%s\",\"check_ok\":true,\"boundaries\":%s}",
                    sha, compiler_hex, bc_sha, proof_sha, man_buf[0] ? man_buf : "{}");
    if (plen <= 0 || (size_t)plen >= sizeof payload) {
        free(src);
        fprintf(stderr, "E_KAZE_LIMIT: certificate payload exceeds buffer\n");
        return KAZE_EXIT_DIAG;
    }
    fp = fopen(out_path, "w");
    if (!fp) { free(src); fprintf(stderr, "kaze verify: cannot write cert %s\n", out_path); return KAZE_EXIT_USAGE; }
    if (key_hex != NULL && key_hex[0] != '\0') {
        uint8_t seed[32], pk[32], sig[64];
        char pk_hex[65], sig_hex[129];
        if (kz_exp_hex_dec(key_hex, seed, 32) != 0) {
            fclose(fp); free(src);
            fprintf(stderr, "kaze verify: --key expects 64 hex chars (32-byte Ed25519 seed)\n");
            return KAZE_EXIT_USAGE;
        }
        kz_ed_ed25519_public_key(seed, pk);
        kz_ed_ed25519_sign_seed(seed, (const uint8_t *)payload, (size_t)plen, sig);
        kz_exp_hex_enc(pk, 32, pk_hex);
        kz_exp_hex_enc(sig, 64, sig_hex);
        fprintf(fp, "{\"payload\":%s,\"pubkey_hex\":\"%s\",\"signature_hex\":\"%s\"}\n", payload, pk_hex, sig_hex);
    } else {
        fprintf(fp, "{\"payload\":%s}\n", payload);
    }
    fclose(fp);
    free(src);
    return KAZE_EXIT_OK;
}
static int kz_exp_check_cert(const char *source, const char *cert_path) {
    char *src = NULL, *cert = NULL;
    size_t slen = 0, clen = 0;
    char sha[65], csha[65], want_sha[128], pk_hex[128], sig_hex[256];
    const char *ps;
    if (kz_read_once_fd_check(source, &src, &slen, sha) != 0 || src == NULL) {
        free(src); return KAZE_EXIT_DIAG;
    }
    if (kz_read_once_fd_check(cert_path, &cert, &clen, csha) != 0 || cert == NULL) {
        free(src); free(cert);
        fprintf(stderr, "E_KAZE_PKG_CHECKSUM_MISMATCH: cannot read certificate %s\n", cert_path);
        return KAZE_EXIT_DIAG;
    }
    if (kz_exp_json_field(cert, "source_sha256", want_sha, sizeof want_sha) != 0 || strcmp(want_sha, sha) != 0) {
        free(src); free(cert);
        fprintf(stderr, "E_KAZE_PKG_CHECKSUM_MISMATCH: certificate source_sha256 does not match %s\n", source);
        return KAZE_EXIT_DIAG;
    }
    if (kz_exp_json_field(cert, "pubkey_hex", pk_hex, sizeof pk_hex) == 0 &&
        kz_exp_json_field(cert, "signature_hex", sig_hex, sizeof sig_hex) == 0) {
        uint8_t pk[32], sig[64];
        const char *q;
        int depth = 0, in_str = 0, esc = 0;
        const char *pe = NULL;
        ps = strstr(cert, "\"payload\":");
        if (ps != NULL) {
            q = ps + 10;
            while (*q) {
                if (in_str) {
                    if (esc) esc = 0;
                    else if (*q == '\\') esc = 1;
                    else if (*q == '"') in_str = 0;
                } else {
                    if (*q == '"') in_str = 1;
                    else if (*q == '{') depth++;
                    else if (*q == '}') {
                        depth--;
                        if (depth == 0) { pe = q; break; }
                    }
                }
                q++;
            }
        }
        if (!ps || !pe || kz_exp_hex_dec(pk_hex, pk, 32) != 0 || kz_exp_hex_dec(sig_hex, sig, 64) != 0 ||
            !kz_ed_ed25519_verify(pk, (const uint8_t *)(ps + 10), (size_t)((pe + 1) - (ps + 10)), sig)) {
            free(src); free(cert);
            fprintf(stderr, "E_KAZE_PKG_CHECKSUM_MISMATCH: certificate Ed25519 signature invalid\n");
            return KAZE_EXIT_DIAG;
        }
    }
    free(src); free(cert);
    return KAZE_EXIT_OK;
}

static int cmd_verify(int argc, char **argv) {
    const char *source = NULL;
    const char *mode = "report";
    const char *cert_out = NULL;
    const char *cert_key = NULL;
    const char *cert_check = NULL;
    int no_cache = 0;
    char compiler_hex[65];
    char vkey[65];
    int v_ok = 0, v_have = 0;
    const char *store_dir = ".kaze-cache/store";
    int i;
    BundledSource bs;
    char err[2048];
    char *std_dir;
    char *tmpdir;
    char *materialized;
    Buf out;
    int rc;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) mode = "json";
        else if (strcmp(argv[i], "--smt2") == 0) mode = "smt2";
        else if (strcmp(argv[i], "--horn") == 0) mode = "horn";
        else if (strcmp(argv[i], "--proof") == 0) mode = "proof";
        else if (strcmp(argv[i], "--no-cache") == 0 || strcmp(argv[i], "--fresh") == 0) no_cache = 1;
        else if (strcmp(argv[i], "--cert") == 0 && i + 1 < argc) cert_out = argv[++i];
        else if (strncmp(argv[i], "--cert=", 7) == 0) cert_out = argv[i] + 7;
        else if (strcmp(argv[i], "--key") == 0 && i + 1 < argc) cert_key = argv[++i];
        else if (strncmp(argv[i], "--key=", 6) == 0) cert_key = argv[i] + 6;
        else if (strcmp(argv[i], "--verify-cert") == 0 && i + 1 < argc) cert_check = argv[++i];
        else if (strncmp(argv[i], "--verify-cert=", 14) == 0) cert_check = argv[i] + 14;
        else if (strncmp(argv[i], "--mode=", 7) == 0) mode = argv[i] + 7;
        else if (argv[i][0] == '-' && argv[i][1] != 0) {
            fprintf(stderr, "kaze verify: unknown option %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        } else if (source == NULL) source = argv[i];
        else {
            fprintf(stderr, "kaze verify: unexpected argument %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        }
    }
    if (source == NULL) {
        fputs("usage: kaze verify [--no-cache] [--json|--smt2|--horn|--proof] <file.kaze>\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    if (!is_regular(source)) {
        fprintf(stderr, "kaze: no such file: %s\n", source);
        return KAZE_EXIT_USAGE;
    }
    kz_compiler_fingerprint_hex(compiler_hex);
    if (cert_check != NULL) {
        return kz_exp_check_cert(source, cert_check);
    }
    if (cert_out != NULL) {
        return kz_exp_emit_cert(source, cert_out, cert_key, compiler_hex);
    }
    if (!no_cache && kz_store_key_for_file("verify-v1", source, compiler_hex, mode, vkey, &v_ok) == 0) {
        Buf cached_v;
        v_have = 1;
        buf_init(&cached_v);
        if (kz_store_hit_kind(store_dir, vkey, "verify", &cached_v)) {
            if (cached_v.len > 0) fwrite(cached_v.data, 1, cached_v.len, stdout);
            buf_free(&cached_v);
            return KAZE_EXIT_OK;
        }
        buf_free(&cached_v);
    }
#if !KAZE_HAVE_VERIFIER
    {
        char *sib = path_join(g_exe_dir, "kaze-verify");
        if (!is_regular(sib)) {
            fprintf(stderr, "kaze: this build has no embedded verifier and no %s\n", sib);
            free(sib);
            return KAZE_EXIT_USAGE;
        }
        {
            Buf out2;
            char *av[7];
            int n = 0;
            av[n++] = sib;
            av[n++] = (char *)"--arg";
            av[n++] = xasprintf("source=%s", source);
            av[n++] = (char *)"--arg";
            av[n++] = xasprintf("mode=%s", mode);
            av[n] = NULL;
            buf_init(&out2);
            rc = capture_child(av, NULL, &out2);
            fwrite(out2.data, 1, out2.len, stdout);
            buf_free(&out2);
            free(sib);
            return rc == 0 ? KAZE_EXIT_OK : KAZE_EXIT_DIAG;
        }
    }
#endif
    tmpdir = make_temp_dir("kaze-verify-");
    if (tmpdir == NULL) return KAZE_EXIT_USAGE;
    std_dir = find_std_dir();
    bundled_source_init(&bs);
    if (bundle_source(source, &bs, std_dir, err, sizeof err) != 0) {
        fprintf(stderr, "kaze: %s\n", err);
        bundled_source_free(&bs);
        free(std_dir);
        return KAZE_EXIT_DIAG;
    }
    materialized = (bs.bundled == 1) ? materialize_bundle(&bs, tmpdir) : xstrdup(bs.path);
    bundled_source_free(&bs);
    free(std_dir);
    if (materialized == NULL) return KAZE_EXIT_USAGE;
    {
        char *argv2[7];
        char *src_arg = xasprintf("source=%s", materialized);
        char *mode_arg = xasprintf("mode=%s", mode);
        buf_init(&out);
        argv2[0] = (char *)"kaze-verify";
        argv2[1] = (char *)"--arg";
        argv2[2] = src_arg;
        argv2[3] = (char *)"--arg";
        argv2[4] = mode_arg;
        argv2[5] = NULL;
#if KAZE_HAVE_VERIFIER
        rc = capture_entry(ENTRY_VERIFIER, argv2, &out);
#else
        rc = KAZE_EXIT_USAGE;
#endif
        fwrite(out.data ? out.data : "", 1, out.len, stdout);
        free(src_arg);
        free(mode_arg);
    }
    free(materialized);
    if (rc != 0) {
        buf_free(&out);
        return KAZE_EXIT_DIAG;
    }
    if (strcmp(mode, "report") == 0) {
        if (strstr(out.data ? out.data : "", "unproven: 0") == NULL &&
            strstr(out.data ? out.data : "", "unproven:") != NULL) {
            /* A non-zero unproven count is a failed proof obligation. */
            const char *u = strstr(out.data, "unproven:");
            if (u != NULL && strncmp(u + 9, " 0", 2) != 0) {
                buf_free(&out);
                return KAZE_EXIT_DIAG;
            }
        }
        if (strstr(out.data ? out.data : "", "certified routines:") != NULL) {
            const char *c = strstr(out.data, "certified routines:");
            int x = 0, y = 0;
            if (c != NULL && sscanf(c + 19, " %d/%d", &x, &y) == 2 && x < y) {
                buf_free(&out);
                return KAZE_EXIT_DIAG;
            }
        }
    } else if (strcmp(mode, "json") == 0) {
        const char *u = strstr(out.data ? out.data : "", "\"unproven\":");
        if (u != NULL) {
            int n = atoi(u + 11);
            if (n > 0) {
                buf_free(&out);
                return KAZE_EXIT_DIAG;
            }
        }
    }
    if (!no_cache && v_have) {
        kz_store_put_kind(store_dir, vkey, "verify", source, &out);
    }
    buf_free(&out);
    return KAZE_EXIT_OK;
}

/* -- run / build option parsing ------------------------------------ */

static int parse_build_opts(int argc, char **argv, BuildOpts *opts, const char **source,
                            StrVec *rest, int allow_rest) {
    int i;
    int seen_source = 0;
    for (i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            while (i < argc) {
                if (allow_rest) svec_push(rest, argv[i]);
                else {
                    fprintf(stderr, "kaze: unexpected argument %s\n", argv[i]);
                    return KAZE_EXIT_USAGE;
                }
                i++;
            }
            return KAZE_EXIT_OK;
        }
        if (strcmp(a, "--release") == 0) opts->release = 1;
        else if (strcmp(a, "--debug") == 0 || strcmp(a, "-g") == 0) opts->debug = 1;
        else if (strcmp(a, "--asan") == 0) opts->asan = 1;
        else if (strcmp(a, "--cap") == 0 && i + 1 < argc) caps_merge_env(argv[++i]);
        else if (strncmp(a, "--cap=", 6) == 0) caps_merge_env(a + 6);
        else if (strcmp(a, "--strict") == 0) opts->strict = 1;
        else if (strcmp(a, "--sitl") == 0) opts->sitl = 1;
        else if (strcmp(a, "--swarm") == 0) opts->swarm = 1;
        else if (strcmp(a, "--gpu=metal") == 0) opts->metal = 1;
        else if (strcmp(a, "--metal") == 0) opts->metal = 1;
        else if (strcmp(a, "--blas") == 0) opts->blas = 1;
        else if (strcmp(a, "--keep-temps") == 0) g_keep_temps = 1;
        else if (strcmp(a, "--verbose") == 0) g_verbose = 1;
        else if (strncmp(a, "--backend=", 10) == 0) opts->backend = a + 10;
        else if (strncmp(a, "--target=", 9) == 0) opts->target = a + 9;
        else if (strncmp(a, "--cc=", 5) == 0) opts->cc = a + 5;
        else if (strncmp(a, "--gpu=", 6) == 0) opts->gpu = a + 6;
        else if (strcmp(a, "-o") == 0 && i + 1 < argc) opts->output = argv[++i];
        else if (strncmp(a, "-O", 2) == 0 && a[2] >= '0' && a[2] <= '3' && a[3] == 0) {
            opts->release = (a[2] == '3');
            opts->debug = (a[2] == '0');
        } else if (a[0] == '-' && a[1] != 0) {
            if (seen_source && allow_rest) {
                svec_push(rest, a);
            } else {
                fprintf(stderr, "kaze: unknown option %s\n", a);
                return KAZE_EXIT_USAGE;
            }
        } else if (!seen_source) {
            *source = a;
            seen_source = 1;
        } else if (allow_rest) {
            svec_push(rest, a);
        } else {
            fprintf(stderr, "kaze: unexpected argument %s\n", a);
            return KAZE_EXIT_USAGE;
        }
    }
    return *source == NULL ? KAZE_EXIT_USAGE : KAZE_EXIT_OK;
}

static int validate_backend(const char *backend) {
    if (backend == NULL || backend[0] == 0 || strcmp(backend, "c99") == 0 ||
        strcmp(backend, "native") == 0 || strcmp(backend, "kir") == 0) return 1;
    fprintf(stderr, "kaze: unknown backend '%s' (expected c99, native, or kir)\n", backend);
    return 0;
}

#include "kaze_ext_link.inc"

static int build_source_kir(const char *source, const BuildOpts *opts,
                            const char *tmpdir, const char *output) {
    Buf diag, kir_c;
    char *c_path, *rt_dir;
    const char *cc;
    int need_ext = 0, need_ml = 0, need_http = 0, rc = 0;
    StrVec cmd;
    buf_init(&diag);
    rc = compiler_check(source, &diag);
    if (rc != 0 || (diag.data != NULL && strstr(diag.data, "E_KAZE_") != NULL)) {
        if (diag.data != NULL && diag.len > 0) fwrite(diag.data, 1, diag.len, stderr);
        buf_free(&diag);
        return rc != 0 ? rc : KAZE_EXIT_DIAG;
    }
    buf_free(&diag);

    {
        char *argv[5];
        argv[0] = (char *)"kaze";
        argv[1] = (char *)(opts->tests ? "test-c" : "emit-kir-c");
        argv[2] = (char *)source;
        argv[3] = NULL;
        buf_init(&kir_c);
        rc = run_compiler(argv, &kir_c);
    }
    if (rc != 0 || kir_c.data == NULL || kir_c.len == 0 ||
        strncmp(kir_c.data, "E_KAZE_", 7) == 0) {
        if (kir_c.data != NULL && kir_c.len > 0) fwrite(kir_c.data, 1, kir_c.len, stderr);
        buf_free(&kir_c);
        return rc != 0 ? rc : KAZE_EXIT_DIAG;
    }
    if (strstr(kir_c.data, "\"bin_") != NULL ||
        strstr(kir_c.data, "\"bitplane_") != NULL ||
        strstr(kir_c.data, "\"ioq_") != NULL) {
        need_ext = 1;
    }
    if (strstr(kir_c.data, "\"model_") != NULL ||
        strstr(kir_c.data, "\"tensor_") != NULL ||
        strstr(kir_c.data, "\"tape_") != NULL ||
        strstr(kir_c.data, "\"dataset_") != NULL ||
        strstr(kir_c.data, "\"opt_") != NULL ||
        strstr(kir_c.data, "\"grad_") != NULL ||
        strstr(kir_c.data, "\"param_") != NULL ||
        strstr(kir_c.data, "\"safetensors") != NULL ||
        strstr(kir_c.data, "\"save_safetensors\"") != NULL ||
        strstr(kir_c.data, "\"load_safetensors\"") != NULL ||
        strstr(kir_c.data, "\"save_gguf\"") != NULL ||
        strstr(kir_c.data, "\"gguf_") != NULL ||
        strstr(kir_c.data, "\"matmul") != NULL ||
        strstr(kir_c.data, "\"add_bias\"") != NULL ||
        strstr(kir_c.data, "\"softmax\"") != NULL ||
        strstr(kir_c.data, "\"gelu\"") != NULL ||
        strstr(kir_c.data, "\"silu\"") != NULL ||
        strstr(kir_c.data, "\"relu\"") != NULL ||
        strstr(kir_c.data, "\"rms_norm\"") != NULL ||
        strstr(kir_c.data, "\"layer_norm\"") != NULL ||
        strstr(kir_c.data, "\"transpose\"") != NULL ||
        strstr(kir_c.data, "\"zeros") != NULL ||
        strstr(kir_c.data, "\"ones_like\"") != NULL ||
        strstr(kir_c.data, "\"reshape") != NULL ||
        strstr(kir_c.data, "\"sum_rows\"") != NULL ||
        strstr(kir_c.data, "\"step_mask\"") != NULL ||
        strstr(kir_c.data, "\"im2col\"") != NULL ||
        strstr(kir_c.data, "\"col2im\"") != NULL ||
        strstr(kir_c.data, "\"argmax\"") != NULL) {
        need_ml = 1;
    }
    if (strstr(kir_c.data, "\"http_fetch\"") != NULL) {
        need_http = 1;
    }

    c_path = path_join(tmpdir, "program.c");
    if (write_tracked(c_path, kir_c.data, kir_c.len, 0644) != 0) {
        fprintf(stderr, "kaze: cannot write %s: %s\n", c_path, strerror(errno));
        free(c_path);
        buf_free(&kir_c);
        return KAZE_EXIT_TRAP;
    }

    rt_dir = path_join(tmpdir, "rt");
    if (mkdir_p(rt_dir) != 0 ||
        embedded_write_suffix(rt_dir, ".h") != 0 ||
        embedded_write(rt_dir, "kaze_rt.c") != 0 ||
        embedded_write(rt_dir, "kaze_kir_rt.c") != 0) {
        fprintf(stderr, "kaze: cannot materialize KIR runtime headers/sources\n");
        free(rt_dir);
        free(c_path);
        buf_free(&kir_c);
        return KAZE_EXIT_TRAP;
    }
    if (need_ext) {
        if (embedded_write(rt_dir, "kaze_kir_ext.c") != 0 ||
            embedded_write(rt_dir, "kaze_fs.c") != 0 ||
            embedded_write(rt_dir, "kaze_bitfield.c") != 0 ||
            embedded_write(rt_dir, "kaze_ioq.c") != 0) {
            fprintf(stderr, "kaze: cannot materialize KIR extension sources\n");
            free(rt_dir);
            free(c_path);
            buf_free(&kir_c);
            return KAZE_EXIT_TRAP;
        }
    }
    if (need_ml) {
        if (embedded_write(rt_dir, "kaze_kir_ml.c") != 0 ||
            (!need_ext && embedded_write(rt_dir, "kaze_fs.c") != 0)) {
            fprintf(stderr, "kaze: cannot materialize KIR ML bridge\n");
            free(rt_dir);
            free(c_path);
            buf_free(&kir_c);
            return KAZE_EXIT_TRAP;
        }
    }
    if (need_http) {
        if (embedded_write(rt_dir, "kaze_kir_http.c") != 0) {
            fprintf(stderr, "kaze: cannot materialize KIR HTTP bridge\n");
            free(rt_dir);
            free(c_path);
            buf_free(&kir_c);
            return KAZE_EXIT_TRAP;
        }
    }

    {
        KzCliExtSet extset;
        char boot_c[PATH_MAX];
        int ext_rc = ext_prepare(source, kir_c.data, opts, tmpdir, rt_dir, &extset, boot_c, sizeof boot_c);
        buf_free(&kir_c);
        if (ext_rc != 0 && ext_rc != 1) {
            free(rt_dir);
            free(c_path);
            return ext_rc;
        }
        cc = compiler_cc(opts);

        if (getenv("SOURCE_DATE_EPOCH") == NULL) setenv("SOURCE_DATE_EPOCH", "0", 1);
        vec_init(&cmd);
        svec_push(&cmd, cc);
        svec_push(&cmd, "-std=c99");
        if (opts->release) svec_push(&cmd, "-O3");
        else if (opts->debug) svec_push(&cmd, "-O0");
        else svec_push(&cmd, "-O2");
        if (opts->debug) svec_push(&cmd, "-g");
        if (opts->asan) {
            svec_push(&cmd, "-fsanitize=address,undefined");
            svec_push(&cmd, "-fno-omit-frame-pointer");
        }
        if (!is_wasm_target(opts)) {
            svec_push(&cmd, "-fstack-protector-strong");
            svec_push(&cmd, "-fPIE");
            svec_push(&cmd, "-Werror=format-security");
            svec_push(&cmd, "-Werror=implicit-function-declaration");
#if defined(__linux__)
            svec_push(&cmd, "-Wl,-z,relro,-z,now");
#elif defined(__APPLE__)
            if (getenv("SOURCE_DATE_EPOCH") != NULL) svec_push(&cmd, "-Wl,-no_uuid");
#endif
        }
        svec_push(&cmd, "-w");
        svec_push(&cmd, "-I");
        svec_push(&cmd, rt_dir);
        if (need_ext) svec_push(&cmd, "-DKAZE_KIR_HAVE_EXT");
        if (need_ml) svec_push(&cmd, "-DKAZE_KIR_HAVE_ML");
        if (need_http) svec_push(&cmd, "-DKAZE_KIR_HAVE_HTTP");
        if (is_wasm_target(opts)) {
            const char *mem = getenv("KAZE_WASM_MEMORY_BYTES");
            const char *pool = getenv("KAZE_WASM_POOL_BYTES");
            unsigned long long mem_bytes = 64ull * 1024ull * 1024ull;
            unsigned long long pool_bytes = 32ull * 1024ull * 1024ull;
            if (mem != NULL && mem[0] != 0) mem_bytes = strtoull(mem, NULL, 10);
            if (pool != NULL && pool[0] != 0) pool_bytes = strtoull(pool, NULL, 10);
            svec_push(&cmd, "-DKAZE_NO_HEAP");
            svec_push(&cmd, "-DKAZE_WASM");
            svec_push(&cmd, "-DKAZE_USE_DOUBLE");
            svec_push(&cmd, "-DKAZE_NO_SIGNALS");
            svec_push(&cmd, "-D_POSIX_C_SOURCE=200809L");
            svec_push(&cmd, "-sSTANDALONE_WASM=1");
            svec_push(&cmd, "-sALLOW_MEMORY_GROWTH=0");
            svec_push(&cmd, "-sERROR_ON_UNDEFINED_SYMBOLS=1");
            vec_push_owned(&cmd, xasprintf("-sINITIAL_MEMORY=%llu", mem_bytes));
            svec_push(&cmd, "-sSTACK_SIZE=1048576");
            vec_push_owned(&cmd, xasprintf("-DKAZE_STATIC_POOL_BYTES=%llu", pool_bytes));
        }
        svec_push(&cmd, c_path);
        {
            char *p = path_join(rt_dir, "kaze_kir_rt.c");
            vec_push_owned(&cmd, p);
            p = path_join(rt_dir, "kaze_rt.c");
            vec_push_owned(&cmd, p);
            if (is_wasm_target(opts)) {
                if (embedded_write(rt_dir, "kaze_wasm.c") != 0) {
                    fprintf(stderr, "kaze: cannot materialize wasm runtime\n");
                    free(rt_dir);
                    free(c_path);
                    return KAZE_EXIT_TRAP;
                }
                vec_push_owned(&cmd, path_join(rt_dir, "kaze_wasm.c"));
            }
            if (need_ext) {
                vec_push_owned(&cmd, path_join(rt_dir, "kaze_kir_ext.c"));
                vec_push_owned(&cmd, path_join(rt_dir, "kaze_fs.c"));
                vec_push_owned(&cmd, path_join(rt_dir, "kaze_bitfield.c"));
                vec_push_owned(&cmd, path_join(rt_dir, "kaze_ioq.c"));
            }
            if (need_ml) {
                vec_push_owned(&cmd, path_join(rt_dir, "kaze_kir_ml.c"));
                if (!need_ext) vec_push_owned(&cmd, path_join(rt_dir, "kaze_fs.c"));
            }
            if (need_http) {
                vec_push_owned(&cmd, path_join(rt_dir, "kaze_kir_http.c"));
            }
        }
        if (ext_rc == 1) ext_append_compile(&cmd, &extset, rt_dir, boot_c);
        if (need_ml) {
            char *libdir = find_lib_dir();
            char *tensor_a = libdir != NULL ? path_join(libdir, "libkaze_tensor.a") : NULL;
            if (tensor_a != NULL && is_regular(tensor_a)) {
                vec_push_owned(&cmd, tensor_a);
            } else {
                free(tensor_a);
                if (embedded_write(rt_dir, "kaze_tensor.c") == 0 &&
                    embedded_write(rt_dir, "kaze_quant.c") == 0 &&
                    embedded_write(rt_dir, "kaze_gguf.c") == 0 &&
                    embedded_write(rt_dir, "kaze_llama.c") == 0 &&
                    embedded_write(rt_dir, "kaze_tokenizer.c") == 0 &&
                    embedded_write(rt_dir, "kaze_autograd.c") == 0 &&
                    embedded_write(rt_dir, "kaze_gemm_avx2.c") == 0 &&
                    embedded_write(rt_dir, "kaze_gpu.c") == 0 &&
                    embedded_write(rt_dir, "kaze_wgpu.c") == 0 &&
                    embedded_write(rt_dir, "kaze_vulkan.c") == 0 &&
                    embedded_write(rt_dir, "kaze_image.c") == 0 &&
                    embedded_write(rt_dir, "kaze_dataset.c") == 0 &&
                    embedded_write(rt_dir, "kaze_safetensors.c") == 0) {
                    vec_push_owned(&cmd, path_join(rt_dir, "kaze_tensor.c"));
                    vec_push_owned(&cmd, path_join(rt_dir, "kaze_quant.c"));
                    vec_push_owned(&cmd, path_join(rt_dir, "kaze_gguf.c"));
                    vec_push_owned(&cmd, path_join(rt_dir, "kaze_llama.c"));
                    vec_push_owned(&cmd, path_join(rt_dir, "kaze_tokenizer.c"));
                    vec_push_owned(&cmd, path_join(rt_dir, "kaze_autograd.c"));
                    vec_push_owned(&cmd, path_join(rt_dir, "kaze_gemm_avx2.c"));
                    vec_push_owned(&cmd, path_join(rt_dir, "kaze_gpu.c"));
                    vec_push_owned(&cmd, path_join(rt_dir, "kaze_wgpu.c"));
                    vec_push_owned(&cmd, path_join(rt_dir, "kaze_vulkan.c"));
                    vec_push_owned(&cmd, path_join(rt_dir, "kaze_image.c"));
                    vec_push_owned(&cmd, path_join(rt_dir, "kaze_dataset.c"));
                    vec_push_owned(&cmd, path_join(rt_dir, "kaze_safetensors.c"));
                }
            }
            free(libdir);
            svec_push(&cmd, "-pthread");
        }
        if (need_http) svec_push(&cmd, "-lcurl");
        if (need_ext && !need_ml && !is_wasm_target(opts)) svec_push(&cmd, "-pthread");
        if (ext_rc == 1) ext_append_link(&cmd, &extset);
        svec_push(&cmd, "-lm");
        svec_push(&cmd, "-o");
        svec_push(&cmd, output);
        vec_push_owned(&cmd, NULL);
        rc = run_child(cmd.items);
        vec_free(&cmd);
        free(rt_dir);
        free(c_path);
        return rc;
    }
}

static int validate_target(const BuildOpts *opts) {
    const char *target = opts->target;
    if (target == NULL || target[0] == 0 || strcmp(target, "native") == 0) return 1;
    if (strcmp(target, "wasm32") == 0 || strncmp(target, "wasm32-", 7) == 0) {
        if (opts->backend == NULL || strcmp(opts->backend, "c99") == 0) return 1;
        fprintf(stderr, "kaze: --target=%s requires the c99 backend (native cannot emit wasm)\n",
                target);
        return 0;
    }
    if (strcmp(target, "arm64_apple") == 0 || strcmp(target, "arm64") == 0 ||
        strcmp(target, "amd64_sysv") == 0 || strcmp(target, "amd64_apple") == 0 ||
        strcmp(target, "rv64") == 0) {
        if (opts->backend != NULL && strcmp(opts->backend, "native") == 0) return 1;
        fprintf(stderr, "kaze: --target=%s requires --backend=native (c99 uses the host C compiler target)\n",
                target);
        return 0;
    }
    fprintf(stderr,
            "kaze: unknown target '%s' (supported: native, wasm32, arm64_apple, arm64, amd64_sysv, amd64_apple, rv64)\n",
            target);
    return 0;
}

/* The native host is a sibling of the unified CLI (or KAZE_NATIVE_BIN).
 * It owns QBE, `as` and `ld`; this file only forwards the command. */
static char *native_tool_path(void) {
    const char *env = getenv("KAZE_NATIVE_BIN");
    if (env != NULL && env[0] != 0) return xstrdup(env);
    if (g_exe_dir != NULL) {
        char *cand = path_join(g_exe_dir, "kaze-native");
        if (access(cand, X_OK) == 0) return cand;
        free(cand);
    }
    return xstrdup("kaze-native");
}

static int run_native_tool(const char *mode, const char *source, const StrVec *rest,
                           const BuildOpts *opts, const char *output) {
    char *tool = native_tool_path();
    char *target_flag = NULL;
    size_t cap = 8 + (rest != NULL ? rest->len : 0);
    char **av = (char **)xmalloc(cap * sizeof *av);
    size_t n = 0;
    const char *target = opts->target;
    int rc;
    av[n++] = tool;
    av[n++] = (char *)mode;
    av[n++] = (char *)source;
    if (output != NULL) {
        av[n++] = (char *)"-o";
        av[n++] = (char *)output;
    }
    if (target != NULL && target[0] != 0 && strcmp(target, "native") != 0) {
        target_flag = xasprintf("--target=%s", target);
        av[n++] = target_flag;
    }
    if (rest != NULL) {
        size_t i;
        for (i = 0; i < rest->len && n + 2 < cap; i++) av[n++] = rest->items[i];
    }
    av[n] = NULL;
    if (g_verbose) {
        size_t i;
        fputs("kaze: command:", stderr);
        for (i = 0; av[i] != NULL; i++) fprintf(stderr, " %s", av[i]);
        fputc('\n', stderr);
    }
    rc = run_child(av);
    if (rc == 127) {
        fprintf(stderr, "E_KAZE_BACKEND_UNSUPPORTED: cannot find %s\n", tool);
        rc = KAZE_EXIT_DIAG;
    }
    free(target_flag);
    free(av);
    free(tool);
    return rc;
}

static int run_child_timeout(char *const argv[], int timeout_sec) {
    pid_t pid;
    int waited = 0;
    if (timeout_sec <= 0) return run_child(argv);
    fflush(NULL);
    pid = fork();
    if (pid < 0) return KAZE_EXIT_TRAP;
    if (pid == 0) {
        execvp(argv[0], argv);
        fprintf(stderr, "kaze: cannot run %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    while (waited < timeout_sec * 10) {
        int status = 0;
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            if (WIFEXITED(status)) return WEXITSTATUS(status);
            if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
            return KAZE_EXIT_TRAP;
        }
        poll(NULL, 0, 100);
        waited++;
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return 124;
}

static int cmd_run(int argc, char **argv) {
    BuildOpts opts;
    const char *source = NULL;
    StrVec rest;
    char *tmpdir;
    char *output;
    int rc;
    int timeout_sec = 0;
    const char *require_cert = NULL;
    const char *record_trace = NULL;
    const char *replay_trace = NULL;
    char **filtered = NULL;
    int filtered_n = 0;
    int i;
    filtered = (char **)calloc((size_t)argc + 1u, sizeof(char *));
    if (filtered == NULL) return KAZE_EXIT_TRAP;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            timeout_sec = atoi(argv[++i]);
            continue;
        }
        if (strncmp(argv[i], "--timeout=", 10) == 0) {
            timeout_sec = atoi(argv[i] + 10);
            continue;
        }
        if (strcmp(argv[i], "--require-cert") == 0 && i + 1 < argc) {
            require_cert = argv[++i];
            continue;
        }
        if (strncmp(argv[i], "--require-cert=", 15) == 0) {
            require_cert = argv[i] + 15;
            continue;
        }
        if (strcmp(argv[i], "--record") == 0 && i + 1 < argc) {
            record_trace = argv[++i];
            continue;
        }
        if (strncmp(argv[i], "--record=", 9) == 0) {
            record_trace = argv[i] + 9;
            continue;
        }
        if (strcmp(argv[i], "--replay") == 0 && i + 1 < argc) {
            replay_trace = argv[++i];
            continue;
        }
        if (strncmp(argv[i], "--replay=", 9) == 0) {
            replay_trace = argv[i] + 9;
            continue;
        }
        filtered[filtered_n++] = argv[i];
    }
    argc = filtered_n;
    argv = filtered;
    build_opts_init(&opts);
    vec_init(&rest);
    if (parse_build_opts(argc, argv, &opts, &source, &rest, 1) != KAZE_EXIT_OK) {
        vec_free(&rest);
        free(filtered);
        return KAZE_EXIT_USAGE;
    }
    if (!is_regular(source)) {
        fprintf(stderr, "kaze: no such file: %s\n", source);
        vec_free(&rest);
        free(filtered);
        return KAZE_EXIT_USAGE;
    }
    if (require_cert != NULL) {
        int crc = kz_exp_check_cert(source, require_cert);
        if (crc != KAZE_EXIT_OK) {
            vec_free(&rest);
            free(filtered);
            return crc;
        }
    }
    if (!validate_backend(opts.backend) || !validate_target(&opts)) {
        vec_free(&rest);
        free(filtered);
        return KAZE_EXIT_USAGE;
    }
    if (is_wasm_target(&opts)) {
        fprintf(stderr, "kaze: run --target=wasm32 is not supported; "
                        "use 'kaze build --target=wasm32' and a WASI runner\n");
        vec_free(&rest);
        free(filtered);
        return KAZE_EXIT_USAGE;
    }
    if (opts.backend != NULL && strcmp(opts.backend, "native") == 0) {
        if (upfront_refusal(source, "native", opts.target)) {
            vec_free(&rest);
            free(filtered);
            return KAZE_EXIT_DIAG;
        }
        {
            char caps[256];
            ext_collect_caps_from_source(source, caps, sizeof caps);
            if (caps[0]) caps_merge_env(caps);
        }
        rc = run_native_tool("run", source, &rest, &opts, NULL);
        vec_free(&rest);
        free(filtered);
        return rc;
    }
    tmpdir = make_temp_dir("kaze-run-");
    if (tmpdir == NULL) {
        vec_free(&rest);
        free(filtered);
        return KAZE_EXIT_USAGE;
    }
    output = xasprintf("%s/program", tmpdir);
    track_path(output);
    if (!is_wasm_target(&opts) && !opts.sitl && !opts.swarm && !opts.metal && !opts.blas) {
        rc = build_source_kir(source, &opts, tmpdir, output);
    } else {
        rc = build_source(source, &opts, tmpdir, output);
    }
    if (rc != 0) {
        free(output);
        vec_free(&rest);
        free(filtered);
        if (g_keep_temps) fprintf(stderr, "kaze: temporary files: %s\n", tmpdir);
        return rc;
    }
    if (record_trace != NULL) setenv("KAZE_RECORD_TRACE", record_trace, 1);
    if (replay_trace != NULL) setenv("KAZE_REPLAY_TRACE", replay_trace, 1);
    {
        StrVec run;
        size_t i;
        vec_init(&run);
        svec_push(&run, output);
        for (i = 0; i < rest.len; i++) svec_push(&run, rest.items[i]);
        vec_push_owned(&run, NULL);
        if (g_verbose) {
            size_t k;
            fputs("kaze: exec:", stderr);
            for (k = 0; run.items[k] != NULL; k++) fprintf(stderr, " [%s]", run.items[k]);
            fputc('\n', stderr);
        }
        {
            char caps[256];
            ext_collect_caps_from_source(source, caps, sizeof caps);
            if (caps[0]) caps_merge_env(caps);
        }
        rc = run_child_timeout(run.items, timeout_sec);
        vec_free(&run);
    }
    if (g_keep_temps) fprintf(stderr, "kaze: temporary files: %s\n", tmpdir);
    free(output);
    vec_free(&rest);
    free(filtered);
    return rc;
}

static int cmd_build(int argc, char **argv) {
    BuildOpts opts;
    const char *source = NULL;
    StrVec rest;
    char *tmpdir;
    char *output;
    int rc;
    build_opts_init(&opts);
    vec_init(&rest);
    if (parse_build_opts(argc, argv, &opts, &source, &rest, 0) != KAZE_EXIT_OK) {
        vec_free(&rest);
        return KAZE_EXIT_USAGE;
    }
    if (!is_regular(source)) {
        fprintf(stderr, "kaze: no such file: %s\n", source);
        vec_free(&rest);
        return KAZE_EXIT_USAGE;
    }
    if (!validate_backend(opts.backend) || !validate_target(&opts)) {
        vec_free(&rest);
        return KAZE_EXIT_USAGE;
    }
    tmpdir = make_temp_dir("kaze-build-");
    if (tmpdir == NULL) {
        vec_free(&rest);
        return KAZE_EXIT_USAGE;
    }
    output = opts.output ? xstrdup(opts.output) : default_output_name(source);
    if (opts.output == NULL && is_wasm_target(&opts)) {
        char *with_ext = xasprintf("%s.wasm", output);
        free(output);
        output = with_ext;
    }
    {
        char *dir = path_dirname(output);
        if (mkdir_p(dir) != 0) {
            fprintf(stderr, "kaze: cannot create output directory %s\n", dir);
            free(dir);
            free(output);
            vec_free(&rest);
            return KAZE_EXIT_USAGE;
        }
        free(dir);
    }
    if (opts.backend != NULL && strcmp(opts.backend, "native") == 0) {
        if (upfront_refusal(source, "native", opts.target)) {
            free(output);
            vec_free(&rest);
            return KAZE_EXIT_DIAG;
        }
        rc = run_native_tool("build", source, NULL, &opts, output);
        if (rc == 0) printf("kaze: built %s\n", output);
        if (g_keep_temps) fprintf(stderr, "kaze: temporary files: %s\n", tmpdir);
        free(output);
        vec_free(&rest);
        return rc;
    }
    if (!is_wasm_target(&opts) && !opts.sitl && !opts.swarm && !opts.metal && !opts.blas) {
        rc = build_source_kir(source, &opts, tmpdir, output);
        if (rc == 0) printf("kaze: built %s\n", output);
        if (g_keep_temps) fprintf(stderr, "kaze: temporary files: %s\n", tmpdir);
        free(output);
        vec_free(&rest);
        return rc;
    }
    if (is_wasm_target(&opts) && ext_refuse_wasm(source, &opts)) {
        free(output);
        vec_free(&rest);
        return KAZE_EXIT_DIAG;
    }
    if (is_wasm_target(&opts) && upfront_refusal(source, "c99", "wasm32")) {
        free(output);
        vec_free(&rest);
        return KAZE_EXIT_DIAG;
    }
    if (is_wasm_target(&opts) && ext_has_packages(source) &&
        !opts.sitl && !opts.swarm && !opts.metal && !opts.blas) {
        rc = build_source_kir(source, &opts, tmpdir, output);
        if (rc == 0) printf("kaze: built %s\n", output);
        if (g_keep_temps) fprintf(stderr, "kaze: temporary files: %s\n", tmpdir);
        free(output);
        vec_free(&rest);
        return rc;
    }
    {
        BuildStats stats;
        rc = build_source_ex(source, &opts, tmpdir, output, 1, &stats);
        if (rc == 0) {
            if (stats.used_cache) {
                printf("kaze: built %s (%d module%s, %d compiled, %d cached)\n",
                       output, stats.nmods, stats.nmods == 1 ? "" : "s",
                       stats.compiled, stats.cached);
            } else {
                printf("kaze: built %s\n", output);
            }
        }
    }
    if (g_keep_temps) fprintf(stderr, "kaze: temporary files: %s\n", tmpdir);
    free(output);
    vec_free(&rest);
    return rc;
}

/* ── B1: Content-addressed test store (.kaze-cache/store) ─────────────── */

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    unsigned char buf[64];
    size_t buflen;
} KzSha256;

static const uint32_t kz_sha256_k[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};

static uint32_t kz_rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static void kz_sha256_block(KzSha256 *ctx, const unsigned char b[64]) {
    uint32_t w[64], a, bv, c, d, e, f, g, h, t1, t2;
    int i;
    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16) |
               ((uint32_t)b[i * 4 + 2] << 8) | ((uint32_t)b[i * 4 + 3]);
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = kz_rotr32(w[i - 15], 7) ^ kz_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = kz_rotr32(w[i - 2], 17) ^ kz_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = ctx->state[0]; bv = ctx->state[1]; c = ctx->state[2]; d = ctx->state[3];
    e = ctx->state[4]; f = ctx->state[5]; g = ctx->state[6]; h = ctx->state[7];
    for (i = 0; i < 64; i++) {
        uint32_t s1 = kz_rotr32(e, 6) ^ kz_rotr32(e, 11) ^ kz_rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t s0 = kz_rotr32(a, 2) ^ kz_rotr32(a, 13) ^ kz_rotr32(a, 22);
        uint32_t maj = (a & bv) ^ (a & c) ^ (bv & c);
        t1 = h + s1 + ch + kz_sha256_k[i] + w[i];
        t2 = s0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = bv; bv = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += bv; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void kz_sha256_init(KzSha256 *ctx) {
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->bitlen = 0;
    ctx->buflen = 0;
}

static void kz_sha256_update(KzSha256 *ctx, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    while (len > 0) {
        size_t take = 64 - ctx->buflen;
        if (take > len) take = len;
        memcpy(ctx->buf + ctx->buflen, p, take);
        ctx->buflen += take;
        p += take;
        len -= take;
        if (ctx->buflen == 64) {
            kz_sha256_block(ctx, ctx->buf);
            ctx->bitlen += 512;
            ctx->buflen = 0;
        }
    }
}

static void kz_sha256_final_hex(KzSha256 *ctx, char out[65]) {
    static const char hex[] = "0123456789abcdef";
    uint64_t total = ctx->bitlen + (uint64_t)ctx->buflen * 8u;
    int i;
    ctx->buf[ctx->buflen++] = 0x80;
    if (ctx->buflen > 56) {
        while (ctx->buflen < 64) ctx->buf[ctx->buflen++] = 0;
        kz_sha256_block(ctx, ctx->buf);
        ctx->buflen = 0;
    }
    while (ctx->buflen < 56) ctx->buf[ctx->buflen++] = 0;
    for (i = 0; i < 8; i++) {
        ctx->buf[56 + i] = (unsigned char)((total >> (56 - i * 8)) & 0xffu);
    }
    kz_sha256_block(ctx, ctx->buf);
    for (i = 0; i < 8; i++) {
        uint32_t v = ctx->state[i];
        out[i * 8 + 0] = hex[(v >> 28) & 15u];
        out[i * 8 + 1] = hex[(v >> 24) & 15u];
        out[i * 8 + 2] = hex[(v >> 20) & 15u];
        out[i * 8 + 3] = hex[(v >> 16) & 15u];
        out[i * 8 + 4] = hex[(v >> 12) & 15u];
        out[i * 8 + 5] = hex[(v >> 8) & 15u];
        out[i * 8 + 6] = hex[(v >> 4) & 15u];
        out[i * 8 + 7] = hex[v & 15u];
    }
    out[64] = '\0';
}

static void kz_sha256_str(KzSha256 *ctx, const char *s) {
    if (s == NULL) s = "";
    kz_sha256_update(ctx, s, strlen(s) + 1);
}

static void kz_sha256_bytes_hex(const void *data, size_t len, char out_hex[65]) {
    KzSha256 sha;
    kz_sha256_init(&sha);
    if (data != NULL && len > 0) kz_sha256_update(&sha, data, len);
    kz_sha256_final_hex(&sha, out_hex);
}

static int kz_test_is_impure_text(const char *src) {
    static const char *const impure[] = {
        "http", "drone", "device", "sensor", "swarm", "browser",
        "sitl", "regs", "serial", "can", "gpio", "pwm", NULL
    };
    const char *p = src;
    if (src == NULL) return 0;
    if (strstr(src, "# impure") != NULL || strstr(src, "# live") != NULL) return 1;
    while ((p = strstr(p, "needs:")) != NULL) {
        const char *line_end = strchr(p, '\n');
        size_t n = line_end ? (size_t)(line_end - p) : strlen(p);
        int i;
        for (i = 0; impure[i] != NULL; i++) {
            const char *kw = impure[i];
            size_t kl = strlen(kw);
            const char *q = p + 6;
            while ((size_t)(q - p) + kl <= n) {
                const char *hit = strstr(q, kw);
                if (hit == NULL || (size_t)(hit - p) + kl > n) break;
                {
                    int left_ok = (hit == p + 6) || !(isalnum((unsigned char)hit[-1]) || hit[-1] == '_');
                    int right_ok = ((size_t)(hit - p) + kl == n) || !(isalnum((unsigned char)hit[kl]) || hit[kl] == '_');
                    if (left_ok && right_ok) return 1;
                }
                q = hit + 1;
            }
        }
        p += 6;
    }
    return 0;
}

static int kz_svec_has(const StrVec *v, const char *s) {
    size_t i;
    for (i = 0; i < v->len; i++) {
        if (strcmp(v->items[i], s) == 0) return 1;
    }
    return 0;
}

static int kz_str_cmp_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static void kz_collect_test_deps(const char *path, StrVec *visited, int *impure_out, int depth) {
    Buf b;
    const char *p;
    char *dir;
    if (path == NULL || depth > 16 || visited->len >= 128) return;
    if (kz_svec_has(visited, path)) return;
    buf_init(&b);
    if (read_file(path, &b) != 0 || b.data == NULL) {
        buf_free(&b);
        return;
    }
    svec_push(visited, xstrdup(path));
    if (kz_test_is_impure_text(b.data)) *impure_out = 1;
    dir = path_dirname(path);
    p = b.data;
    while (*p != '\0') {
        const char *eol = strchr(p, '\n');
        const char *ls = p;
        while (*ls == ' ' || *ls == '\t') ls++;
        if (strncmp(ls, "use ", 4) == 0) {
            const char *q1 = strchr(ls, '"');
            const char *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
            if (q1 != NULL && q2 != NULL && (!eol || q2 < eol) && q2 > q1 + 1) {
                size_t sl = (size_t)(q2 - (q1 + 1));
                char *spec = (char *)xmalloc(sl + 1);
                char *cand;
                memcpy(spec, q1 + 1, sl);
                spec[sl] = '\0';
                if (spec[0] == '/') cand = xstrdup(spec);
                else cand = path_join(dir, spec);
                if (is_regular(cand)) {
                    kz_collect_test_deps(cand, visited, impure_out, depth + 1);
                } else if (spec[0] != '/') {
                    char *alt = xasprintf("lib/%s", spec);
                    if (is_regular(alt)) kz_collect_test_deps(alt, visited, impure_out, depth + 1);
                    free(alt);
                }
                free(spec);
                free(cand);
            }
        }
        if (eol == NULL) break;
        p = eol + 1;
    }
    free(dir);
    buf_free(&b);
}

/* Hash Kaze source after stripping # comments outside string literals and
 * trailing whitespace per line so comment-only edits hit .kaze-cache/store. */
static void kz_sha256_normalized_kaze(KzSha256 *sha, const char *data, size_t len) {
    size_t i = 0;
    while (i < len) {
        size_t start = i, end;
        int in_str = 0, esc = 0;
        while (i < len && data[i] != '\n') i++;
        end = i;
        if (end > start && data[end - 1] == '\r') end--;
        {
            size_t j, code_end = end;
            for (j = start; j < end; j++) {
                char c = data[j];
                if (in_str) {
                    if (esc) esc = 0;
                    else if (c == '\\') esc = 1;
                    else if (c == '"') in_str = 0;
                } else {
                    if (c == '"') in_str = 1;
                    else if (c == '#') { code_end = j; break; }
                }
            }
            while (code_end > start && (data[code_end - 1] == ' ' || data[code_end - 1] == '\t')) code_end--;
            if (code_end > start) {
                kz_sha256_update(sha, data + start, code_end - start);
                kz_sha256_update(sha, "\n", 1);
            }
        }
        if (i < len && data[i] == '\n') i++;
    }
}

static void kz_compiler_fingerprint_hex(char out_hex[65]) {
    KzSha256 csha;
    kz_sha256_init(&csha);
    if (g_self_path != NULL && is_regular(g_self_path)) {
        Buf self_b;
        buf_init(&self_b);
        if (read_file(g_self_path, &self_b) == 0 && self_b.data != NULL) {
            kz_sha256_update(&csha, self_b.data, self_b.len);
        } else {
            kz_sha256_str(&csha, KAZE_VERSION);
        }
        buf_free(&self_b);
    } else {
        kz_sha256_str(&csha, KAZE_VERSION);
    }
    kz_sha256_final_hex(&csha, out_hex);
}

static int kz_store_key_for_file(const char *kind, const char *file, const char *compiler_hex,
                                 const char *flags, char out_hex[65], int *cacheable_out) {
    StrVec deps;
    int impure = 0;
    size_t i;
    KzSha256 sha;
    vec_init(&deps);
    kz_collect_test_deps(file, &deps, &impure, 0);
    if (deps.len == 0) {
        vec_free(&deps);
        return -1;
    }
    if (deps.len > 1) qsort(deps.items, deps.len, sizeof(char *), kz_str_cmp_ptr);
    kz_sha256_init(&sha);
    kz_sha256_str(&sha, kind ? kind : "kaze-store-v1");
    kz_sha256_str(&sha, compiler_hex);
    kz_sha256_str(&sha, flags ? flags : "");
    kz_sha256_str(&sha, file);
    /* Include kaze.lock if present for hermetic package cache invalidation. */
    if (is_regular("kaze.lock")) {
        Buf lb;
        buf_init(&lb);
        if (read_file("kaze.lock", &lb) == 0 && lb.data != NULL) {
            kz_sha256_str(&sha, "kaze.lock");
            kz_sha256_update(&sha, lb.data, lb.len);
        }
        buf_free(&lb);
    }
    for (i = 0; i < deps.len; i++) {
        Buf b;
        buf_init(&b);
        kz_sha256_str(&sha, deps.items[i]);
        if (read_file(deps.items[i], &b) == 0 && b.data != NULL) {
            kz_sha256_normalized_kaze(&sha, b.data, b.len);
        }
        buf_free(&b);
    }
    kz_sha256_final_hex(&sha, out_hex);
    vec_free(&deps);
    *cacheable_out = (!impure || getenv("KAZE_CACHE_IMPURE") != NULL) ? 1 : 0;
    return 0;
}

static int kz_store_hit_kind(const char *store_dir, const char *key_hex, const char *kind, Buf *cached_out) {
    char *path = xasprintf("%s/%s.json", store_dir, key_hex);
    Buf b;
    int hit = 0;
    char k_needle[128], kind_needle[64];
    buf_init(&b);
    if (read_file(path, &b) == 0 && b.data != NULL && b.len > 20 && b.len < 131072) {
        snprintf(k_needle, sizeof k_needle, "\"key\":\"%s\"", key_hex);
        snprintf(kind_needle, sizeof kind_needle, "\"kind\":\"%s\"", kind ? kind : "test");
        if (b.data[0] == '{' &&
            b.data[b.len - 1] == '}' &&
            strstr(b.data, "\"schema\":2") != NULL &&
            strstr(b.data, k_needle) != NULL &&
            strstr(b.data, kind_needle) != NULL &&
            strstr(b.data, "\"status\":\"PASS\"") != NULL) {
            hit = 1;
            if (cached_out != NULL) {
                const char *dp = strstr(b.data, "\"data\":\"");
                if (dp != NULL) {
                    dp += 8;
                    while (*dp != '\0' && *dp != '"') {
                        if (*dp == '\\' && dp[1] != '\0') {
                            dp++;
                            if (*dp == 'n') buf_appendc(cached_out, '\n');
                            else if (*dp == 'r') buf_appendc(cached_out, '\r');
                            else if (*dp == 't') buf_appendc(cached_out, '\t');
                            else buf_appendc(cached_out, *dp);
                        } else {
                            buf_appendc(cached_out, *dp);
                        }
                        dp++;
                    }
                }
            }
        }
    }
    buf_free(&b);
    free(path);
    return hit;
}

static void kz_store_put_kind(const char *store_dir, const char *key_hex, const char *kind,
                              const char *file, const Buf *out_buf) {
    Buf esc;
    char *path, *tmp_path, *json;
    size_t i;
    if (mkdir_p(store_dir) != 0) return;
    buf_init(&esc);
    if (out_buf != NULL && out_buf->data != NULL && out_buf->len > 0 && out_buf->len < 65536) {
        for (i = 0; i < out_buf->len; i++) {
            unsigned char c = (unsigned char)out_buf->data[i];
            if (c == '\\') buf_append(&esc, "\\\\", 2);
            else if (c == '"') buf_append(&esc, "\\\"", 2);
            else if (c == '\n') buf_append(&esc, "\\n", 2);
            else if (c == '\r') buf_append(&esc, "\\r", 2);
            else if (c == '\t') buf_append(&esc, "\\t", 2);
            else if (c >= 32) buf_appendc(&esc, (char)c);
        }
    }
    path = xasprintf("%s/%s.json", store_dir, key_hex);
    tmp_path = xasprintf("%s/%s.json.tmp.%ld", store_dir, key_hex, (long)getpid());
    json = xasprintf("{\"schema\":2,\"kind\":\"%s\",\"key\":\"%s\",\"file\":\"%s\",\"status\":\"PASS\",\"data\":\"%s\"}",
                     kind ? kind : "test", key_hex, file ? file : "", esc.data ? esc.data : "");
    if (write_tracked(tmp_path, json, strlen(json), 0644) == 0) {
        if (rename(tmp_path, path) != 0) remove(tmp_path);
    }
    free(json);
    free(tmp_path);
    free(path);
    buf_free(&esc);
}

static void kz_emit_routines_json(FILE *fp, const char *file) {
    Buf b;
    const char *p;
    int first_r = 1;
    buf_init(&b);
    fputc('[', fp);
    if (read_file(file, &b) == 0 && b.data != NULL) {
        p = b.data;
        while (*p != '\0') {
            const char *eol = strchr(p, '\n');
            const char *ls = p;
            if (strncmp(ls, "pub ", 4) == 0) ls += 4;
            if (strncmp(ls, "action ", 7) == 0 || strncmp(ls, "check ", 6) == 0 ||
                strncmp(ls, "filter ", 7) == 0 || strncmp(ls, "fiber ", 6) == 0) {
                const char *np = strchr(ls, ' ');
                if (np != NULL) {
                    const char *ne;
                    char rname[128];
                    size_t nl = 0;
                    const char *q;
                    int first_n = 1, first_f = 1;
                    char needs_buf[512];
                    char fails_buf[512];
                    needs_buf[0] = 0; fails_buf[0] = 0;
                    np++;
                    ne = np;
                    while (*ne != '\0' && (isalnum((unsigned char)*ne) || *ne == '_')) ne++;
                    nl = (size_t)(ne - np);
                    if (nl >= sizeof rname) nl = sizeof rname - 1;
                    memcpy(rname, np, nl); rname[nl] = 0;
                    q = eol ? eol + 1 : "";
                    while (*q != '\0' && (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')) {
                        const char *qe = strchr(q, '\n');
                        const char *ql = q;
                        while (*ql == ' ' || *ql == '\t') ql++;
                        if (*ql == '\n' || *ql == '\r' || *ql == '#') {
                            if (!qe) break;
                            q = qe + 1;
                            continue;
                        }
                        if (strncmp(ql, "needs:", 6) == 0) {
                            const char *x = ql + 6;
                            size_t ln = qe ? (size_t)(qe - x) : strlen(x);
                            char tmp[256];
                            if (ln >= sizeof tmp) ln = sizeof tmp - 1;
                            memcpy(tmp, x, ln); tmp[ln] = 0;
                            {
                                char *tok = strtok(tmp, ", \t\r");
                                while (tok) {
                                    if (!first_n) strncat(needs_buf, ",", sizeof needs_buf - strlen(needs_buf) - 1);
                                    strncat(needs_buf, tok, sizeof needs_buf - strlen(needs_buf) - 1);
                                    first_n = 0;
                                    tok = strtok(NULL, ", \t\r");
                                }
                            }
                        } else if (strncmp(ql, "fails:", 6) == 0) {
                            const char *x = ql + 6;
                            size_t ln = qe ? (size_t)(qe - x) : strlen(x);
                            char tmp[256];
                            if (ln >= sizeof tmp) ln = sizeof tmp - 1;
                            memcpy(tmp, x, ln); tmp[ln] = 0;
                            {
                                char *tok = strtok(tmp, ", \t\r");
                                while (tok) {
                                    if (strcmp(tok, "[]") != 0) {
                                        if (!first_f) strncat(fails_buf, ",", sizeof fails_buf - strlen(fails_buf) - 1);
                                        strncat(fails_buf, tok, sizeof fails_buf - strlen(fails_buf) - 1);
                                        first_f = 0;
                                    }
                                    tok = strtok(NULL, ", \t\r");
                                }
                            }
                        } else if (strncmp(ql, "requires", 8) == 0 || strncmp(ql, "ensures", 7) == 0 ||
                                   strncmp(ql, "require", 7) == 0 || strncmp(ql, "ensure", 6) == 0 ||
                                   strncmp(ql, "recursion", 9) == 0 || strncmp(ql, "fuel", 4) == 0) {
                            /* keep scanning contract header */
                        } else {
                            break;
                        }
                        if (!qe) break;
                        q = qe + 1;
                    }
                    if (!first_r) fputc(',', fp);
                    first_r = 0;
                    fputs("{\"name\":", fp);
                    json_escape_fp(fp, rname);
                    fputs(",\"needs\":[", fp);
                    if (needs_buf[0]) {
                        char *tok = strtok(needs_buf, ",");
                        int k = 0;
                        while (tok) { if (k++) fputc(',', fp); json_escape_fp(fp, tok); tok = strtok(NULL, ","); }
                    }
                    fputs("],\"fails\":[", fp);
                    if (fails_buf[0]) {
                        char *tok = strtok(fails_buf, ",");
                        int k = 0;
                        while (tok) { if (k++) fputc(',', fp); json_escape_fp(fp, tok); tok = strtok(NULL, ","); }
                    }
                    fputs("]}", fp);
                }
            }
            if (!eol) break;
            p = eol + 1;
        }
    }
    fputc(']', fp);
    buf_free(&b);
}

static int kz_test_cache_key(const char *file, const char *compiler_hex, int asan,
                             char out_hex[65], int *cacheable_out) {
    char flags[160];
    const char *seed = getenv("KAZE_PROP_SEED");
    snprintf(flags, sizeof flags, "asan=%d|tests=1|kir=1|ticks=4|seed=%s", asan, seed ? seed : "");
    return kz_store_key_for_file("kaze-test-store-v2", file, compiler_hex, flags, out_hex, cacheable_out);
}

static int kz_test_store_hit(const char *store_dir, const char *key_hex) {
    char *path = xasprintf("%s/%s.json", store_dir, key_hex);
    Buf b;
    int hit = 0;
    char needle[128];
    buf_init(&b);
    if (read_file(path, &b) == 0 && b.data != NULL && b.len > 20 && b.len < 65536) {
        snprintf(needle, sizeof needle, "\"key\":\"%s\"", key_hex);
        if (b.data[0] == '{' &&
            b.data[b.len - 1] == '}' &&
            strstr(b.data, "\"schema\":1") != NULL &&
            strstr(b.data, needle) != NULL &&
            strstr(b.data, "\"status\":\"PASS\"") != NULL &&
            strstr(b.data, "\"exit\":0") != NULL) {
            hit = 1;
        }
    }
    buf_free(&b);
    free(path);
    return hit;
}

static void kz_test_store_put_pass(const char *store_dir, const char *key_hex,
                                   const char *file, const Buf *stdout_buf) {
    KzSha256 sha;
    char out_sha[65];
    char *path;
    char *tmp_path;
    char *json;
    if (mkdir_p(store_dir) != 0) return;
    kz_sha256_init(&sha);
    if (stdout_buf != NULL && stdout_buf->data != NULL && stdout_buf->len > 0) {
        kz_sha256_update(&sha, stdout_buf->data, stdout_buf->len);
    }
    kz_sha256_final_hex(&sha, out_sha);
    path = xasprintf("%s/%s.json", store_dir, key_hex);
    tmp_path = xasprintf("%s/%s.json.tmp.%ld", store_dir, key_hex, (long)getpid());
    json = xasprintf("{\"schema\":1,\"key\":\"%s\",\"file\":\"%s\",\"status\":\"PASS\",\"exit\":0,\"stdout_sha256\":\"%s\"}",
                     key_hex, file ? file : "", out_sha);
    if (write_tracked(tmp_path, json, strlen(json), 0644) == 0) {
        if (rename(tmp_path, path) != 0) remove(tmp_path);
    }
    free(json);
    free(tmp_path);
    free(path);
}

static int cmd_test(int argc, char **argv) {
    const char *filter = NULL;
    int no_cache = 0;
    int want_ext = 0;
    int want_json = 0;
    StrVec files;
    int i;
    char *tmpdir;
    char *policy_dir;
    char compiler_hex[65];
    const char *store_dir = ".kaze-cache/store";
    int passed = 0, cached = 0, executed = 0, failed = 0;
    int rc = KAZE_EXIT_OK;
    vec_init(&files);
    for (i = 0; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] != 0) {
            if (strcmp(argv[i], "--verbose") == 0) g_verbose = 1;
            else if (strcmp(argv[i], "--keep-temps") == 0) g_keep_temps = 1;
            else if (strcmp(argv[i], "--no-cache") == 0 || strcmp(argv[i], "--fresh") == 0) no_cache = 1;
            else if (strcmp(argv[i], "--ext") == 0) want_ext = 1;
            else if (strcmp(argv[i], "--json") == 0) want_json = 1;
            else if (strncmp(argv[i], "--seed=", 7) == 0) setenv("KAZE_PROP_SEED", argv[i] + 7, 1);
            else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) setenv("KAZE_PROP_SEED", argv[++i], 1);
            else {
                fprintf(stderr, "kaze test: unknown option %s\n", argv[i]);
                vec_free(&files);
                return KAZE_EXIT_USAGE;
            }
        } else if (filter == NULL) filter = argv[i];
        else {
            fprintf(stderr, "kaze test: unexpected argument %s\n", argv[i]);
            vec_free(&files);
            return KAZE_EXIT_USAGE;
        }
    }
    {
        KzSha256 csha;
        kz_sha256_init(&csha);
        if (g_self_path != NULL && is_regular(g_self_path)) {
            Buf self_b;
            buf_init(&self_b);
            if (read_file(g_self_path, &self_b) == 0 && self_b.data != NULL) {
                kz_sha256_update(&csha, self_b.data, self_b.len);
            } else {
                kz_sha256_str(&csha, KAZE_VERSION);
            }
            buf_free(&self_b);
        } else {
            kz_sha256_str(&csha, KAZE_VERSION);
        }
        kz_sha256_final_hex(&csha, compiler_hex);
    }
    if (want_ext) {
        if (is_dir("tests/ext")) collect_kaze_files("tests/ext", &files, 0);
    } else if (is_dir("tests/stdlib")) collect_kaze_files("tests/stdlib", &files, 0);
    /* The compiler's own suites live beside the source they exercise. They are
     * `_test.kaze` files, so `kaze test` is the only harness that runs them. */
    if (!want_ext && is_dir("tests/compiler")) collect_kaze_files("tests/compiler", &files, 0);
    else if (!want_ext && is_dir("tests") && !is_dir("tests/stdlib")) collect_kaze_files("tests", &files, 1);
    /* Co-located tests: a source file that carries `test "..."` blocks is a
     * suite too. Modules of a library live in lib/; a project's application
     * sources live in src/. Only top-level files are scanned; subdirectories
     * are modules of a suite rather than suites themselves. */
    {
        static const char *const co_dirs[] = { "lib", "src", NULL };
        size_t di;
        for (di = 0; co_dirs[di] != NULL; di++) {
            StrVec libs;
            size_t li;
            if (!is_dir(co_dirs[di])) continue;
            vec_init(&libs);
            collect_kaze_files(co_dirs[di], &libs, 0);
            for (li = 0; li < libs.len; li++) {
                Buf body;
                int has = 0;
                buf_init(&body);
                if (read_file(libs.items[li], &body) == 0 && body.data != NULL) {
                    if (strstr(body.data, "\ntest \"") != NULL ||
                        strstr(body.data, "\npub test \"") != NULL ||
                        strncmp(body.data, "test \"", 6) == 0 ||
                        strncmp(body.data, "pub test \"", 10) == 0 ||
                        strstr(body.data, "\nproperty \"") != NULL ||
                        strncmp(body.data, "property \"", 10) == 0) has = 1;
                }
                buf_free(&body);
                if (has) svec_push(&files, xstrdup(libs.items[li]));
            }
            vec_free(&libs);
        }
    }
    if (files.len == 0) {
        fprintf(stderr, "kaze test: no suites in tests/stdlib, lib/*.kaze or src/*.kaze\n");
        vec_free(&files);
        return KAZE_EXIT_USAGE;
    }
    tmpdir = make_temp_dir("kaze-test-");
    if (tmpdir == NULL) {
        vec_free(&files);
        return KAZE_EXIT_USAGE;
    }
    policy_dir = xasprintf("%s/policy", tmpdir);
    {
        char *policy_path = xasprintf("%s/policy.json", policy_dir);
        int policy_ok = mkdir_p(policy_dir) == 0 &&
                        write_tracked(policy_path, "{\"deny\":[]}\n", 12, 0644) == 0;
        free(policy_path);
        if (!policy_ok) {
            fprintf(stderr, "kaze: cannot create the test policy directory\n");
            free(tmpdir);
            free(policy_dir);
            vec_free(&files);
            return KAZE_EXIT_USAGE;
        }
    }
    for (i = 0; i < (int)files.len; i++) {
        const char *file = files.items[i];
        const char *base = path_basename(file);
        size_t n = strlen(base);
        if (n > 10 && strcmp(base + n - 10, "_test.kaze") == 0) n -= 10;
        else if (n > 5) n -= 5;
        {
            char *name = (char *)xmalloc(n + 1);
            memcpy(name, base, n);
            name[n] = 0;
            if (filter != NULL && strstr(name, filter) == NULL) {
                free(name);
                continue;
            }
            {
                char key_hex[65];
                int cacheable = 0;
                int have_key = 0;
                int use_asan = getenv("KAZE_TEST_ASAN") != NULL;
                if (!no_cache && kz_test_cache_key(file, compiler_hex, use_asan, key_hex, &cacheable) == 0) {
                    have_key = 1;
                    if (cacheable && kz_test_store_hit(store_dir, key_hex)) {
                        printf("CACHED PASS  %-24s\n", name);
                        passed++;
                        cached++;
                        free(name);
                        continue;
                    }
                }
                {
                    char *out = xasprintf("%s/test-%d", tmpdir, passed + failed);
                    BuildOpts opts;
                    int brc;
                    build_opts_init(&opts);
                    opts.asan = use_asan;
                    opts.tests = 1;
                    executed++;
                    brc = build_source_kir(file, &opts, tmpdir, out);
                    if (brc != 0) {
                        if (want_json) printf("{\"name\":\"%s\",\"ok\":false,\"stage\":\"build\"}\n", name);
                        else printf("FAIL  %-24s build\n", name);
                        failed++;
                        rc = KAZE_EXIT_DIAG;
                    } else {
                        char *run_argv[4];
                        Buf outbuf;
                        int rrc;
                        run_argv[0] = out;
                        run_argv[1] = (char *)"--ticks";
                        run_argv[2] = (char *)"4";
                        run_argv[3] = NULL;
                        buf_init(&outbuf);
                        rrc = run_program_capture(out, run_argv, policy_dir, &outbuf);
                        if (rrc != 0 || (outbuf.data != NULL && strstr(outbuf.data, "FAIL") != NULL)) {
                            if (want_json) printf("{\"name\":\"%s\",\"ok\":false,\"exit\":%d}\n", name, rrc);
                            else printf("FAIL  %-24s exit %d\n", name, rrc);
                            if (outbuf.len) {
                                const char *p = outbuf.data;
                                int lines = 0;
                                while (p != NULL && *p != 0 && lines < 12) {
                                    const char *e = strchr(p, '\n');
                                    size_t ln = e ? (size_t)(e - p) : strlen(p);
                                    fprintf(stderr, "    %.*s\n", (int)ln, p);
                                    lines++;
                                    p = e ? e + 1 : NULL;
                                }
                            }
                            failed++;
                            rc = KAZE_EXIT_DIAG;
                        } else {
                            if (!no_cache && have_key && cacheable) {
                                kz_test_store_put_pass(store_dir, key_hex, file, &outbuf);
                            }
                            if (want_json) printf("{\"name\":\"%s\",\"ok\":true}\n", name);
                            else printf("PASS  %-24s\n", name);
                            passed++;
                        }
                        buf_free(&outbuf);
                    }
                    free(out);
                }
            }
            free(name);
        }
    }
    if (want_json)
        printf("{\"passed\":%d,\"cached\":%d,\"executed\":%d,\"failed\":%d}\n", passed, cached, executed, failed);
    else
        printf("\nkaze test: %d passed (%d cached, %d executed), %d failed\n", passed, cached, executed, failed);
    if (g_keep_temps) fprintf(stderr, "kaze: temporary files: %s\n", tmpdir);
    free(tmpdir);
    free(policy_dir);
    vec_free(&files);
    if (passed + failed == 0) {
        fprintf(stderr, "kaze test: filter '%s' matched no tests\n", filter ? filter : "");
        return KAZE_EXIT_USAGE;
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* init / pkg / repl                                                   */
/* ------------------------------------------------------------------ */

static int safe_project_name(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    if (s == NULL || s[0] == 0) return 0;
    for (; *p != 0; p++) {
        if (!(isalnum(*p) || *p == '_' || *p == '-' || *p == '.')) return 0;
    }
    return 1;
}

static int cmd_init(int argc, char **argv) {
    const char *name = NULL;
    int force = 0;
    int i;
    char *cwd;
    char *root;
    char *src;
    char *tests;
    char *path;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--force") == 0) force = 1;
        else if (argv[i][0] == '-' && argv[i][1] != 0) {
            fprintf(stderr, "kaze init: unknown option %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        } else if (name == NULL) name = argv[i];
        else {
            fprintf(stderr, "kaze init: unexpected argument %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        }
    }
    if (name == NULL) name = ".";
    cwd = getcwd(NULL, 0);
    if (cwd == NULL) cwd = xstrdup(".");
    if (strcmp(name, ".") == 0) {
        root = xstrdup(cwd);
        name = path_basename(cwd);
    } else {
        root = path_join(cwd, name);
    }
    if (!safe_project_name(name)) {
        fprintf(stderr, "kaze init: project name '%s' may only contain letters, digits, '_', '-' and '.'\n", name);
        free(cwd);
        free(root);
        return KAZE_EXIT_USAGE;
    }
    if (path_exists(root) && !is_dir(root)) {
        fprintf(stderr, "kaze init: %s exists and is not a directory\n", root);
        free(cwd);
        free(root);
        return KAZE_EXIT_USAGE;
    }
    if (is_dir(root) && !force) {
        DIR *d = opendir(root);
        int nonempty = 0;
        if (d != NULL) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
                    nonempty = 1;
                    break;
                }
            }
            closedir(d);
        }
        if (nonempty) {
            fprintf(stderr, "kaze init: %s is not empty (use --force to scaffold anyway)\n", root);
            free(cwd);
            free(root);
            return KAZE_EXIT_USAGE;
        }
    }
    src = path_join(root, "src");
    tests = path_join(root, "tests");
    if (mkdir_p(src) != 0 || mkdir_p(tests) != 0) {
        fprintf(stderr, "kaze init: cannot create the project directories under %s\n", root);
        free(cwd); free(root); free(src); free(tests);
        return KAZE_EXIT_USAGE;
    }
    path = path_join(root, "kaze.toml");
    {
        char *body = xasprintf(
            "[package]\n"
            "name = \"%s\"\n"
            "version = \"0.1.0\"\n"
            "entry = \"src/main.kaze\"\n"
            "\n"
            "[dependencies]\n"
            "\n"
            "[capabilities]\n"
            "allow = []\n"
            "\n"
            "[target]\n"
            "backend = \"c99\"\n",
            name);
        if (write_file_raw(path, body, strlen(body), 0644) != 0) {
            fprintf(stderr, "kaze init: cannot write %s\n", path);
            free(body); free(path); free(cwd); free(root); free(src); free(tests);
            return KAZE_EXIT_USAGE;
        }
        free(body);
    }
    free(path);
    path = path_join(src, "main.kaze");
    {
        const char *body =
            "# A Kaze 1.0 program.\n"
            "# Import std/ modules with: use \"std/json\"\n"
            "action main() -> num:\n"
            "    return 2 + 3\n";
        if (write_file_raw(path, body, strlen(body), 0644) != 0) {
            fprintf(stderr, "kaze init: cannot write %s\n", path);
            free(path); free(cwd); free(root); free(src); free(tests);
            return KAZE_EXIT_USAGE;
        }
    }
    free(path);
    path = path_join(tests, "smoke_test.kaze");
    {
        const char *body =
            "# Run by `kaze test`: a suite passes when it exits 0 and prints no FAIL.\n"
            "action main() -> num:\n"
            "    return 0\n";
        if (write_file_raw(path, body, strlen(body), 0644) != 0) {
            fprintf(stderr, "kaze init: cannot write %s\n", path);
            free(path); free(cwd); free(root); free(src); free(tests);
            return KAZE_EXIT_USAGE;
        }
    }
    free(path);
    path = path_join(root, ".gitignore");
    write_file_raw(path, "kaze-build/\n", 12, 0644);
    free(path);
    printf("kaze: created project '%s' in %s\n", name, root);
    printf("  cd %s\n", root);
    printf("  kaze check src/main.kaze\n");
    printf("  kaze run src/main.kaze\n");
    free(cwd);
    free(root);
    free(src);
    free(tests);
    return KAZE_EXIT_OK;
}

/* Read the value of `key` inside `[section]` from a kaze.toml text. Returns 1
 * when found. The quoted string value is copied into out without quotes. */
static int toml_section_string(const char *text, const char *section, const char *key,
                               char *out, size_t cap) {
    const char *p = text;
    int in_section = 0;
    size_t klen = strlen(key);
    if (cap > 0) out[0] = 0;
    while (p != NULL && *p != 0) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        size_t i = 0;
        while (i < len && (p[i] == ' ' || p[i] == '\t' || p[i] == '\r')) i++;
        if (i < len && p[i] == '[') {
            size_t j = i + 1;
            while (j < len && p[j] != ']') j++;
            in_section = (j - i - 1 == strlen(section) && strncmp(p + i + 1, section, j - i - 1) == 0);
        } else if (in_section && len - i >= klen && strncmp(p + i, key, klen) == 0) {
            size_t j = i + klen;
            while (j < len && (p[j] == ' ' || p[j] == '\t')) j++;
            if (j < len && p[j] == '=') {
                const char *q1;
                const char *q2;
                j++;
                while (j < len && (p[j] == ' ' || p[j] == '\t')) j++;
                q1 = p + j;
                if (q1 < p + len && *q1 == '"') {
                    q2 = memchr(q1 + 1, '"', (size_t)((p + len) - (q1 + 1)));
                    if (q2 != NULL) {
                        size_t n = (size_t)(q2 - q1 - 1);
                        if (n >= cap) n = cap - 1;
                        memcpy(out, q1 + 1, n);
                        out[n] = 0;
                        return 1;
                    }
                }
            }
        }
        if (e == NULL) break;
        p = e + 1;
    }
    return 0;
}

/* Run compiler mode `pkg` with manifest path and subcommand ("lock"/"verify").
 * The compiler reads the manifest (setting source_path()), scans the module
 * closure, digests every file and audits capabilities. */
static int pkg_delegate(const char *manifest, const char *sub, Buf *out) {
    char *av[5];
    av[0] = (char *)"kaze";
    av[1] = (char *)"pkg";
    av[2] = (char *)manifest;
    av[3] = (char *)sub;
    av[4] = NULL;
    /* pkg verify/lock open module sources from a validated closure: refuse a
     * symlink leaf atomically (O_NOFOLLOW) unless the user explicitly allows
     * it (KAZE_SOURCE_ALLOW_SYMLINKS=1). */
    setenv("KAZE_SOURCE_NOFOLLOW", "1", 1);
    buf_init(out);
    return run_compiler(av, out);
}

/* Resolve the manifest path from pkg arguments: `--manifest <path>` or a bare
 * trailing path that names a kaze.toml. Default is ./kaze.toml. */
static int pkg_manifest_arg(int argc, char **argv, int *used, char *out, size_t cap) {
    int i;
    snprintf(out, cap, "kaze.toml");
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc) {
            snprintf(out, cap, "%s", argv[i + 1]);
            *used = i + 2;
            return 0;
        }
        if (strncmp(argv[i], "--manifest=", 11) == 0) {
            snprintf(out, cap, "%s", argv[i] + 11);
            *used = i + 1;
            return 0;
        }
    }
    *used = 0;
    return 0;
}

static int pkg_manifest_root(const char *manifest, char *out, size_t cap) {
    char *dir = path_dirname(manifest);
    snprintf(out, cap, "%s", dir);
    free(dir);
    return 0;
}

/* Extract the path a manifest value names: a quoted string, or the `path =`
 * member of an inline table. Returns 0 when the value carries no path. */
static int pkg_path_token(const char *val, char *out, size_t cap) {
    const char *at = val;
    const char *q;
    const char *end;
    char quote;
    size_t n;
    if (at[0] == '{') {
        const char *pp = strstr(at, "path");
        if (pp == NULL) return 0;
        at = pp + 4;
    }
    while (*at == ' ' || *at == '\t') at++;
    if (*at == '"' || *at == '\'') {
        quote = *at;
        q = at + 1;
    } else {
        q = strchr(at, '"');
        if (q == NULL) q = strchr(at, '\'');
        if (q == NULL) return 0;
        quote = *q;
        q++;
    }
    end = strchr(q, quote);
    if (end == NULL) return 0;
    n = (size_t)(end - q);
    if (n >= cap) n = cap - 1;
    memcpy(out, q, n);
    out[n] = 0;
    return n > 0;
}

static int pkg_path_is_remote(const char *p) {
    if (strstr(p, "://") != NULL) return 1;
    if (strncmp(p, "git@", 4) == 0) return 1;
    if (strncmp(p, "registry:", 9) == 0) return 1;
    return 0;
}

/* A path is inside the root when its canonical target is the root itself or a
 * child of it. This is the realpath check the pure-Kaze reader cannot do: it
 * resolves symlinks, so vendor/link -> ../outside is refused even though the
 * written path never leaves the tree. */
static int pkg_path_escapes(const char *root, const char *raw) {
    char full[PATH_MAX];
    char *canon;
    size_t rn;
    int escapes;
    if (raw[0] == 0 || pkg_path_is_remote(raw)) return 0;
    if (raw[0] == '/') snprintf(full, sizeof full, "%s", raw);
    else snprintf(full, sizeof full, "%s/%s", root, raw);
    canon = canonical_path(full);
    if (canon == NULL) return 0;   /* missing or looping: the compiler reports it */
    rn = strlen(root);
    escapes = !(strcmp(canon, root) == 0 ||
                (strncmp(canon, root, rn) == 0 && canon[rn] == '/'));
    if (escapes) {
        fprintf(stderr,
                "E_KAZE_PKG_UNVERIFIED: '%s' resolves to '%s', outside the project root '%s'; "
                "an ambient network dependency from outside the project is refused\n",
                raw, canon, root);
    }
    free(canon);
    return escapes;
}

/* Canonical containment for the entry module and every dependency path in the
 * manifest. Runs before the compiler so a symlinked dependency cannot smuggle
 * an outside tree in under an inside-looking path. */
static int pkg_preflight_paths(const char *manifest) {
    Buf src;
    char root[PATH_MAX];
    char *dir;
    char section[64] = "";
    size_t i = 0;
    int escapes = 0;
    buf_init(&src);
    if (read_file(manifest, &src) != 0) {
        buf_free(&src);
        return 0;
    }
    dir = path_dirname(manifest);
    if (realpath(dir, root) == NULL) snprintf(root, sizeof root, "%s", dir);
    free(dir);
    while (i < src.len) {
        char line[4096];
        size_t n = 0;
        char *p;
        char *eq;
        while (i < src.len && src.data[i] != '\n' && n + 1 < sizeof line) line[n++] = src.data[i++];
        while (i < src.len && src.data[i] != '\n') i++;
        if (i < src.len) i++;
        line[n] = 0;
        p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == 0) continue;
        if (*p == '[') {
            char *close = strchr(p, ']');
            size_t sn;
            if (close == NULL) continue;
            p++;
            sn = (size_t)(close - p);
            if (sn >= sizeof section) sn = sizeof section - 1;
            memcpy(section, p, sn);
            section[sn] = 0;
            continue;
        }
        eq = strchr(p, '=');
        if (eq == NULL) continue;
        *eq = 0;
        {
            char *key = p;
            char *val = eq + 1;
            char *ke = key + strlen(key);
            while (ke > key && (ke[-1] == ' ' || ke[-1] == '\t')) *--ke = 0;
            while (*val == ' ' || *val == '\t') val++;
            {
                char token[PATH_MAX];
                if (pkg_path_token(val, token, sizeof token)) {
                    if (strcmp(section, "dependencies") == 0) {
                        if (pkg_path_escapes(root, token)) escapes = 1;
                    } else if (strcmp(section, "package") == 0 && strcmp(key, "entry") == 0) {
                        if (pkg_path_escapes(root, token)) escapes = 1;
                    } else if (strncmp(section, "extensions.", 11) == 0 && strcmp(key, "path") == 0) {
                        if (pkg_path_escapes(root, token)) escapes = 1;
                    }
                }
            }
        }
    }
    buf_free(&src);
    return escapes;
}

/* `kaze pkg add <name> <path>` -- strictly local: a dependency that names a
 * URL/registry is refused (no network path exists). Appends or replaces
 * `name = { path = "..." }` under [dependencies]. */
static int pkg_add(int argc, char **argv, const char *manifest) {
    const char *name = NULL;
    const char *dep = NULL;
    int i;
    char root[PATH_MAX];
    Buf src;
    Buf out;
    char full[PATH_MAX];
    char entry_line[2048];
    int replaced = 0;
    int in_deps = 0;
    int saw_deps = 0;
    const char *p;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc) { i++; continue; }
        if (strncmp(argv[i], "--manifest=", 11) == 0) continue;
        if (strcmp(argv[i], "--path") == 0 && i + 1 < argc) { dep = argv[++i]; continue; }
        if (strncmp(argv[i], "--path=", 7) == 0) { dep = argv[i] + 7; continue; }
        if (strcmp(argv[i], "--url") == 0 && i + 1 < argc) {
            fprintf(stderr, "E_KAZE_PKG_UNVERIFIED: dependency '%s' needs ambient network access (%s); kaze pkg is offline-only\n",
                    name ? name : "?", argv[i + 1]);
            return KAZE_EXIT_DIAG;
        }
        if (argv[i][0] == '-') continue;
        if (name == NULL) name = argv[i];
        else if (dep == NULL) dep = argv[i];
        else {
            fprintf(stderr, "kaze pkg add: unexpected argument %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        }
    }
    if (name == NULL || dep == NULL) {
        fputs("usage: kaze pkg add <name> <path> [--manifest kaze.toml]\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    if (strpbrk(name, "\"\r\n\\") != NULL || strpbrk(dep, "\"\r\n\\") != NULL) {
        fprintf(stderr, "E_KAZE_PKG_UNVERIFIED: dependency name/path contains disallowed characters\n");
        return KAZE_EXIT_DIAG;
    }
    if (strstr(dep, "://") != NULL || strncmp(dep, "git+", 4) == 0 ||
        strncmp(dep, "git@", 4) == 0 || strncmp(dep, "ssh:", 4) == 0 ||
        strncmp(dep, "ftp:", 4) == 0 || strncmp(dep, "registry:", 9) == 0) {
        fprintf(stderr, "E_KAZE_PKG_UNVERIFIED: dependency '%s' needs ambient network access (%s); kaze pkg is offline-only\n",
                name, dep);
        return KAZE_EXIT_DIAG;
    }
    if (!is_regular(manifest)) {
        fprintf(stderr, "kaze pkg add: no manifest at %s\n", manifest);
        return KAZE_EXIT_USAGE;
    }
    pkg_manifest_root(manifest, root, sizeof root);
    if (dep[0] == '/') snprintf(full, sizeof full, "%s", dep);
    else snprintf(full, sizeof full, "%s/%s", root, dep);
    if (!path_exists(full)) {
        fprintf(stderr, "E_KAZE_PKG_UNVERIFIED: dependency path missing for '%s': %s\n", name, dep);
        return KAZE_EXIT_DIAG;
    }
    buf_init(&src);
    if (read_file(manifest, &src) != 0) {
        buf_free(&src);
        fprintf(stderr, "kaze pkg add: cannot read %s\n", manifest);
        return KAZE_EXIT_USAGE;
    }
    snprintf(entry_line, sizeof entry_line, "%s = { path = \"%s\" }\n", name, dep);
    buf_init(&out);
    p = src.data;
    while (p != NULL && (size_t)(p - src.data) < src.len) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p + 1) : (src.len - (size_t)(p - src.data));
        const char *q = p;
        size_t j = 0;
        while (j < len && (p[j] == ' ' || p[j] == '\t')) j++;
        if (j < len && p[j] == '[') {
            size_t k = j + 1;
            while (k < len && p[k] != ']' && p[k] != '\n') k++;
            in_deps = (k - j == 13 && strncmp(p + j, "[dependencies", 13) == 0 && k < len && p[k] == ']');
            saw_deps = saw_deps || in_deps;
        } else if (in_deps) {
            size_t nlen = strlen(name);
            if (j + nlen <= len && strncmp(p + j, name, nlen) == 0) {
                size_t k = j + nlen;
                while (k < len && (p[k] == ' ' || p[k] == '\t')) k++;
                if (k < len && p[k] == '=') {
                    buf_appends(&out, entry_line);
                    replaced = 1;
                    p = e ? e + 1 : p + len;
                    continue;
                }
            }
        }
        buf_append(&out, q, len);
        /* Insert the new entry right after the [dependencies] header line. */
        if (in_deps && !replaced && j < len && p[j] == '[') {
            if (out.len == 0 || out.data[out.len - 1] != '\n') buf_appendc(&out, '\n');
            buf_appends(&out, entry_line);
            replaced = 1;
        }
        p = e ? e + 1 : p + len;
    }
    if (!replaced) {
        if (!saw_deps) buf_appends(&out, "\n[dependencies]\n");
        buf_appends(&out, entry_line);
    }
    if (write_file_raw(manifest, out.data ? out.data : "", out.len, 0644) != 0) {
        fprintf(stderr, "kaze pkg add: cannot write %s\n", manifest);
        buf_free(&src);
        buf_free(&out);
        return KAZE_EXIT_USAGE;
    }
    buf_free(&src);
    buf_free(&out);
    printf("kaze pkg add: dependency '%s' -> %s (run 'kaze pkg lock' to pin its digest)\n", name, dep);
    return KAZE_EXIT_OK;
}

static int cmd_pkg_build(int argc, char **argv, const char *manifest) {
    char root[PATH_MAX];
    char entry[1024];
    char target_name[256];
    char target_backend[128];
    char target_output[1024];
    Buf text;
    Buf ver;
    int rc;
    int i;
    int used = 0;
    StrVec bargs;
    char entry_path[PATH_MAX];
    char out_path[PATH_MAX];
    char *av[3];
    int escaped = 0;

    if (!is_regular(manifest)) {
        fprintf(stderr, "kaze pkg build: no kaze.toml at %s\n", manifest);
        return KAZE_EXIT_USAGE;
    }
    buf_init(&text);
    if (read_file(manifest, &text) != 0) {
        buf_free(&text);
        fprintf(stderr, "kaze pkg build: cannot read %s\n", manifest);
        return KAZE_EXIT_USAGE;
    }
    buf_appendc(&text, '\0');
    if (!toml_section_string(text.data, "package", "entry", entry, sizeof entry) || entry[0] == 0) {
        fputs("E_KAZE_PKG_UNVERIFIED: kaze.toml [package] is missing entry\n", stderr);
        buf_free(&text);
        return KAZE_EXIT_DIAG;
    }
    toml_section_string(text.data, "package", "name", target_name, sizeof target_name);
    target_backend[0] = 0;
    target_output[0] = 0;
    toml_section_string(text.data, "target", "backend", target_backend, sizeof target_backend);
    toml_section_string(text.data, "target", "output", target_output, sizeof target_output);
    buf_free(&text);

    rc = pkg_delegate(manifest, "verify", &ver);
    if (rc != 0) {
        if (ver.len > 0) fwrite(ver.data, 1, ver.len, stderr);
        buf_free(&ver);
        return rc;
    }
    buf_free(&ver);

    pkg_manifest_root(manifest, root, sizeof root);
    snprintf(entry_path, sizeof entry_path, "%s/%s", root, entry);
    if (!is_regular(entry_path)) {
        fprintf(stderr, "kaze pkg build: entry %s does not exist\n", entry_path);
        return KAZE_EXIT_DIAG;
    }
    /* Build argument vector: source first, manifest defaults, then explicit
     * user options so an explicit -o/--release wins. */
    vec_init(&bargs);
    svec_push(&bargs, entry_path);
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc) { i++; used = i; continue; }
        if (strncmp(argv[i], "--manifest=", 11) == 0) { used = i; continue; }
    }
    if (target_backend[0] != 0 && strcmp(target_backend, "c99") != 0) {
        svec_push(&bargs, xasprintf("--backend=%s", target_backend));
    }
    if (target_output[0] != 0) {
        if (target_output[0] == '/') snprintf(out_path, sizeof out_path, "%s", target_output);
        else snprintf(out_path, sizeof out_path, "%s/%s", root, target_output);
        svec_push(&bargs, (char *)"-o");
        svec_push(&bargs, xstrdup(out_path));
        escaped = 1;
    } else if (target_name[0] != 0) {
        snprintf(out_path, sizeof out_path, "%s/%s", root, target_name);
        svec_push(&bargs, (char *)"-o");
        svec_push(&bargs, xstrdup(out_path));
        escaped = 1;
    }
    for (i = 0; i < argc; i++) {
        if (i == used) continue;
        if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc) { i++; continue; }
        if (strncmp(argv[i], "--manifest=", 11) == 0) continue;
        svec_push(&bargs, argv[i]);
    }
    {
        int n = (int)bargs.len;
        char **bargv = (char **)xmalloc(((size_t)n + 1) * sizeof *bargv);
        for (i = 0; i < n; i++) bargv[i] = bargs.items[i];
        bargv[n] = NULL;
        rc = cmd_build(n, bargv);
        free(bargv);
    }
    vec_free(&bargs);
    (void)av; (void)escaped;
    return rc;
}

static int cmd_pkg(int argc, char **argv) {
    char manifest[PATH_MAX];
    int used = 0;
    if (argc < 1) {
        fputs("usage: kaze pkg <init|add|lock|verify|build>\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    if (strcmp(argv[0], "init") == 0) return cmd_init(argc - 1, argv + 1);
    pkg_manifest_arg(argc - 1, argv + 1, &used, manifest, sizeof manifest);
    (void)used;
    if (strcmp(argv[0], "verify") == 0 || strcmp(argv[0], "lock") == 0) {
        Buf out;
        int rc;
        if (!is_regular(manifest)) {
            fprintf(stderr, "kaze pkg %s: no kaze.toml at %s\n", argv[0], manifest);
            return KAZE_EXIT_USAGE;
        }
        if (pkg_preflight_paths(manifest) != 0) return KAZE_EXIT_DIAG;
        rc = pkg_delegate(manifest, argv[0], &out);
        if (strcmp(argv[0], "lock") == 0 && rc == 0) {
            char root[PATH_MAX];
            char lock_path[PATH_MAX];
            pkg_manifest_root(manifest, root, sizeof root);
            snprintf(lock_path, sizeof lock_path, "%s/kaze.lock", root);
            if (write_file_raw(lock_path, out.data ? out.data : "", out.len, 0644) != 0) {
                fprintf(stderr, "kaze pkg lock: cannot write %s\n", lock_path);
                buf_free(&out);
                return KAZE_EXIT_USAGE;
            }
            printf("kaze pkg lock: wrote %s (%lu bytes)\n", lock_path, (unsigned long)out.len);
        } else if (out.len > 0) {
            fwrite(out.data, 1, out.len, stdout);
        }
        buf_free(&out);
        return rc;
    }
    if (strcmp(argv[0], "add") == 0) {
        return pkg_add(argc - 1, argv + 1, manifest);
    }
    if (strcmp(argv[0], "build") == 0) {
        return cmd_pkg_build(argc - 1, argv + 1, manifest);
    }
    fprintf(stderr, "kaze pkg: unknown subcommand %s\n", argv[0]);
    return KAZE_EXIT_USAGE;
}

static int repl_has_needs(const Buf *session) {
    return session->len > 0 && strstr(session->data, "needs:") != NULL;
}

static int repl_has_main(const Buf *session) {
    if (session->len == 0) return 0;
    return strstr(session->data, "action main(") != NULL ||
           strstr(session->data, "check main(") != NULL ||
           strstr(session->data, "filter main(") != NULL ||
           strstr(session->data, "fiber main(") != NULL;
}

static void repl_help(void) {
    fputs(
        "Kaze REPL -- definitions accumulate; effects run in a fresh process.\n"
        "\n"
        "  <kaze source>   append a line (a blank line commits the block)\n"
        "  = <expression>  evaluate and print a value\n"
        "  :run            compile and run the buffer\n"
        "  :check          compile-check the buffer\n"
        "  :show           print the buffer\n"
        "  :clear          empty the buffer\n"
        "  :load FILE      replace the buffer with FILE\n"
        "  :save FILE      write the buffer to FILE\n"
        "  :history        numbered input history\n"
        "  :help           this text\n"
        "  :needs          print declared capabilities in the buffer\n"
        "  :doc <module>   print comments and signatures from lib/\n"
        "  :caps           print known capability families\n"
        "  :std            list lib/*.kaze modules\n"
        "  :quit           leave\n"
        "\n"
        "A run does not preserve values, only source.  `=` is unavailable once\n"
        "the buffer defines its own main.\n",
        stdout);
}

static void repl_compose(const Buf *session, const char *expr, Buf *source) {
    buf_init(source);
    if (!repl_has_needs(session)) buf_appends(source, "needs: log\n");
    if (session->len > 0) {
        buf_append(source, session->data, session->len);
        if (session->data[session->len - 1] != '\n') buf_appendc(source, '\n');
    }
    if (expr != NULL) {
        buf_appends(source, "\naction main() -> text:\n    return \"\" + (");
        buf_appends(source, expr);
        buf_appends(source, ")\n");
    } else if (!repl_has_main(session)) {
        buf_appends(source, "\naction main() -> num:\n    return 0\n");
    }
}

static int repl_compile(const Buf *source, const char *tmpdir, int serial, int check_only) {
    char *src = xasprintf("%s/repl-%d.kaze", tmpdir, serial);
    int rc;
    if (write_tracked(src, source->data, source->len, 0644) != 0) {
        fprintf(stderr, "kaze repl: cannot write %s\n", src);
        free(src);
        return KAZE_EXIT_USAGE;
    }
    if (check_only) {
        Buf out;
        buf_init(&out);
        rc = compiler_check(src, &out);
        if (out.len > 0) fwrite(out.data, 1, out.len, stdout);
        else if (rc == 0) fputs("check: ok\n", stdout);
        buf_free(&out);
    } else {
        char *bin = xasprintf("%s/repl-bin-%d", tmpdir, serial);
        BuildOpts opts;
        build_opts_init(&opts);
        track_path(bin);
        rc = build_source(src, &opts, tmpdir, bin);
        if (rc == 0) {
            char *av[2];
            Buf out;
            av[0] = bin;
            av[1] = NULL;
            buf_init(&out);
            rc = run_program_capture(bin, av, NULL, &out);
            if (out.len > 0) fwrite(out.data, 1, out.len, stdout);
            buf_free(&out);
        }
        free(bin);
    }
    free(src);
    return rc;
}

static char *repl_argument(const char *line, size_t prefix) {
    const char *p = line + prefix;
    char *out;
    size_t n;
    while (*p == ' ' || *p == '\t') p++;
    n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t')) n--;
    if (n >= 2 && p[0] == '"' && p[n - 1] == '"') {
        p++;
        n -= 2;
    }
    out = (char *)xmalloc(n + 1);
    memcpy(out, p, n);
    out[n] = 0;
    return out;
}

static int cmd_repl(int argc, char **argv) {
    char line[4096];
    char *tmpdir = make_temp_dir("kaze-repl-");
    Buf session;
    Buf pending;
    StrVec history;
    int serial = 0;
    int interactive = isatty(fileno(stdin));
    size_t h;
    if (tmpdir == NULL) return KAZE_EXIT_USAGE;
    buf_init(&session);
    buf_init(&pending);
    vec_init(&history);
    if (argc > 1) {
        fputs("usage: kaze repl [file.kaze]\n", stderr);
        return KAZE_EXIT_USAGE;
    }
    if (argc == 1) {
        Buf preload;
        buf_init(&preload);
        if (read_file(argv[0], &preload) != 0) {
            fprintf(stderr, "kaze repl: cannot read %s\n", argv[0]);
            buf_free(&preload);
            return KAZE_EXIT_USAGE;
        }
        buf_append(&session, preload.data, preload.len);
        if (preload.len > 0 && preload.data[preload.len - 1] != '\n') buf_appendc(&session, '\n');
        buf_free(&preload);
        if (interactive) fprintf(stderr, "loaded %s\n", argv[0]);
    }
    if (interactive) fputs("Kaze REPL. :help for commands, :quit to leave.\n", stderr);
    for (;;) {
        if (interactive) {
            fputs(pending.len > 0 ? "...> " : "kaze> ", stderr);
            fflush(stderr);
        }
        if (fgets(line, sizeof line, stdin) == NULL) {
            if (interactive) fputc('\n', stderr);
            break;
        }
        {
            size_t n = strlen(line);
            while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        }
        if (pending.len == 0) {
            if (strcmp(line, ":quit") == 0 || strcmp(line, ":q") == 0 ||
                strcmp(line, "quit") == 0 || strcmp(line, "exit") == 0) {
                break;
            }
            if (strcmp(line, ":help") == 0 || strcmp(line, "help") == 0 || strcmp(line, "?") == 0) {
                repl_help();
                continue;
            }
            if (strcmp(line, ":caps") == 0) {
                cmd_caps(0, NULL);
                continue;
            }
            if (strcmp(line, ":std") == 0) {
                cmd_std(0, NULL);
                continue;
            }
            if (strncmp(line, ":doc ", 5) == 0) {
                char *mod = repl_argument(line, 5);
                char *av[1];
                av[0] = mod;
                cmd_doc(1, av);
                free(mod);
                continue;
            }
            if (strcmp(line, ":needs") == 0) {
                char caps[256];
                char tmpath[PATH_MAX];
                snprintf(tmpath, sizeof tmpath, "%s/session.kaze", tmpdir);
                write_file_raw(tmpath, session.data ? session.data : "", session.len, 0644);
                ext_collect_caps_from_source(tmpath, caps, sizeof caps);
                printf("%s\n", caps[0] ? caps : "(none)");
                continue;
            }
            if (strcmp(line, ":show") == 0) {
                if (session.len > 0) fwrite(session.data, 1, session.len, stdout);
                continue;
            }
            if (strcmp(line, ":clear") == 0) {
                session.len = 0;
                pending.len = 0;
                fputs("buffer cleared\n", stdout);
                continue;
            }
            if (strcmp(line, ":history") == 0) {
                for (h = 0; h < history.len; h++) {
                    printf("%4lu  %s\n", (unsigned long)(h + 1), history.items[h]);
                }
                continue;
            }
            if (strncmp(line, ":load ", 6) == 0) {
                char *path = repl_argument(line, 6);
                Buf loaded;
                buf_init(&loaded);
                if (read_file(path, &loaded) != 0) {
                    fprintf(stderr, "kaze repl: no such file: %s\n", path);
                } else {
                    session.len = 0;
                    buf_append(&session, loaded.data, loaded.len);
                    if (loaded.len > 0 && loaded.data[loaded.len - 1] != '\n') {
                        buf_appendc(&session, '\n');
                    }
                    pending.len = 0;
                    printf("loaded %s\n", path);
                }
                buf_free(&loaded);
                free(path);
                continue;
            }
            if (strncmp(line, ":save ", 6) == 0) {
                char *path = repl_argument(line, 6);
                Buf saved;
                repl_compose(&session, NULL, &saved);
                if (write_file_raw(path, saved.data, saved.len, 0644) != 0) {
                    fprintf(stderr, "kaze repl: cannot write %s\n", path);
                } else {
                    printf("wrote %s\n", path);
                }
                buf_free(&saved);
                free(path);
                continue;
            }
            if (strcmp(line, ":check") == 0) {
                Buf source;
                repl_compose(&session, NULL, &source);
                repl_compile(&source, tmpdir, serial++, 1);
                buf_free(&source);
                continue;
            }
            if (strcmp(line, ":run") == 0) {
                Buf source;
                repl_compose(&session, NULL, &source);
                repl_compile(&source, tmpdir, serial++, 0);
                buf_free(&source);
                continue;
            }
            if (line[0] == '=') {
                const char *expr = line + 1;
                while (*expr == ' ' || *expr == '\t') expr++;
                if (*expr != 0) {
                    Buf source;
                    vec_push_owned(&history, xstrdup(line));
                    if (repl_has_main(&session)) {
                        fputs("eval: the buffer already defines main; use :run or :clear\n", stderr);
                    } else {
                        repl_compose(&session, expr, &source);
                        repl_compile(&source, tmpdir, serial++, 0);
                        buf_free(&source);
                    }
                }
                continue;
            }
            if (line[0] == ':') {
                fprintf(stderr, "kaze repl: unknown command %s\n", line);
                continue;
            }
        }
        if (line[0] != 0) {
            buf_appends(&pending, line);
            buf_appendc(&pending, '\n');
            vec_push_owned(&history, xstrdup(line));
        } else if (pending.len > 0) {
            if (session.len > 0 && session.data[session.len - 1] != '\n') buf_appendc(&session, '\n');
            buf_append(&session, pending.data, pending.len);
            pending.len = 0;
        }
    }
    vec_free(&history);
    buf_free(&pending);
    buf_free(&session);
    if (interactive) fputc('\n', stderr);
    return KAZE_EXIT_OK;
}

/* ------------------------------------------------------------------ */
/* LSP                                                                 */
/* ------------------------------------------------------------------ */

#if defined(__APPLE__)
#include <malloc/_malloc_type.h>
#include <malloc/malloc.h>
#endif

static void lsp_release_memory(void) {
#if defined(__APPLE__)
    (void)malloc_zone_pressure_relief(NULL, 0);
#endif
}

static char lsp_msg[1 << 20];
static char lsp_doc[1 << 20];
static size_t lsp_doc_len = 0;
static char lsp_src_path[PATH_MAX];
static int lsp_src_fd = -1;

static int lsp_write(const char *body) {
    size_t n = strlen(body);
    printf("Content-Length: %lu\r\n\r\n%s", (unsigned long)n, body);
    fflush(stdout);
    return 0;
}

static int json_string(const char *src, const char *key, char *out, size_t cap) {
    const char *p = strstr(src, key);
    size_t n = 0;
    if (p == NULL) return 0;
    p = strchr(p + strlen(key), ':');
    if (p == NULL) return 0;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != '"') return 0;
    p++;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            char e = *p++;
            if (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else if (e == 'r') c = '\r';
            else if (e == 'b') c = '\b';
            else if (e == 'f') c = '\f';
            else if (e == 'u' && p[0] && p[1] && p[2] && p[3]) {
                unsigned cp = 0;
                int k, ok = 1;
                for (k = 0; k < 4; k++) {
                    char h = p[k];
                    int v = (h >= '0' && h <= '9') ? h - '0' :
                            (h >= 'a' && h <= 'f') ? h - 'a' + 10 :
                            (h >= 'A' && h <= 'F') ? h - 'A' + 10 : -1;
                    if (v < 0) { ok = 0; break; }
                    cp = (cp << 4) | (unsigned)v;
                }
                if (ok) {
                    p += 4;
                    if (cp < 0x80) {
                        c = (char)cp;
                    } else if (cp < 0x800) {
                        if (n + 2 < cap) {
                            out[n++] = (char)(0xC0 | (cp >> 6));
                            out[n++] = (char)(0x80 | (cp & 0x3F));
                        }
                        continue;
                    } else if (cp >= 0xD800 && cp <= 0xDFFF) {
                        c = '?';
                    } else {
                        if (n + 3 < cap) {
                            out[n++] = (char)(0xE0 | (cp >> 12));
                            out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                            out[n++] = (char)(0x80 | (cp & 0x3F));
                        }
                        continue;
                    }
                } else {
                    c = 'u';
                }
            } else c = e;
        }
        if (n + 1 < cap) out[n++] = c;
    }
    out[n] = 0;
    return 1;
}

static int json_id_token(const char *src, char *out, size_t cap) {
    int depth = 0;
    int in_str = 0;
    const char *p;
    if (cap < 2) return 0;
    out[0] = 0;
    for (p = src; *p != 0; p++) {
        if (in_str) {
            if (*p == '\\' && p[1] != 0) { p++; continue; }
            if (*p == '"') in_str = 0;
            continue;
        }
        if (*p == '"') {
            const char *q = p + 1;
            const char *r = q;
            while (*r != 0 && *r != '"') { if (*r == '\\' && r[1] != 0) r++; r++; }
            if (depth <= 1 && (r - q) == 2 && q[0] == 'i' && q[1] == 'd') {
                const char *v = (r != 0 && *r == '"') ? r + 1 : r;
                size_t n = 0;
                while (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r' || *v == ':') v++;
                if (*v == '"') {
                    out[n++] = *v++;
                    while (*v != 0 && *v != '"' && n + 2 < cap) out[n++] = *v++;
                    if (*v == '"') out[n++] = *v++;
                } else {
                    while (*v == '-' || *v == '+' || *v == '.' || *v == 'e' || *v == 'E' ||
                           (*v >= '0' && *v <= '9')) {
                        if (n + 2 >= cap) break;
                        out[n++] = *v++;
                    }
                }
                out[n] = 0;
                return n > 0;
            }
            in_str = 1;
            continue;
        }
        if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') depth--;
    }
    return 0;
}

static void json_escape_buf(char *dst, size_t cap, const char *src) {
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)(src ? src : "");
    for (; *p != 0; p++) {
        unsigned char ch = *p;
        if (o + 8 >= cap) break;
        if (ch == '"' || ch == '\\') { dst[o++] = '\\'; dst[o++] = (char)ch; }
        else if (ch == '\n') { dst[o++] = '\\'; dst[o++] = 'n'; }
        else if (ch == '\r') { dst[o++] = '\\'; dst[o++] = 'r'; }
        else if (ch == '\t') { dst[o++] = '\\'; dst[o++] = 't'; }
        else if (ch < 0x20) {
            static const char hex[] = "0123456789abcdef";
            dst[o++] = '\\'; dst[o++] = 'u'; dst[o++] = '0'; dst[o++] = '0';
            dst[o++] = hex[(ch >> 4) & 0xF]; dst[o++] = hex[ch & 0xF];
        } else dst[o++] = (char)ch;
    }
    while (o > 0 && ((unsigned char)dst[o - 1] & 0xC0) == 0x80) o--;
    dst[o] = 0;
}

static char lsp_doc_uri[512];

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static int lsp_uri_to_path(const char *uri, char *out, size_t cap) {
    const char *p;
    size_t o = 0;
    if (uri == NULL || strncmp(uri, "file://", 7) != 0) return 0;
    p = uri + 7;
    if (strncmp(p, "localhost/", 10) == 0) p += 9;
    while (*p != 0 && o + 1 < cap) {
        if (*p == '%' && p[1] != 0 && p[2] != 0) {
            int hi = hex_val(p[1]);
            int lo = hex_val(p[2]);
            if (hi >= 0 && lo >= 0) {
                out[o++] = (char)((hi << 4) | lo);
                p += 3;
                continue;
            }
        }
        out[o++] = *p++;
    }
    out[o] = 0;
    return o > 0;
}

static void buf_append_json_str(Buf *b, const char *s, size_t len) {
    size_t i;
    buf_appendc(b, '"');
    for (i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch == '"' || ch == '\\') {
            buf_appendc(b, '\\');
            buf_appendc(b, (char)ch);
        } else if (ch == '\n') buf_appends(b, "\\n");
        else if (ch == '\r') buf_appends(b, "\\r");
        else if (ch == '\t') buf_appends(b, "\\t");
        else if (ch < 0x20) {
            static const char hex[] = "0123456789abcdef";
            char esc[7];
            esc[0] = '\\'; esc[1] = 'u'; esc[2] = '0'; esc[3] = '0';
            esc[4] = hex[(ch >> 4) & 0xF]; esc[5] = hex[ch & 0xF]; esc[6] = 0;
            buf_appends(b, esc);
        } else {
            buf_appendc(b, (char)ch);
        }
    }
    buf_appendc(b, '"');
}

static void lsp_append_frame(Buf *b, const char *json, size_t len) {
    char hdr[64];
    snprintf(hdr, sizeof hdr, "Content-Length: %lu\r\n\r\n", (unsigned long)len);
    buf_appends(b, hdr);
    buf_append(b, json, len);
}

static void lsp_cleanup_file(void) {
    if (lsp_src_fd >= 0) { close(lsp_src_fd); lsp_src_fd = -1; }
    if (lsp_src_path[0] != 0) unlink(lsp_src_path);
}

static void lsp_publish(const char *uri) {
    char *av[5];
    Buf out;
    char body[16384];
    size_t used;
    char safe_uri[1024];
    char doc_path[PATH_MAX];
    char sib_path[PATH_MAX];
    const char *check_path = NULL;
    int unlink_after = 0;
    const char *p;
    int count = 0;

    if (lsp_uri_to_path(uri, doc_path, sizeof doc_path)) {
        char *dir = path_dirname(doc_path);
        if (is_dir(dir)) {
            snprintf(sib_path, sizeof sib_path, "%s/.kaze-lsp-%ld-XXXXXX", dir, (long)getpid());
            {
                int fd = mkstemp(sib_path);
                if (fd >= 0) {
                    int wrote = write_fd_all(fd, lsp_doc, lsp_doc_len);
                    (void)fchmod(fd, 0644);
                    if (close(fd) != 0) wrote = -1;
                    if (wrote == 0) {
                        check_path = sib_path;
                        unlink_after = 1;
                    } else {
                        unlink(sib_path);
                    }
                }
            }
        }
        free(dir);
    }

    if (check_path == NULL) {
        if (lsp_src_path[0] == 0) {
            snprintf(lsp_src_path, sizeof lsp_src_path, "%s/kaze-lsp-XXXXXX", temp_root());
            lsp_src_fd = mkstemp(lsp_src_path);
            if (lsp_src_fd < 0) { lsp_src_path[0] = 0; return; }
            atexit(lsp_cleanup_file);
        }
        /* The descriptor is kept, not reopened by name: this file is rewritten
         * on every keystroke, and a reopen would return whatever the path now
         * names. */
        if (ftruncate(lsp_src_fd, 0) != 0 || lseek(lsp_src_fd, 0, SEEK_SET) < 0 ||
            write_fd_all(lsp_src_fd, lsp_doc, lsp_doc_len) != 0) return;
        check_path = lsp_src_path;
    }

    av[0] = (char *)"kaze";
    av[1] = (char *)"check";
    av[2] = (char *)check_path;
    av[3] = NULL;
    buf_init(&out);
    /* Plan 17: check in process. The embedded library reports a status instead of
     * exiting and holds its own arena, so an editing session does not fork a
     * compiler per keystroke. It takes a path, so relative imports resolve
     * exactly as the child did. */
#if defined(KAZE_HAVE_EMBED) && KAZE_HAVE_EMBED
    {
        static kz_compiler_t *lsp_embed = NULL;
        if (lsp_embed == NULL) lsp_embed = kz_embed_compiler_new(16u * 1024u * 1024u);
        if (lsp_embed != NULL) {
            kz_embed_result_t r = kz_embed_check_path(lsp_embed, check_path, strlen(check_path));
            if (r.text != NULL && r.len > 0) buf_append(&out, r.text, r.len);
            kz_embed_compiler_reset(lsp_embed);
        } else {
            run_compiler(av, &out);
        }
    }
#else
    run_compiler(av, &out);
#endif
    if (unlink_after) unlink(check_path);
    json_escape_buf(safe_uri, sizeof safe_uri, uri);
    {
        int n = snprintf(body, sizeof body,
                         "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
                         "\"params\":{\"uri\":\"%s\",\"diagnostics\":[", safe_uri);
        if (n < 0 || (size_t)n >= sizeof body) { buf_free(&out); return; }
        used = (size_t)n;
    }
    p = out.data;
    while (p != NULL && *p != 0) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n > 2 && (p[0] == 'E' || p[0] == 'W') && p[1] == '_') {
            const char *at = strstr(p, " at line ");
            if (at != NULL && at < p + n) {
                int lineno = atoi(at + 9) - 1;
                char msg[2048];
                char *colon;
                size_t room;
                int n2;
                if (lineno < 0) lineno = 0;
                json_escape_buf(msg, sizeof msg, p);
                colon = NULL;
                (void)colon;
                room = sizeof body - used;
                n2 = snprintf(body + used, room,
                              "%s{\"range\":{\"start\":{\"line\":%d,\"character\":0},"
                              "\"end\":{\"line\":%d,\"character\":0}},\"severity\":1,\"message\":\"%s\"}",
                              count > 0 ? "," : "", lineno, lineno, msg);
                if (n2 < 0 || (size_t)n2 >= room) break;
                used += (size_t)n2;
                count++;
            }
        }
        if (e == NULL) break;
        p = e + 1;
    }
    if (used + 4 > sizeof body) used = sizeof body - 4;
    snprintf(body + used, sizeof body - used, "]}}");
    buf_free(&out);
    lsp_release_memory();
    lsp_write(body);
}

/* Delegate hover/definition JSON-RPC requests to the pure-Kaze LSP engine
 * (`compiler/lsp.kaze`) by sending [didOpen(uri, lsp_doc), request] as a
 * temporary framed session and extracting the matching reply frame. */
static int lsp_delegate_compiler(const char *uri, const char *req_msg, char *reply_out, size_t cap) {
    Buf open_json;
    Buf sess;
    Buf out;
    char sess_path[PATH_MAX];
    char *av[4];
    const char *use_uri = (uri != NULL && uri[0] != 0) ? uri :
                          (lsp_doc_uri[0] != 0 ? lsp_doc_uri : "file:///document.kaze");
    int fd;
    int rc;
    const char *p;
    int found = 0;

    buf_init(&open_json);
    buf_appends(&open_json, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":");
    buf_append_json_str(&open_json, use_uri, strlen(use_uri));
    buf_appends(&open_json, ",\"languageId\":\"kaze\",\"version\":1,\"text\":");
    buf_append_json_str(&open_json, lsp_doc, lsp_doc_len);
    buf_appends(&open_json, "}}}");

    buf_init(&sess);
    lsp_append_frame(&sess, open_json.data, open_json.len);
    lsp_append_frame(&sess, req_msg, strlen(req_msg));
    buf_free(&open_json);

    snprintf(sess_path, sizeof sess_path, "%s/kaze-lsp-sess-XXXXXX", temp_root());
    fd = mkstemp(sess_path);
    if (fd < 0) {
        buf_free(&sess);
        return 0;
    }
    {
        int wrote = write_fd_all(fd, sess.data, sess.len);
        if (close(fd) != 0) wrote = -1;
        if (wrote != 0) {
            unlink(sess_path);
            buf_free(&sess);
            return 0;
        }
    }
    buf_free(&sess);

    av[0] = (char *)"kaze";
    av[1] = (char *)"lsp";
    av[2] = sess_path;
    av[3] = NULL;
    buf_init(&out);
    rc = run_compiler(av, &out);
    unlink(sess_path);
    if (rc != 0 || out.data == NULL) {
        buf_free(&out);
        return 0;
    }

    p = out.data;
    while (p != NULL && (size_t)(p - out.data) < out.len) {
        const char *cl = NULL;
        const char *hdr_end = NULL;
        long len = -1;
        while (*p != 0 && (*p == '\r' || *p == '\n')) p++;
        if (strncasecmp(p, "Content-Length:", 15) != 0) {
            const char *nl = strchr(p, '\n');
            if (nl == NULL) break;
            p = nl + 1;
            continue;
        }
        cl = p + 15;
        len = strtol(cl, NULL, 10);
        hdr_end = strstr(p, "\r\n\r\n");
        if (hdr_end != NULL) hdr_end += 4;
        else {
            hdr_end = strstr(p, "\n\n");
            if (hdr_end != NULL) hdr_end += 2;
        }
        if (hdr_end == NULL || len < 0 || (size_t)(hdr_end - out.data) + (size_t)len > out.len) break;
        {
            char *frame = (char *)xmalloc((size_t)len + 1);
            memcpy(frame, hdr_end, (size_t)len);
            frame[len] = 0;
            if (strstr(frame, "\"id\":") != NULL && (size_t)len < cap) {
                memcpy(reply_out, frame, (size_t)len + 1);
                found = 1;
            }
            free(frame);
        }
        p = hdr_end + (size_t)len;
    }
    buf_free(&out);
    return found;
}

static int read_frame(void) {
    char header[512];
    for (;;) {
        if (fgets(header, sizeof header, stdin) == NULL) return 1;
        if (strncasecmp(header, "Content-Length:", 15) == 0) break;
    }
    {
        char *end = NULL;
        long len = strtol(header + 15, &end, 10);
        size_t got = 0;
        if (end == header + 15 || (*end != 0 && *end != '\r' && *end != '\n' && *end != ' ')) return 2;
        if (len < 0 || len > (long)sizeof lsp_msg - 1) return 2;
        while (fgets(header, sizeof header, stdin) != NULL) {
            if (strcmp(header, "\r\n") == 0 || strcmp(header, "\n") == 0) break;
        }
        if (len == 0) return 3;
        while (got < (size_t)len) {
            size_t n = fread(lsp_msg + got, 1, (size_t)len - got, stdin);
            if (n == 0) return 1;
            got += n;
        }
        lsp_msg[got] = 0;
    }
    return 0;
}

static int more_input(int ms) {
    struct pollfd pfd;
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    pfd.revents = 0;
    return poll(&pfd, 1, ms) > 0;
}

/* ------------------------------------------------------------------ */
/* Debug Adapter Protocol (Phase 20)                                   */
/*                                                                     */
/* `kaze lsp --dap` speaks DAP on stdin/stdout and drives lldb-dap for */
/* the compiled C99 debug binary. The pure-Kaze engine              */
/* (compiler/dap.kaze) produces the `#line` debug C and translates    */
/* telemetry expressions; this host owns the pipes, the launch        */
/* translation, seq remapping and the `kaze/telemetry` aggregation.   */
/* ------------------------------------------------------------------ */

typedef struct {
    int internal_seq;
    char client_seq[64];
} DapSeq;

typedef struct {
    int in_fd;
    int out_fd;
    pid_t pid;
    Buf in_buf;
    int next_seq;
    DapSeq map[4096];
    int nmap;
    Buf pending;   /* frames read while serving a synchronous telemetry request */
    int child_eof;
} DapConn;

static int dap_json_string_span(const char *json, const char *key,
                                size_t *start, size_t *len, size_t from);
static char *dap_str_replace(const char *src, size_t start, size_t len, const char *repl);

/* Find `"key"` at any depth (first match at or after `from`) and report the
 * span of its value including quotes for strings. */
static int dap_json_span_from(const char *json, const char *key, size_t *start,
                              size_t *len, size_t from) {
    size_t klen = strlen(key);
    const char *p = json + from;
    while ((p = strchr(p, '"')) != NULL) {
        const char *q = p + 1;
        while (*q != 0 && *q != '"') {
            if (*q == '\\' && q[1] != 0) q++;
            q++;
        }
        if (*q != '"') return 0;
        if ((size_t)(q - p - 1) == klen && strncmp(p + 1, key, klen) == 0) {
            const char *v = q + 1;
            while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
            if (*v == ':') {
                v++;
                while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
                if (*v == '"') {
                    const char *e = v + 1;
                    while (*e != 0 && *e != '"') {
                        if (*e == '\\' && e[1] != 0) e++;
                        e++;
                    }
                    if (*e != '"') return 0;
                    *start = (size_t)(v - json);
                    *len = (size_t)(e - v + 1);
                    return 1;
                }
                {
                    const char *e = v;
                    while (*e != 0 && *e != ',' && *e != '}' && *e != ']' &&
                           *e != ' ' && *e != '\r' && *e != '\n' && *e != '\t') e++;
                    if (e == v) return 0;
                    *start = (size_t)(v - json);
                    *len = (size_t)(e - v);
                    return 1;
                }
            }
        }
        p = q + 1;
    }
    return 0;
}

static int dap_json_string_span(const char *json, const char *key,
                                size_t *start, size_t *len, size_t from) {
    if (!dap_json_span_from(json, key, start, len, from)) return 0;
    return json[*start] == '"';
}

/* Find "key" only at the top level of the JSON object (depth 1), skipping
 * strings and nested objects/arrays. lldb-dap emits keys alphabetically, so the
 * body object precedes the top-level type/seq keys and a naive scan would
 * match a nested "type" inside the body first. */
static int dap_json_top_span(const char *json, const char *key, size_t *start,
                             size_t *len) {
    size_t klen = strlen(key);
    const char *p = json;
    int depth = 0;
    while (*p != 0) {
        char c = *p;
        if (c == '"') {
            const char *q = p + 1;
            while (*q != 0 && *q != '"') {
                if (*q == '\\' && q[1] != 0) q++;
                q++;
            }
            if (*q != '"') return 0;
            if (depth == 1 && (size_t)(q - p - 1) == klen && strncmp(p + 1, key, klen) == 0) {
                const char *v = q + 1;
                while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
                if (*v == ':') {
                    v++;
                    while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
                    if (*v == '"') {
                        const char *e = v + 1;
                        while (*e != 0 && *e != '"') {
                            if (*e == '\\' && e[1] != 0) e++;
                            e++;
                        }
                        if (*e != '"') return 0;
                        *start = (size_t)(v - json);
                        *len = (size_t)(e - v + 1);
                        return 1;
                    }
                    {
                        const char *e = v;
                        while (*e != 0 && *e != ',' && *e != '}' && *e != ']' &&
                               *e != ' ' && *e != '\r' && *e != '\n' && *e != '\t') e++;
                        if (e == v) return 0;
                        *start = (size_t)(v - json);
                        *len = (size_t)(e - v);
                        return 1;
                    }
                }
                return 0;
            }
            p = q + 1;
            continue;
        }
        if (c == '{' || c == '[') depth++;
        else if (c == '}' || c == ']') depth--;
        p++;
    }
    return 0;
}

static char *dap_str_replace(const char *src, size_t start, size_t len, const char *repl) {
    size_t slen = strlen(src);
    size_t rlen = strlen(repl);
    size_t outlen = slen - len + rlen;
    char *out = (char *)xmalloc(outlen + 1);
    memcpy(out, src, start);
    memcpy(out + start, repl, rlen);
    memcpy(out + start + rlen, src + start + len, slen - start - len + 1);
    return out;
}

/* Unescape a JSON string value span (including quotes) into out. */
static void dap_json_unquote(const char *span, size_t len, char *out, size_t cap) {
    size_t i = 0, o = 0;
    if (len >= 2 && span[0] == '"') {
        i = 1;
        if (len >= 2 && span[len - 1] == '"') len -= 1;
    }
    while (i < len && o + 1 < cap) {
        char c = span[i++];
        if (c == '\\' && i < len) {
            char e = span[i++];
            if (e == 'n') c = '\n';
            else if (e == 'r') c = '\r';
            else if (e == 't') c = '\t';
            else c = e;
        }
        out[o++] = c;
    }
    out[o] = 0;
}

static int dap_abs_path(const char *path, char *out, size_t cap) {
    if (path[0] == '/') {
        snprintf(out, cap, "%s", path);
        return 0;
    }
    {
        char *cwd = getcwd(NULL, 0);
        if (cwd == NULL) cwd = xstrdup(".");
        snprintf(out, cap, "%s/%s", cwd, path);
        free(cwd);
    }
    return 0;
}

static int dap_write_frame(int fd, const char *body, size_t len) {
    char hdr[64];
    int n = snprintf(hdr, sizeof hdr, "Content-Length: %lu\r\n\r\n", (unsigned long)len);
    if (n <= 0) return -1;
    if (write_fd_all(fd, hdr, (size_t)n) != 0) return -1;
    return write_fd_all(fd, body, len);
}

/* Read one frame from the connection, waiting up to timeout_ms (0 = block).
 * Returns 1 when a frame is in out (caller frees), 0 on timeout, -1 on EOF. */
static int dap_read_frame(DapConn *c, char **out, size_t *out_len, int timeout_ms) {
    for (;;) {
        char *hdr_end = NULL;
        long cl = -1;
        {
            size_t i;
            for (i = 0; i + 3 < c->in_buf.len; i++) {
                if (memcmp(c->in_buf.data + i, "\r\n\r\n", 4) == 0) {
                    hdr_end = c->in_buf.data + i;
                    break;
                }
            }
            if (hdr_end == NULL) {
                for (i = 0; i + 1 < c->in_buf.len; i++) {
                    if (c->in_buf.data[i] == '\n' && c->in_buf.data[i + 1] == '\n') {
                        hdr_end = c->in_buf.data + i;
                        break;
                    }
                }
            }
        }
        if (hdr_end != NULL) {
            const char *p = c->in_buf.data;
            size_t body_off;
            char hdr[1024];
            size_t hlen;
            const char *q = hdr_end;
            while (q > c->in_buf.data && (q[-1] == '\n' || q[-1] == '\r')) q--;
            hlen = (size_t)(q - c->in_buf.data);
            if (hlen >= sizeof hdr) hlen = sizeof hdr - 1;
            memcpy(hdr, p, hlen);
            hdr[hlen] = 0;
            {
                size_t hi;
                for (hi = 0; hi + 15 < hlen; hi++) {
                    if (strncasecmp(hdr + hi, "Content-Length:", 15) == 0) {
                        cl = strtol(hdr + hi + 15, NULL, 10);
                        break;
                    }
                }
            }
            body_off = (size_t)((hdr_end - c->in_buf.data) + 4);
            if (cl >= 0 && c->in_buf.len >= body_off + (size_t)cl) {
                char *body = (char *)xmalloc((size_t)cl + 1);
                memcpy(body, c->in_buf.data + body_off, (size_t)cl);
                body[cl] = 0;
                {
                    size_t remaining = c->in_buf.len - (body_off + (size_t)cl);
                    memmove(c->in_buf.data, c->in_buf.data + body_off + (size_t)cl, remaining);
                    c->in_buf.len = remaining;
                }
                *out = body;
                *out_len = (size_t)cl;
                return 1;
            }
        }
        if (c->child_eof) return -1;
        {
            struct pollfd pfd;
            int pr;
            char chunk[65536];
            ssize_t n;
            pfd.fd = c->out_fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            pr = poll(&pfd, 1, timeout_ms < 0 ? -1 : timeout_ms);
            if (pr == 0) return 0;
            if (pr < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            n = read(c->out_fd, chunk, sizeof chunk);
            if (n <= 0) {
                c->child_eof = 1;
                return -1;
            }
            buf_append(&c->in_buf, chunk, (size_t)n);
        }
    }
}

/* Rewrite the outgoing client request: replace `seq` with an internal number
 * and remember the client's original token for the response mapping. */
static char *dap_rewrite_request(DapConn *c, const char *json, int *internal_out) {
    size_t s = 0, l = 0;
    int internal = ++c->next_seq;
    char *rewritten;
    if (!dap_json_top_span(json, "seq", &s, &l)) {
        if (internal_out) *internal_out = 0;
        return xstrdup(json);
    }
    if (c->nmap < (int)(sizeof c->map / sizeof c->map[0])) {
        char tmp[64];
        size_t cl = l < sizeof tmp - 1 ? l : sizeof tmp - 1;
        memcpy(tmp, json + s, cl);
        tmp[cl] = 0;
        c->map[c->nmap].internal_seq = internal;
        snprintf(c->map[c->nmap].client_seq, sizeof c->map[0].client_seq, "%s", tmp);
        c->nmap++;
    }
    {
        char num[32];
        snprintf(num, sizeof num, "%d", internal);
        rewritten = dap_str_replace(json, s, l, num);
    }
    if (internal_out) *internal_out = internal;
    return rewritten;
}

/* Rewrite a child-originated message before it goes to the client: response
 * request_seq through the map, and assign a fresh outgoing seq. */
static char *dap_rewrite_child(DapConn *c, const char *json) {
    char *cur = xstrdup(json);
    size_t s = 0, l = 0;
    if (dap_json_top_span(cur, "request_seq", &s, &l)) {
        long want = strtol(cur + s, NULL, 10);
        int k;
        for (k = 0; k < c->nmap; k++) {
            if (c->map[k].internal_seq == (int)want) {
                char *next = dap_str_replace(cur, s, l, c->map[k].client_seq);
                free(cur);
                cur = next;
                break;
            }
        }
    }
    s = 0; l = 0;
    if (dap_json_top_span(cur, "seq", &s, &l)) {
        char num[32];
        snprintf(num, sizeof num, "%d", ++c->next_seq);
        {
            char *next = dap_str_replace(cur, s, l, num);
            free(cur);
            cur = next;
        }
    }
    return cur;
}

static int dap_conn_spawn(DapConn *c, const char *adapter, char *const argv[]) {
    int to_child[2];
    int from_child[2];
    pid_t pid;
    memset(c, 0, sizeof *c);
    c->in_fd = -1;
    c->out_fd = -1;
    buf_init(&c->in_buf);
    buf_init(&c->pending);
    if (pipe(to_child) != 0) return -1;
    if (pipe(from_child) != 0) {
        close(to_child[0]); close(to_child[1]);
        return -1;
    }
    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        close(to_child[0]); close(to_child[1]);
        close(from_child[0]); close(from_child[1]);
        return -1;
    }
    if (pid == 0) {
        close(to_child[1]);
        close(from_child[0]);
        if (dup2(to_child[0], STDIN_FILENO) < 0) _exit(127);
        if (dup2(from_child[1], STDOUT_FILENO) < 0) _exit(127);
        close(to_child[0]);
        close(from_child[1]);
        execvp(adapter, argv);
        _exit(127);
    }
    close(to_child[0]);
    close(from_child[1]);
    c->in_fd = to_child[1];
    c->out_fd = from_child[0];
    c->pid = pid;
    return 0;
}

static int dap_send_child(DapConn *c, const char *body, size_t len) {
    return dap_write_frame(c->in_fd, body, len);
}

static void dap_send_client_raw(const char *body, size_t len) {
    (void)dap_write_frame(STDOUT_FILENO, body, len);
}

static void dap_send_client_json(const char *body) {
    dap_send_client_raw(body, strlen(body));
}

static void dap_sanitize_diag(const char *src, size_t len, char *dst, size_t cap) {
    size_t i, j = 0;
    for (i = 0; i < len && j + 1 < cap; i++) {
        char ch = src[i];
        if (ch == '\n' || ch == '\r' || ch == '\t') {
            if (j > 0 && dst[j - 1] != ' ') dst[j++] = ' ';
        } else {
            dst[j++] = ch;
        }
    }
    while (j > 0 && dst[j - 1] == ' ') j--;
    dst[j] = 0;
}

static void dap_send_request_error(const char *json, const char *command, const char *message) {
    size_t s = 0, l = 0;
    Buf b;
    buf_init(&b);
    buf_appends(&b, "{\"type\":\"response\",\"success\":false,\"command\":");
    buf_append_json_str(&b, command != NULL ? command : "",
                        strlen(command != NULL ? command : ""));
    buf_appends(&b, ",\"request_seq\":");
    if (json != NULL && dap_json_top_span(json, "seq", &s, &l)) {
        buf_append(&b, json + s, l);
    } else {
        buf_appends(&b, "null");
    }
    buf_appends(&b, ",\"message\":");
    buf_append_json_str(&b, message, strlen(message));
    buf_appends(&b, ",\"body\":{\"error\":{\"id\":1,\"format\":");
    buf_append_json_str(&b, message, strlen(message));
    buf_appends(&b, ",\"variables\":{}}}}");
    dap_send_client_json(b.data);
    buf_free(&b);
}

static const char *dap_find_adapter(void) {
    const char *env = getenv("KAZE_LLDB_DAP");
    static const char *const candidates[] = {
        "/Applications/Xcode.app/Contents/Developer/usr/bin/lldb-dap",
        "/usr/bin/lldb-dap",
        "/opt/homebrew/opt/llvm/bin/lldb-dap",
        "/usr/local/opt/llvm/bin/lldb-dap",
        NULL
    };
    int i;
    if (env != NULL && env[0] != 0) return env;
    for (i = 0; candidates[i] != NULL; i++) {
        if (access(candidates[i], X_OK) == 0) return candidates[i];
    }
    return "lldb-dap";
}

/* Ask the pure-Kaze engine (compiler/dap.kaze) to insert debug `#line`
 * anchors and the telemetry helpers into the emitted C. */
static int dap_debug_source_c(const char *source, const char *src_abs, const char *tmpdir, char **c_path_out,
                              char *err, size_t err_cap) {
    Buf emitted;
    char *c_path;
    char *dap_av[5];
    Buf out;
    int rc;
    if (compiler_emit_c(source, &emitted) != 0) {
        char diag[400];
        dap_sanitize_diag(emitted.data ? emitted.data : "", emitted.len, diag, sizeof diag);
        if (diag[0] != 0) snprintf(err, err_cap, "kaze-dap: %s", diag);
        else snprintf(err, err_cap, "E_KAZE_IO: kaze-dap: could not lower %s to C", source);
        buf_free(&emitted);
        return -1;
    }
    c_path = xasprintf("%s/kaze-dbg-%ld.c", tmpdir, (long)getpid());
    if (write_tracked(c_path, emitted.data, emitted.len, 0644) != 0) {
        buf_free(&emitted);
        free(c_path);
        return -1;
    }
    buf_free(&emitted);
    setenv("KAZE_DAP_SOURCE", src_abs, 1);
    dap_av[0] = (char *)"kaze";
    dap_av[1] = (char *)"dap";
    dap_av[2] = c_path;
    dap_av[3] = (char *)"debug-c";
    dap_av[4] = NULL;
    buf_init(&out);
    rc = run_compiler(dap_av, &out);
    unsetenv("KAZE_DAP_SOURCE");
    if (rc != 0 || out.len == 0 || strstr(out.data ? out.data : "", "#line") == NULL) {
        buf_free(&out);
        free(c_path);
        return -1;
    }
    {
        char *tagged = xasprintf("%s/kaze-dbg-%ld-tagged.c", tmpdir, (long)getpid());
        if (write_tracked(tagged, out.data, out.len, 0644) != 0) {
            buf_free(&out);
            free(c_path);
            free(tagged);
            return -1;
        }
        buf_free(&out);
        /* Keep the tagged translation unit; remove the intermediate. */
        unlink(c_path);
        free(c_path);
        *c_path_out = tagged;
    }
    return 0;
}

/* Build the debug executable for the launch request. Returns 0 on success. */
static int dap_build_binary(const char *source, const char *src_abs, const char *tmpdir,
                            char **bin_out, char *err, size_t err_cap) {
    char *tagged = NULL;
    char *bin;
    BuildOpts opts;
    Features features;
    StrVec inputs;
    Buf c;
    int rc;
    err[0] = 0;
    {
        Buf checked;
        if (compiler_check(source, &checked) != 0) {
            char diag[400];
            dap_sanitize_diag(checked.data ? checked.data : "", checked.len, diag, sizeof diag);
            if (strstr(diag, "E_KAZE_") == NULL) {
                snprintf(err, err_cap, "E_KAZE_PARSE: kaze-dap: %s", diag[0] ? diag : "the source does not check");
            } else {
                snprintf(err, err_cap, "kaze-dap: %s", diag);
            }
            buf_free(&checked);
            return -1;
        }
        buf_free(&checked);
    }
    if (dap_debug_source_c(source, src_abs, tmpdir, &tagged, err, err_cap) != 0) {
        if (err[0] == 0) snprintf(err, err_cap, "E_KAZE_IO: kaze-dap: could not prepare debug C for %s", source);
        return -1;
    }
    bin = xasprintf("%s/kaze-dbg-bin", tmpdir);
    buf_init(&c);
    if (read_file(tagged, &c) != 0) {
        snprintf(err, err_cap, "kaze-dap: cannot read %s", tagged);
        buf_free(&c);
        free(tagged);
        free(bin);
        return -1;
    }
    detect_features(c.data, &features);
    buf_free(&c);
    build_opts_init(&opts);
    opts.debug = 1;
    vec_init(&inputs);
    argv_push(&inputs, tagged);
    {
        char *kir_rt_src = path_join(tmpdir, "kaze_kir_rt.c");
        if (embedded_write_suffix(tmpdir, ".h") == 0 &&
            embedded_write(tmpdir, "kaze_kir_rt.c") == 0) {
            vec_push_owned(&inputs, kir_rt_src);
        } else {
            free(kir_rt_src);
        }
    }
    rc = link_program_inputs(&inputs, tmpdir, NULL, &opts, &features, bin);
    vec_free(&inputs);
    if (rc != 0) {
        snprintf(err, err_cap, "kaze-dap: C compiler failed to build the debug binary");
        free(tagged);
        free(bin);
        return -1;
    }
    track_path(bin);
    free(tagged);
    *bin_out = bin;
    return 0;
}

/* Translate a telemetry expression via compiler/dap.kaze `dap expr`. */
static int dap_translate_expression(const char *expr, char *out, size_t cap) {
    char expr_path[PATH_MAX];
    char *av[5];
    Buf b;
    int fd;
    int rc;
    out[0] = 0;
    snprintf(expr_path, sizeof expr_path, "%s/kaze-dap-expr-XXXXXX", temp_root());
    fd = mkstemp(expr_path);
    if (fd < 0) return 0;
    if (write_fd_all(fd, expr, strlen(expr)) != 0 || close(fd) != 0) {
        unlink(expr_path);
        return 0;
    }
    av[0] = (char *)"kaze";
    av[1] = (char *)"dap";
    av[2] = expr_path;
    av[3] = (char *)"expr";
    av[4] = NULL;
    buf_init(&b);
    rc = run_compiler(av, &b);
    unlink(expr_path);
    if (rc == 0 && b.len > 0) {
        size_t n = b.len;
        const char *p = b.data;
        while (n > 0 && (p[n - 1] == '\n' || p[n - 1] == '\r' || p[n - 1] == ' ')) n--;
        if (n > 0 && n < cap) {
            memcpy(out, p, n);
            out[n] = 0;
        }
    }
    buf_free(&b);
    return out[0] != 0;
}

/* Send one evaluate request to lldb-dap and wait for its response while
 * buffering any events for later delivery to the client. */
static char *dap_sync_evaluate(DapConn *c, const char *expr, const char *frame_id, long *num_out) {
    int internal = ++c->next_seq;
    char *result = NULL;
    {
        Buf msg;
        char seq_buf[32];
        snprintf(seq_buf, sizeof seq_buf, "%d", internal);
        buf_init(&msg);
        buf_appends(&msg, "{\"seq\":");
        buf_appends(&msg, seq_buf);
        buf_appends(&msg, ",\"type\":\"request\",\"command\":\"evaluate\",\"arguments\":{\"expression\":");
        buf_append_json_str(&msg, expr, strlen(expr));
        buf_appends(&msg, ",\"context\":\"repl\"");
        if (frame_id != NULL && frame_id[0] != 0) {
            buf_appends(&msg, ",\"frameId\":");
            buf_appends(&msg, frame_id);
        }
        buf_appends(&msg, "}}");
        if (dap_send_child(c, msg.data, msg.len) != 0) {
            buf_free(&msg);
            return NULL;
        }
        buf_free(&msg);
    }
    for (;;) {
        char *frame = NULL;
        size_t flen = 0;
        int r = dap_read_frame(c, &frame, &flen, 10000);
        if (r <= 0) {
            free(frame);
            break;
        }
        {
            size_t s = 0, l = 0;
            int is_resp = 0;
            if (dap_json_top_span(frame, "type", &s, &l)) {
                char t[16];
                dap_json_unquote(frame + s, l, t, sizeof t);
                is_resp = strcmp(t, "response") == 0;
            }
            if (is_resp && dap_json_top_span(frame, "request_seq", &s, &l)) {
                long rs = strtol(frame + s, NULL, 10);
                if (rs == internal) {
                    if (dap_json_string_span(frame, "result", &s, &l, 0)) {
                        char tmp[512];
                        dap_json_unquote(frame + s, l, tmp, sizeof tmp);
                        result = xstrdup(tmp);
                        if (num_out != NULL) {
                            char *eq = strrchr(result, '=');
                            *num_out = eq ? strtol(eq + 1, NULL, 10) : strtol(result, NULL, 10);
                        }
                    }
                    free(frame);
                    break;
                }
            }
            /* Buffer events / unrelated messages for the client loop. */
            {
                char hdr[64];
                int n = snprintf(hdr, sizeof hdr, "Content-Length: %lu\r\n\r\n", (unsigned long)flen);
                if (n > 0) {
                    buf_append(&c->pending, hdr, (size_t)n);
                    buf_append(&c->pending, frame, flen);
                }
            }
            free(frame);
        }
    }
    return result;
}

/* Handle a `kaze/telemetry` custom request: aggregate live arena and fiber
 * measurements from the stopped frame. Returns 1 when handled. */
static int dap_handle_telemetry(DapConn *c, const char *json) {
    size_t s = 0, l = 0;
    char client_seq[64] = "null";
    long arena_used = 0, arena_cap = 0, fibers_live = 0, fibers_decl = 0, switches = 0;
    char *r1, *r2, *r3, *r4, *r5;
    if (!dap_json_top_span(json, "seq", &s, &l)) return 0;
    {
        size_t cl = l < sizeof client_seq - 1 ? l : sizeof client_seq - 1;
        memcpy(client_seq, json + s, cl);
        client_seq[cl] = 0;
    }
    {
        size_t fs = 0, fl = 0;
        char fid[64];
        const char *frame_id = NULL;
        if (dap_json_span_from(json, "frameId", &fs, &fl, 0) && fl < sizeof fid) {
            memcpy(fid, json + fs, fl);
            fid[fl] = 0;
            frame_id = fid;
        }
    r1 = dap_sync_evaluate(c, "kz_dap_arena_used()", frame_id, &arena_used);
        r2 = dap_sync_evaluate(c, "kz_dap_arena_capacity()", frame_id, &arena_cap);
        r3 = dap_sync_evaluate(c, "kz_dap_fibers_live()", frame_id, &fibers_live);
        r4 = dap_sync_evaluate(c, "kz_dap_fibers_declared()", frame_id, &fibers_decl);
        r5 = dap_sync_evaluate(c, "kz_dap_switches()", frame_id, &switches);
    }
    free(r1); free(r2); free(r3); free(r4); free(r5);
    {
        Buf out;
        buf_init(&out);
        buf_appends(&out, "{\"type\":\"response\",\"success\":true,\"command\":\"kaze/telemetry\",\"request_seq\":");
        buf_appends(&out, client_seq);
        buf_appends(&out, ",\"body\":{");
        buf_appends(&out, "\"arena_used\":");
        buf_appends(&out, xasprintf("%ld", arena_used));
        buf_appends(&out, ",\"arena_capacity\":");
        buf_appends(&out, xasprintf("%ld", arena_cap));
        buf_appends(&out, ",\"fibers_live\":");
        buf_appends(&out, xasprintf("%ld", fibers_live));
        buf_appends(&out, ",\"fibers_declared\":");
        buf_appends(&out, xasprintf("%ld", fibers_decl));
        buf_appends(&out, ",\"switches\":");
        buf_appends(&out, xasprintf("%ld", switches));
        buf_appends(&out, "}}");
        dap_send_client_json(out.data);
        buf_free(&out);
    }
    /* Flush buffered events as-is. */
    if (c->pending.len > 0) {
        dap_send_client_raw(c->pending.data, c->pending.len);
        c->pending.len = 0;
        c->pending.data[0] = 0;
    }
    return 1;
}

static int cmd_dap(void) {
    DapConn c;
    const char *adapter = dap_find_adapter();
    char *av[3];
    char *tmpdir = make_temp_dir("kaze-dap-");
    char *debug_bin = NULL;
    int rc = 0;
    int saw_disconnect = 0;

    if (tmpdir == NULL) return KAZE_EXIT_USAGE;
    av[0] = (char *)adapter;
    av[1] = NULL;
    if (dap_conn_spawn(&c, adapter, av) != 0) {
        fprintf(stderr, "kaze lsp --dap: cannot start %s\n", adapter);
        return KAZE_EXIT_USAGE;
    }
    for (;;) {
        struct pollfd fds[2];
        int pr;
        fds[0].fd = STDIN_FILENO;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        fds[1].fd = c.out_fd;
        fds[1].events = POLLIN;
        fds[1].revents = 0;
        if (c.pending.len > 0) {
            dap_send_client_raw(c.pending.data, c.pending.len);
            c.pending.len = 0;
        }
        pr = poll(fds, 2, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            char *frame = NULL;
            size_t flen = 0;
            int r = dap_read_frame(&c, &frame, &flen, 0);
            if (r < 0) {
                free(frame);
                break;
            }
            if (r > 0) {
                /* Drop the module/memory storm lldb-dap emits for system libs. */
                int drop = 0;
                size_t s = 0, l = 0;
                if (dap_json_top_span(frame, "type", &s, &l)) {
                    char t[16];
                    dap_json_unquote(frame + s, l, t, sizeof t);
                    if (strcmp(t, "event") == 0 && dap_json_top_span(frame, "event", &s, &l)) {
                        char e[32];
                        dap_json_unquote(frame + s, l, e, sizeof e);
                        if (strcmp(e, "module") == 0 || strcmp(e, "memory") == 0) drop = 1;
                    }
                }
                if (!drop) {
                    char *rw = dap_rewrite_child(&c, frame);
                    dap_send_client_json(rw);
                    free(rw);
                }
                free(frame);
            }
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            int r = read_frame();
            const char *json;
            size_t s = 0, l = 0;
            char command[64] = "";
            if (r == 1 || r == 2) {
                saw_disconnect = saw_disconnect || (r == 1);
                break;
            }
            if (r == 3) continue;
            json = lsp_msg;
            if (dap_json_top_span(json, "command", &s, &l)) {
                dap_json_unquote(json + s, l, command, sizeof command);
            }
            if (strcmp(command, "initialize") == 0 || strcmp(command, "configurationDone") == 0 ||
                strcmp(command, "setBreakpoints") == 0 || strcmp(command, "next") == 0 ||
                strcmp(command, "stepIn") == 0 || strcmp(command, "stepOut") == 0 ||
                strcmp(command, "continue") == 0 || strcmp(command, "pause") == 0 ||
                strcmp(command, "stackTrace") == 0 || strcmp(command, "scopes") == 0 ||
                strcmp(command, "variables") == 0 || strcmp(command, "threads") == 0 ||
                strcmp(command, "disconnect") == 0 || strcmp(command, "terminate") == 0 ||
                strcmp(command, "source") == 0 || strcmp(command, "loadedSources") == 0) {
                char *rw = dap_rewrite_request(&c, json, NULL);
                if (strcmp(command, "disconnect") == 0) saw_disconnect = 1;
                dap_send_child(&c, rw, strlen(rw));
                free(rw);
            } else if (strcmp(command, "launch") == 0) {
                size_t ps = 0, pl = 0;
                char src_path[PATH_MAX] = "";
                char src_abs[PATH_MAX] = "";
                char err[512];
                if (dap_json_string_span(json, "program", &ps, &pl, 0)) {
                    dap_json_unquote(json + ps, pl, src_path, sizeof src_path);
                } else if (dap_json_string_span(json, "source", &ps, &pl, 0)) {
                    dap_json_unquote(json + ps, pl, src_path, sizeof src_path);
                }
                if (src_path[0] == 0) {
                    dap_send_request_error(json, command, "kaze-dap: launch expects a 'program' path to a .kaze source");
                    continue;
                }
                dap_abs_path(src_path, src_abs, sizeof src_abs);
                if (!is_regular(src_abs)) {
                    char msg[1024];
                    snprintf(msg, sizeof msg, "E_KAZE_IO: kaze-dap: no such source file: %s", src_abs);
                    dap_send_request_error(json, command, msg);
                    continue;
                }
                if (debug_bin == NULL) {
                    if (dap_build_binary(src_abs, src_abs, tmpdir, &debug_bin, err, sizeof err) != 0) {
                        dap_send_request_error(json, command, err);
                        continue;
                    }
                }
                {
                    size_t prog_s = 0, prog_l = 0;
                    char *json2;
                    if (!dap_json_string_span(json, "program", &prog_s, &prog_l, 0) &&
                        dap_json_string_span(json, "source", &prog_s, &prog_l, 0)) {
                        /* Replace "source" with "program" is easier by adding a program key. */
                        prog_s = 0;
                        prog_l = 0;
                    }
                    if (prog_s > 0) {
                        Buf q;
                        buf_init(&q);
                        buf_append_json_str(&q, debug_bin, strlen(debug_bin));
                        json2 = dap_str_replace(json, prog_s, prog_l, q.data);
                        buf_free(&q);
                    } else {
                        Buf nb;
                        buf_init(&nb);
                        nb.data = (char *)json; /* borrow for prefix construction */
                        {
                            Buf add;
                            buf_init(&add);
                            buf_appends(&add, "\"program\":");
                            buf_append_json_str(&add, debug_bin, strlen(debug_bin));
                            buf_appends(&add, ",");
                            {
                                size_t s2 = 0, l2 = 0;
                                size_t at = (size_t)(strchr(json, '{') - json) + 1;
                                (void)s2; (void)l2;
                                json2 = (char *)xmalloc(strlen(json) + add.len + 2);
                                memcpy(json2, json, at);
                                memcpy(json2 + at, add.data, add.len);
                                strcpy(json2 + at + add.len, json + at);
                            }
                            buf_free(&add);
                        }
                        buf_free(&nb);
                    }
                    {
                        /* Ensure cwd points at the source directory. */
                        char dir[PATH_MAX];
                        char *slash = strrchr(src_abs, '/');
                        char *cwd_json;
                        size_t cs = 0, cl = 0;
                        snprintf(dir, sizeof dir, "%s", src_abs);
                        if (slash != NULL) *strchr(dir, '/') = 0;
                        if (slash != NULL && slash != src_abs) {
                            size_t dlen = (size_t)(slash - src_abs);
                            if (dlen < sizeof dir) {
                                memcpy(dir, src_abs, dlen);
                                dir[dlen] = 0;
                            }
                        } else {
                            snprintf(dir, sizeof dir, "/");
                        }
                        if (dap_json_string_span(json2, "cwd", &cs, &cl, 0)) {
                            Buf q;
                            buf_init(&q);
                            buf_append_json_str(&q, dir, strlen(dir));
                            cwd_json = dap_str_replace(json2, cs, cl, q.data);
                            buf_free(&q);
                            free(json2);
                            json2 = cwd_json;
                        }
                        {
                            char *rw = dap_rewrite_request(&c, json2, NULL);
                            dap_send_child(&c, rw, strlen(rw));
                            free(rw);
                        }
                        free(json2);
                    }
                }
            } else if (strcmp(command, "evaluate") == 0) {
                size_t es = 0, el = 0;
                if (dap_json_string_span(json, "expression", &es, &el, 0)) {
                    char expr[512];
                    char helper[256];
                    dap_json_unquote(json + es, el, expr, sizeof expr);
                    if (dap_translate_expression(expr, helper, sizeof helper) && helper[0] != 0) {
                        Buf q;
                        char *json2;
                        buf_init(&q);
                        buf_append_json_str(&q, helper, strlen(helper));
                        json2 = dap_str_replace(json, es, el, q.data);
                        buf_free(&q);
                        {
                            char *rw = dap_rewrite_request(&c, json2, NULL);
                            dap_send_child(&c, rw, strlen(rw));
                            free(rw);
                        }
                        free(json2);
                        continue;
                    }
                }
                {
                    char *rw = dap_rewrite_request(&c, json, NULL);
                    dap_send_child(&c, rw, strlen(rw));
                    free(rw);
                }
            } else if (strcmp(command, "kaze/telemetry") == 0) {
                if (!dap_handle_telemetry(&c, json)) {
                    dap_send_request_error(json, command, "E_KAZE_ARGS: kaze/telemetry: missing seq");
                }
            } else {
                /* Unknown requests are forwarded so lldb-dap can answer. */
                char *rw = dap_rewrite_request(&c, json, NULL);
                dap_send_child(&c, rw, strlen(rw));
                free(rw);
            }
        }
    }
    if (c.in_fd >= 0) close(c.in_fd);
    if (c.out_fd >= 0) close(c.out_fd);
    if (c.pid > 0) {
        int status;
        if (waitpid(c.pid, &status, WNOHANG) == 0) {
            kill(c.pid, SIGTERM);
            waitpid(c.pid, &status, 0);
        }
    }
    buf_free(&c.in_buf);
    buf_free(&c.pending);
    free(debug_bin);
    return rc;
}

static int cmd_lsp(int argc, char **argv) {
    int saw_shutdown = 0;
    int pending = 0;
    char pending_uri[512];
    int i;
    int want_dap = 0;
    pending_uri[0] = 0;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--dap") == 0) {
            want_dap = 1;
        } else {
            fprintf(stderr, "kaze lsp: unknown option %s\n", argv[i]);
            return KAZE_EXIT_USAGE;
        }
    }
    if (want_dap) return cmd_dap();
    for (;;) {
        if (pending && !more_input(0)) {
            lsp_publish(pending_uri);
            pending = 0;
        }
        {
            int rc = read_frame();
            char method[128];
            char id_tok[64];
            int has_id;
            if (rc == 1 || rc == 2) {
                if (pending) lsp_publish(pending_uri);
                return rc == 1 ? 0 : 1;
            }
            if (rc == 3) continue;
            if (!json_string(lsp_msg, "\"method\"", method, sizeof method)) continue;
            has_id = json_id_token(lsp_msg, id_tok, sizeof id_tok);
            if (strcmp(method, "initialize") == 0) {
                char body[512];
                snprintf(body, sizeof body,
                         "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"capabilities\":{\"textDocumentSync\":1,\"hoverProvider\":true,\"definitionProvider\":true},\"serverInfo\":{\"name\":\"kaze-lsp\",\"version\":\"%s\"}}}",
                         id_tok, KAZE_VERSION);
                lsp_write(body);
            } else if (strcmp(method, "initialized") == 0) {
                /* notification */
            } else if (strcmp(method, "textDocument/didOpen") == 0 ||
                       strcmp(method, "textDocument/didChange") == 0) {
                char text[1 << 20];
                char uri[512];
                if (json_string(lsp_msg, "\"uri\"", uri, sizeof uri) &&
                    json_string(lsp_msg, "\"text\"", text, sizeof text)) {
                    size_t n = strlen(text);
                    if (n > sizeof lsp_doc - 1) n = sizeof lsp_doc - 1;
                    memcpy(lsp_doc, text, n);
                    lsp_doc[n] = 0;
                    lsp_doc_len = n;
                    snprintf(lsp_doc_uri, sizeof lsp_doc_uri, "%s", uri);
                    snprintf(pending_uri, sizeof pending_uri, "%s", uri);
                    pending = 1;
                }
            } else if (strcmp(method, "textDocument/hover") == 0 ||
                       strcmp(method, "textDocument/definition") == 0) {
                char uri[512] = "";
                char reply[65536];
                (void)json_string(lsp_msg, "\"uri\"", uri, sizeof uri);
                if (uri[0] == 0 && lsp_doc_uri[0] != 0) snprintf(uri, sizeof uri, "%s", lsp_doc_uri);
                if (lsp_delegate_compiler(uri, lsp_msg, reply, sizeof reply)) {
                    lsp_write(reply);
                } else {
                    char fallback[256];
                    snprintf(fallback, sizeof fallback, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":null}", id_tok);
                    lsp_write(fallback);
                }
            } else if (strcmp(method, "shutdown") == 0) {
                char body[256];
                saw_shutdown = 1;
                snprintf(body, sizeof body, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":null}", id_tok);
                lsp_write(body);
            } else if (strcmp(method, "exit") == 0) {
                if (pending) lsp_publish(pending_uri);
                return saw_shutdown ? 0 : 1;
            } else if (has_id) {
                char body[256];
                snprintf(body, sizeof body,
                         "{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32601,\"message\":\"method not found\"}}",
                         id_tok);
                lsp_write(body);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv) {
    const char *cmd;
    int rest_argc;
    char **rest_argv;
    int rc;
    init_paths(argv[0]);
    install_cleanup();
    /* The compiler resolves `std/` from KAZE_STD_DIR and a few conventional
     * prefixes.  An arbitrary installation prefix (the isolated gate uses
     * /tmp/...) is not conventional, so publish the directory discovered from
     * the executable before the compiler child runs.  An explicit user value
     * always wins.
     *
     * When no on-disk stdlib is usable, extract the copy carried inside this
     * executable.  That is what makes a lone `kaze` binary work on a machine
     * with no share/ tree and no source checkout. */
    {
        const char *explicit_std = getenv("KAZE_STD_DIR");
        if (explicit_std == NULL || explicit_std[0] == 0) {
            char *std_dir = find_std_dir();
            if (std_dir == NULL) std_dir = materialize_embedded_std();
            if (std_dir != NULL) {
                setenv("KAZE_STD_DIR", std_dir, 1);
                free(std_dir);
            }
        }
    }
    {
        int argi = 1;
        while (argi < argc) {
            if (strcmp(argv[argi], "--verbose") == 0) {
                g_verbose = 1;
                argi++;
            } else if (strcmp(argv[argi], "--keep-temps") == 0) {
                g_keep_temps = 1;
                argi++;
            } else {
                break;
            }
        }
        if (argi >= argc) {
            usage(stderr);
            return KAZE_EXIT_USAGE;
        }
        cmd = argv[argi];
        rest_argc = argc - argi - 1;
        rest_argv = argv + argi + 1;
    }
    if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0 || strcmp(cmd, "help") == 0) {
        usage(stdout);
        return KAZE_EXIT_OK;
    }
    if (strcmp(cmd, "--version") == 0 || strcmp(cmd, "-V") == 0 || strcmp(cmd, "version") == 0) {
        return cmd_version();
    }
    if (strcmp(cmd, "check") == 0) rc = cmd_check(rest_argc, rest_argv);
    else if (strcmp(cmd, "audit") == 0) rc = cmd_audit(rest_argc, rest_argv);
    else if (strcmp(cmd, "migrate") == 0) rc = cmd_migrate(rest_argc, rest_argv);
    else if (strcmp(cmd, "fmt") == 0) rc = cmd_fmt(rest_argc, rest_argv);
    else if (strcmp(cmd, "emit-c") == 0) rc = cmd_emit_c(rest_argc, rest_argv);
    else if (strcmp(cmd, "compile") == 0) rc = cmd_compile_like("compile", rest_argc, rest_argv);
    else if (strcmp(cmd, "verify-bc") == 0) rc = cmd_verify_bc(rest_argc, rest_argv);
    else if (strcmp(cmd, "asm") == 0) rc = cmd_asm(rest_argc, rest_argv);
    else if (strcmp(cmd, "disasm") == 0) rc = cmd_disasm(rest_argc, rest_argv);
    else if (strcmp(cmd, "run-bc") == 0) rc = cmd_run_bc(rest_argc, rest_argv);
    else if (strcmp(cmd, "sign-bc") == 0) rc = cmd_sign_bc(rest_argc, rest_argv);
    else if (strcmp(cmd, "run-wasm") == 0) rc = cmd_run_wasm(rest_argc, rest_argv);
    else if (strcmp(cmd, "to-machine") == 0) rc = cmd_compile_like("to-machine", rest_argc, rest_argv);
    else if (strcmp(cmd, "to-human") == 0) rc = cmd_compile_like("to-human", rest_argc, rest_argv);
    else if (strcmp(cmd, "ast-hash") == 0) rc = cmd_compile_like("ast-hash", rest_argc, rest_argv);
    else if (strcmp(cmd, "patch") == 0) rc = cmd_patch(rest_argc, rest_argv);
    else if (strcmp(cmd, "emit-ir") == 0) rc = cmd_compile_like("emit-ir", rest_argc, rest_argv);
    else if (strcmp(cmd, "emit-kir") == 0) rc = cmd_compile_like("emit-kir", rest_argc, rest_argv);
    else if (strcmp(cmd, "emit-kir-c") == 0) rc = cmd_compile_like("emit-kir-c", rest_argc, rest_argv);
    else if (strcmp(cmd, "emit-kir-qbe") == 0) rc = cmd_compile_like("emit-kir-qbe", rest_argc, rest_argv);
    else if (strcmp(cmd, "emit-kir-bc-text") == 0) rc = cmd_compile_like("emit-kir-bc-text", rest_argc, rest_argv);
    else if (strcmp(cmd, "emit-kir-bc") == 0) rc = cmd_emit_kir_bc(rest_argc, rest_argv);
    else if (strcmp(cmd, "run-kir-bc") == 0) rc = cmd_run_kir_bc(rest_argc, rest_argv);
    else if (strcmp(cmd, "verify-kir") == 0) rc = cmd_verify_kir(rest_argc, rest_argv);
    else if (strcmp(cmd, "emit-qbe") == 0) rc = cmd_compile_like("emit-qbe", rest_argc, rest_argv);
    else if (strcmp(cmd, "module-manifest") == 0) rc = cmd_passthrough("module-manifest", rest_argc, rest_argv);
    else if (strcmp(cmd, "emit-c-unit") == 0) rc = cmd_passthrough("emit-c-unit", rest_argc, rest_argv);
    else if (strcmp(cmd, "emit-ir-c") == 0) rc = cmd_passthrough("emit-ir-c", rest_argc, rest_argv);
    else if (strcmp(cmd, "surface") == 0) {
        char *av[3];
        Buf out;
        av[0] = (char *)"kaze";
        av[1] = (char *)"surface";
        av[2] = NULL;
        buf_init(&out);
        run_compiler(av, &out);
        fwrite(out.data ? out.data : "", 1, out.len, stdout);
        buf_free(&out);
        rc = KAZE_EXIT_OK;
    }
    else if (strcmp(cmd, "verify") == 0) rc = cmd_verify(rest_argc, rest_argv);
    else if (strcmp(cmd, "run") == 0) rc = cmd_run(rest_argc, rest_argv);
    else if (strcmp(cmd, "build") == 0) rc = cmd_build(rest_argc, rest_argv);
    else if (strcmp(cmd, "test") == 0) rc = cmd_test(rest_argc, rest_argv);
    else if (strcmp(cmd, "init") == 0) rc = cmd_init(rest_argc, rest_argv);
    else if (strcmp(cmd, "pkg") == 0) rc = cmd_pkg(rest_argc, rest_argv);
    else if (strcmp(cmd, "explain") == 0) rc = cmd_explain(rest_argc, rest_argv);
    else if (strcmp(cmd, "doc") == 0) rc = cmd_doc(rest_argc, rest_argv);
    else if (strcmp(cmd, "tree") == 0) rc = cmd_tree(rest_argc, rest_argv);
    else if (strcmp(cmd, "add") == 0) rc = cmd_add(rest_argc, rest_argv);
    else if (strcmp(cmd, "doctor") == 0) rc = cmd_doctor(rest_argc, rest_argv);
    else if (strcmp(cmd, "std") == 0) rc = cmd_std(rest_argc, rest_argv);
    else if (strcmp(cmd, "ext") == 0) rc = cmd_ext(rest_argc, rest_argv);
    else if (strcmp(cmd, "search") == 0) rc = cmd_search(rest_argc, rest_argv);
    else if (strcmp(cmd, "expand") == 0) rc = cmd_expand(rest_argc, rest_argv);
    else if (strcmp(cmd, "caps") == 0) rc = cmd_caps(rest_argc, rest_argv);
    else if (strcmp(cmd, "clean") == 0) rc = cmd_clean(rest_argc, rest_argv);
    else if (strcmp(cmd, "lint") == 0) rc = cmd_lint(rest_argc, rest_argv);
    else if (strcmp(cmd, "graph") == 0) rc = cmd_graph(rest_argc, rest_argv);
    else if (strcmp(cmd, "env") == 0) rc = cmd_env(rest_argc, rest_argv);
    else if (strcmp(cmd, "which") == 0) rc = cmd_which(rest_argc, rest_argv);
    else if (strcmp(cmd, "completions") == 0) rc = cmd_completions(rest_argc, rest_argv);
    else if (strcmp(cmd, "repl") == 0) rc = cmd_repl(rest_argc, rest_argv);
    else if (strcmp(cmd, "lsp") == 0) rc = cmd_lsp(rest_argc, rest_argv);
    else if (is_known_command(cmd)) {
        usage(stderr);
        rc = KAZE_EXIT_USAGE;
    } else if (is_regular(cmd)) {
        /* Legacy: `kaze file.kaze` emits C. */
        char *av[4];
        Buf out;
        av[0] = (char *)"kaze";
        av[1] = (char *)"emit-c";
        av[2] = (char *)cmd;
        av[3] = NULL;
        buf_init(&out);
        run_compiler(av, &out);
        fwrite(out.data ? out.data : "", 1, out.len, stdout);
        buf_free(&out);
        rc = KAZE_EXIT_OK;
    } else {
        fprintf(stderr, "kaze: unknown command or file: %s\n", cmd);
        usage(stderr);
        rc = KAZE_EXIT_USAGE;
    }
    return rc;
}
