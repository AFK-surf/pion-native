/* Who waits for a descriptor, where the kernel only says that something can be read or written now: in a kqueue
 * (`pion_aio_fiber_kqueue.h`), an epoll set (`pion_aio_fiber_epoll.h`) or a port of Windows (`pion_aio_fiber_notes.h`). A
 * part of `pion_aio_fiber.h`.
 *
 * All who wait at one place are a ring, in the order they came. The place holds the last one, whose `next` is the first. The
 * thread's own, without a lock. */
typedef struct on_fd {
  struct on_fd *next, *prev; /* next: NULL, it waits for nothing */
  fiber *f;
#ifdef __APPLE__
  int fd, side; /* side: 0 to read, 1 to write */
#elif defined(_WIN32)
  slot *of;
  int side;
#else
  struct in_set *at;
  uint32_t what; /* any of these events ends it */
#endif
} on_fd;
/* Whether it is the only one now. */
static int fd_join(on_fd **last, on_fd *x) {
  on_fd *l = *last;
  *last = x;
  if (!l) { x->next = x->prev = x; return 1; }
  x->next = l->next;
  x->prev = l;
  l->next->prev = x;
  l->next = x;
  return 0;
}
/* Whether nobody waits there any more. */
static int fd_part(on_fd **last, on_fd *x) {
  int none = x->next == x;
  if (*last == x) *last = none ? NULL : x->prev;
  x->next->prev = x->prev;
  x->prev->next = x->next;
  x->next = NULL;
  return none;
}
