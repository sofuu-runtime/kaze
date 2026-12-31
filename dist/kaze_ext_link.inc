/* kaze_ext_link.inc -- Plan 36 generic [extensions] discovery and linking.
 * Included from dist/kaze_cli.c after the CLI helpers are defined. */

#define KAZE_EXT_MAX 64
#define KAZE_EXT_SRC_MAX 8
#define KAZE_EXT_LIB_MAX 8
static int g_ext_wasm = 0;

typedef struct {
    char name[64];
    char dir[PATH_MAX];
    char header[128];
    char sources[KAZE_EXT_SRC_MAX][128];
    int nsources;
    char libs[KAZE_EXT_LIB_MAX][32];
    int nlibs;
    char needs[8][32];
    int nneeds;
    char targets[4][32];
    int ntargets;
} KzCliExt;

typedef struct {
    KzCliExt items[KAZE_EXT_MAX];
    int n;
    char root[PATH_MAX];
    char caps[256];
} KzCliExtSet;

static int ext_lib_ok(const char *tok) {
    static const char *allow[] = {
        "sqlite3", "z", "zstd", "png", "jpeg", "webp",
        "avformat", "avcodec", "avutil", "swscale", "swresample",
        "ssl", "crypto", "sodium", "freetype",
        "lz4", "brotlidec", "brotlienc", "lzma", "bz2", "tiff",
        "m", "pthread", NULL
    };
    int i;
    if (tok == NULL || tok[0] == 0) return 0;
    for (i = 0; tok[i]; i++) {
        unsigned char c = (unsigned char)tok[i];
        if (!(isalnum(c) || c == '_')) return 0;
    }
    for (i = 0; allow[i]; i++) if (strcmp(tok, allow[i]) == 0) return 1;
    return 0;
}

static void ext_trim(char *s) {
    char *e;
    while (*s == ' ' || *s == '\t') memmove(s, s + 1, strlen(s));
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) *--e = 0;
}

static int ext_unquote(char *s) {
    size_t n = strlen(s);
    if (n >= 2 && s[0] == '"' && s[n - 1] == '"') {
        memmove(s, s + 1, n - 2);
        s[n - 2] = 0;
        return 1;
    }
    return 0;
}

static void ext_parse_array(const char *val, char out[][128], int *n, int max, int width) {
    const char *p = val;
    *n = 0;
    while (*p && *n < max) {
        char tok[128];
        size_t k = 0;
        while (*p == ' ' || *p == '\t' || *p == '[' || *p == ',') p++;
        if (*p == ']' || *p == 0) break;
        if (*p == '"') {
            p++;
            while (*p && *p != '"' && k + 1 < sizeof tok) tok[k++] = *p++;
            if (*p == '"') p++;
        } else {
            while (*p && *p != ',' && *p != ']' && *p != ' ' && k + 1 < sizeof tok) tok[k++] = *p++;
        }
        tok[k] = 0;
        if (tok[0]) {
            snprintf(out[*n], (size_t)width, "%s", tok);
            (*n)++;
        }
    }
}

static int ext_find_manifest(const char *source, char *out, size_t cap) {
    char dir[PATH_MAX];
    char *d = path_dirname(source);
    int hops = 0;
    snprintf(dir, sizeof dir, "%s", d ? d : ".");
    free(d);
    while (hops++ < 32) {
        char cand[PATH_MAX];
        snprintf(cand, sizeof cand, "%s/kaze.toml", dir);
        if (is_regular(cand)) {
            snprintf(out, cap, "%s", cand);
            return 1;
        }
        {
            char *parent = path_dirname(dir);
            if (parent == NULL || strcmp(parent, dir) == 0 || strcmp(parent, ".") == 0 ||
                strcmp(parent, "/") == 0) {
                free(parent);
                break;
            }
            snprintf(dir, sizeof dir, "%s", parent);
            free(parent);
        }
    }
    return 0;
}

static char *ext_sdk_root(void) {
    char *cand = path_join(g_exe_dir, "..");
    char *ext = path_join(cand, "ext");
    if (is_dir(ext)) { free(ext); return cand; }
    free(ext); free(cand);
    cand = path_join(g_prefix_dir, "share/kaze");
    ext = path_join(cand, "ext");
    if (is_dir(ext)) { free(ext); return cand; }
    free(ext); free(cand);
    return NULL;
}

