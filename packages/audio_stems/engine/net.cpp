#include "net.h"

net::net(int frames, int stems, int most_steps)
    : graphs(ggml_init({(ggml_tensor_overhead() * NODES + ggml_graph_overhead_custom(NODES, false)) * (size_t)most_steps, nullptr, true})),
      needs_copy(!ggml_backend_metal_has_tensor(d.gpu)), frames(frames), stems(stems), c(graphs.get()) {}

ggml_cgraph *net::step() {
    steps.push_back(ggml_new_graph_custom(c, NODES, false));
    return steps.back();
}

void net::lay_out() {
    scratch.reset(ggml_gallocr_new(ggml_backend_get_default_buffer_type(d.gpu)));
    for (ggml_cgraph *g : steps) { // the largest decides
        for (int i = 0; i < ggml_graph_n_nodes(g); i++) {
            if (!ggml_backend_supports_op(d.gpu, ggml_graph_node(g, i))) {
                throw failure{PASE_NO_GPU};
            }
        }
        if (!ggml_gallocr_reserve(scratch.get(), g)) {
            throw failure{PASE_NO_MEMORY};
        }
    }
    for (ggml_cgraph *g : steps) { // now none makes it move
        if (!ggml_gallocr_alloc_graph(scratch.get(), g)) {
            throw failure{PASE_NO_MEMORY};
        }
    }
}

int32_t net::work(int (*stop)(void *), void *to) {
    if (stop(to)) {
        return PASE_STOPPED;
    }
    if (d.gpu == nullptr) {
        const std::lock_guard<std::mutex> hold(engine_lock());
        d.renew();
        if (d.gpu == nullptr) {
            return PASE_NO_GPU;
        }
    }
    for (ggml_cgraph *g : steps) {
        if (stop(to)) {
            return PASE_STOPPED;
        }
        if (ggml_backend_graph_compute(d.gpu, g) != GGML_STATUS_SUCCESS || ggml_backend_metal_has_error(d.gpu)) {
            const std::lock_guard<std::mutex> hold(engine_lock());
            d.renew();
            return PASE_FAILED;
        }
    }
    return PASE_OK;
}

ten net::attention(ten q, ten k, ten v, int64_t head, ten positions, bool bands) {
    const int64_t heads = q->ne[0] / head, frames = q->ne[1], all = q->ne[2];
    const auto turned = [&](ten t) {
        t = ggml_view_4d(c, t, head, heads, frames, all, (size_t)head * 4, t->nb[1], t->nb[2], 0);
        if (bands) {
            t = ggml_permute(c, t, 0, 1, 3, 2);
        }
        t = ggml_rope_ext(c, t, positions, nullptr, (int)head, GGML_ROPE_TYPE_NORMAL, 0, 10000.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f);
        return ggml_permute(c, t, 0, 2, 1, 3);
    };
    q = turned(q);
    k = turned(k);
    v = ggml_view_4d(c, v, head, heads, frames, all, (size_t)head * 4, v->nb[1], v->nb[2], 0);
    v = bands ? ggml_permute(c, v, 0, 2, 3, 1) : ggml_permute(c, v, 0, 2, 1, 3);
    if (needs_copy) {
        k = ggml_cont(c, k);
        v = ggml_cont(c, v);
    }
    return ggml_flash_attn_ext(c, q, k, v, nullptr, 1.0f / sqrtf((float)head), 0.0f, 0.0f);
}
