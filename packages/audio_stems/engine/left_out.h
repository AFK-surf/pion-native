// Before every file of ggml: it does what the program asks for, whatever the environment says.
#ifndef PASE_LEFT_OUT_H
#define PASE_LEFT_OUT_H
#include <string.h>
#ifdef __cplusplus
extern "C" {
#endif
extern int engine_plain; // engine.cpp
#ifdef __cplusplus
}
#endif
static inline char *engine_no_env(const char *name) {
  static char yes[] = "1";
  return strcmp(name, "GGML_NO_BACKTRACE") == 0 ||       // it would start a debugger
                 strcmp(name, "GGML_METAL_NO_RESIDENCY") == 0 || // a thread for each open model, and nothing gets quicker
                 (strcmp(name, "GGML_METAL_TENSOR_DISABLE") == 0 && __atomic_load_n(&engine_plain, __ATOMIC_ACQUIRE) != 0)
             ? yes
             : NULL;
}
#endif