static int ext_load_manifest(const char *manifest, KzCliExtSet *set) {
    Buf src;
    char *root;
    size_t i = 0;
    char section[80] = "";
    KzCliExt *cur = NULL;
    buf_init(&src);
    if (read_file(manifest, &src) != 0) { buf_free(&src); return 0; }
    buf_appendc(&src, 0);
    root = path_dirname(manifest);
    if (realpath(root, set->root) == NULL) snprintf(set->root, sizeof set->root, "%s", root);
    free(root);
    while (i < src.len) {
        char line[4096];
        size_t n = 0;
        char *p, *eq;
        while (i < src.len && src.data[i] != '\n' && n + 1 < sizeof line) line[n++] = src.data[i++];
        while (i < src.len && src.data[i] != '\n') i++;
        if (i < src.len) i++;
        line[n] = 0;
        p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == 0) continue;
        if (*p == '[') {
            char *close = strchr(p, ']');
            if (!close) continue;
            *close = 0;
            snprintf(section, sizeof section, "%s", p + 1);
            ext_trim(section);
            cur = NULL;
            if (strncmp(section, "extensions.", 11) == 0 && set->n < KAZE_EXT_MAX) {
                cur = &set->items[set->n++];
                memset(cur, 0, sizeof *cur);
                snprintf(cur->name, sizeof cur->name, "%s", section + 11);
            }
            continue;
        }
        if (cur == NULL) continue;
        eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        {
            char key[64], val[1024];
            snprintf(key, sizeof key, "%s", p);
            snprintf(val, sizeof val, "%s", eq + 1);
            ext_trim(key); ext_trim(val); ext_unquote(val);
            if (strcmp(key, "path") == 0) {
                if (val[0] == '/') snprintf(cur->dir, sizeof cur->dir, "%s", val);
                else snprintf(cur->dir, sizeof cur->dir, "%s/%s", set->root, val);
            } else if (strcmp(key, "header") == 0) {
                snprintf(cur->header, sizeof cur->header, "%s", val);
            } else if (strcmp(key, "sources") == 0) {
                char tmp[KAZE_EXT_SRC_MAX][128];
                int k, m = 0;
                ext_parse_array(eq + 1, tmp, &m, KAZE_EXT_SRC_MAX, 128);
                cur->nsources = m;
                for (k = 0; k < m; k++) snprintf(cur->sources[k], sizeof cur->sources[k], "%s", tmp[k]);
            } else if (strcmp(key, "system_libs") == 0) {
                char tmp[KAZE_EXT_LIB_MAX][128];
                int k, m = 0;
                ext_parse_array(eq + 1, tmp, &m, KAZE_EXT_LIB_MAX, 128);
                cur->nlibs = 0;
                for (k = 0; k < m; k++) {
                    if (!ext_lib_ok(tmp[k])) {
                        fprintf(stderr, "E_KAZE_PKG_UNVERIFIED: unsafe or unknown system_libs token '%s'\n", tmp[k]);
                        buf_free(&src);
                        return -1;
                    }
                    snprintf(cur->libs[cur->nlibs++], 32, "%s", tmp[k]);
                }
            } else if (strcmp(key, "needs") == 0) {
                char tmp[8][128];
                int k, m = 0;
                ext_parse_array(eq + 1, tmp, &m, 8, 128);
                cur->nneeds = m;
                for (k = 0; k < m; k++) snprintf(cur->needs[k], 32, "%s", tmp[k]);
            } else if (strcmp(key, "targets") == 0) {
                char tmp[4][128];
                int k, m = 0;
                ext_parse_array(eq + 1, tmp, &m, 4, 128);
                cur->ntargets = m;
                for (k = 0; k < m; k++) snprintf(cur->targets[k], 32, "%s", tmp[k]);
            }
        }
    }
    buf_free(&src);
    return 1;
}

static int ext_already(const KzCliExtSet *set, const char *name) {
    int i;
    for (i = 0; i < set->n; i++) if (strcmp(set->items[i].name, name) == 0) return 1;
    return 0;
}

