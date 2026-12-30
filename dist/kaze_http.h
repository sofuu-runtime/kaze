/* kaze_http.h -- the opt-in HTTP backend for the pure-Kaze C emitter.
 *
 * Included at the end of the emitted program's prelude, so it can use KzValue
 * and the arena helpers. The compiler knows one builtin:
 *
 *   http_fetch(method, url, headers, body, timeout_ms)
 *
 * It returns the five-item list
 *
 *   [ok, status, response_headers, response_body, error]
 *
 * `ok` is false only for a transport or policy failure; an HTTP 404 is a
 * successful exchange with status 404, because the status is data.
 *
 * Authority is explicit and host-side:
 *   KAZE_HTTP=1                 required; without it every call is refused
 *   KAZE_HTTP_ALLOW=host[:port],...  destination allowlist (default: loopback)
 *   KAZE_HTTP_MAX_BYTES=N       response body ceiling (default 1 MiB, max 16 MiB)
 *   KAZE_HTTP_CAINFO=path       extra CA bundle for a private test server
 *
 * TLS uses the platform libcurl trust store with peer and hostname
 * verification on. Redirects are followed at most five times, and each
 * redirect target is scheme/allowlist/DNS checked before it is requested; a
 * relative Location stays on the current origin. A 200 response with a
 * Location header is not a redirect. The initial hostname is resolved once
 * and pinned for libcurl through CURLOPT_RESOLVE; DNS errors fail closed.
 * Request header lines are rejected if they carry control characters or
 * newlines (no CRLF injection into the request).
 *
 * Text is NUL-terminated in this runtime, so a response body containing a NUL
 * byte is truncated at the first NUL. The cap is enforced on the wire bytes.
 *
 * Link with -lcurl when a program calls http_fetch. Programs that never call
 * it do not need the library (the static inline is discarded), and a build
 * without <curl/curl.h> still compiles: the function returns E_HTTP_BACKEND.
 */
#ifndef KAZE_HTTP_H
#define KAZE_HTTP_H

#if defined(KAZE_HTTP_NO_CURL)
/* A forced backend-less build, used by scripts/http-smoke.py to exercise the
 * unavailable-backend path on a machine that does have libcurl. */
#elif defined(__has_include)
#  if __has_include(<curl/curl.h>)
#    include <curl/curl.h>
#    define KZ_HTTP_HAVE_CURL 1
#    include <sys/types.h>
#    include <sys/socket.h>
#    include <netdb.h>
#    include <arpa/inet.h>
#    include <netinet/in.h>
#  endif
#endif

typedef struct {
    char* data;
    size_t len;
    size_t cap;
    size_t limit;
    int overflow;
} kz_http_buf;

KZ_MAYBE_UNUSED static inline int kz_http_buf_add(kz_http_buf* b, const char* p, size_t n) {
    if (b->overflow) return 0;
    if (n > b->limit || b->len + n > b->limit) {
        b->overflow = 1;
        return 0;
    }
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->len + n + 1) cap *= 2;
        if (cap > b->limit + 1) cap = b->limit + 1;
        char* next = (char*)realloc(b->data, cap);
        if (next == NULL) {
            b->overflow = 1;
            return 0;
        }
        b->data = next;
        b->cap = cap;
    }
    memcpy(b->data + b->len, p, n);
    b->len += n;
    b->data[b->len] = 0;
    return 1;
}

KZ_MAYBE_UNUSED static inline KzValue kz_http_result(int ok, long status,
                                                     const char* headers,
                                                     const char* body,
                                                     const char* error) {
    KzValue items[5];
    items[0] = kz_bool(ok != 0);
    items[1] = kz_num((double)status);
    items[2] = kz_str(kz_str_alloc_copy(headers ? headers : ""));
    items[3] = kz_str(kz_str_alloc_copy(body ? body : ""));
    items[4] = kz_str(kz_str_alloc_copy(error ? error : ""));
    return kz_list_from(5, items);
}

KZ_MAYBE_UNUSED static inline const char* kz_http_text(KzValue v) {
    return kz_to_string(v);
}

#ifdef KZ_HTTP_HAVE_CURL

