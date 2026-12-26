#include <stdlib.h>
#define NONE(f) void f(void); void f(void) { abort(); }
NONE(pion_panic) NONE(pion_alloc_uninit) NONE(pion_rc_inc_mask) NONE(pion_arr_push_flat_grow) NONE(pion_arr_push_owned)