static void ext_add_sdk(KzCliExtSet *set, const char *sdk_name, const char *reg) {
    char *sdk, *dir, *mf;
    KzCliExtSet one;
    if (ext_already(set, reg) || set->n >= KAZE_EXT_MAX) return;
    sdk = ext_sdk_root();
    if (sdk == NULL) return;
    dir = path_join(sdk, "ext");
    mf = path_join(dir, sdk_name);
    free(dir);
    dir = path_join(mf, "kaze.toml");
    free(mf);
    memset(&one, 0, sizeof one);
    if (is_regular(dir) && ext_load_manifest(dir, &one) == 1 && one.n > 0) {
        set->items[set->n++] = one.items[0];
    }
    free(dir);
    free(sdk);
}

static void ext_detect_from_c(const char *c, KzCliExtSet *set) {
    if (c == NULL) return;
    if (strstr(c, "\"echo_ping\"") || strstr(c, "\"echo_fail\"")) ext_add_sdk(set, "echo_demo", "echo");
    if (strstr(c, "\"sqlite_")) ext_add_sdk(set, "sqlite", "sqlite");
    if (strstr(c, "\"gzip_") || strstr(c, "\"deflate_") || strstr(c, "\"zstd_")) ext_add_sdk(set, "compress", "compress");
    if (strstr(c, "\"media_")) ext_add_sdk(set, "media", "media");
    if (strstr(c, "\"ffmpeg_")) ext_add_sdk(set, "ffmpeg", "ffmpeg");
    if (strstr(c, "\"kv_")) ext_add_sdk(set, "kv", "kv");
    if (strstr(c, "\"tar_") || strstr(c, "\"zip_")) ext_add_sdk(set, "archive", "archive");
    if (strstr(c, "\"watch_")) ext_add_sdk(set, "watch", "watch");
    if (strstr(c, "\"tls_")) ext_add_sdk(set, "tls", "tls");
    if (strstr(c, "\"http_serve_")) ext_add_sdk(set, "http_server", "http_server");
    if (strstr(c, "\"ws_")) ext_add_sdk(set, "websocket", "websocket");
    if (strstr(c, "\"dns_")) ext_add_sdk(set, "dns", "dns");
    if (strstr(c, "\"unix_")) ext_add_sdk(set, "unix_sock", "unix_sock");
    if (strstr(c, "\"proc_")) ext_add_sdk(set, "process", "process");
    if (strstr(c, "\"sig_")) ext_add_sdk(set, "signal", "signal");
    if (strstr(c, "\"term_")) ext_add_sdk(set, "term", "term");
    if (strstr(c, "\"user_")) ext_add_sdk(set, "user", "user");
    if (strstr(c, "\"crypto_available\"") || strstr(c, "\"crypto_aead_") || strstr(c, "\"crypto_sign"))
        ext_add_sdk(set, "crypto", "crypto");
    if (strstr(c, "\"cert_")) ext_add_sdk(set, "os_cert", "os_cert");
    if (strstr(c, "\"serial_")) ext_add_sdk(set, "serial", "serial");
    if (strstr(c, "\"gpio_")) ext_add_sdk(set, "gpio_host", "gpio_host");
    if (strstr(c, "\"font_")) ext_add_sdk(set, "font", "font");
    if (strstr(c, "\"tcp_")) ext_add_sdk(set, "tcp", "tcp");
    if (strstr(c, "\"udp_")) ext_add_sdk(set, "udp", "udp");
    if (strstr(c, "\"osinfo_")) ext_add_sdk(set, "osinfo", "osinfo");
    if (strstr(c, "\"flock_")) ext_add_sdk(set, "flock", "flock");
    if (strstr(c, "\"rlimit_")) ext_add_sdk(set, "rlimit", "rlimit");
    if (strstr(c, "\"syslog_")) ext_add_sdk(set, "syslog", "syslog");
    if (strstr(c, "\"netiface_")) ext_add_sdk(set, "netiface", "netiface");
    if (strstr(c, "\"disk_")) ext_add_sdk(set, "disk", "disk");
    if (strstr(c, "\"pty_")) ext_add_sdk(set, "pty", "pty");
    if (strstr(c, "\"xattr_")) ext_add_sdk(set, "xattr", "xattr");
    if (strstr(c, "\"lz4_")) ext_add_sdk(set, "lz4", "lz4");
    if (strstr(c, "\"brotli_")) ext_add_sdk(set, "brotli", "brotli");
    if (strstr(c, "\"lzma_")) ext_add_sdk(set, "lzma", "lzma");
    if (strstr(c, "\"bzip2_")) ext_add_sdk(set, "bzip2", "bzip2");
    if (strstr(c, "\"tiff_")) ext_add_sdk(set, "tiff", "tiff");
    if (strstr(c, "\"mqtt_")) ext_add_sdk(set, "mqtt", "mqtt");
    if (strstr(c, "\"redis_")) ext_add_sdk(set, "redis", "redis");
}

