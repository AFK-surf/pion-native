/* The stub that Android links must refuse the call and leave the closure with the caller. */
#include "pion_aio.h"
#include <stdio.h>

static int ran;
static void run(void *p) { (void)p; ran = 1; }

int main(void) {
  void *cell = &ran;
  int32_t r = pion_aio_start(1, (void *)(uintptr_t)run, &cell);
  if (r == PION_AIO_E_UNSUPPORTED && !ran && cell == &ran) return 0;
  fprintf(stderr, "pion_aio_start on the stub returned %d, ran %d, changed cell %d\n", (int)r, ran, cell != &ran);
  return 1;
}
