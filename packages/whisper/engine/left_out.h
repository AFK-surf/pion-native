// Before every file of the engine: it does what the program asks for, whatever the environment says.
#ifndef PW_LEFT_OUT_H
#define PW_LEFT_OUT_H
#include <string.h>
static inline char *pw_no_env(const char *name) {
  static char yes[] = "1";
  return strcmp(name, "GGML_NO_BACKTRACE") == 0 ? yes : NULL; // it would start a debugger
}
#endif
