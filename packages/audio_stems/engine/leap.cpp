// Leap Xe: a BS-RoFormer (Lu et al., 2023) as lucidrains and MSST (https://github.com/ZFTurbo/Music-Source-Separation-Training)
// write it. A spectrogram of both channels is cut into 90 bands, each band of each frame becomes a vector of 256 numbers, 16
// pairs of transformers look along the time and along the bands, and what comes out is a mask for every point.
#include "net.h"
#include "stft.h"

namespace {

const int FRAMES = 881559, SIZE = 256, HEADS = 8, HEAD = 64, LAYERS = 16, HIDDEN = 4 * SIZE, POINTS = stft::BINS * 4;
const float EPS = 1e-30f; // F.normalize has its own, 1e-12 on the length: nothing that this network makes is so small

// Bands that are equally wide are worked on together.
struct width {
    int bands, bins;
};
const width WIDTHS[] = {{24, 2}, {36, 4}, {16, 12}, {8, 24}, {4, 48}, {1, 128}, {1, 129}};
const int BANDS = 90;

// The steps go through the grid in pieces, one after the other in the same memory: 344 MB with 6 pieces. With 12 it is 183 MB,
// but the work takes a tenth more time.
const int PIECES = 6;
const int MASKS_AT_ONCE = 18;

struct group {
    int band, bands, size, at; // numbers of a frame for each band, and where they begin
    ten gain, in, in_bias, out, out_bias;
};
struct layer {
    ten gain, qkv, gate, gate_bias, out, gain2, wide, wide_bias, narrow, narrow_bias;
};

class leap : public net {
    stft spectrogram{FRAMES};
    const int times = spectrogram.times;
    std::vector<float> points, masks;
    std::vector<group> groups;
    layer layers[LAYERS][2];
    ten last_gain, mask_in, mask_in_bias;
    ten sound, grid, mask, by_time, by_band; // `grid` is [SIZE, frames, bands]

    ten all_bands(ten t, int first, int n) { return ggml_view_3d(c, t, t->ne[0], t->ne[1], n, t->nb[1], t->nb[2], (size_t)first * t->nb[2]); }

    void load(source &s) {
        int band = 0, at = 0;
        for (const width &w : WIDTHS) {
            const int n = 4 * w.bins; // two channels, real and imaginary
            groups.push_back({band, w.bands, n, at, weights.floats(n, 1, w.bands), weights.floats(n, SIZE, w.bands), weights.floats(SIZE, 1, w.bands),
                              weights.floats(HIDDEN, 2 * n, w.bands), weights.floats(2 * n, 1, w.bands)});
            band += w.bands;
            at += w.bands * n;
        }
        for (auto &pair : layers) {
            for (layer &l : pair) {
                l = {weights.floats(SIZE), weights.floats(SIZE, 3 * HEADS * HEAD), weights.floats(SIZE, HEADS), weights.floats(HEADS), weights.floats(HEADS * HEAD, SIZE),
                     weights.floats(SIZE), weights.floats(SIZE, HIDDEN), weights.floats(HIDDEN), weights.floats(HIDDEN, SIZE), weights.floats(SIZE)};
            }
        }
        last_gain = weights.floats(SIZE);
        mask_in = weights.floats(SIZE, HIDDEN, BANDS);
        mask_in_bias = weights.floats(HIDDEN, 1, BANDS);
        place(weights);

        for (const group &g : groups) {
            for (int i = 0; i < g.bands; i++) {
                const std::string in = "band_split.to_features." + std::to_string(g.band + i), out = "mask_estimators.0.to_freqs." + std::to_string(g.band + i) + ".0.";
                s.put(g.gain, in + ".0.gamma", i, g.bands);
                s.put(g.in, in + ".1.weight", i, g.bands);
                s.put(g.in_bias, in + ".1.bias", i, g.bands);
                s.put(mask_in, out + "0.weight", g.band + i, BANDS);
                s.put(mask_in_bias, out + "0.bias", g.band + i, BANDS);
                s.put(g.out, out + "2.weight", i, g.bands);
                s.put(g.out_bias, out + "2.bias", i, g.bands);
            }
        }
        for (int i = 0; i < LAYERS; i++) {
            for (int k = 0; k < 2; k++) {
                const std::string name = "layers." + std::to_string(i) + "." + std::to_string(k) + ".layers.0.";
                const layer &l = layers[i][k];
                s.put(l.gain, name + "0.norm.gamma");
                s.put(l.qkv, name + "0.to_qkv.weight");
                s.put(l.gate, name + "0.to_gates.weight");
                s.put(l.gate_bias, name + "0.to_gates.bias");
                s.put(l.out, name + "0.to_out.0.weight");
                s.put(l.gain2, name + "1.net.0.gamma");
                s.put(l.wide, name + "1.net.1.weight");
                s.put(l.wide_bias, name + "1.net.1.bias");
                s.put(l.narrow, name + "1.net.4.weight");
                s.put(l.narrow_bias, name + "1.net.4.bias");
            }
        }
        s.put(last_gain, "final_norm.gamma");
    }