static int ext_confine(const KzCliExt *e, const char *root) {
    char *canon = canonical_path(e->dir);
    size_t rn;
    int ok;
    if (canon == NULL) {
        fprintf(stderr, "E_KAZE_PKG_UNVERIFIED: extension '%s' path is missing\n", e->name);
        return 0;
    }
    rn = strlen(root);
    ok = (strcmp(canon, root) == 0) || (strncmp(canon, root, rn) == 0 && canon[rn] == '/');
    if (!ok) {
        /* SDK extensions live outside a user project; allow the checkout ext/ tree. */
        char *sdk = ext_sdk_root();
        if (sdk != NULL) {
            char *sdkext = path_join(sdk, "ext");
            char *sdkcanon = canonical_path(sdkext);
            size_t sn = sdkcanon ? strlen(sdkcanon) : 0;
            if (sdkcanon && ((strcmp(canon, sdkcanon) == 0) ||
                             (strncmp(canon, sdkcanon, sn) == 0 && canon[sn] == '/'))) {
                ok = 1;
            }
            free(sdkcanon); free(sdkext); free(sdk);
        }
    }
    if (!ok) {
        fprintf(stderr, "E_KAZE_PKG_UNVERIFIED: extension '%s' resolves outside the project root\n", e->name);
    }
    free(canon);
    return ok;
}

static int ext_target_ok(const KzCliExt *e, const BuildOpts *opts) {
    int i;
    const char *want = is_wasm_target(opts) ? "wasm32" : "native";
    if (e->ntargets == 0) {
        if (is_wasm_target(opts)) {
            fprintf(stderr, "E_KAZE_BACKEND_UNSUPPORTED: extension '%s' does not support wasm32\n", e->name);
            return 0;
        }
        return 1;
    }
    for (i = 0; i < e->ntargets; i++) {
        if (strcmp(e->targets[i], want) == 0) return 1;
        if (!is_wasm_target(opts) && strcmp(e->targets[i], "native") == 0) return 1;
    }
    fprintf(stderr, "E_KAZE_BACKEND_UNSUPPORTED: extension '%s' does not declare this target\n", e->name);
    return 0;
}

static int ext_pkg_exists(const char *pkg) {
    char cmd[128];
    snprintf(cmd, sizeof cmd, "pkg-config --exists %s >/dev/null 2>&1", pkg);
    return system(cmd) == 0;
}

static void ext_pkg_flags(StrVec *cmd, const char *pkg, int libs) {
    char line[512];
    FILE *fp;
    char buf[128];
    snprintf(buf, sizeof buf, "pkg-config %s %s", libs ? "--libs" : "--cflags", pkg);
    fp = popen(buf, "r");
    if (fp == NULL) return;
    if (fgets(line, sizeof line, fp) != NULL) {
        char *tok = strtok(line, " \t\r\n");
        while (tok) {
            svec_push(cmd, tok);
            tok = strtok(NULL, " \t\r\n");
        }
    }
    pclose(fp);
}

static const char *ext_pkg_name(const char *lib) {
    if (strcmp(lib, "z") == 0) return "zlib";
    if (strcmp(lib, "png") == 0) return "libpng";
    if (strcmp(lib, "jpeg") == 0) return "libjpeg";
    if (strcmp(lib, "webp") == 0) return "libwebp";
    if (strcmp(lib, "zstd") == 0) return "libzstd";
    if (strcmp(lib, "sqlite3") == 0) return "sqlite3";
    if (strcmp(lib, "ssl") == 0) return "openssl";
    if (strcmp(lib, "crypto") == 0) return "openssl";
    if (strcmp(lib, "sodium") == 0) return "libsodium";
    if (strcmp(lib, "freetype") == 0) return "freetype2";
    if (strcmp(lib, "lz4") == 0) return "liblz4";
    if (strcmp(lib, "brotlidec") == 0) return "libbrotlidec";
    if (strcmp(lib, "brotlienc") == 0) return "libbrotlienc";
    if (strcmp(lib, "lzma") == 0) return "liblzma";
    if (strcmp(lib, "bz2") == 0) return "bzip2";
    if (strcmp(lib, "tiff") == 0) return "libtiff-4";
    if (strcmp(lib, "avformat") == 0) return "libavformat";
    if (strcmp(lib, "avcodec") == 0) return "libavcodec";
    if (strcmp(lib, "avutil") == 0) return "libavutil";
    if (strcmp(lib, "swscale") == 0) return "libswscale";
    if (strcmp(lib, "swresample") == 0) return "libswresample";
    return lib;
}

