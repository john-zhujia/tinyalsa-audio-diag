#ifndef AUDIO_DIAG_H
#define AUDIO_DIAG_H

#include <stdint.h>
#include <stdio.h>
#include "audio_format.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char    *backend;        /* "alsa" | "file" */
    const char    *threading_mode; /* "dual-thread" | "single-thread" */
    const char    *source_desc;    /* e.g. "hw:1,0" or path to .pcm */
    const char    *output_wav;
    const char    *full_policy;    /* "drop-newest" | "drop-oldest" | "block" | "none" */
    const char    *exit_reason;    /* "eof" | "duration_reached" | "sigint" | "device_error" | "write_error" */

    audio_format_t fmt;
    uint32_t       queue_capacity;
    uint32_t       slow_write_ms;
    int            pace_realtime;
    int64_t        duration_ms;

    /* Frame & block conservation:
     * input_frames == written_frames + app_dropped_frames + discarded_on_abort_frames
     */
    uint64_t       input_blocks;
    uint64_t       input_frames;
    uint64_t       written_blocks;
    uint64_t       written_frames;
    uint64_t       written_bytes;

    /* Application queue layer (explicitly distinct from ALSA XRUN!) */
    uint64_t       app_dropped_blocks;
    uint64_t       app_dropped_frames;
    uint64_t       discarded_on_abort_blocks;
    uint64_t       discarded_on_abort_frames;
    uint64_t       queue_blocked_pushes;
    uint32_t       queue_peak_depth;

    /* Device / input layer errors */
    uint64_t       device_xruns;       /* Real ALSA kernel overruns (-EPIPE) ONLY */
    uint64_t       device_read_errors;
    int            last_device_errno;

    /* File output layer errors */
    uint64_t       file_write_errors;
    int            last_file_errno;

    /* Consumer latency telemetry */
    int64_t        max_write_ms;

    /* Optional v2 on-device KWS inference telemetry (ONNX Runtime C API) */
    int            kws_enabled;
    const char    *kws_model;
    uint32_t       kws_stride_ms;
    uint32_t       kws_repeat;
    uint64_t       kws_inferences;
    uint64_t       kws_keyword_hits;
    uint64_t       kws_errors;
    double         kws_avg_infer_ms;
    double         kws_p95_infer_ms;
    double         kws_max_infer_ms;
} audio_diag_report_t;

/* Prints human-readable diagnostic summary including exact frame conservation check. */
void audio_diag_print_summary(FILE *fp, const audio_diag_report_t *r);

/* Writes structured CSV row (writes header automatically if new file or !append).
 * Returns 0 on success, -1 on I/O failure. */
int audio_diag_write_csv(const char *path, const audio_diag_report_t *r, int append);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_DIAG_H */
