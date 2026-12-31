/* kaze_ext_os_cert.c -- system trust-store paths. */
#include "kaze_ext_os_cert.h"
#include "kaze_ext_abi.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static kz_kir_ext_fn g_prev = NULL;

static const char *cert_candidates[] = {
    "/etc/ssl/cert.pem",
    "/private/etc/ssl/cert.pem",
    "/etc/ssl/certs/ca-certificates.crt",
    "/etc/pki/tls/certs/ca-bundle.crt",
    "/usr/local/etc/openssl@4/cert.pem",
    "/opt/homebrew/etc/openssl@4/cert.pem",
    "/opt/homebrew/etc/openssl/cert.pem",
    NULL
};

static const char *cert_find(void)
{
    int i;
    struct stat st;
    for (i = 0; cert_candidates[i]; i++) {
        if (stat(cert_candidates[i], &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
            return cert_candidates[i];
    }
    return NULL;
}

static int cert_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "cert_", 5) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("memory");
    if (strcmp(name, "cert_bundle_path") == 0) {
        const char *p = cert_find();
        if (!p) {
            kz_ext_recover("E_EXT_CERT_UNAVAILABLE");
            *out = kz_kir_str("");
            return 1;
        }
        *out = kz_kir_str(p);
        return 1;
    }
    if (strcmp(name, "cert_available") == 0) {
        *out = kz_kir_bool(cert_find() != NULL);
        return 1;
    }
    if (strcmp(name, "cert_count_pem") == 0) {
        const char *p = cert_find();
        FILE *f;
        char line[256];
        int n = 0;
        if (!p) {
            kz_ext_recover("E_EXT_CERT_UNAVAILABLE");
            *out = kz_kir_i64(0);
            return 1;
        }
        f = fopen(p, "r");
        if (!f) {
            kz_ext_recover("E_EXT_CERT_UNAVAILABLE");
            *out = kz_kir_i64(0);
            return 1;
        }
        while (fgets(line, sizeof line, f)) {
            if (strstr(line, "BEGIN CERTIFICATE")) n++;
            if (n > 100000) break;
        }
        fclose(f);
        *out = kz_kir_i64(n);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void cert_shutdown(void) {}

void kz_ext_register_os_cert(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "os_cert";
    d.required_cap = "memory";
    d.dispatch = cert_dispatch;
    d.shutdown = cert_shutdown;
    kz_ext_register(&d);
}
