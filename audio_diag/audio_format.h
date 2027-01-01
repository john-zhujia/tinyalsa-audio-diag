#ifndef AUDIO_FORMAT_H
#define AUDIO_FORMAT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t sample_rate;     /* e.g. 16000, 44100, 48000 */
    uint16_t channels;        /* 1..8 */
    uint16_t bits_per_sample; /* 16 (S16_LE) or 32 (S32_LE) */
    uint32_t period_frames;   /* frames per capture block, e.g. 1024 */
    uint32_t period_count;    /* ALSA ring buffer periods, e.g. 4 */
} audio_format_t;

static inline uint32_t audio_bytes_per_frame(const audio_format_t *fmt)
{
    return (uint32_t)fmt->channels * (uint32_t)(fmt->bits_per_sample / 8u);
}

static inline uint32_t audio_block_bytes(const audio_format_t *fmt)
{
    return fmt->period_frames * audio_bytes_per_frame(fmt);
}

static inline int audio_format_validate(const audio_format_t *fmt)
{
    if (!fmt) {
        return -1;
    }
    if (fmt->sample_rate < 8000u || fmt->sample_rate > 192000u) {
        return -1;
    }
    if (fmt->channels < 1u || fmt->channels > 8u) {
        return -1;
    }
    if (fmt->bits_per_sample != 16u && fmt->bits_per_sample != 32u) {
        return -1;
    }
    if (fmt->period_frames < 16u || fmt->period_frames > 65536u) {
        return -1;
    }
    if (fmt->period_count < 2u || fmt->period_count > 32u) {
        return -1;
    }
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_FORMAT_H */