    // The points of each band, brought to one loudness, times the band's own matrix.
    void split(ggml_cgraph *g) {
        for (const group &b : groups) {
            ten x = ggml_view_3d(c, sound, b.size, b.bands, times, (size_t)b.size * 4, sound->nb[1], (size_t)b.at * 4);
            x = norm(ggml_permute(c, x, 0, 2, 1, 3), b.gain, EPS);
            ggml_build_forward_expand(g, ggml_cpy(c, ggml_add(c, ggml_mul_mat(c, b.in, x), b.in_bias), all_bands(grid, b.band, b.bands)));
        }
    }

    // One transformer on a part of the grid, x [SIZE, frames, bands], which it changes where it is.
    void transform(ggml_cgraph *g, ten x, const layer &l, bool bands) {
        const int64_t rows = bands ? x->ne[2] : x->ne[1], rest = bands ? x->ne[1] : x->ne[2];
        const ten h = norm(x, l.gain, EPS), qkv = mul(l.qkv, h);
        const int all = HEADS * HEAD;
        ten y = attention(cut(qkv, all, 0), cut(qkv, all, all), cut(qkv, all, 2 * all), HEAD, bands ? by_band : by_time, bands);
        ten gates = ggml_sigmoid(c, ggml_add(c, mul(l.gate, h), l.gate_bias)); // how much of each head to take
        gates = ggml_reshape_4d(c, gates, 1, HEADS, x->ne[1], x->ne[2]);
        y = ggml_mul(c, y, bands ? ggml_permute(c, gates, 0, 1, 3, 2) : gates);
        y = mul(l.out, ggml_reshape_3d(c, y, all, rows, rest));
        x = ggml_add_inplace(c, x, bands ? ggml_permute(c, y, 0, 2, 1, 3) : y);
        y = lin(l.wide, l.wide_bias, norm(x, l.gain2, EPS));
        ggml_build_forward_expand(g, ggml_add_inplace(c, x, lin(l.narrow, l.narrow_bias, ggml_gelu_erf(c, y))));
    }

    void make_masks(ggml_cgraph *g) {
        for (const group &b : groups) {
            for (int from = 0; from < b.bands; from += MASKS_AT_ONCE) {
                const int n = std::min(MASKS_AT_ONCE, b.bands - from), band = b.band + from;
                ten x = norm(all_bands(grid, band, n), last_gain, EPS);
                x = ggml_tanh(c, ggml_add(c, ggml_mul_mat(c, all_bands(mask_in, band, n), x), all_bands(mask_in_bias, band, n)));
                x = ggml_add(c, ggml_mul_mat(c, all_bands(b.out, from, n), x), all_bands(b.out_bias, from, n));
                x = ggml_mul(c, cut(x, b.size, 0), ggml_sigmoid(c, cut(x, b.size, b.size)));
                ten to = ggml_view_3d(c, mask, b.size, n, times, (size_t)b.size * 4, mask->nb[1], (size_t)(b.at + from * b.size) * 4);
                ggml_build_forward_expand(g, ggml_cpy(c, ggml_permute(c, x, 0, 2, 1, 3), to));
            }
        }
    }

  public:
    explicit leap(source &s) : net(FRAMES, 1, 2 * LAYERS + 2), points((size_t)times * POINTS), masks((size_t)times * POINTS) {
        load(s);
        sound = kept.floats(POINTS, times);
        grid = kept.floats(SIZE, times, BANDS);
        mask = kept.floats(POINTS, times);
        by_time = kept.numbers(times);
        by_band = kept.numbers(BANDS);
        place(kept);
        std::vector<int32_t> count((size_t)times);
        for (int i = 0; i < times; i++) {
            count[i] = i;
        }
        ggml_backend_tensor_set(by_time, count.data(), 0, (size_t)times * 4);
        ggml_backend_tensor_set(by_band, count.data(), 0, BANDS * 4);

        split(step());
        for (const auto &pair : layers) {
            ggml_cgraph *g = step();
            for (int i = 0; i < PIECES; i++) {
                const int from = BANDS * i / PIECES, n = BANDS * (i + 1) / PIECES - from;
                transform(g, all_bands(grid, from, n), pair[0], false);
            }
            g = step();
            for (int i = 0; i < PIECES; i++) {
                const int from = times * i / PIECES, n = times * (i + 1) / PIECES - from;
                transform(g, ggml_view_3d(c, grid, SIZE, n, BANDS, grid->nb[1], grid->nb[2], (size_t)from * grid->nb[1]), pair[1], true);
            }
        }
        make_masks(step());
        lay_out();
    }

    int32_t run(const float *in, float *out, int (*stop)(void *), void *to) override {
        spectrogram.forward(in, points.data());
        ggml_backend_tensor_set(sound, points.data(), 0, points.size() * 4);
        const int32_t rc = work(stop, to);
        if (rc == PASE_OK) {
            ggml_backend_tensor_get(mask, masks.data(), 0, masks.size() * 4);
            spectrogram.backward(points.data(), masks.data(), out);
        }
        return rc;
    }
};

} // namespace

net *make_leap(source &s) { return new leap(s); }
