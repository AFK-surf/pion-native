// `Reader::open_imm`: reads the caller's `ImmBytes` where they are. This alone calls Pion's runtime, so it is a file of its own: the C
// tests and the browser have pion_ffmpeg.c without one.
#include "pion_ffmpeg.h"

#include <string.h>

// Pion's own, `pion_rt.h`.
extern void pion_rc_freeze(void *object);
extern void pion_rc_inc(void *object);
extern void pion_rc_dec(void *object);

// `array` has one `ImmBytesView`, which is three words: its `ImmBytes`, its first byte and its length.
int64_t pion_ffmpeg_reader_open_imm(const void *array, const int64_t *cfg) {
    const struct {
        void *owner;
        const uint8_t *data;
        int64_t len;
    } *view;
    memcpy(&view, array, sizeof(view));
    // The view may be gone once this returns, so what is kept is its `ImmBytes`, which any thread may let go of.
    void *owner = view->owner;
    pion_rc_freeze(owner);
    pion_rc_inc(owner);
    return pion_ffmpeg_reader_open_kept(view->data, view->len, cfg, pion_rc_dec, owner);
}
