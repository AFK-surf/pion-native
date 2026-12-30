/* The stub that Android links must refuse the call and leave the closure with the caller. */
#include "pion_aio.h"
#include <stdio.h>

static int ran;
static void run(void *p) { (void)p; ran = 1; }

int main(void) {
  void *word = &ran; /* first word of a dummy closure */
  int32_t r = pion_aio_start(1, (void *)(uintptr_t)run, &word);
  if (r != PION_AIO_E_UNSUPPORTED || ran || word != &ran) {
    fprintf(stderr, "pion_aio_start on the stub returned %d, ran %d, changed closure %d\n", (int)r, ran, word != &ran);
    return 1;
  }
  void *place[2] = {NULL, NULL};
  int32_t s = pion_aio_try_send(1, 1, "x", 1);
  int32_t fl = pion_aio_fake_try_send_limit(1, 1, 0);
  if (s != PION_AIO_E_UNSUPPORTED || fl != PION_AIO_E_UNSUPPORTED) {
    fprintf(stderr, "try_send/fake_try_send_limit on the stub returned %d, %d\n", (int)s, (int)fl);
    return 1;
  }
  int64_t t = pion_aio_task_start(1, (void *)(uintptr_t)run, &word, place, 0);
  if (t == PION_AIO_E_UNSUPPORTED && !ran && word == &ran && !place[0] && !place[1]) return 0;
  fprintf(stderr, "pion_aio_task_start on the stub returned %lld, ran %d, changed closure %d, wrote a result %d\n",
          (long long)t, ran, word != &ran, place[0] || place[1]);
  return 1;
}
