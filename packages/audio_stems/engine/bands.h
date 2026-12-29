// The two ends of SubRoformer (DSP3 in the official code): two seconds of sound at 48 kHz become 128 bands with 1600 complex
// samples each, every band a spectrogram of 32 points, and all of it back.
//
// The official code filters sample by sample, phase by phase of a 60-fold bank. Written out, band k is, at its sample t,
//
//   sum over n of  xa[n] h_k[n - 60 t] exp(-i w_k 60 t)      h_k real and even, xa the analytic signal
//
// and with a transform of M = 60 * 2048 points, long enough that nothing wraps around,
//
//   the 2048-point inverse transform of  sum over p of  X[r + 2048 p] H_k[r + 2048 p]
//
// which is one short transform for each band. The way back is the same from its end. All in double; it agrees with the
// official code in double to ten digits.
#pragma once
#include "net.h"

#include <Accelerate/Accelerate.h>

class bands {
  public:
    static const int BANDS = 128, SAMPLES = 96000, POINTS = 32, TIMES = 201;

  private:
    typedef std::vector<double> doubles;
    static const int DOWN = 60, R = 2048, M = DOWN * R, HALF = M / 2 + 1;
    static const int SLOW = SAMPLES / DOWN; // samples of a band
    static const int HOP = 8;
    static const int PART = SAMPLES / 25;   // 96000 is no length for vDSP, 25 times 3840 is
    static const int SPAN = 2 * 2000 * M / 48000; // the filter of the way back reaches 2000 Hz to either side

    struct dft {
        vDSP_DFT_SetupD s;
        dft(int n, vDSP_DFT_Direction to) : s(vDSP_DFT_zop_CreateSetupD(nullptr, (vDSP_Length)n, to)) {
            if (s == nullptr) {
                throw failure{PASE_NO_MEMORY};
            }
        }
        ~dft() { vDSP_DFT_DestroySetupD(s); }
        dft(const dft &) = delete;
        dft &operator=(const dft &) = delete;
        void operator()(const double *re, const double *im, double *to_re, double *to_im) const { vDSP_DFT_ExecuteD(s, re, im, to_re, to_im); }
    };
    const dft long_there{M, vDSP_DFT_FORWARD}, long_back{M, vDSP_DFT_INVERSE}, short_there{R, vDSP_DFT_FORWARD}, short_back{R, vDSP_DFT_INVERSE};
    const dft part_there{PART, vDSP_DFT_FORWARD}, part_back{PART, vDSP_DFT_INVERSE};

    std::vector<float> down;     // [BANDS][HALF]: H_k, which is real and the same on both sides of 0
    std::vector<float> up;       // [BANDS][SPAN]: the filter of the way back, moved to its band
    std::vector<int> up_from;    // the bin where that begins
    doubles turn_re, turn_im;    // [BANDS][SLOW]: exp(i w_k 60 t)
    doubles twist_re, twist_im;  // [25][PART]
    doubles five_there, five_back; // the 25-point transforms as real 50 x 50 matrices
    doubles there, back;         // window and transform of the 32 points, and back, as real 64 x 64 matrices
    doubles level;               // the sum of the squared windows that meet at a sample of a band

    // What each worker writes to.
    struct desk {
        doubles a, b, c, d;       // [M]
        doubles in, out;          // [64][TIMES]
        doubles slow;             // [SLOW + POINTS][re, im]
    };
    std::vector<desk> desks;
    doubles wide, wide2, spec_re, spec_im; // [2 channels][...]

    // The 96000-point transform, unscaled: x and y are [re, im][SAMPLES]. x is lost.
    void whole(double *x, double *y, bool is_back) const {
        const double sign = is_back ? -1 : 1;
        for (int p = 0; p < 25; p++) {
            for (int q = 0; q < PART; q++) {
                y[p * PART + q] = x[25 * q + p];
                y[SAMPLES + p * PART + q] = x[SAMPLES + 25 * q + p];
            }
        }
        for (int p = 0; p < 25; p++) {
            (is_back ? part_back : part_there)(y + p * PART, y + SAMPLES + p * PART, x + p * PART, x + SAMPLES + p * PART);
        }
        for (int i = 0; i < SAMPLES; i++) {
            const double re = x[i], im = x[SAMPLES + i], c = twist_re[i], s = sign * twist_im[i];
            x[i] = re * c - im * s;
            x[SAMPLES + i] = re * s + im * c;
        }
        vDSP_mmulD((is_back ? five_back : five_there).data(), 1, x, 1, y, 1, 50, PART, 50);
    }