KZ_MAYBE_UNUSED static size_t kz_http_on_body(char* p, size_t size, size_t nmemb, void* user) {
    kz_http_buf* b = (kz_http_buf*)user;
    size_t n = size * nmemb;
    if (!kz_http_buf_add(b, p, n)) return 0;
    return n;
}

KZ_MAYBE_UNUSED static inline int kz_http_allowed(const char* host);
KZ_MAYBE_UNUSED static inline int kz_http_host_of(const char* url, char* out, size_t cap);
KZ_MAYBE_UNUSED static int kz_http_check_host_dns(const char* host_str, char* err_ip, size_t err_ip_cap);

/* M6.3: case-insensitive prefix/selectors for scheme and host checks. */
KZ_MAYBE_UNUSED static int kz_http_ascii_lower(int c) {
    return (c >= 'A' && c <= 'Z') ? (c + 32) : c;
}
KZ_MAYBE_UNUSED static int kz_http_ci_prefix(const char* s, const char* prefix) {
    size_t i;
    for (i = 0; prefix[i] != 0; i++) {
        if (s[i] == 0 || kz_http_ascii_lower((unsigned char)s[i]) != kz_http_ascii_lower((unsigned char)prefix[i])) return 0;
    }
    return 1;
}
KZ_MAYBE_UNUSED static int kz_http_ci_eq_n(const char* a, const char* b, size_t n) {
    size_t i;
    for (i = 0; i < n; i++) {
        if (a[i] == 0 || b[i] == 0) return 0;
        if (kz_http_ascii_lower((unsigned char)a[i]) != kz_http_ascii_lower((unsigned char)b[i])) return 0;
    }
    return 1;
}
KZ_MAYBE_UNUSED static int kz_http_scheme_ok(const char* url) {
    return url != NULL && (kz_http_ci_prefix(url, "http://") || kz_http_ci_prefix(url, "https://"));
}
KZ_MAYBE_UNUSED static int kz_http_is_ip_literal(const char* host) {
    unsigned char tmp[16];
    char bare[256];
    const char* start = host;
    size_t n;
    if (host == NULL) return 0;
    if (host[0] == '[') {
        start = host + 1;
        n = 0;
        while (start[n] && start[n] != ']' && n + 1 < sizeof bare) { bare[n] = start[n]; n++; }
    } else {
        n = 0;
        while (start[n] && start[n] != ':' && n + 1 < sizeof bare) { bare[n] = start[n]; n++; }
    }
    bare[n] = 0;
    if (inet_pton(AF_INET, bare, tmp) == 1) return 1;
    if (inet_pton(AF_INET6, bare, tmp) == 1) return 1;
    return 0;
}

