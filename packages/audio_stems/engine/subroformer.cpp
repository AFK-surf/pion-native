// SubRoformer, "Perceptual" (https://github.com/archimickey/SubRoformer): two seconds of sound become 128 bands with 201
// frames of 32 points each (bands.h). One block of two layers looks at every frame, 12 blocks at groups of four, one more at
// every frame again, and what comes out are four masks for every point.
#include "bands.h"
#include "net.h"

namespace {

// 201 frames are made up to 204, which are 51 groups of four. 3 silent ones on each side are for the filter of width 7.
const int FRAMES = 204, GROUPS = FRAMES / 4, EDGE = 3, WITH_EDGES = EDGE + FRAMES + EDGE;
const int BANDS = bands::BANDS, SMALL = 128, LARGE = 576, HEAD = 32, BLOCKS = 12, STEMS = 4, TAPS = 7, MIXED = 341;
const int BLOCKS_AT_ONCE = 3; // in one step
const float EPS = 1e-6f, EPS_2D = 1e-16f; // the second norm of the official code has 1e-8 on the length

struct layer {
    ten gain, qkv, qkv_bias, gain_q, gain_k, out, out_bias, gain2, wide, wide_bias, narrow, narrow_bias;
};
struct mixer {
    ten taps, taps_bias, gain, wide, wide_bias, gamma, beta, narrow, narrow_bias;
};

class subroformer : public net {
    bands ends;
    std::vector<float> points, masks;
    mixer mixers[2];
    layer small[2], large[BLOCKS][2];
    ten down, down_bias, up, up_bias, gain_dec, gain_enc, join, join_bias, joined, joined_bias, heads, heads_bias;
    ten sound, first, middle, last, last_out, mask, by_frame, by_band; // [size, frames, bands]

    layer make_layer(int size) {
        const int hidden = size * 8 / 3;
        return {weights.floats(size), weights.floats(size, 3 * size), weights.floats(3 * size), weights.floats(size), weights.floats(size), weights.floats(size, size),
                weights.floats(size), weights.floats(size), weights.floats(size, 2 * hidden), weights.floats(2 * hidden), weights.floats(hidden, size), weights.floats(size)};
    }

    void load_layer(source &s, const layer &l, const std::string &name) {
        s.put(l.gain, name + "norm1.scale");
        s.put(l.qkv, name + "attn.qkv_linear.weight");
        s.put(l.qkv_bias, name + "attn.qkv_linear.bias");
        s.put(l.gain_q, name + "attn.norm_q.scale");
        s.put(l.gain_k, name + "attn.norm_k.scale");
        s.put(l.out, name + "attn.proj.weight");
        s.put(l.out_bias, name + "attn.proj.bias");
        s.put(l.gain2, name + "norm2.scale");
        s.put(l.wide, name + "ffn.gate_proj.weight", 0, 2); // both halves of the gated layer as one matrix
        s.put(l.wide, name + "ffn.up_proj.weight", 1, 2);
        s.put(l.wide_bias, name + "ffn.gate_proj.bias", 0, 2);
        s.put(l.wide_bias, name + "ffn.up_proj.bias", 1, 2);
        s.put(l.narrow, name + "ffn.down_proj.weight");
        s.put(l.narrow_bias, name + "ffn.down_proj.bias");
    }