  public:
    // Takes the filters from the model.
    explicit bands(source &s)
        : down((size_t)BANDS * HALF), up((size_t)BANDS * SPAN), up_from(BANDS), turn_re((size_t)BANDS * SLOW), turn_im((size_t)BANDS * SLOW),
          twist_re(SAMPLES), twist_im(SAMPLES), five_there(2500), five_back(2500), there(64 * 64), back(64 * 64), level(SLOW + POINTS), desks(WORKERS),
          wide(4 * (size_t)SAMPLES), wide2(4 * (size_t)SAMPLES), spec_re(2 * (size_t)M), spec_im(2 * (size_t)M) {
        for (desk &d : desks) {
            for (doubles *v : {&d.a, &d.b, &d.c, &d.d}) {
                v->resize(M);
            }
            d.in.resize((size_t)64 * TIMES);
            d.out.resize((size_t)64 * TIMES);
            d.slow.resize(2 * (SLOW + POINTS));
        }
        for (int p = 0; p < 25; p++) {
            for (int q = 0; q < PART; q++) {
                const double w = -2 * M_PI * p * q / SAMPLES;
                twist_re[p * PART + q] = cos(w);
                twist_im[p * PART + q] = sin(w);
            }
            for (int q = 0; q < 25; q++) {
                const double w = 2 * M_PI * (p * q % 25) / 25;
                five_there[p * 50 + q] = five_there[(p + 25) * 50 + q + 25] = five_back[p * 50 + q] = five_back[(p + 25) * 50 + q + 25] = cos(w);
                five_there[p * 50 + q + 25] = five_back[(p + 25) * 50 + q] = sin(w);
                five_there[(p + 25) * 50 + q] = five_back[p * 50 + q + 25] = -sin(w);
            }
        }
        double window[POINTS];
        for (int i = 0; i < POINTS; i++) {
            window[i] = 0.5 - 0.5 * cos(2 * M_PI * i / POINTS);
        }
        for (int f = 0; f < POINTS; f++) {
            for (int i = 0; i < POINTS; i++) {
                const double w = 2 * M_PI * (f * i % POINTS) / POINTS, g = window[i] / sqrt((double)POINTS), c = cos(w) * g, z = sin(w) * g;
                there[(2 * f) * 64 + 2 * i] = there[(2 * f + 1) * 64 + 2 * i + 1] = c;
                there[(2 * f) * 64 + 2 * i + 1] = z;
                there[(2 * f + 1) * 64 + 2 * i] = -z;
                back[(2 * i) * 64 + 2 * f] = back[(2 * i + 1) * 64 + 2 * f + 1] = c;
                back[(2 * i) * 64 + 2 * f + 1] = -z;
                back[(2 * i + 1) * 64 + 2 * f] = z;
            }
        }
        for (int t = 0; t < TIMES; t++) {
            for (int i = 0; i < POINTS; i++) {
                level[t * HOP + i] += window[i] * window[i];
            }
        }
        // The official code counts phases in parts of 2^32 of a turn.
        std::vector<int64_t> phase(BANDS);
        const float *centre = s.get("sb_filter.f_center", BANDS);
        for (int k = 0; k < BANDS; k++) {
            phase[k] = ((int64_t)rint((double)centre[k] * 4294967296.0) + 24000) / 48000;
            for (int t = 0; t < SLOW; t++) {
                const double w = 2 * M_PI * (double)(int32_t)(uint32_t)(phase[k] * (int64_t)(t * DOWN)) / 4294967296.0;
                turn_re[(size_t)k * SLOW + t] = cos(w);
                turn_im[(size_t)k * SLOW + t] = sin(w);
            }
        }
        static const int LONG = 48000, BRIEF = 12000;
        const float *from = s.get("sb_filter.up", BRIEF);
        const std::vector<float> brief(from, from + BRIEF);
        const float *filters = s.get("sb_filter.w", (size_t)BANDS * LONG);
        share(BANDS, [&](int worker, int k) {
            desk &d = desks[worker];
            std::fill(d.a.begin(), d.a.end(), 0.0);
            std::fill(d.b.begin(), d.b.end(), 0.0);
            for (int i = 0; i < LONG; i++) {
                d.a[(i - LONG / 2 + M) % M] = filters[(size_t)k * LONG + i];
            }
            long_there(d.a.data(), d.b.data(), d.c.data(), d.d.data());
            for (int f = 0; f < HALF; f++) {
                down[(size_t)k * HALF + f] = (float)d.c[f];
            }
            std::fill(d.a.begin(), d.a.end(), 0.0);
            const double turns = (double)phase[k] / 4294967296.0;
            for (int i = 0; i < BRIEF; i++) {
                const int n = i - BRIEF / 2;
                const double w = 2 * M_PI * fmod(turns * n, 1.0);
                d.a[(n + M) % M] = brief[i] * cos(w);
                d.b[(n + M) % M] = brief[i] * sin(w);
            }
            long_there(d.a.data(), d.b.data(), d.c.data(), d.d.data());
            up_from[k] = (int)rint(turns * M) - SPAN / 2;
            for (int i = 0; i < SPAN; i++) {
                up[(size_t)k * SPAN + i] = (float)(DOWN * d.c[(up_from[k] + i + M) % M]);
            }
        });
    }

