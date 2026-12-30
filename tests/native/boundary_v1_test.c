/* boundary_v1_test.c — Plan 31 kaze-boundary-v1 + kz_host_boundary_v1 test suite. */
#include "kaze_embed.h"
#include "kaze_fs.h"
#include "kaze_kir_rt.h"
#include "kaze_kir_http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

static void check(const char *label, int ok)
{
    if (ok) {
        g_pass++;
        printf("PASS  %s\n", label);
    } else {
        g_fail++;
        printf("FAIL  %s\n", label);
    }
}

static void run_http_fault(const char *fi, const char *method, const char *want_code)
{
    KzKirVal args[5];
    KzKirVal res;
    KzKirObj *ro;
    const char *err;
    setenv("KAZE_HTTP", "1", 1);
    setenv("KAZE_FAULT_INJECT", fi, 1);
    args[0] = kz_kir_str(method);
    args[1] = kz_kir_str("http://127.0.0.1:9/");
    args[2] = kz_kir_str("");
    args[3] = kz_kir_str("{}");
    args[4] = kz_kir_f64(100.0);
    res = kz_kir_builtin("http_fetch", 5, args);
    unsetenv("KAZE_FAULT_INJECT");
    ro = ((res & KZ_KIR_TAG_MASK) == KZ_KIR_TAG_OBJ) ? (KzKirObj *)(uintptr_t)(res & KZ_KIR_PAY_MASK) : NULL;
    err = (ro && ro->kind == KZ_KIR_VEC && ro->as.v && ro->as.v->len == 5)
              ? kz_kir_as_cstr(ro->as.v->items[4]) : "";
    check(fi, strstr(err, want_code) != NULL);
}

int main(void)
{
    kz_boundary_result_t br;
    kz_exec_limits_t lim;
    size_t need;
    unsigned char *backing;
    kaze_arena_t caller_arena;
    kz_vm_t *vm;

    /* 1. All 7 canonical outcome mappings */
    check("outcome_ok", kz_outcome_of_code("") == KZ_OUTCOME_OK);
    check("outcome_denied_cap", kz_outcome_of_code("E_CAP_DENIED") == KZ_OUTCOME_DENIED);
    check("outcome_denied_arm", kz_outcome_of_code("E_ARMING_DENIED") == KZ_OUTCOME_DENIED);
    check("outcome_denied_http", kz_outcome_of_code("E_HTTP_DENIED") == KZ_OUTCOME_DENIED);
    check("outcome_invalid_parse", kz_outcome_of_code("E_KAZE_PARSE") == KZ_OUTCOME_INVALID);
    check("outcome_invalid_badcode", kz_outcome_of_code("E_KAZE_BADCODE") == KZ_OUTCOME_INVALID);
    check("outcome_transient_link", kz_outcome_of_code("E_KAZE_LINK_TIMEOUT") == KZ_OUTCOME_TRANSIENT);
    check("outcome_transient_dns", kz_outcome_of_code("E_HTTP_DNS") == KZ_OUTCOME_TRANSIENT);
    check("outcome_unknown_http", kz_outcome_of_code("E_HTTP_UNKNOWN") == KZ_OUTCOME_UNKNOWN);
    check("outcome_unknown_link", kz_outcome_of_code("E_KAZE_LINK_UNKNOWN") == KZ_OUTCOME_UNKNOWN);
    check("outcome_cancelled_fuel", kz_outcome_of_code("E_KAZE_FUEL_EXHAUSTED") == KZ_OUTCOME_CANCELLED);
    check("outcome_cancelled_to", kz_outcome_of_code("E_TIMEOUT") == KZ_OUTCOME_CANCELLED);
    check("outcome_fatal_oom", kz_outcome_of_code("E_KAZE_OOM") == KZ_OUTCOME_FATAL);
    check("outcome_fatal_div0", kz_outcome_of_code("E_KAZE_DIV0") == KZ_OUTCOME_FATAL);

    /* 2. Null VM boundary result */
    br = kz_vm_boundary_result(NULL);
    check("null_vm_boundary_fatal", br.version == KAZE_BOUNDARY_VERSION && br.outcome == KZ_OUTCOME_FATAL && br.retryable == 0);

    /* 3. Caller-owned arena API sizing + fault injection */
    need = kz_vm_arena_need(1024);
    check("vm_arena_need_sane", need > 1024u * 1024u && need < (size_t)-1);
    backing = (unsigned char *)malloc(need);
    kaze_arena_init(&caller_arena, backing, need);

    setenv("KAZE_FAULT_INJECT", "vm.bad_bytecode", 1);
    vm = kz_vm_create_in_arena((const uint8_t *)"bad", 3, &caller_arena, 1000);
    unsetenv("KAZE_FAULT_INJECT");
    check("fi_vm_bad_bytecode", vm == NULL && strstr(kz_vm_last_error(), "E_KAZE_BADCODE") != NULL);

    setenv("KAZE_FAULT_INJECT", "arena.oom", 1);
    vm = kz_vm_create_in_arena((const uint8_t *)"bad", 3, &caller_arena, 1000);
    unsetenv("KAZE_FAULT_INJECT");
    check("fi_arena_oom", vm == NULL && strstr(kz_vm_last_error(), "E_KAZE_OOM") != NULL);

    memset(&lim, 0, sizeof lim);
    lim.version = 99u;
    check("limits_reject_bad_version", kz_vm_set_limits(NULL, &lim) == 0);

    /* 4. HTTP OutcomeUnknown vs Transient vs Denied fault injection */
    kz_kir_rt_init();
    kz_kir_http_register();
    run_http_fault("http.dns_fail", "GET", "E_HTTP_DNS");
    run_http_fault("http.ssrf_redirect", "GET", "E_HTTP_DENIED");
    run_http_fault("http.drop_mid_body", "POST", "E_HTTP_UNKNOWN");
    run_http_fault("http.drop_mid_body", "GET", "E_HTTP_DNS");

    /* 5. FS read/write fault injection */
    {
        char *raw = NULL;
        size_t rlen = 0;
        setenv("KAZE_FAULT_INJECT", "fs.read", 1);
        check("fault_fs_read_fails", !kaze_file_read_alloc("LICENSE", &raw, &rlen));
        check("fault_fs_read_code", strstr(kaze_file_error(), "E_KAZE_IO") != NULL);
        setenv("KAZE_FAULT_INJECT", "fs.write", 1);
        check("fault_fs_write_fails", !kaze_file_write("/tmp/kz_should_not_exist_b1.tmp", "x", 1));
        check("fault_fs_write_code", strstr(kaze_file_error(), "E_KAZE_IO") != NULL);
        unsetenv("KAZE_FAULT_INJECT");
    }

    kz_kir_rt_shutdown();
    free(backing);

    printf("boundary-v1: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