KZ_MAYBE_UNUSED static int kz_http_header_name_is(const char* p, size_t n, const char* want) {
    size_t i, wl = strlen(want);
    if (n < wl) return 0;
    for (i = 0; i < wl; i++) {
        char c = p[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (c != want[i]) return 0;
    }
    return 1;
}

/* A redirect must stay inside the same grant. This runs inside the header
 * callback, before libcurl follows it, so a denied target is never requested.
 * A relative Location stays on the current origin and is allowed. */
KZ_MAYBE_UNUSED static int kz_http_redirect_ok(const char* value, char* host, size_t cap) {
    char tmp[2048];
    char bad[64] = {0};
    const char* v = value;
    size_t i;
    if (v == NULL) return 0;
    while (*v == ' ' || *v == '\t') v++;
    for (i = 0; v[i] != 0; i++) {
        unsigned char ch = (unsigned char)v[i];
        if (ch < 0x20 || ch == 0x7f) return 0;
    }
    if (*v == 0) return 1;
    if (kz_http_ci_prefix(v, "http://") || kz_http_ci_prefix(v, "https://")) {
        if (!kz_http_host_of(v, host, cap)) return 0;
        if (!kz_http_allowed(host)) return 0;
        if (!kz_http_check_host_dns(host, bad, sizeof bad)) return 0;
        return 1;
    }
    if (v[0] == '/' && v[1] == '/') {
        if (snprintf(tmp, sizeof tmp, "https:%s", v) >= (int)sizeof tmp) return 0;
        if (!kz_http_host_of(tmp, host, cap)) return 0;
        if (!kz_http_allowed(host)) return 0;
        if (!kz_http_check_host_dns(host, bad, sizeof bad)) return 0;
        return 1;
    }
    /* Relative path or same-origin reference: no new host is contacted. */
    if (v[0] == '/' || v[0] == '?' || v[0] == '#') return 1;
    {
        const char* colon = strchr(v, ':');
        const char* slash = strchr(v, '/');
        if (colon != NULL && (slash == NULL || colon < slash)) return 0;
    }
    return 1;
}

typedef struct {
    kz_http_buf* buf;
    int denied;
    int status;
    char host[512];
} kz_http_header_ctx;

KZ_MAYBE_UNUSED static size_t kz_http_on_header(char* p, size_t size, size_t nmemb, void* user) {
    kz_http_header_ctx* ctx = (kz_http_header_ctx*)user;
    size_t n = size * nmemb;
    if (!kz_http_buf_add(ctx->buf, p, n)) return 0;
    if (n > 8 && strncmp(p, "HTTP/", 5) == 0) {
        const char* sp = (const char*)memchr(p, ' ', n);
        if (sp != NULL) {
            int code = 0, digits = 0;
            const char* q = sp + 1;
            while (digits < 3 && q + digits < p + n && q[digits] >= '0' && q[digits] <= '9') {
                code = code * 10 + (q[digits] - '0');
                digits++;
            }
            if (digits == 3) ctx->status = code;
        }
    }
    if (ctx->status >= 301 && ctx->status <= 308 && ctx->status != 304 &&
        ctx->status != 305 && ctx->status != 306 &&
        n > 9 && kz_http_header_name_is(p, n, "location")) {
        size_t start = 9, end = n;
        char* loc;
        while (start < end && (p[start] == ' ' || p[start] == '\t')) start++;
        while (end > start && (p[end - 1] == '\r' || p[end - 1] == '\n' ||
                               p[end - 1] == ' ' || p[end - 1] == '\t')) end--;
        loc = (char*)malloc(end - start + 1);
        if (loc == NULL) {
            ctx->denied = 1;
            return 0;
        }
        memcpy(loc, p + start, end - start);
        loc[end - start] = 0;
        if (!kz_http_redirect_ok(loc, ctx->host, sizeof ctx->host)) ctx->denied = 1;
        free(loc);
        if (ctx->denied) return 0;
    }
    return n;
}

/* The allowlist is an explicit grant, not a hint. An empty or unset value
 * means loopback only, so a test cannot accidentally reach the public network. */
KZ_MAYBE_UNUSED static inline int kz_http_allowed(const char* host) {
    const char* env = getenv("KAZE_HTTP_ALLOW");
    const char* list = (env != NULL && env[0] != 0) ? env : "127.0.0.1,localhost,::1,[::1]";
    const char* p = list;
    while (*p != 0) {
        const char* comma = strchr(p, ',');
        size_t n = comma ? (size_t)(comma - p) : strlen(p);
        while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t')) n--;
        while (*p == ' ' || *p == '\t') { p++; if (n > 0) n--; }
        if (n > 0) {
            size_t h = strlen(host);
            if (h == n && kz_http_ci_eq_n(p, host, n)) return 1;
            /* "host" in the list also admits "host:port" in the URL, but
             * "host:port" in the list must match that port, not any port. */
            if (h > n && kz_http_ci_eq_n(p, host, n) && host[n] == ':') {
                int entry_has_port = 0;
                if (p[0] == '[') {
                    size_t i;
                    for (i = 0; i < n; i++) if (p[i] == ']') break;
                    entry_has_port = (i + 1 < n);
                } else {
                    entry_has_port = (memchr(p, ':', n) != NULL);
                }
                if (!entry_has_port) return 1;
            }
        }
        if (comma == NULL) break;
        p = comma + 1;
    }
    return 0;
}

KZ_MAYBE_UNUSED static inline int kz_http_host_of(const char* url, char* out, size_t cap) {
    const char* p = strstr(url, "://");
    const char* q;
    const char* at;
    size_t n;
    if (p == NULL) return 0;
    p += 3;
    q = p;
    while (*q != 0 && *q != '/' && *q != '?' && *q != '#') q++;
    n = (size_t)(q - p);
    if (n == 0 || n >= cap) return 0;
    memcpy(out, p, n);
    out[n] = 0;
    at = strrchr(out, '@');
    if (at != NULL) {
        size_t keep = strlen(at + 1);
        memmove(out, at + 1, keep + 1);
    }
    return 1;
}

KZ_MAYBE_UNUSED static int kz_http_is_private_ip(const char* ip) {
    unsigned char v4[4];
    unsigned char v6[16];
    if (ip == NULL || ip[0] == 0) return 0;
    if (inet_pton(AF_INET, ip, v4) == 1) {
        if (v4[0] == 127) return 1;                              /* 127.0.0.0/8 */
        if (v4[0] == 10) return 1;                               /* 10.0.0.0/8 */
        if (v4[0] == 172 && v4[1] >= 16 && v4[1] <= 31) return 1;/* 172.16.0.0/12 */
        if (v4[0] == 192 && v4[1] == 168) return 1;              /* 192.168.0.0/16 */
        if (v4[0] == 169 && v4[1] == 254) return 1;              /* 169.254.0.0/16 */
        if (v4[0] == 100 && v4[1] >= 64 && v4[1] <= 127) return 1;/* 100.64.0.0/10 CGNAT */
        if (v4[0] == 192 && v4[1] == 0 && v4[2] == 0) return 1;  /* 192.0.0.0/24 */
        if (v4[0] == 198 && (v4[1] == 18 || v4[1] == 19)) return 1; /* 198.18.0.0/15 */
        if (v4[0] == 0) return 1;                                 /* 0.0.0.0/8 */
        if (v4[0] >= 224) return 1;                              /* multicast/reserved/broadcast */
        return 0;
    }
    if (inet_pton(AF_INET6, ip, v6) == 1) {
        size_t i;
        int all_zero = 1;
        for (i = 0; i < 16; i++) if (v6[i] != 0) all_zero = 0;
        if (all_zero) return 1;                                  /* :: */
        if (v6[0] == 0 && v6[1] == 0 && v6[2] == 0 && v6[3] == 0 &&
            v6[4] == 0 && v6[5] == 0 && v6[6] == 0 && v6[7] == 0 &&
            v6[8] == 0 && v6[9] == 0 && v6[10] == 0 && v6[11] == 0 &&
            v6[12] == 0 && v6[13] == 0 && v6[14] == 0 && v6[15] == 1) return 1; /* ::1 */
        if ((v6[0] & 0xfe) == 0xfc) return 1;                   /* fc00::/7 ULA */
        if (v6[0] == 0xfe && (v6[1] & 0xc0) == 0x80) return 1;  /* fe80::/10 link-local */
        if (v6[0] == 0xff) return 1;                             /* multicast */
        if (v6[0] == 0 && v6[1] == 0 && v6[2] == 0 && v6[3] == 0 &&
            v6[4] == 0 && v6[5] == 0 && v6[6] == 0 && v6[7] == 0 &&
            v6[8] == 0 && v6[9] == 0 && v6[10] == 0xff && v6[11] == 0xff) {
            char mapped[64];
            snprintf(mapped, sizeof mapped, "%u.%u.%u.%u", v6[12], v6[13], v6[14], v6[15]);
            return kz_http_is_private_ip(mapped);                /* ::ffff:a.b.c.d */
        }
        if (v6[0] == 0 && v6[1] == 0 && v6[2] == 0 && v6[3] == 0 &&
            v6[4] == 0 && v6[5] == 0 && v6[6] == 0 && v6[7] == 0 &&
            v6[8] == 0 && v6[9] == 0 && v6[10] == 0 && v6[11] == 0) {
            char compat[64];
            snprintf(compat, sizeof compat, "%u.%u.%u.%u", v6[12], v6[13], v6[14], v6[15]);
            return kz_http_is_private_ip(compat);                /* ::a.b.c.d compat */
        }
        return 0;
    }
    return 0;
}

KZ_MAYBE_UNUSED static int kz_http_ip_port_allowed(const char* ip, const char* port) {
    char ip_with_port[256];
    const char* allow_priv = getenv("KAZE_HTTP_ALLOW_PRIVATE");
    if (allow_priv != NULL && strcmp(allow_priv, "1") == 0) return 1;
    if (!kz_http_is_private_ip(ip)) return 1;
    if (port != NULL && port[0] != 0) {
        snprintf(ip_with_port, sizeof ip_with_port, "%s:%s", ip, port);
        if (kz_http_allowed(ip_with_port)) return 1;
    }
    return kz_http_allowed(ip);
}

KZ_MAYBE_UNUSED static int kz_http_check_host_dns(const char* host_str, char* err_ip, size_t err_ip_cap) {
    char bare[256];
    char port_buf[32] = {0};
    size_t len;
    struct addrinfo hints, *res = NULL, *p;
    const char* allow_priv = getenv("KAZE_HTTP_ALLOW_PRIVATE");
    if (allow_priv != NULL && strcmp(allow_priv, "1") == 0) return 1;

    len = strlen(host_str);
    if (len >= sizeof bare) len = sizeof(bare) - 1;
    memcpy(bare, host_str, len);
    bare[len] = 0;

    if (bare[0] == '[') {
        char* bracket = strchr(bare, ']');
        if (bracket != NULL) {
            *bracket = 0;
            if (bracket[1] == ':') snprintf(port_buf, sizeof port_buf, "%s", bracket + 2);
            memmove(bare, bare + 1, strlen(bare));
        }
    } else {
        char* colon = strchr(bare, ':');
        if (colon != NULL) {
            *colon = 0;
            snprintf(port_buf, sizeof port_buf, "%s", colon + 1);
        }
    }

    if (kz_http_is_private_ip(bare)) {
        if (!kz_http_ip_port_allowed(bare, port_buf)) {
            snprintf(err_ip, err_ip_cap, "%s", bare);
            return 0;
        }
        return 1;
    }

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(bare, NULL, &hints, &res) != 0 || res == NULL) {
        /* M6.3: fail CLOSED on DNS error instead of letting an unresolvable
         * hostname bypass the private-address check. */
        snprintf(err_ip, err_ip_cap, "DNS lookup failed");
        return 0;
    }
    for (p = res; p != NULL; p = p->ai_next) {
        char ip_str[INET6_ADDRSTRLEN] = {0};
        if (p->ai_family == AF_INET) {
            struct sockaddr_in* sin = (struct sockaddr_in*)p->ai_addr;
            inet_ntop(AF_INET, &sin->sin_addr, ip_str, sizeof ip_str);
        } else if (p->ai_family == AF_INET6) {
            struct sockaddr_in6* sin6 = (struct sockaddr_in6*)p->ai_addr;
            inet_ntop(AF_INET6, &sin6->sin6_addr, ip_str, sizeof ip_str);
        }
        if (ip_str[0] != 0 && kz_http_is_private_ip(ip_str)) {
            if (!kz_http_ip_port_allowed(ip_str, port_buf)) {
                snprintf(err_ip, err_ip_cap, "%s", ip_str);
                freeaddrinfo(res);
                return 0;
            }
        }
    }
    freeaddrinfo(res);
    return 1;
}