    // x [2][SAMPLES] -> f [BANDS][rows][128: channel, point, re or im], of which it fills TIMES rows.
    void forward(const float *x, float *f, int rows) {
        share(2, [&](int, int ch) {
            double *a = &wide[(size_t)ch * 2 * SAMPLES], *b = &wide2[(size_t)ch * 2 * SAMPLES];
            for (int i = 0; i < SAMPLES; i++) {
                a[i] = x[(size_t)ch * SAMPLES + i];
                a[SAMPLES + i] = 0;
            }
            whole(a, b, false);
            for (int i = 0; i < SAMPLES; i++) { // the analytic signal has no frequencies below 0
                const double g = i == 0 || i == SAMPLES / 2 ? 1 : i < SAMPLES / 2 ? 2 : 0;
                b[i] *= g / SAMPLES;
                b[SAMPLES + i] *= g / SAMPLES;
            }
            whole(b, a, true);
            desk &d = desks[ch];
            std::copy(a, a + SAMPLES, d.a.begin());
            std::copy(a + SAMPLES, a + 2 * SAMPLES, d.b.begin());
            std::fill(d.a.begin() + SAMPLES, d.a.end(), 0.0);
            std::fill(d.b.begin() + SAMPLES, d.b.end(), 0.0);
            long_there(d.a.data(), d.b.data(), &spec_re[(size_t)ch * M], &spec_im[(size_t)ch * M]);
        });
        share(BANDS, [&](int worker, int k) {
            desk &d = desks[worker];
            const float *h = &down[(size_t)k * HALF];
            const double *turn_c = &turn_re[(size_t)k * SLOW], *turn_s = &turn_im[(size_t)k * SLOW];
            for (int ch = 0; ch < 2; ch++) {
                double *a = d.a.data(), *b = d.b.data(), *slow = d.slow.data();
                std::fill(a, a + R, 0.0);
                std::fill(b, b + R, 0.0);
                for (int p = 0; p < DOWN; p++) {
                    const double *re = &spec_re[(size_t)ch * M + p * R], *im = &spec_im[(size_t)ch * M + p * R];
                    if (p < DOWN / 2) {
                        const float *g = h + p * R;
                        for (int r = 0; r < R; r++) {
                            a[r] += re[r] * g[r];
                            b[r] += im[r] * g[r];
                        }
                    } else { // bins beyond the middle are the negative ones
                        const float *g = h + (DOWN - p) * R;
                        for (int r = 0; r < R; r++) {
                            a[r] += re[r] * g[-r];
                            b[r] += im[r] * g[-r];
                        }
                    }
                }
                short_back(a, b, d.c.data(), d.d.data());
                for (int t = 0; t < SLOW; t++) {
                    const double re = d.c[t] / M, im = d.d[t] / M;
                    slow[2 * t] = re * turn_c[t] + im * turn_s[t];
                    slow[2 * t + 1] = im * turn_c[t] - re * turn_s[t];
                }
                for (int t = 0; t < TIMES; t++) {
                    for (int i = 0; i < POINTS; i++) {
                        int at = t * HOP - POINTS / 2 + i;
                        at = at < 0 ? -at : at >= SLOW ? 2 * (SLOW - 1) - at : at;
                        d.in[(size_t)(2 * i) * TIMES + t] = slow[2 * at];
                        d.in[(size_t)(2 * i + 1) * TIMES + t] = slow[2 * at + 1];
                    }
                }
                vDSP_mmulD(there.data(), 1, d.in.data(), 1, d.out.data(), 1, 64, TIMES, 64);
                for (int t = 0; t < TIMES; t++) {
                    float *to = f + ((size_t)k * rows + t) * 128 + ch * 64;
                    for (int i = 0; i < 64; i++) {
                        to[i] = (float)d.out[(size_t)i * TIMES + t];
                    }
                }
            }
        });
    }

