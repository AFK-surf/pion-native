// Handles of `updater_sys` (internal): what a lock or a file writer holds of the system never leaves C. A caller gets
// `generation << 16 | slot`, checked with its kind on every use, so one that is stale, forged or of the other kind is
// refused. A slot whose generations are used up is retired, never begun again.
#ifndef PION_UPDATER_SYS_SLOTS_H
#define PION_UPDATER_SYS_SLOTS_H

#include <stdint.h>

#define PION_UPDATER_SYS_MAX_SLOTS 256
#define PION_UPDATER_SYS_MAX_GENERATION ((INT64_C(1) << 47) - 1)

enum { PION_UPDATER_SYS_KIND_LOCK = 1, PION_UPDATER_SYS_KIND_WRITER = 2 };

// The handle for `os`, or -1 where every slot is taken (`os` stays the caller's). `owner`: the only thread that may
// take it back (a Windows mutex belongs to one), 0 for any.
int64_t pion_updater_sys_slot_put(int kind, intptr_t os, uint64_t owner);

// Keeps the handle's `os` from being closed until `slot_unpin`. 0, or -1 where the handle is no live one of `kind`.
int pion_updater_sys_slot_pin(int64_t handle, int kind, intptr_t *os);
void pion_updater_sys_slot_unpin(int64_t handle);

// Ends the handle: refused to everyone from now on, waited for until nobody uses it, and `os` given back to be closed.
// 0, or -1 where it is no live one of `kind`, someone else ends it already, or `caller` is not its owner.
int pion_updater_sys_slot_take(int64_t handle, int kind, uint64_t caller, intptr_t *os);

// What a cancelled write came to: 0 where it was `completed` all the same (it had just finished; its bytes count), else
// the error to tell, `wait_err` (why it was cancelled) where the system only says that it was.
uint32_t pion_updater_sys_cancelled_write_error(int completed, uint32_t cancel_err, uint32_t wait_err);

#ifdef PION_UPDATER_SYS_TESTING
// Sets the generation the handle's slot goes on from.
void pion_updater_sys_test_set_generation(int slot, int64_t generation);
int pion_updater_sys_test_live_slots(void);
#ifndef _WIN32
// Holds every program `run_capture` starts for that long before it is loaded, as a disk that does not answer would.
void pion_updater_sys_test_set_start_delay(int32_t seconds);
// How much is read of `path`, which never runs dry, between two looks at the clock.
int64_t pion_updater_sys_test_capture_pass(const char *path);
#endif
#endif

#endif
