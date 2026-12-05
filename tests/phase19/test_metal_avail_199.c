/* tests/phase19/test_metal_avail_199.c -- Plan 19 gate 19.9a precondition.
 *
 * The strict full-graph check needs a working Metal training backend.  This
 * helper exits 0 when kaze_metal_train_available() is true and 77 with the
 * backend's exact reason otherwise, so phase19-gates.sh can report SKIP
 * instead of blaming the graph for a missing MSL compiler service.
 */
#include <stdio.h>

#include "kaze_metal.h"

int main(void)
{
    if (kaze_metal_train_available()) {
        printf("PASS Metal training backend available\n");
        return 0;
    }
    printf("SKIP no Metal training backend: %s\n", kaze_metal_last_error());
    return 77;
}
