#include "kws_mel.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define KWS_F_MIN   20.0
#define KWS_F_MAX   7600.0
#define KWS_LOG_EPS 1e-6f

static double hz_to_mel_htk(double hz)
{
    return 2595.0 * log10(1.0 + hz / 700.0);
}

static double mel_to_hz_htk(double mel)
{
    return 700.0 * (pow(10.0, mel / 2595.0) - 1.0);
}

void kws_mel_init(kws_mel_t *m)
{
    double mel_min;
    double mel_max;
    double hz_pts[KWS_N_MELS + 2u];
    uint32_t i;
    uint32_t k;

    if (m == NULL) {
        return;
    }
    memset(m, 0, sizeof(*m));

    /* Periodic Hann window: 0.5 * (1 - cos(2*pi*n / N_FFT)) */
    for (i = 0u; i < KWS_N_FFT; i++) {
        m->window[i] = (float)(0.5 * (1.0 - cos((2.0 * M_PI * (double)i) / (double)KWS_N_FFT)));
    }

    /* Precomputed twiddle factors for radix-2 Cooley-Tukey FFT */
    for (i = 0u; i < KWS_N_FFT / 2u; i++) {
        double angle = -2.0 * M_PI * (double)i / (double)KWS_N_FFT;
        m->cos_tbl[i] = (float)cos(angle);
        m->sin_tbl[i] = (float)sin(angle);
    }

    /* 40-bin HTK triangular Mel filterbank */
    mel_min = hz_to_mel_htk(KWS_F_MIN);
    mel_max = hz_to_mel_htk(KWS_F_MAX);
    for (i = 0u; i < KWS_N_MELS + 2u; i++) {
        double mel = mel_min + ((mel_max - mel_min) * (double)i) / (double)(KWS_N_MELS + 1u);
        hz_pts[i] = mel_to_hz_htk(mel);
    }

    for (i = 0u; i < KWS_N_MELS; i++) {
        double f_left = hz_pts[i];
        double f_center = hz_pts[i + 1u];
        double f_right = hz_pts[i + 2u];
        for (k = 0u; k < KWS_N_BINS; k++) {
            double f = (double)k * ((double)KWS_SAMPLE_RATE / (double)KWS_N_FFT);
            if (f >= f_left && f <= f_center && f_center > f_left) {
                m->mel_fb[i][k] = (float)((f - f_left) / (f_center - f_left));
            } else if (f > f_center && f <= f_right && f_right > f_center) {
                m->mel_fb[i][k] = (float)((f_right - f) / (f_right - f_center));
            } else {
                m->mel_fb[i][k] = 0.0f;
            }
        }
    }

    m->initialized = 1;
}

static void fft_512_inplace(const kws_mel_t *m, float re[KWS_N_FFT], float im[KWS_N_FFT])
{
    uint32_t i;
    uint32_t j = 0u;
    uint32_t len;

    /* Bit-reversal permutation */
    for (i = 1u; i < KWS_N_FFT; i++) {
        uint32_t bit = KWS_N_FFT >> 1u;
        while (j & bit) {
            j ^= bit;
            bit >>= 1u;
        }
        j ^= bit;
        if (i < j) {
            float tr = re[i];
            float ti = im[i];
            re[i] = re[j];
            im[i] = im[j];
            re[j] = tr;
            im[j] = ti;
        }
    }

    /* Butterfly stages: len = 2, 4, 8, ..., 512 */
    for (len = 2u; len <= KWS_N_FFT; len <<= 1u) {
        uint32_t half = len >> 1u;
        uint32_t step = KWS_N_FFT / len;
        for (i = 0u; i < KWS_N_FFT; i += len) {
            uint32_t k;
            for (k = 0u; k < half; k++) {
                uint32_t tw = k * step;
                float wr = m->cos_tbl[tw];
                float wi = m->sin_tbl[tw];
                uint32_t u = i + k;
                uint32_t v = u + half;
                float vr = re[v] * wr - im[v] * wi;
                float vi = re[v] * wi + im[v] * wr;
                re[v] = re[u] - vr;
                im[v] = im[u] - vi;
                re[u] = re[u] + vr;
                im[u] = im[u] + vi;
            }
        }
    }
}

int kws_mel_compute(const kws_mel_t *m,
                    const float *wav_16k,
                    float out_feat[KWS_FEAT_LEN])
{
    float re[KWS_N_FFT];
    float im[KWS_N_FFT];
    float power[KWS_N_BINS];
    uint32_t f;

    if (m == NULL || !m->initialized || wav_16k == NULL || out_feat == NULL) {
        return -1;
    }

    for (f = 0u; f < KWS_N_FRAMES; f++) {
        const float *frame_src = wav_16k + (size_t)f * (size_t)KWS_HOP_LEN;
        float *dst_row = out_feat + (size_t)f * (size_t)KWS_N_MELS;
        uint32_t n;
        uint32_t k;
        uint32_t mel;

        for (n = 0u; n < KWS_N_FFT; n++) {
            re[n] = frame_src[n] * m->window[n];
            im[n] = 0.0f;
        }

        fft_512_inplace(m, re, im);

        for (k = 0u; k < KWS_N_BINS; k++) {
            power[k] = re[k] * re[k] + im[k] * im[k];
        }

        for (mel = 0u; mel < KWS_N_MELS; mel++) {
            const float *fb_row = m->mel_fb[mel];
            float sum = 0.0f;
            for (k = 0u; k < KWS_N_BINS; k++) {
                sum += fb_row[k] * power[k];
            }
            dst_row[mel] = logf(sum + KWS_LOG_EPS);
        }
    }

    return 0;
}
