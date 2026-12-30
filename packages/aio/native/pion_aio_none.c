/* aio on systems it has no implementation for yet: every entry point answers that, so a program that
 * depends on the package links there and can say so. No fake either. */
#include "pion_aio.h"
#include <string.h>
#define NO PION_AIO_E_UNSUPPORTED
int64_t pion_aio_open(int32_t backend, int32_t tasks, int32_t cores) { (void)backend, (void)tasks, (void)cores; return NO; }
int32_t pion_aio_why_not(int32_t backend, void *out, int32_t cap) {
  static const char says[] = "there is no implementation for this system yet";
  int32_t n = cap < 0 ? 0 : cap < (int32_t)sizeof says - 1 ? cap : (int32_t)sizeof says - 1;
  (void)backend;
  memcpy(out, says, (size_t)n);
  return n;
}
int32_t pion_aio_backend(int64_t io) { (void)io; return NO; }
int32_t pion_aio_reason(int64_t io, void *out, int32_t cap) { (void)io, (void)out, (void)cap; return 0; }
int32_t pion_aio_shutdown(int64_t io) { (void)io; return NO; }
int32_t pion_aio_group_enter(int64_t io) { (void)io; return NO; }
void pion_aio_group_exit(void) {}
int32_t pion_aio_group_cancel(int64_t io) { (void)io; return NO; }
int32_t pion_aio_start(int64_t io, void *run, void *closure) { (void)io, (void)run, (void)closure; return NO; }
int64_t pion_aio_task_start(int64_t io, void *run, void *closure, void *place, int32_t waits) { (void)io, (void)run, (void)closure, (void)place, (void)waits; return NO; }
void pion_aio_stay(int32_t more) { (void)more; }
void pion_aio_blocking(void *run, const void *cell) { ((void (*)(void *))(uintptr_t)run)(*(void *const *)cell); }
void pion_aio_task_begin(int64_t task) { (void)task; }
void pion_aio_task_end(void) {}
void pion_aio_task_wait(int64_t task) { (void)task; }
void pion_aio_task_cancel(int64_t task) { (void)task; }
int32_t pion_aio_check(int64_t io) { (void)io; return NO; }
int64_t pion_aio_chan_send(int64_t io, void *ch, int64_t v) { (void)io, (void)ch, (void)v; return NO; }
int64_t pion_aio_chan_recv(int64_t io, void *ch, int64_t *out) { (void)io, (void)ch, (void)out; return NO; }
int32_t pion_aio_sleep(int64_t io, int64_t ms) { (void)io, (void)ms; return NO; }
int64_t pion_aio_listen(int64_t io, const void *host, int32_t host_len, int32_t port, int32_t share) {
  (void)io, (void)host, (void)host_len, (void)port, (void)share;
  return NO;
}
int32_t pion_aio_port(int64_t io, int64_t listener) { (void)io, (void)listener; return NO; }
int64_t pion_aio_accept(int64_t io, int64_t listener, int64_t timeout_ms) {
  (void)io, (void)listener, (void)timeout_ms;
  return NO;
}
int64_t pion_aio_connect(int64_t io, const void *host, int32_t host_len, int32_t port, int64_t timeout_ms) {
  (void)io, (void)host, (void)host_len, (void)port, (void)timeout_ms;
  return NO;
}
int32_t pion_aio_recv(int64_t io, int64_t conn, void *into, int32_t len, int64_t timeout_ms) {
  (void)io, (void)conn, (void)into, (void)len, (void)timeout_ms;
  return NO;
}
int32_t pion_aio_send(int64_t io, int64_t conn, const void *data, int32_t len, int64_t timeout_ms) {
  (void)io, (void)conn, (void)data, (void)len, (void)timeout_ms;
  return NO;
}
int32_t pion_aio_try_send(int64_t io, int64_t conn, const void *data, int32_t len) {
  (void)io, (void)conn, (void)data, (void)len;
  return NO;
}
int64_t pion_aio_open_file(int64_t io, const void *path, int32_t path_len, int32_t direct, int32_t write) {
  (void)io, (void)path, (void)path_len, (void)direct, (void)write;
  return NO;
}
int64_t pion_aio_size(int64_t io, int64_t file) { (void)io, (void)file; return NO; }
int32_t pion_aio_read_at(int64_t io, int64_t file, int64_t at, void *into, int32_t len) {
  (void)io, (void)file, (void)at, (void)into, (void)len;
  return NO;
}
int32_t pion_aio_write_at(int64_t io, int64_t file, int64_t at, const void *data, int32_t len) {
  (void)io, (void)file, (void)at, (void)data, (void)len;
  return NO;
}
int32_t pion_aio_sync(int64_t io, int64_t file) { (void)io, (void)file; return NO; }
int32_t pion_aio_path(int64_t io, int32_t op, const void *a, int32_t a_len, const void *b, int32_t b_len, int32_t follow, void *out) {
  (void)io, (void)op, (void)a, (void)a_len, (void)b, (void)b_len, (void)follow, (void)out;
  return NO;
}
int32_t pion_aio_stat(int64_t io, int64_t file, void *out) { (void)io, (void)file, (void)out; return NO; }
void *pion_aio_list_dir(int64_t io, const void *path, int32_t len, void *out) {
  (void)io, (void)path, (void)len;
  *(int32_t *)out = NO;
  return 0;
}
void pion_aio_free(void *p) { (void)p; }
void *pion_aio_tasks(void *len) { memset(len, 0, 4); return NULL; }
int32_t pion_aio_print_tasks_on(int32_t signal) { (void)signal; return NO; }
int32_t pion_aio_lookup(int64_t io, const void *host, int32_t host_len, int32_t port, int32_t names, void *out, int32_t max) {
  (void)io, (void)host, (void)host_len, (void)port, (void)names, (void)out, (void)max;
  return NO;
}
int32_t pion_aio_addr_text(const void *addr, void *out, int32_t cap) { (void)addr, (void)out, (void)cap; return 0; }
int32_t pion_aio_addr(int64_t io, int64_t handle, int32_t peer, void *out) { (void)io, (void)handle, (void)peer, (void)out; return NO; }
int32_t pion_aio_shutdown_send(int64_t io, int64_t conn) { (void)io, (void)conn; return NO; }
int64_t pion_aio_udp_open(int64_t io, const void *host, int32_t host_len, int32_t port) {
  (void)io, (void)host, (void)host_len, (void)port;
  return NO;
}
int32_t pion_aio_send_to(int64_t io, int64_t socket, const void *data, int32_t len, const void *to, int64_t timeout_ms) {
  (void)io, (void)socket, (void)data, (void)len, (void)to, (void)timeout_ms;
  return NO;
}
int32_t pion_aio_receive_from(int64_t io, int64_t socket, void *into, int32_t len, void *out, int64_t timeout_ms) {
  (void)io, (void)socket, (void)into, (void)len, (void)out, (void)timeout_ms;
  return NO;
}
void pion_aio_close(int64_t io, int64_t handle) { (void)io, (void)handle; }
void pion_aio_close_file(int64_t io, int64_t file) { (void)io, (void)file; }
void pion_aio_own(int64_t handle, void *out) { (void)handle, (void)out; }
void pion_aio_batch_keep(int64_t batch, int64_t op, void *place) { (void)batch, (void)op, (void)place; }
void pion_aio_give(int64_t obj, void *out) { (void)obj, (void)out; }
int64_t pion_aio_batch_open(int64_t io, int32_t ops, int32_t buf_size) {
  (void)io, (void)ops, (void)buf_size;
  return NO;
}
int64_t pion_aio_batch_buf(int64_t batch) { (void)batch; return NO; }
void pion_aio_batch_free(int64_t batch, int64_t buf) { (void)batch, (void)buf; }
int32_t pion_aio_batch_copy_in(int64_t batch, int64_t buf, int32_t to, const void *data, int32_t len) {
  (void)batch, (void)buf, (void)to, (void)data, (void)len;
  return NO;
}
int32_t pion_aio_batch_copy_out(int64_t batch, int64_t buf, int32_t from, void *into, int32_t len) {
  (void)batch, (void)buf, (void)from, (void)into, (void)len;
  return NO;
}
int64_t pion_aio_batch_submit(int64_t batch, int32_t kind, int64_t target, int64_t buf, int32_t from,
                              int32_t len, int64_t at, int64_t tag) {
  (void)batch, (void)kind, (void)target, (void)buf, (void)from, (void)len, (void)at, (void)tag;
  return NO;
}
int64_t pion_aio_batch_connect(int64_t batch, const void *host, int32_t host_len, int32_t port, int64_t tag) {
  (void)batch, (void)host, (void)host_len, (void)port, (void)tag;
  return NO;
}
void pion_aio_batch_cancel(int64_t batch, int64_t op) { (void)batch, (void)op; }
int32_t pion_aio_batch_wait(int64_t batch, void *done, int32_t max, int64_t timeout_ms) {
  (void)batch, (void)done, (void)max, (void)timeout_ms;
  return NO;
}
void pion_aio_batch_waker(int64_t batch) { (void)batch; }
int32_t pion_aio_batch_wake(int64_t batch) { (void)batch; return NO; }
void pion_aio_batch_close(int64_t batch) { (void)batch; }
int64_t pion_aio_fake_open(const void *order, int32_t count, int32_t tasks) {
  (void)order, (void)count, (void)tasks;
  return NO;
}
int64_t pion_aio_fake_conn(int64_t io, int32_t send_limit) { (void)io, (void)send_limit; return NO; }
int32_t pion_aio_fake_try_send_limit(int64_t io, int64_t conn, int32_t limit) {
  (void)io, (void)conn, (void)limit;
  return NO;
}
int32_t pion_aio_fake_feed(int64_t io, int64_t conn, int32_t kind, const void *data, int32_t len, int32_t err) {
  (void)io, (void)conn, (void)kind, (void)data, (void)len, (void)err;
  return NO;
}
int64_t pion_aio_fake_listener(int64_t io) { (void)io; return NO; }
int32_t pion_aio_fake_client(int64_t io, int64_t listener, int64_t conn, int32_t err) {
  (void)io, (void)listener, (void)conn, (void)err;
  return NO;
}
int64_t pion_aio_fake_file(int64_t io, const void *data, int32_t len, int64_t bad_at) {
  (void)io, (void)data, (void)len, (void)bad_at;
  return NO;
}
int32_t pion_aio_fake_content(int64_t io, int64_t handle, void *out, int32_t cap) {
  (void)io, (void)handle, (void)out, (void)cap;
  return NO;
}
int32_t pion_aio_is_open(int64_t handle) { (void)handle; return 0; }