static int ext_optional_lib(const char *lib) {
    return strcmp(lib, "zstd") == 0 || strcmp(lib, "webp") == 0 ||
           strcmp(lib, "ssl") == 0 || strcmp(lib, "crypto") == 0 ||
           strcmp(lib, "sodium") == 0 || strcmp(lib, "freetype") == 0 ||
           strcmp(lib, "lz4") == 0 || strcmp(lib, "brotlidec") == 0 ||
           strcmp(lib, "brotlienc") == 0 || strcmp(lib, "lzma") == 0 ||
           strcmp(lib, "bz2") == 0 || strcmp(lib, "tiff") == 0 ||
           strncmp(lib, "av", 2) == 0 || strncmp(lib, "sw", 2) == 0;
}

static void ext_collect_caps_from_source(const char *source, char *caps, size_t cap) {
    Buf src;
    buf_init(&src);
    caps[0] = 0;
    if (read_file(source, &src) != 0) { buf_free(&src); return; }
    buf_appendc(&src, 0);
    {
        char *p = src.data;
        while (p && *p) {
            char *nl = strchr(p, '\n');
            char line[1024];
            size_t n = nl ? (size_t)(nl - p) : strlen(p);
            if (n >= sizeof line) n = sizeof line - 1;
            memcpy(line, p, n); line[n] = 0;
            {
                char *s = line;
                while (*s == ' ' || *s == '\t') s++;
                if (strncmp(s, "needs", 5) == 0) {
                    s += 5;
                    while (*s == ' ' || *s == ':' || *s == '\t') s++;
                    while (*s) {
                        char word[32];
                        size_t k = 0;
                        while (*s == ' ' || *s == ',') s++;
                        while (*s && *s != ',' && *s != ' ' && k + 1 < sizeof word) word[k++] = *s++;
                        word[k] = 0;
                        if (word[0]) {
                            if (caps[0]) strncat(caps, ",", cap - strlen(caps) - 1);
                            strncat(caps, word, cap - strlen(caps) - 1);
                        }
                    }
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
    }
    buf_free(&src);
}

static int ext_source_mentions(const char *source, int depth) {
    Buf src;
    char *dir;
    size_t i = 0;
    if (source == NULL || depth > 8) return 0;
    buf_init(&src);
    if (read_file(source, &src) != 0) { buf_free(&src); return 0; }
    buf_appendc(&src, 0);
    if (strstr(src.data, "echo_ping") || strstr(src.data, "echo_fail") ||
        strstr(src.data, "sqlite_") || strstr(src.data, "gzip_") ||
        strstr(src.data, "deflate_") || strstr(src.data, "zstd_") ||
        strstr(src.data, "media_") || strstr(src.data, "ffmpeg_") ||
        strstr(src.data, "kv_") || strstr(src.data, "tar_") || strstr(src.data, "zip_") ||
        strstr(src.data, "watch_") || strstr(src.data, "tls_") || strstr(src.data, "http_serve_") ||
        strstr(src.data, "ws_") || strstr(src.data, "dns_") || strstr(src.data, "unix_") ||
        strstr(src.data, "proc_") || strstr(src.data, "sig_") || strstr(src.data, "term_") ||
        strstr(src.data, "user_") || strstr(src.data, "crypto_available") ||
        strstr(src.data, "crypto_aead_") || strstr(src.data, "crypto_sign") || strstr(src.data, "cert_") ||
        strstr(src.data, "serial_") || strstr(src.data, "gpio_") || strstr(src.data, "font_") ||
        strstr(src.data, "tcp_") || strstr(src.data, "udp_") || strstr(src.data, "osinfo_") ||
        strstr(src.data, "flock_") || strstr(src.data, "rlimit_") || strstr(src.data, "syslog_") ||
        strstr(src.data, "netiface_") || strstr(src.data, "disk_") || strstr(src.data, "pty_") ||
        strstr(src.data, "xattr_") || strstr(src.data, "lz4_") || strstr(src.data, "brotli_") ||
        strstr(src.data, "lzma_") || strstr(src.data, "bzip2_") || strstr(src.data, "tiff_") ||
        strstr(src.data, "mqtt_") || strstr(src.data, "redis_")) {
        buf_free(&src);
        return 1;
    }
    dir = path_dirname(source);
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
            while (*q && *q != '"' && *q != ' ' && k + 1 < sizeof spec) spec[k++] = *q++;
            spec[k] = 0;
            if (spec[0]) {
                char *joined = path_join(dir, spec);
                if (ext_source_mentions(joined, depth + 1)) {
                    free(joined); free(dir); buf_free(&src); return 1;
                }
                free(joined);
            }
        }
    }
    free(dir);
    buf_free(&src);
    return 0;
}

static int ext_refuse_wasm(const char *source, const BuildOpts *opts) {
    char manifest[PATH_MAX];
    KzCliExtSet set;
    int i;
    if (!is_wasm_target(opts)) return 0;
    memset(&set, 0, sizeof set);
    if (ext_find_manifest(source, manifest, sizeof manifest) &&
        ext_load_manifest(manifest, &set) == 1 && set.n > 0) {
        for (i = 0; i < set.n; i++) {
            if (!ext_target_ok(&set.items[i], opts)) return 1;
        }
        return 0;
    }
    if (ext_source_mentions(source, 0)) {
        fprintf(stderr, "E_KAZE_BACKEND_UNSUPPORTED: native extensions do not support wasm32\n");
        return 1;
    }
    return 0;
}

static int ext_has_packages(const char *source) {
    char manifest[PATH_MAX];
    KzCliExtSet set;
    memset(&set, 0, sizeof set);
    if (ext_find_manifest(source, manifest, sizeof manifest) &&
        ext_load_manifest(manifest, &set) == 1 && set.n > 0) {
        return 1;
    }
    return ext_source_mentions(source, 0);
}

static int ext_prepare(const char *source, const char *kir_c, const BuildOpts *opts,
                       const char *tmpdir, const char *rt_dir, KzCliExtSet *set,
                       char *boot_c, size_t boot_cap) {
    char manifest[PATH_MAX];
    int i, j;
    memset(set, 0, sizeof *set);
    boot_c[0] = 0;
    g_ext_wasm = is_wasm_target(opts);
    if (ext_find_manifest(source, manifest, sizeof manifest)) {
        int rc = ext_load_manifest(manifest, set);
        if (rc < 0) return KAZE_EXIT_DIAG;
    }
    ext_detect_from_c(kir_c, set);
    if (set->n == 0) return 0;
    if (embedded_write(rt_dir, "kaze_ext_abi.h") != 0) {
        /* Checkout builds can compile against dist/ directly. */
        char *sdk = ext_sdk_root();
        if (sdk != NULL) {
            char *src = path_join(sdk, "dist/kaze_ext_abi.h");
            char *dst = path_join(rt_dir, "kaze_ext_abi.h");
            Buf b;
            buf_init(&b);
            if (read_file(src, &b) == 0) write_tracked(dst, b.data, b.len, 0644);
            buf_free(&b); free(src); free(dst); free(sdk);
        }
    }
    {
        Buf boot;
        buf_init(&boot);
        buf_appends(&boot, "/* generated Plan 36 extension boot */\n#include \"kaze_kir_rt.h\"\n");
        for (i = 0; i < set->n; i++) {
            char line[128];
            snprintf(line, sizeof line, "void kz_ext_register_%s(void);\n", set->items[i].name);
            buf_appends(&boot, line);
        }
        buf_appends(&boot, "void kz_ext_boot(void) {\n");
        for (i = 0; i < set->n; i++) {
            char line[128];
            snprintf(line, sizeof line, "    kz_ext_register_%s();\n", set->items[i].name);
            buf_appends(&boot, line);
        }
        buf_appends(&boot, "}\n");
        snprintf(boot_c, boot_cap, "%s/kaze_ext_boot.c", tmpdir);
        if (write_tracked(boot_c, boot.data, boot.len, 0644) != 0) {
            buf_free(&boot);
            return KAZE_EXIT_TRAP;
        }
        buf_free(&boot);
    }
    for (i = 0; i < set->n; i++) {
        KzCliExt *e = &set->items[i];
        if (e->dir[0] == 0) {
            fprintf(stderr, "E_KAZE_PKG_UNVERIFIED: extension '%s' is missing path\n", e->name);
            return KAZE_EXIT_DIAG;
        }
        if (!ext_confine(e, set->root[0] ? set->root : e->dir)) return KAZE_EXIT_DIAG;
        if (!ext_target_ok(e, opts)) return KAZE_EXIT_DIAG;
        for (j = 0; j < e->nsources; j++) {
            char src[PATH_MAX];
            snprintf(src, sizeof src, "%s/%s", e->dir, e->sources[j]);
            if (!is_regular(src)) {
                fprintf(stderr, "kaze: extension source missing: %s\n", src);
                return KAZE_EXIT_DIAG;
            }
        }
        for (j = 0; j < e->nlibs; j++) {
            if (!ext_lib_ok(e->libs[j])) {
                fprintf(stderr, "E_KAZE_PKG_UNVERIFIED: unsafe or unknown system_libs token '%s'\n", e->libs[j]);
                return KAZE_EXIT_DIAG;
            }
        }
        if (strcmp(e->name, "sqlite") == 0) {
            const char *amalg = getenv("KAZE_SQLITE_AMALGAMATION");
            if (amalg != NULL && strcmp(amalg, "1") == 0) {
                char vend[PATH_MAX];
                snprintf(vend, sizeof vend, "%s/vendor/sqlite3.c", e->dir);
                if (!is_regular(vend)) {
                    fprintf(stderr, "E_KAZE_PKG_UNVERIFIED: KAZE_SQLITE_AMALGAMATION=1 but %s is missing; this package never downloads SQLite\n", vend);
                    return KAZE_EXIT_DIAG;
                }
            }
        }
    }
    ext_collect_caps_from_source(source, set->caps, sizeof set->caps);
    return 1;
}

static void ext_append_compile(StrVec *cmd, const KzCliExtSet *set, const char *rt_dir,
                               const char *boot_c) {
    int i, j;
    if (set->n == 0) return;
    svec_push(cmd, "-DKAZE_EXT_BOOT");
    svec_push(cmd, "-I");
    svec_push(cmd, rt_dir);
    svec_push(cmd, boot_c);
    for (i = 0; i < set->n; i++) {
        const KzCliExt *e = &set->items[i];
        int have_zstd = 0, have_webp = 0, have_ff = 1;
        svec_push(cmd, "-I");
        svec_push(cmd, e->dir);
        for (j = 0; j < e->nlibs; j++) {
            const char *pkg = ext_pkg_name(e->libs[j]);
            if (!g_ext_wasm && ext_pkg_exists(pkg)) ext_pkg_flags(cmd, pkg, 0);
            if (!g_ext_wasm && strcmp(e->libs[j], "zstd") == 0 && ext_pkg_exists(pkg)) have_zstd = 1;
            if (!g_ext_wasm && strcmp(e->libs[j], "webp") == 0 && ext_pkg_exists(pkg)) have_webp = 1;
            if (ext_optional_lib(e->libs[j]) && strncmp(e->libs[j], "av", 2) == 0 && !ext_pkg_exists(pkg))
                have_ff = 0;
        }
        if (!g_ext_wasm && strcmp(e->name, "compress") == 0 && (have_zstd || ext_pkg_exists("libzstd")))
            svec_push(cmd, "-DKAZE_HAVE_ZSTD");
        if (g_ext_wasm && strcmp(e->name, "compress") == 0)
            svec_push(cmd, "-sUSE_ZLIB=1");
        if (!g_ext_wasm && strcmp(e->name, "media") == 0 && (have_webp || ext_pkg_exists("libwebp")))
            svec_push(cmd, "-DKAZE_HAVE_WEBP");
        if (!g_ext_wasm && strcmp(e->name, "ffmpeg") == 0 && have_ff && ext_pkg_exists("libavformat"))
            svec_push(cmd, "-DKAZE_HAVE_FFMPEG");
        if (!g_ext_wasm && strcmp(e->name, "tls") == 0 && ext_pkg_exists("openssl"))
            svec_push(cmd, "-DKAZE_HAVE_OPENSSL");
        if (!g_ext_wasm && strcmp(e->name, "crypto") == 0 && ext_pkg_exists("libsodium"))
            svec_push(cmd, "-DKAZE_HAVE_SODIUM");
        if (!g_ext_wasm && strcmp(e->name, "crypto") == 0 && ext_pkg_exists("openssl"))
            svec_push(cmd, "-DKAZE_HAVE_OPENSSL");
        if (!g_ext_wasm && strcmp(e->name, "font") == 0 && ext_pkg_exists("freetype2"))
            svec_push(cmd, "-DKAZE_HAVE_FREETYPE");
        if (!g_ext_wasm && strcmp(e->name, "lz4") == 0 && ext_pkg_exists("liblz4"))
            svec_push(cmd, "-DKAZE_HAVE_LZ4");
        if (!g_ext_wasm && strcmp(e->name, "brotli") == 0 && ext_pkg_exists("libbrotlidec") && ext_pkg_exists("libbrotlienc"))
            svec_push(cmd, "-DKAZE_HAVE_BROTLI");
        if (!g_ext_wasm && strcmp(e->name, "lzma") == 0 && ext_pkg_exists("liblzma"))
            svec_push(cmd, "-DKAZE_HAVE_LZMA");
        if (!g_ext_wasm && strcmp(e->name, "bzip2") == 0)
            svec_push(cmd, "-DKAZE_HAVE_BZ2");
        if (!g_ext_wasm && strcmp(e->name, "tiff") == 0 && ext_pkg_exists("libtiff-4"))
            svec_push(cmd, "-DKAZE_HAVE_TIFF");
        if (strcmp(e->name, "sqlite") == 0) {
            const char *amalg = getenv("KAZE_SQLITE_AMALGAMATION");
            if (amalg != NULL && strcmp(amalg, "1") == 0) {
                char vend[PATH_MAX];
                snprintf(vend, sizeof vend, "%s/vendor/sqlite3.c", e->dir);
                if (!is_regular(vend)) {
                    fprintf(stderr, "E_KAZE_PKG_UNVERIFIED: KAZE_SQLITE_AMALGAMATION=1 but %s is missing; this package never downloads SQLite\n", vend);
                } else {
                    svec_push(cmd, "-DKAZE_SQLITE_AMALGAMATION");
                    svec_push(cmd, "-I");
                    svec_push(cmd, e->dir);
                    {
                        char *vdir = path_join(e->dir, "vendor");
                        svec_push(cmd, "-I");
                        vec_push_owned(cmd, vdir);
                    }
                    vec_push_owned(cmd, xasprintf("%s", vend));
                }
            }
        }
        for (j = 0; j < e->nsources; j++) {
            char *src = xasprintf("%s/%s", e->dir, e->sources[j]);
            vec_push_owned(cmd, src);
        }
    }
}

static void ext_append_link(StrVec *cmd, const KzCliExtSet *set) {
    int i, j;
    for (i = 0; i < set->n; i++) {
        const KzCliExt *e = &set->items[i];
        for (j = 0; j < e->nlibs; j++) {
            const char *pkg = ext_pkg_name(e->libs[j]);
            if (g_ext_wasm) {
                if (strcmp(e->libs[j], "z") == 0) {
                    svec_push(cmd, "-sUSE_ZLIB=1");
                    continue;
                }
                if (ext_optional_lib(e->libs[j])) continue;
                fprintf(stderr, "E_KAZE_BACKEND_UNSUPPORTED: extension '%s' library '%s' has no wasm32 host\n",
                        e->name, e->libs[j]);
                continue;
            }
            if (ext_optional_lib(e->libs[j]) && !ext_pkg_exists(pkg)) continue;
            if (strcmp(e->name, "sqlite") == 0 && strcmp(e->libs[j], "sqlite3") == 0) {
                const char *amalg = getenv("KAZE_SQLITE_AMALGAMATION");
                char vend[PATH_MAX];
                snprintf(vend, sizeof vend, "%s/vendor/sqlite3.c", e->dir);
                if (amalg != NULL && strcmp(amalg, "1") == 0 && is_regular(vend)) continue;
            }
            if (ext_pkg_exists(pkg)) ext_pkg_flags(cmd, pkg, 1);
            else {
                char *flag = xasprintf("-l%s", e->libs[j]);
                vec_push_owned(cmd, flag);
            }
        }
    }
}
