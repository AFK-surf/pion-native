/* Native math wrappers (SPEC.md §4.2, compiler builtins `math_*`): the runtime's
 * only libm users. scripts/build-runtime.sh archives this file as its own
 * member pion_math.o of libpionrt.a (next to pion_rt.o), so a program links it
 * only when it calls one of these functions: on ELF, a program that never
 * calls one carries no `DT_NEEDED libm.so.6` (pionc links `-lm` as needed).
 * A runtime built as a single object (pionc's MSVC runtime object) compiles
 * this file into pion_rt.c instead (-DPION_RT_WITH_MATH). Built with the
 * flags of pion_rt.c (`-ffp-contract=off` included). */
#include "pion_rt.h"
#include <math.h>

/* Cold, size-optimized and without unwind entries, as in pion_rt.c. */
#if defined(__clang__)
#define PION_MATH_FN __attribute__((minsize, nouwtable))
#else
#define PION_MATH_FN __attribute__((optimize("Os")))
#endif

PION_MATH_FN double pion_math_sqrt(double x) {
    return sqrt(x);
}

PION_MATH_FN double pion_math_abs(double x) {
    return fabs(x);
}

PION_MATH_FN double pion_math_floor(double x) {
    return floor(x);
}

PION_MATH_FN double pion_math_ceil(double x) {
    return ceil(x);
}

PION_MATH_FN double pion_math_sin(double x) {
    return sin(x);
}

PION_MATH_FN double pion_math_cos(double x) {
    return cos(x);
}

PION_MATH_FN double pion_math_pow(double x, double y) {
    return pow(x, y);
}

#undef PION_MATH_FN
