// What `pion_aio.c` uses of Pion's runtime, to start tasks. Nothing here starts one.
void pion_enter_mt(void) {}
void pion_rc_freeze(void *p) { (void)p; }
void pion_rc_inc(void *p) { (void)p; }
void pion_rc_dec(void *p) { (void)p; }