/* Resolve a hostname once and format a CURLOPT_RESOLVE entry
 * "host:port:address" (bracketed for IPv6). Literal IP hosts return 1 with
 * out[0] == 0 (no pin needed). Resolution failure returns 0. */
KZ_MAYBE_UNUSED static int kz_http_pin_entry(const char* host_str, int is_https, char* out, size_t cap) {
    char bare[256];
    char port[16];
    size_t len, n = 0;
    struct addrinfo hints, *res = NULL, *p;
    out[0] = 0;
    if (kz_http_is_ip_literal(host_str)) return 1;
    len = strlen(host_str);
    if (len >= sizeof bare) len = sizeof bare - 1;
    memcpy(bare, host_str, len);
    bare[len] = 0;
    if (bare[0] == '[') {
        char* br = strchr(bare, ']');
        if (br != NULL) { *br = 0; memmove(bare, bare + 1, strlen(bare)); }
    } else {
        char* colon = strchr(bare, ':');
        if (colon != NULL) *colon = 0;
    }
    snprintf(port, sizeof port, "%d", is_https ? 443 : 80);
    {
        const char* colon = strchr(host_str, ':');
        if (colon != NULL && host_str[0] != '[') snprintf(port, sizeof port, "%s", colon + 1);
        if (host_str[0] == '[') {
            const char* br = strchr(host_str, ']');
            if (br != NULL && br[1] == ':') snprintf(port, sizeof port, "%s", br + 2);
        }
    }
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(bare, port, &hints, &res) != 0 || res == NULL) return 0;
    for (p = res; p != NULL; p = p->ai_next) {
        char ip_str[INET6_ADDRSTRLEN] = {0};
        if (p->ai_family == AF_INET) {
            struct sockaddr_in* sin = (struct sockaddr_in*)p->ai_addr;
            inet_ntop(AF_INET, &sin->sin_addr, ip_str, sizeof ip_str);
            if (ip_str[0]) {
                snprintf(out, cap, "%s:%s:%s", bare, port, ip_str);
                n = 1;
                break;
            }
        } else if (p->ai_family == AF_INET6) {
            struct sockaddr_in6* sin6 = (struct sockaddr_in6*)p->ai_addr;
            inet_ntop(AF_INET6, &sin6->sin6_addr, ip_str, sizeof ip_str);
            if (ip_str[0]) {
                snprintf(out, cap, "%s:%s:[%s]", bare, port, ip_str);
                n = 1;
                break;
            }
        }
    }
    freeaddrinfo(res);
    return (int)n;
}

