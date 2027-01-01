#ifndef AUDIO_SOURCE_H
#define AUDIO_SOURCE_H

#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include "audio_format.h"
#include "audio_queue.h"

#ifdef __cplusplus
extern "C" {
#endif

struct pcm;

typedef enum {
    AUDIO_SRC_ALSA = 0,
    AUDIO_SRC_FILE = 1
} audio_source_kind_t;

typedef enum {
    AUDIO_READ_OK    =  0, /* Read `out_frames` (>0) frames */
    AUDIO_READ_EOF   =  1, /* File backend reached EOF cleanly */
    AUDIO_READ_STOP  =  2, /* Interrupted / stop_fn requested bounded exit */
    AUDIO_READ_XRUN  =  3, /* Real ALSA hardware overrun (-EPIPE), stream recovered */
    AUDIO_READ_ERR   = -1  /* Fatal device or input file I/O error */
} audio_read_status_t;

typedef struct {
    audio_source_kind_t kind;
    audio_format_t      fmt;
    uint32_t            bytes_per_frame;

    /* ALSA backend state */
    unsigned int        card;
    unsigned int        device;
    struct pcm         *pcm;

    /* File backend state (raw interleaved little-endian signed PCM) */
    FILE               *fp;
    int                 pace_realtime;
    int                 pacing_started;
    struct timespec     next_tick_mono;
    uint64_t            file_partial_tail_bytes;

    /* Error & diagnostic counters (input/device layer only) */
    uint64_t            device_xruns;
    uint64_t            device_read_errors;
    int                 last_errno;
    char                last_error_msg[160];
} audio_source_t;

/* Opens a real ALSA capture device via TinyALSA (PCM_IN | PCM_NORESTART | PCM_MONOTONIC).
 * Returns 0 on success, -1 on error (src->last_error_msg populated). */
int audio_source_open_alsa(audio_source_t *src,
                           unsigned int card,
                           unsigned int device,
                           const audio_format_t *fmt);

/* Opens a fixed raw PCM input file (interleaved S16_LE / S32_LE matching `fmt`).
 * If `pace_realtime` != 0, paces reads on CLOCK_MONOTONIC at the real audio frame rate.
 * Returns 0 on success, -1 on error. */
int audio_source_open_file(audio_source_t *src,
                           const char *path,
                           const audio_format_t *fmt,
                           int pace_realtime);

/* Reads up to `max_frames` frames into `buf`.
 * Respects `stop_fn` for bounded exit on SIGINT or abort. */
int audio_source_read(audio_source_t *src,
                      void *buf,
                      uint32_t max_frames,
                      uint32_t *out_frames,
                      audio_stop_check_fn stop_fn,
                      void *stop_ctx);

/* Closes ALSA PCM handle or input file safely (idempotent). */
void audio_source_close(audio_source_t *src);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_SOURCE_H */