    void load(source &s) {
        for (int i = 0; i < 2; i++) {
            mixers[i] = {weights.floats(SMALL, TAPS), weights.floats(SMALL), weights.floats(SMALL), weights.floats(SMALL, 2 * MIXED), weights.floats(2 * MIXED),
                         weights.floats(MIXED), weights.floats(MIXED), weights.floats(MIXED, SMALL), weights.floats(SMALL)};
            small[i] = make_layer(SMALL);
        }
        for (auto &block : large) {
            block[0] = make_layer(LARGE);
            block[1] = make_layer(LARGE);
        }
        down = weights.floats(4 * SMALL, LARGE);
        down_bias = weights.floats(LARGE);
        up = weights.floats(LARGE, 4 * SMALL);
        up_bias = weights.floats(4 * SMALL);
        gain_dec = weights.floats(SMALL);
        gain_enc = weights.floats(SMALL);
        join = weights.floats(2 * SMALL, 4 * SMALL);
        join_bias = weights.floats(4 * SMALL);
        joined = weights.floats(2 * SMALL, SMALL);
        joined_bias = weights.floats(SMALL);
        heads = weights.floats(SMALL, STEMS * SMALL);
        heads_bias = weights.floats(STEMS * SMALL);
        place(weights);

        const auto set = [](ten t, const std::vector<float> &v) { ggml_backend_tensor_set(t, v.data(), 0, v.size() * sizeof(float)); };
        for (int i = 0; i < 2; i++) {
            const std::string block = i == 0 ? "pre_blocks.0." : "post_blocks.0.", name = block + "time_block.";
            const mixer &m = mixers[i];
            const float *w = s.get(name + "pwconv.weight", TAPS * SMALL);
            std::vector<float> taps(TAPS * SMALL);
            for (int a = 0; a < SMALL; a++) {
                for (int t = 0; t < TAPS; t++) {
                    taps[t * SMALL + a] = w[a * TAPS + t];
                }
            }
            set(m.taps, taps);
            s.put(m.taps_bias, name + "pwconv.bias");
            s.put(m.gain, name + "norm.scale");
            s.put(m.wide, name + "proj.weight");
            s.put(m.wide_bias, name + "proj.bias");
            s.put(m.gamma, name + "grn.gamma");
            s.put(m.beta, name + "grn.beta");
            s.put(m.narrow, name + "proj_out.weight");
            s.put(m.narrow_bias, name + "proj_out.bias");
            load_layer(s, small[i], block + "freq_block.");
        }
        for (int i = 0; i < BLOCKS; i++) {
            const std::string block = "blocks." + std::to_string(i) + ".";
            load_layer(s, large[i][0], block + "time_block.");
            load_layer(s, large[i][1], block + "freq_block.");
        }
        // The two layers between single frames and groups of four are plain matrices once the four lie behind each other.
        const size_t n = (size_t)LARGE * SMALL * 4;
        std::vector<float> turned(n), bias(4 * SMALL);
        const float *w = s.get("down.weight", n);
        for (int o = 0; o < LARGE; o++) {
            for (int a = 0; a < SMALL; a++) {
                for (int i = 0; i < 4; i++) {
                    turned[(size_t)o * 4 * SMALL + i * SMALL + a] = w[((size_t)o * SMALL + a) * 4 + i];
                }
            }
        }
        set(down, turned);
        s.put(down_bias, "down.bias");
        w = s.get("up.weight", n);
        for (int o = 0; o < LARGE; o++) {
            for (int a = 0; a < SMALL; a++) {
                for (int i = 0; i < 4; i++) {
                    turned[(size_t)(i * SMALL + a) * LARGE + o] = w[((size_t)o * SMALL + a) * 4 + i];
                }
            }
        }
        set(up, turned);
        w = s.get("up.bias", SMALL);
        for (int i = 0; i < 4 * SMALL; i++) {
            bias[i] = w[i % SMALL];
        }
        set(up_bias, bias);
        s.put(gain_dec, "fusion.norm_dec.scale");
        s.put(gain_enc, "fusion.norm_enc.scale");
        s.put(join, "fusion.proj_in.weight");
        s.put(join_bias, "fusion.proj_in.bias");
        s.put(joined, "fusion.proj_out.weight");
        s.put(joined_bias, "fusion.proj_out.bias");
        for (int i = 0; i < STEMS; i++) {
            s.put(heads, "stem_mask_heads." + std::to_string(i) + ".weight", i, STEMS);
            s.put(heads_bias, "stem_mask_heads." + std::to_string(i) + ".bias", i, STEMS);
        }
    }

    // One transformer on x [size, frames, bands], which it changes where it is.
    void transform(ggml_cgraph *g, ten x, const layer &l, bool bands) {
        const int64_t size = x->ne[0];
        const ten qkv = lin(l.qkv, l.qkv_bias, norm(x, l.gain, EPS));
        ten y = attention(norm(cut(qkv, size, 0), l.gain_q, EPS), norm(cut(qkv, size, size), l.gain_k, EPS), cut(qkv, size, 2 * size), HEAD,
                          bands ? by_band : by_frame, bands);
        y = lin(l.out, l.out_bias, ggml_reshape_3d(c, y, size, bands ? x->ne[2] : x->ne[1], bands ? x->ne[1] : x->ne[2]));
        x = ggml_add_inplace(c, x, bands ? ggml_permute(c, y, 0, 2, 1, 3) : y);
        y = lin(l.narrow, l.narrow_bias, ggml_swiglu(c, lin(l.wide, l.wide_bias, norm(x, l.gain2, EPS))));
        ggml_build_forward_expand(g, ggml_add_inplace(c, x, y));
    }