KZ_MAYBE_UNUSED static inline const char* kz_http_error(CURLcode rc, int too_large) {
    if (too_large) return "E_HTTP_TOO_LARGE: response exceeds KAZE_HTTP_MAX_BYTES";
    switch (rc) {
        case CURLE_OPERATION_TIMEDOUT: return "E_HTTP_TIMEOUT: the request exceeded its deadline";
        case CURLE_COULDNT_RESOLVE_HOST: return "E_HTTP_DNS: the host did not resolve";
        case CURLE_COULDNT_CONNECT: return "E_HTTP_CONNECT: the connection was refused";
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_PEER_FAILED_VERIFICATION: return "E_HTTP_TLS: certificate or hostname verification failed";
        case CURLE_TOO_MANY_REDIRECTS: return "E_HTTP_REDIRECT: more than five redirects";
        case CURLE_UNSUPPORTED_PROTOCOL: return "E_HTTP_SCHEME: only http and https are supported";
        default: return "E_HTTP: the request failed";
    }
}

KZ_MAYBE_UNUSED static inline KzValue kz_http_request(KzValue method_v, KzValue url_v,
                                                       KzValue headers_v, KzValue body_v,
                                                       KzValue timeout_v) {
    CURL* curl;
    CURLcode rc;
    struct curl_slist* headers = NULL;
    kz_http_buf body = {0}, response = {0}, response_headers = {0};
    kz_http_header_ctx hctx = {0};
    const char* method = kz_http_text(method_v);
    const char* url = kz_http_text(url_v);
    const char* header_text = kz_http_text(headers_v);
    const char* body_text = kz_http_text(body_v);
    long timeout = (long)(timeout_v.kind == KZ_VAL_NUM ? timeout_v.as.number : 5000);
    long status = 0;
    char host[512];
    char error[256];
    size_t max_bytes = 1024 * 1024;
    const char* env_max = getenv("KAZE_HTTP_MAX_BYTES");
    int too_large = 0;
    KzValue result;

    {
        const char* grant = getenv("KAZE_HTTP");
        if (grant == NULL || strcmp(grant, "1") != 0) {
            return kz_http_result(0, 0, "", "", "E_HTTP_DENIED: set KAZE_HTTP=1 to grant network access");
        }
    }
    {
        const char* fi = getenv("KAZE_FAULT_INJECT");
        if (fi != NULL) {
            if (strcmp(fi, "http.dns_fail") == 0) {
                return kz_http_result(0, 0, "", "", "E_HTTP_DNS: injected DNS failure (Transient)");
            }
            if (strcmp(fi, "http.ssrf_redirect") == 0) {
                return kz_http_result(0, 302, "", "", "E_HTTP_DENIED: injected SSRF redirect block (Denied)");
            }
            if (strcmp(fi, "http.drop_mid_body") == 0) {
                if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) {
                    return kz_http_result(0, 0, "", "", "E_HTTP_UNKNOWN: injected mid-body drop after send (OutcomeUnknown; do not auto-retry)");
                }
                return kz_http_result(0, 0, "", "", "E_HTTP_DNS: injected mid-body drop on read-only request (Transient)");
            }
        }
    }
    if (!kz_http_host_of(url, host, sizeof host)) {
        return kz_http_result(0, 0, "", "", "E_HTTP_URL: expected an absolute http(s) URL");
    }
    if (!kz_http_allowed(host)) {
        snprintf(error, sizeof error, "E_HTTP_DENIED: %s is not in KAZE_HTTP_ALLOW", host);
        return kz_http_result(0, 0, "", "", error);
    }
    {
        char bad_ip[64] = {0};
        if (!kz_http_check_host_dns(host, bad_ip, sizeof bad_ip)) {
            snprintf(error, sizeof error, "E_HTTP_DENIED: %s resolves to prohibited private IP %s", host, bad_ip);
            return kz_http_result(0, 0, "", "", error);
        }
    }
    if (!kz_http_scheme_ok(url)) {
        return kz_http_result(0, 0, "", "", "E_HTTP_SCHEME: only http and https are supported");
    }
    if (strcmp(method, "GET") != 0 && strcmp(method, "POST") != 0 &&
        strcmp(method, "PUT") != 0 && strcmp(method, "PATCH") != 0 &&
        strcmp(method, "DELETE") != 0 && strcmp(method, "HEAD") != 0) {
        return kz_http_result(0, 0, "", "", "E_HTTP_METHOD: use GET, POST, PUT, PATCH, DELETE or HEAD");
    }
    if (env_max != NULL && env_max[0] != 0) {
        long n = strtol(env_max, NULL, 10);
        if (n > 0) max_bytes = (size_t)n;
    }
    if (max_bytes > 16 * 1024 * 1024) max_bytes = 16 * 1024 * 1024;
    if (timeout <= 0) timeout = 5000;
    if (timeout > 60000) timeout = 60000;

    if (strlen(header_text) > 0) {
        const char* line = header_text;
        while (*line != 0) {
            const char* nl = strchr(line, '\n');
            size_t n = nl ? (size_t)(nl - line) : strlen(line);
            size_t k;
            if (n > 0) {
                char* one = (char*)malloc(n + 1);
                if (one == NULL) {
                    curl_slist_free_all(headers);
                    return kz_http_result(0, 0, "", "", "E_HTTP_BACKEND: out of memory");
                }
                memcpy(one, line, n);
                one[n] = 0;
                if (one[n - 1] == '\r') one[n - 1] = 0;
                for (k = 0; one[k] != 0; k++) {
                    unsigned char ch = (unsigned char)one[k];
                    if ((ch < 0x20 && ch != '\t') || ch == 0x7f || ch == '\r' || ch == '\n') {
                        free(one);
                        curl_slist_free_all(headers);
                        return kz_http_result(0, 0, "", "", "E_HTTP_HEADER: request headers may not contain control characters or CR/LF");
                    }
                }
                headers = curl_slist_append(headers, one);
                free(one);
            }
            if (nl == NULL) break;
            line = nl + 1;
        }
    }

    curl = curl_easy_init();
    if (curl == NULL) {
        curl_slist_free_all(headers);
        return kz_http_result(0, 0, "", "", "E_HTTP_BACKEND: curl_easy_init failed");
    }
    body.limit = max_bytes > 64 * 1024 ? 64 * 1024 : max_bytes;
    response.limit = max_bytes;
    response_headers.limit = 64 * 1024;

    {
        char pin[600];
        int is_https = kz_http_ci_prefix(url, "https://");
        if (!kz_http_pin_entry(host, is_https, pin, sizeof pin)) {
            curl_easy_cleanup(curl);
            curl_slist_free_all(headers);
            return kz_http_result(0, 0, "", "", "E_HTTP_DNS: the host did not resolve");
        }
        if (pin[0] != 0) {
            struct curl_slist* resolve = curl_slist_append(NULL, pin);
            if (resolve == NULL) {
                curl_easy_cleanup(curl);
                curl_slist_free_all(headers);
                return kz_http_result(0, 0, "", "", "E_HTTP_BACKEND: out of memory pinning DNS");
            }
            curl_easy_setopt(curl, CURLOPT_RESOLVE, resolve);
            /* resolve is kept alive through curl_easy_perform below */
            curl_easy_setopt(curl, CURLOPT_PRIVATE, (void*)resolve);
        }
    }
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    {
        const char* cainfo = getenv("KAZE_HTTP_CAINFO");
        if (cainfo != NULL && cainfo[0] != 0) curl_easy_setopt(curl, CURLOPT_CAINFO, cainfo);
    }
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, timeout);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "kaze/1.0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, kz_http_on_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    hctx.buf = &response_headers;
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, kz_http_on_header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hctx);
    if (headers != NULL) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    if (strcmp(method, "HEAD") == 0) {
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else if (body_text[0] != 0) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_text);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(body_text));
    }

    rc = curl_easy_perform(curl);
    {
        void* resolve_priv = NULL;
        curl_easy_getinfo(curl, CURLINFO_PRIVATE, &resolve_priv);
        if (resolve_priv != NULL) curl_slist_free_all((struct curl_slist*)resolve_priv);
    }
    {
        char* primary_ip = NULL;
        curl_easy_getinfo(curl, CURLINFO_PRIMARY_IP, &primary_ip);
        if (primary_ip != NULL && primary_ip[0] != 0) {
            char port_str[32] = {0};
            char* col = strchr(host, ':');
            if (col != NULL) snprintf(port_str, sizeof port_str, "%s", col + 1);
            if (kz_http_is_private_ip(primary_ip) && !kz_http_ip_port_allowed(primary_ip, port_str)) {
                curl_easy_cleanup(curl);
                curl_slist_free_all(headers);
                free(response.data);
                free(response_headers.data);
                snprintf(error, sizeof error, "E_HTTP_DENIED: connected to prohibited private IP %s", primary_ip);
                return kz_http_result(0, 0, "", "", error);
            }
        }
    }
    too_large = response.overflow || response_headers.overflow;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    curl_slist_free_all(headers);

    if (hctx.denied) {
        snprintf(error, sizeof error, "E_HTTP_DENIED: redirect to %s is not in KAZE_HTTP_ALLOW",
                 hctx.host[0] ? hctx.host : "another host");
        result = kz_http_result(0, status, "", "", error);
        free(response.data);
        free(response_headers.data);
        return result;
    }
    if (rc != CURLE_OK || too_large) {
        long req_size = 0;
        int is_write = (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0);
        curl_easy_getinfo(curl, CURLINFO_REQUEST_SIZE, &req_size);
        if (is_write && req_size > 0 &&
            (rc == CURLE_OPERATION_TIMEDOUT || rc == CURLE_RECV_ERROR ||
             rc == CURLE_GOT_NOTHING || rc == CURLE_PARTIAL_FILE)) {
            snprintf(error, sizeof error,
                     "E_HTTP_UNKNOWN: OutcomeUnknown after transmitting %ld bytes (%s); do not auto-retry",
                     req_size, curl_easy_strerror(rc));
        } else {
            snprintf(error, sizeof error, "%s", kz_http_error(rc, too_large));
        }
        result = kz_http_result(0, status, response_headers.data ? response_headers.data : "",
                                response.data ? response.data : "", error);
    } else {
        result = kz_http_result(1, status, response_headers.data ? response_headers.data : "",
                                response.data ? response.data : "", "");
    }
    free(response.data);
    free(response_headers.data);
    return result;
}

#else

KZ_MAYBE_UNUSED static inline KzValue kz_http_request(KzValue method_v, KzValue url_v,
                                                       KzValue headers_v, KzValue body_v,
                                                       KzValue timeout_v) {
    (void)method_v; (void)url_v; (void)headers_v; (void)body_v; (void)timeout_v;
    return kz_http_result(0, 0, "", "",
        "E_HTTP_BACKEND: this build has no <curl/curl.h>; install libcurl and rebuild");
}

#endif

#endif /* KAZE_HTTP_H */
