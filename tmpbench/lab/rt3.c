#include <stdlib.h>
#define NONE(f) void f(void); void f(void) { abort(); }
NONE(__real_pion_mutex_lock) NONE(__real_pion_mutex_set) NONE(__real_pion_mutex_set_and_unlock) NONE(__real_pion_mutex_unlock)
NONE(__real_pion_scope_spawn) NONE(__real_pion_scope_end) NONE(__real_pion_tl_get)
