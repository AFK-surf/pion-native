/* What a task does with a file where the ring cannot do it: on macOS and Windows. A part of `pion_aio_fiber.h`.
 *
 * What goes through the system's memory is done at once: a thread for each small read would be several times its work.
 * Nothing says beforehand whether one has to wait for the disk. So after one that took long the next ones are watched, and
 * once one of those waited, all go to the threads for a hundred times as long: this one stands still for some hundredth of
 * the time. To wait is to have used hardly any of that time: a call that worked for long and lost its turn meanwhile did not.
 * One that lost its turn just as it began looks the same as one that waited, since macOS does not count for a thread how
 * often it slept. That costs a busy machine some calls through the threads, and nothing else. */
#define READ_LONG 50000 /* ns: a small one from memory takes a tenth of that, one from the disk more */
#ifdef _WIN32
#define busy_ns() thread_ns()
#else
static int64_t busy_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
  return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
#endif
static int file_at_once(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at, int32_t *n) {
  sched *w = t_sched;
  int64_t t = now_ns(), most = kind == PION_AIO_READ ? READ_LONG : WRITE_LONG;
  if (s->direct || kind == PION_AIO_SYNC || len > WRITE_SMALL || t < w->write_rest) return 0;
  int64_t busy = t < w->write_watch ? busy_ns() : -1;
  *n = file_now(kind, s, p, len, at);
  if (SLOW_WRITE() > 0) pause_us(SLOW_WRITE() * 1000);
  if (SLOW_WRITE() < 0) for (int64_t b = busy_ns(); busy_ns() - b < 2 * WRITE_LONG;) {}
  int64_t now = now_ns(), took = now - t;
  if (took > most) {
    if (busy >= 0 && WAITED(busy_ns() - busy < most / 2)) w->write_rest = now + 100 * took;
    w->write_watch = now + 200 * took;
  }
  return 1;
}
static int32_t fiber_pool(int64_t io, int32_t (*f)(void *), void *with);
typedef struct { int32_t kind, len; slot *s; uint8_t *p; int64_t at; } file_job;
static int32_t file_run(void *v) {
  const file_job *j = v;
  return file_now(j->kind, j->s, j->p, j->len, j->at);
}
/* As `pread`, `pwrite` and `fsync` answer, or -errno. A cancel does not end it, as it does not end those. */
static int32_t fiber_file(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at) {
  int32_t n;
  if (!file_at_once(kind, s, p, len, at, &n))
    return fiber_pool(atomic_load(&s->owner), file_run, &(file_job){.kind = kind, .len = len, .s = s, .p = p, .at = at});
  AT_ONCE();
  fiber_turn_amid();
  return n;
}
