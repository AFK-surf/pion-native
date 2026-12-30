// What both networks are made of: memory on the graphics processor, the layers they share, and the way they run.
#pragma once
#include "pion_audio_stems_engine.h"

#include "ggml-alloc.h"
#include "ggml-backend.h"
#include "ggml-metal.h"
#include "ggml.h"

#include <atomic>
#include <cmath>
#include <dispatch/dispatch.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

// Of ggml.patch.
bool ggml_backend_metal_has_tensor(ggml_backend_t gpu); // are there matrix units, and are they in use?
bool ggml_backend_metal_has_error(ggml_backend_t gpu);  // did a piece of work fail since it was made?

// engine.cpp: serializes ggml's global Metal init/teardown across open, close and error recovery.
std::mutex &engine_lock();

typedef ggml_context *ctx;
typedef ggml_tensor *ten;

struct failure {
    int32_t status;
};

// Calls f(worker, item) for every item on the threads that the system keeps for such work. Whoever calls it has set aside
// all memory before, one part for each worker: nothing in there may fail.
static const int WORKERS = 8;
template <class F> static void share(int items, const F &f) {
    std::atomic<int> next{0}, *at = &next;
    const F *g = &f;
    dispatch_apply((size_t)(items < WORKERS ? items : WORKERS), DISPATCH_APPLY_AUTO, ^(size_t worker) {
        for (int i; (i = (*at)++) < items;) {
            (*g)((int)worker, i);
        }
    });
}

// The tensors of the model's file, by name.
class source {
    std::unordered_map<std::string, const pase_tensor *> all;
    pase_read_fn read;
    void *to;
    std::vector<float> buf;

  public:
    source(const pase_tensor *t, int32_t count, pase_read_fn read, void *to) : read(read), to(to) {
        for (int32_t i = 0; i < count; i++) {
            all[t[i].name] = &t[i];
        }
    }
    // Its `n` numbers, there until the next call.
    const float *get(const std::string &name, size_t n) {
        const auto i = all.find(name);
        if (i == all.end() || i->second->size != (int64_t)(n * sizeof(float))) {
            throw failure{PASE_BAD_MODEL};
        }
        if (buf.size() < n) {
            buf.resize(n);
        }
        if (!read(to, i->second->at, buf.data(), n * sizeof(float))) {
            throw failure{PASE_UNREADABLE};
        }
        return buf.data();
    }
    // Fills the tensor, or one of several equal parts of it.
    void put(ten t, const std::string &name, int part = 0, int parts = 1) {
        const size_t n = (size_t)ggml_nelements(t) / (size_t)parts;
        ggml_backend_tensor_set(t, get(name, n), (size_t)part * n * sizeof(float), n * sizeof(float));
    }
};

// Tensors that lie together in the graphics processor's memory.
struct heap {
    ctx c;
    ggml_backend_buffer_t memory = nullptr;

    explicit heap(int tensors) : c(ggml_init({ggml_tensor_overhead() * (size_t)tensors, nullptr, true})) {}
    ~heap() {
        ggml_backend_buffer_free(memory);
        ggml_free(c);
    }
    heap(const heap &) = delete;
    heap &operator=(const heap &) = delete;

    ten floats(int64_t a, int64_t b = 1, int64_t d = 1) { return ggml_new_tensor_3d(c, GGML_TYPE_F32, a, b, d); }
    ten numbers(int64_t n) { return ggml_new_tensor_1d(c, GGML_TYPE_I32, n); }
    void place(ggml_backend_t gpu) {
        memory = ggml_backend_alloc_ctx_tensors(c, gpu);
        if (memory == nullptr) {
            throw failure{PASE_NO_MEMORY};
        }
    }
};

struct device {
    ggml_backend_t gpu = nullptr;

    device() {
        renew();
        if (gpu == nullptr) {
            throw failure{PASE_NO_GPU};
        }
    }
    ~device() { ggml_backend_free(gpu); }
    device(const device &) = delete;
    device &operator=(const device &) = delete;
    // ggml does nothing more with one on which a piece of work failed. Caller holds engine_lock().
    void renew() {
        ggml_backend_free(gpu);
        gpu = nullptr;
        gpu = ggml_backend_metal_init();
        // Older ones than the M1's (family Apple7), and that of a virtual machine, lack what the shaders for a product need.
        // ggml would say that they can do it, and end the process over it.
        if (gpu != nullptr && !ggml_backend_metal_supports_family(gpu, 7)) {
            ggml_backend_free(gpu);
            gpu = nullptr;
        }
    }
};

struct let_go {
    void operator()(ggml_context *c) const { ggml_free(c); }
    void operator()(ggml_gallocr *a) const { ggml_gallocr_free(a); }
};

// A network for one length of sound. Its work is cut into steps, so that a program can stop it between two of them and the
// screen gets its turn. All that a step needs only for itself lies in one piece of memory that they share.
class net {
    static const int NODES = 1024; // of one step at most
    device d;                      // the first here, so the last to be let go of
    std::unique_ptr<ggml_context, let_go> graphs;
    std::unique_ptr<ggml_gallocr, let_go> scratch;
    std::vector<ggml_cgraph *> steps;
    bool needs_copy; // ggml's older attention shaders set memory aside for keys and values with a stride, many times theirs

  public:
    const int frames, stems;

    virtual ~net() = default;
    // As pase_model_run.
    virtual int32_t run(const float *in, float *out, int (*stop)(void *), void *to) = 0;

  protected:
    heap weights{1024}, kept{16}; // `kept`: what one step leaves for the next
    const ctx c; // where the graphs are made

    net(int frames, int stems, int most_steps);
    void place(heap &h) { h.place(d.gpu); }
    ggml_cgraph *step();                          // the next one, still empty
    void lay_out();                               // once all steps are there
    int32_t work(int (*stop)(void *), void *to);  // all of them

    // `n` numbers of each row, from the one at `at` on.
    ten cut(ten x, int64_t n, int64_t at) {
        return ggml_view_4d(c, x, n, x->ne[1], x->ne[2], x->ne[3], x->nb[1], x->nb[2], x->nb[3], (size_t)at * sizeof(float));
    }
    // y = x w for each row of x.
    ten mul(ten w, ten x) {
        return ggml_reshape_4d(c, ggml_mul_mat(c, w, ggml_reshape_2d(c, x, x->ne[0], ggml_nrows(x))), w->ne[1], x->ne[1], x->ne[2], x->ne[3]);
    }
    // y = x w + b. With a third operand the shaders of ggml.patch add the bias as they write the product, which saves a pass
    // over it all.
    ten lin(ten w, ten b, ten x) {
        if (w->ne[1] % 64 != 0) {
            return ggml_add(c, mul(w, x), b);
        }
        ten y = mul(w, x);
        y->src[0]->src[2] = b;
        return y;
    }
    ten norm(ten x, ten gain, float eps) { return ggml_mul(c, ggml_rms_norm(c, x, eps), gain); }

    // Attention along the frames or along the bands of what is laid out as [size, frames, bands] and never turned: only the
    // attention itself reads and writes with a stride. q, k and v are [head * heads, frames, bands]. Answers
    // [head, heads, frames, bands], and along the bands [head, heads, bands, frames].
    ten attention(ten q, ten k, ten v, int64_t head, ten positions, bool bands);
};