    // x with its edges -> `to` without: a filter for each number along the time, a gated layer, and what it answers brought to
    // one loudness over all frames, the silent ones too.
    void mix(ggml_cgraph *g, ten x, const mixer &m, ten to) {
        const auto from = [&](int frame) { return ggml_view_3d(c, x, SMALL, FRAMES, BANDS, x->nb[1], x->nb[2], (size_t)frame * x->nb[1]); };
        ten h = nullptr;
        for (int i = 0; i < TAPS; i++) {
            const ten part = ggml_mul(c, from(i), ggml_view_1d(c, m.taps, SMALL, (size_t)i * m.taps->nb[1]));
            h = h == nullptr ? part : ggml_add(c, h, part);
        }
        h = ggml_swiglu(c, lin(m.wide, m.wide_bias, norm(ggml_add(c, h, m.taps_bias), m.gain, EPS)));
        ten loud = ggml_sum_rows(c, ggml_sqr(c, ggml_cont(c, ggml_permute(c, h, 1, 0, 2, 3))));
        loud = ggml_sqrt(c, ggml_reshape_3d(c, loud, MIXED, 1, BANDS));
        loud = ggml_div(c, loud, ggml_scale_bias(c, ggml_mean(c, loud), 1.0f, 1e-6f));
        h = ggml_add(c, ggml_add(c, ggml_mul(c, ggml_mul(c, h, loud), m.gamma), m.beta), h);
        ggml_build_forward_expand(g, ggml_cpy(c, ggml_add(c, from(EDGE), lin(m.narrow, m.narrow_bias, h)), to));
    }

    void make_steps() {
        ggml_cgraph *g = step();
        mix(g, sound, mixers[0], first);
        transform(g, first, small[0], true);
        ggml_build_forward_expand(g, ggml_cpy(c, lin(down, down_bias, ggml_reshape_3d(c, first, 4 * SMALL, GROUPS, BANDS)), middle));
        for (int i = 0; i < BLOCKS; i++) {
            g = i > 0 && i % BLOCKS_AT_ONCE == 0 ? step() : g;
            transform(g, middle, large[i][0], false);
            transform(g, middle, large[i][1], true);
        }
        ten x = ggml_reshape_3d(c, lin(up, up_bias, middle), SMALL, FRAMES, BANDS);
        const ten both = ggml_concat(c, norm(x, gain_dec, EPS_2D), norm(first, gain_enc, EPS_2D), 0);
        x = ggml_add(c, x, lin(joined, joined_bias, ggml_swiglu(c, lin(join, join_bias, both))));
        ggml_build_forward_expand(g, ggml_cpy(c, x, ggml_view_3d(c, last, SMALL, FRAMES, BANDS, last->nb[1], last->nb[2], EDGE * last->nb[1])));
        mix(g, last, mixers[1], last_out);
        transform(g, last_out, small[1], true);
        ggml_build_forward_expand(g, ggml_cpy(c, lin(heads, heads_bias, last_out), mask));
    }

  public:
    explicit subroformer(source &s)
        : net(bands::SAMPLES, STEMS, BLOCKS), ends(s), points((size_t)SMALL * WITH_EDGES * BANDS), masks((size_t)STEMS * SMALL * FRAMES * BANDS) {
        load(s);
        sound = kept.floats(SMALL, WITH_EDGES, BANDS);
        first = kept.floats(SMALL, FRAMES, BANDS);
        middle = kept.floats(LARGE, GROUPS, BANDS);
        last = kept.floats(SMALL, WITH_EDGES, BANDS);
        last_out = kept.floats(SMALL, FRAMES, BANDS);
        mask = kept.floats(STEMS * SMALL, FRAMES, BANDS);
        by_frame = kept.numbers(GROUPS);
        by_band = kept.numbers(BANDS);
        place(kept);
        ggml_backend_buffer_clear(kept.memory, 0);
        std::vector<int32_t> count(BANDS);
        for (int i = 0; i < BANDS; i++) {
            count[i] = i;
        }
        ggml_backend_tensor_set(by_frame, count.data(), 0, GROUPS * 4);
        ggml_backend_tensor_set(by_band, count.data(), 0, BANDS * 4);
        make_steps();
        lay_out();
    }

    int32_t run(const float *in, float *out, int (*stop)(void *), void *to) override {
        ends.forward(in, points.data() + EDGE * SMALL, WITH_EDGES);
        ggml_backend_tensor_set(sound, points.data(), 0, points.size() * 4);
        const int32_t rc = work(stop, to);
        if (rc == PASE_OK) {
            ggml_backend_tensor_get(mask, masks.data(), 0, masks.size() * 4);
            ends.backward(points.data() + EDGE * SMALL, WITH_EDGES, masks.data(), FRAMES, STEMS, out);
        }
        return rc;
    }
};

} // namespace

net *make_subroformer(source &s) { return new subroformer(s); }
