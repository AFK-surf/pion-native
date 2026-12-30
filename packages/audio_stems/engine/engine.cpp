// The calls of pion_audio_stems_engine.h. No exception and no message of ggml leaves this file.
#include "net.h"

#include <mutex>
#include <new>

net *make_leap(source &s);
net *make_subroformer(source &s);
extern "C" {
int engine_plain = 0; // left_out.h
}

struct pase_model {
    std::unique_ptr<net> n;
};

namespace {

std::mutex g_lock; // ggml makes the first of everything without looking whether another thread does

void be_silent(ggml_log_level, const char *, void *) {}

} // namespace

std::mutex &engine_lock() { return g_lock; }

int32_t pase_abi(void) { return PASE_ABI; }

pase_model *pase_model_open(int32_t kind, const pase_tensor *tensors, int32_t count, pase_read_fn read, void *to, int32_t flags, int32_t *status) {
    pase_model *m = nullptr;
    *status = PASE_BAD_MODEL;
    try {
        const std::lock_guard<std::mutex> hold(g_lock);
        static bool is_silent = false; // a block that runs reads ggml's logger without g_lock
        if (!is_silent) {
            ggml_log_set(be_silent, nullptr);
            is_silent = true;
        }
        if ((flags & PASE_PLAIN) != 0) {
            __atomic_store_n(&engine_plain, 1, __ATOMIC_RELEASE);
        }
        source s(tensors, count, read, to);
        std::unique_ptr<net> n(kind == PASE_LEAP ? make_leap(s) : kind == PASE_SUBROFORMER ? make_subroformer(s) : nullptr);
        if (n != nullptr) {
            m = new pase_model{std::move(n)};
            *status = PASE_OK;
        }
    } catch (const failure &f) {
        *status = f.status;
    } catch (const std::bad_alloc &) {
        *status = PASE_NO_MEMORY;
    } catch (...) {
        *status = PASE_FAILED;
    }
    return m;
}

void pase_model_close(pase_model *m) {
    const std::lock_guard<std::mutex> hold(g_lock);
    delete m;
}

int32_t pase_model_frames(const pase_model *m) { return m->n->frames; }
int32_t pase_model_stems(const pase_model *m) { return m->n->stems; }

int32_t pase_model_run(pase_model *m, const float *in, float *out, int (*stop)(void *), void *to) {
    int32_t rc = PASE_FAILED;
    try {
        rc = m->n->run(in, out, stop, to);
    } catch (...) {
    }
    if (rc == PASE_OK) {
        const size_t n = (size_t)m->n->stems * 2 * (size_t)m->n->frames;
        float sum = 0;
        for (size_t i = 0; i < n; i++) {
            sum += out[i] * 0.0f; // stays 0 unless one of them is infinite or no number
        }
        rc = sum == 0 ? PASE_OK : PASE_BROKEN;
    }
    return rc;
}
