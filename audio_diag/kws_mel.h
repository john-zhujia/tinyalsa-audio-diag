#ifndef KWS_MEL_H
#define KWS_MEL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KWS_SAMPLE_RATE    16000u
#define KWS_WINDOW_SAMPLES 16000u
#define KWS_N_FFT          512u
#define KWS_HOP_LEN        320u
#define KWS_N_FRAMES       49u    /* (16000 - 512) / 320 + 1 */
#define KWS_N_BINS         257u   /* 512 / 2 + 1 */
#define KWS_N_MELS         40u
#define KWS_FEAT_LEN       (KWS_N_FRAMES * KWS_N_MELS) /* 1960 */

typedef struct {
    float window[KWS_N_FFT];
    float mel_fb[KWS_N_MELS][KWS_N_BINS];
    float cos_tbl[KWS_N_FFT / 2u];
    float sin_tbl[KWS_N_FFT / 2u];
    int   initialized;
} kws_mel_t;

/* Initializes Hann window, 512-pt radix-2 FFT twiddles, and 40-bin HTK Mel filterbank. */
void kws_mel_init(kws_mel_t *m);

/* Computes [49, 40] Log-Mel spectrogram from 16000 float32 samples in [-1.0, 1.0].
 * Matches kws_train/train_dscnn_kws.py LogMelExtractor to < 1e-4.
 * Returns 0 on success, -1 on invalid args. */
int kws_mel_compute(const kws_mel_t *m,
                    const float *wav_16k,
                    float out_feat[KWS_FEAT_LEN]);

#ifdef __cplusplus
}
#endif

#endif /* KWS_MEL_H */
