// What `pion_aio.c` uses of Pion's runtime, to start tasks and to make connections. Nothing here starts a task.
#include <stdint.h>
#include <stdlib.h>
void pion_enter_mt(void) {}
void pion_rc_freeze(void *p) { (void)p; }
void pion_rc_inc(void *p) { (void)p; }
void pion_rc_dec(void *p) { (void)p; }
void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *));
void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *)) { (void)tag, (void)drop; return calloc(1, size); }
