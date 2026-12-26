// Takes the CPU code that this machine can run: ggml-cpu is in the library twice, see build.sh.
#include "ggml-backend.h"
#include "ggml-cpu.h"
#if defined(PW_TWO)
extern "C" ggml_backend_reg_t fast_ggml_backend_cpu_reg(void);
#if defined(__x86_64__)
#include <cpuid.h>
static bool is_fast() {
  unsigned a, b, c, d, lo, hi;
  if (!__get_cpuid(1, &a, &b, &c, &d)) return false;
  const unsigned need = (1u << 12) | (1u << 27) | (1u << 28) | (1u << 29); // FMA, OSXSAVE, AVX, F16C
  if ((c & need) != need) return false;
  __asm__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
  if ((lo & 6) != 6) return false;
  if (!__get_cpuid_count(7, 0, &a, &b, &c, &d)) return false;
  return (b & (1u << 5)) && (b & (1u << 8)); // AVX2, BMI2
}
#else
#include <sys/auxv.h>
static bool is_fast() {
  const unsigned long h = getauxval(AT_HWCAP);
  return (h & (1ul << 20)) && (h & (1ul << 10)); // asimddp, asimdhp
}
#endif
extern "C" const char *pw_cpu_name(void) { return is_fast() ? "fast" : "plain"; }
extern "C" ggml_backend_reg_t pw_cpu_reg(void) { return is_fast() ? fast_ggml_backend_cpu_reg() : ggml_backend_cpu_reg(); }
#else
extern "C" const char *pw_cpu_name(void) { return "plain"; }
extern "C" ggml_backend_reg_t pw_cpu_reg(void) { return ggml_backend_cpu_reg(); }
#endif
