#ifndef AUDIO_KWS_H
#define AUDIO_KWS_H

#include <stddef.h>
#include <stdint.h>
#include "audio_format.h"
#include "kws_mel.h"

#ifdef __cplusplus
extern "C" {
#endif

#define KWS_NUM_CLASSES 12u
#define KWS_LATENCY_CAP 4096u

typedef struct {
    int   pred_idx;
    float prob;
    float logits[KWS_NUM_CLASSES];
    int64_t infer_us;
} audio_kws_result_t;

typedef struct {
    uint64_t inferences;
    uint64_t keyword_hits;
    uint64_t errors;
    double   avg_infer_ms;
    double   p95_infer_ms;
    double   max_infer_ms;
    int      last_pred_idx;
    float    last_prob;
} audio_kws_stats_t;

typedef struct audio_kws audio_kws_t;

/* Returns static label string for class index 0..11 ("silence","unknown","yes",...,"go"). */
const char *audio_kws_label_name(int idx);

/* Creates and initializes an ONNX Runtime C API KWS engine for consumer-thread execution.
 * Returns NULL on failure (err_buf optionally receives message). */
audio_kws_t *audio_kws_create(const char *model_path,
                              const audio_format_t *input_fmt,
                              uint32_t stride_ms,
                              float threshold,
                              uint32_t intra_threads,
                              uint32_t repeat_count,
                              int verbose,
                              char *err_buf,
                              size_t err_cap);

/* Destroys ONNX Runtime session/env and frees all memory. */
void audio_kws_destroy(audio_kws_t *kws);

/* Feeds an interleaved PCM block from the consumer thread:
 * downmixes stereo->mono, resamples to 16 kHz, updates 1.0 s ring window,
 * and triggers ONNX inference whenever stride_ms samples have accumulated.
 * Returns number of inferences executed (>=0), or -1 on error. */
int audio_kws_feed_pcm(audio_kws_t *kws,
                       const void *pcm_data,
                       uint32_t frames,
                       int64_t timestamp_ms);

/* Runs a single deterministic inference on an exact 16000-sample float32 16 kHz window.
 * If out_feat != NULL, also copies the computed [49, 40] Log-Mel feature tensor.
 * Returns 0 on success, -1 on error. */
int audio_kws_infer_window(audio_kws_t *kws,
                           const float wav_16k[KWS_WINDOW_SAMPLES],
                           float *out_feat,
                           audio_kws_result_t *out_res);

/* Copies aggregated inference latency & hit statistics. */
void audio_kws_get_stats(const audio_kws_t *kws, audio_kws_stats_t *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_KWS_H */