    // f as above times the masks m [BANDS][mask_rows][stems][128], complex -> y [stems][2][SAMPLES]. 2 * stems <= WORKERS.
    void backward(const float *f, int rows, const float *m, int mask_rows, int stems, float *y) {
        share(2 * stems, [&](int worker, int job) {
            desk &d = desks[worker];
            const int stem = job / 2, ch = job % 2;
            double *all_re = d.a.data(), *all_im = d.b.data(), *re = d.c.data(), *im = d.d.data(), *got_re = re + R, *got_im = im + R, *slow = d.slow.data();
            std::fill(all_re, all_re + M, 0.0);
            std::fill(all_im, all_im + M, 0.0);
            for (int k = 0; k < BANDS; k++) {
                for (int t = 0; t < TIMES; t++) {
                    const float *from = f + ((size_t)k * rows + t) * 128 + ch * 64, *mask = m + (((size_t)k * mask_rows + t) * stems + stem) * 128 + ch * 64;
                    for (int i = 0; i < POINTS; i++) {
                        const double a = from[2 * i], b = from[2 * i + 1], p = mask[2 * i], q = mask[2 * i + 1];
                        d.in[(size_t)(2 * i) * TIMES + t] = a * p - b * q;
                        d.in[(size_t)(2 * i + 1) * TIMES + t] = a * q + b * p;
                    }
                }
                vDSP_mmulD(back.data(), 1, d.in.data(), 1, d.out.data(), 1, 64, TIMES, 64);
                std::fill(slow, slow + 2 * (SLOW + POINTS), 0.0);
                for (int t = 0; t < TIMES; t++) {
                    for (int i = 0; i < 64; i++) {
                        slow[2 * t * HOP + i] += d.out[(size_t)i * TIMES + t];
                    }
                }
                const double *turn_c = &turn_re[(size_t)k * SLOW], *turn_s = &turn_im[(size_t)k * SLOW];
                for (int t = 0; t < SLOW; t++) {
                    const int at = t + POINTS / 2;
                    const double a = slow[2 * at] / level[at], b = slow[2 * at + 1] / level[at];
                    re[t] = a * turn_c[t] - b * turn_s[t];
                    im[t] = a * turn_s[t] + b * turn_c[t];
                }
                std::fill(re + SLOW, re + R, 0.0);
                std::fill(im + SLOW, im + R, 0.0);
                short_there(re, im, got_re, got_im);
                const float *g = &up[(size_t)k * SPAN];
                for (int i = 0; i < SPAN;) {
                    const int to = (up_from[k] + i + M) % M, r = to % R, n = std::min(SPAN - i, R - r);
                    for (int j = 0; j < n; j++) {
                        all_re[to + j] += got_re[r + j] * g[i + j];
                        all_im[to + j] += got_im[r + j] * g[i + j];
                    }
                    i += n;
                }
            }
            long_back(all_re, all_im, re, im);
            float *to = y + (size_t)job * SAMPLES;
            for (int i = 0; i < SAMPLES; i++) {
                to[i] = (float)(re[i] / M);
            }
        });
    }
};
