/* pion_budget_stub.c — Cold stub for pion_rt_budget_counters in libpionrt.a.
 * Kept in its own archive member so programs that never call it link 0 extra
 * bytes. libpionrt_prof.a supplies the live implementation from pion_prof.c. */

#include "pion_rt.h"
#include <string.h>

int32_t pion_rt_budget_counters(int64_t *out, int32_t count) {
    if (out && count > 0) {
        memset(out, 0, (size_t)count * sizeof(int64_t));
    }
    return 0;
}
