// The 2048-point transform of Leap Xe and back, as torch.stft and torch.istft do it: centred frames, the ends mirrored, a
// periodic Hann window. In double: the network begins with making every band equally loud, so in a band without sound the
// rounding of a float transform would come out as loud as the music.
#pragma once
#include "net.h"

#include <Accelerate/Accelerate.h>

class stft {
    static const int N = 2048, HALF = N / 2, HOP = 512;
    const int length;
    FFTSetupD setup = vDSP_create_fftsetupD(11, kFFTRadix2);
    std::vector<double> window, level; // `level`: one over the sum of the squared windows that meet at a sample
    std::vector<double> sums;          // [2][frames of the result, N / 2 more on each side]

  public:
    static const int BINS = HALF + 1;
    const int times;

    explicit stft(int length) : length(length), window(N), times(1 + length / HOP) {
        if (setup == nullptr) {
            throw failure{PASE_NO_MEMORY};
        }
        for (int i = 0; i < N; i++) {
            window[i] = 0.5 - 0.5 * cos(2 * M_PI * i / N);
        }
        level.assign((size_t)length + 2 * N, 0);
        sums.resize(2 * level.size());
        for (int t = 0; t < times; t++) {
            for (int i = 0; i < N; i++) {
                level[(size_t)t * HOP + i] += window[i] * window[i];
            }
        }
        for (double &v : level) {
            v = v > 1e-11 ? 1 / v : 0;
        }
    }
    ~stft() { vDSP_destroy_fftsetupD(setup); }
    stft(const stft &) = delete;
    stft &operator=(const stft &) = delete;

    // x [2][length] -> f [times][BINS][2 channels][re, im]
    void forward(const float *x, float *f) const {
        share(times, [&](int, int t) {
            double d[N], re[BINS], im[BINS];
            for (int ch = 0; ch < 2; ch++) {
                const float *from = x + (size_t)ch * length;
                for (int i = 0; i < N; i++) {
                    int64_t at = (int64_t)t * HOP - HALF + i;
                    at = at < 0 ? -at : at >= length ? 2 * (int64_t)(length - 1) - at : at;
                    d[i] = from[at] * window[i];
                }
                DSPDoubleSplitComplex z = {re, im};
                vDSP_ctozD((const DSPDoubleComplex *)d, 2, &z, 1, HALF);
                vDSP_fft_zripD(setup, &z, 1, 11, kFFTDirection_Forward); // twice the transform, the last bin in im[0]
                re[HALF] = im[0];
                im[HALF] = im[0] = 0;
                float *to = f + (size_t)t * BINS * 4 + 2 * ch;
                for (int i = 0; i < BINS; i++) {
                    to[4 * i] = (float)(0.5 * re[i]);
                    to[4 * i + 1] = (float)(0.5 * im[i]);
                }
            }
        });
    }

    // f times the mask m, both as above and complex, the lowest bin silent -> y [2][length]
    void backward(const float *f, const float *m, float *y) {
        share(2, [&](int, int ch) {
            double *sum = &sums[(size_t)ch * level.size()], d[N], re[BINS], im[BINS];
            std::fill(sum, sum + level.size(), 0.0);
            for (int t = 0; t < times; t++) {
                const size_t at = (size_t)t * BINS * 4 + 2 * (size_t)ch;
                for (int i = 0; i < BINS; i++) {
                    const double a = f[at + 4 * i], b = f[at + 4 * i + 1], p = m[at + 4 * i], q = m[at + 4 * i + 1];
                    re[i] = a * p - b * q;
                    im[i] = a * q + b * p;
                }
                re[0] = 0;
                im[0] = re[HALF];
                DSPDoubleSplitComplex z = {re, im};
                vDSP_fft_zripD(setup, &z, 1, 11, kFFTDirection_Inverse); // N times the samples
                vDSP_ztocD(&z, 1, (DSPDoubleComplex *)d, 2, HALF);
                for (int i = 0; i < N; i++) {
                    sum[(size_t)t * HOP + i] += d[i] * window[i];
                }
            }
            for (int i = 0; i < length; i++) {
                y[(size_t)ch * length + i] = (float)(sum[HALF + i] * level[HALF + i] / N);
            }
        });
    }
};
