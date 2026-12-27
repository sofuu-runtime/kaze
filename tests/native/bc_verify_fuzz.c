/* bc_verify_fuzz.c -- libFuzzer target for dist/kaze_bc_verify.c (Plan 30).
 *
 * Builds with `clang -fsanitize=fuzzer,address,undefined` and feeds arbitrary
 * bytes directly into kz_vm_verify() in three grant configurations:
 *   - NULL   : structural verification only
 *   - empty  : zero grants, so any declared need must be denied
 *   - all    : every capability family granted
 *
 * Invariants asserted (abort on violation):
 *   - a failure always carries E_KAZE_BADCODE or E_KAZE_CAP_DENIED with a
 *     non-empty message
 *   - neither the stricter empty-grant list nor the all-granted list can
 *     accept a module that the structural (NULL) verification rejects
 */
#include "kaze_bc_verify.h"

#include <stdlib.h>
#include <string.h>

static const char *const k_all_caps[] = {
    "log", "drone", "rover", "sensor", "device", "memory", "policy",
    "ai", "tool", "swarm", "regs"
};

static void check_diag(int ok, const kz_verify_diag_t *d)
{
    if (ok) return;
    if (strcmp(d->code, "E_KAZE_BADCODE") != 0 &&
        strcmp(d->code, "E_KAZE_CAP_DENIED") != 0) {
        abort();
    }
    if (d->message[0] == 0) abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    kz_verify_diag_t d;
    int ok_null;
    int ok_empty;
    int ok_all;
    const char *const empty_caps[1] = { NULL };

    ok_null = kz_vm_verify(data, size, NULL, 0, &d);
    check_diag(ok_null, &d);

    ok_empty = kz_vm_verify(data, size, empty_caps, 0, &d);
    check_diag(ok_empty, &d);

    ok_all = kz_vm_verify(data, size, k_all_caps,
                           sizeof k_all_caps / sizeof k_all_caps[0], &d);
    check_diag(ok_all, &d);

    if (ok_empty && !ok_null) abort();
    if (ok_all && !ok_null) abort();

    return 0;
}
