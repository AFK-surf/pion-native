// How many threads a piece of the engine's work gets.
//
// whisper.cpp hears a recording piece by piece, the encoder over 30 s of sound and then the decoder once for every token,
// and ggml makes the threads anew for each. When several recordings are heard at once, each with the threads that are
// right for one alone, there are more threads than processors, and they work less while they wait for each other. So each
// piece asks here, and gets no more than its share of the processors.
//
// Asked once for a whole recording that brings nothing: the one that began last would go on with its single thread when
// the others are long over. Piece by piece it takes at once what they have freed.
//
// `engine/share.patch` calls this where ggml begins and ends a piece.

#ifndef PION_WHISPER_SHARE_H
#define PION_WHISPER_SHARE_H

#include <stdatomic.h>

// The processors that the job of this thread shares with the others, `pwe_run.processors`. engine.cpp has it.
extern _Thread_local int pw_processors;

static atomic_int pw_pieces; // that are under way, whosever they are

// The threads of a piece that begins now, of `most` it can use. Rounded up: with five pieces on eight processors, one
// thread for each would leave three of them idle.
static inline int pw_share_take(int most, int processors) {
    const int pieces = atomic_fetch_add_explicit(&pw_pieces, 1, memory_order_relaxed) + 1;
    const int share = (processors + pieces - 1) / pieces;
    return processors > 0 && share < most ? share : most;
}

static inline void pw_share_give(void) { atomic_fetch_sub_explicit(&pw_pieces, 1, memory_order_relaxed); }

#endif
