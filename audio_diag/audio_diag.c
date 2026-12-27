#include "audio_diag.h"

#include <errno.h>
#include <inttypes.h>
#include <string.h>

static void write_csv_field(FILE *fp, const char *s)
{
    int needs_quote = 0;
    const char *p;

    if (s == NULL) {
        return;
    }
    for (p = s; *p != '\0'; p++) {
        if (*p == ',' || *p == '"' || *p == '\n' || *p == '\r') {
            needs_quote = 1;
            break;
        }
    }
    if (!needs_quote) {
        fputs(s, fp);
        return;
    }
    fputc('"', fp);
    for (p = s; *p != '\0'; p++) {
        if (*p == '"') {
            fputs("\"\"", fp);
        } else {
            fputc(*p, fp);
        }
    }
    fputc('"', fp);
}

void audio_diag_print_summary(FILE *fp, const audio_diag_report_t *r)
{
    uint64_t accounted_frames;

    if (fp == NULL || r == NULL) {
        return;
    }

    accounted_frames = r->written_frames + r->app_dropped_frames + r->discarded_on_abort_frames;

    fprintf(fp, "=== Audio Diagnostic Report ===\n");
    fprintf(fp, "backend=%s, mode=%s, source=%s, out=%s, exit_reason=%s, duration_ms=%" PRId64 "\n",
            r->backend ? r->backend : "unknown",
            r->threading_mode ? r->threading_mode : "unknown",
            r->source_desc ? r->source_desc : "",
            r->output_wav ? r->output_wav : "",
            r->exit_reason ? r->exit_reason : "unknown",
            r->duration_ms);
    fprintf(fp, "format: rate=%u Hz, ch=%u, bits=%u, period=%u frames, queue_cap=%u, policy=%s, slow_write=%u ms, pace=%d\n",
            r->fmt.sample_rate,
            (unsigned int)r->fmt.channels,
            (unsigned int)r->fmt.bits_per_sample,
            r->fmt.period_frames,
            r->queue_capacity,
            r->full_policy ? r->full_policy : "none",
            r->slow_write_ms,
            r->pace_realtime);
    fprintf(fp, "frames: input=%" PRIu64 " (%" PRIu64 " blks), written=%" PRIu64 " (%" PRIu64 " blks, %" PRIu64 " B), "
                "app_dropped=%" PRIu64 " (%" PRIu64 " blks), abort_discarded=%" PRIu64 " (%" PRIu64 " blks), balanced=%s\n",
            r->input_frames, r->input_blocks,
            r->written_frames, r->written_blocks, r->written_bytes,
            r->app_dropped_frames, r->app_dropped_blocks,
            r->discarded_on_abort_frames, r->discarded_on_abort_blocks,
            (accounted_frames == r->input_frames) ? "YES" : "NO");
    fprintf(fp, "queue: peak_depth=%u/%u, blocked_pushes=%" PRIu64 ", max_write_ms=%" PRId64 "\n",
            r->queue_peak_depth, r->queue_capacity, r->queue_blocked_pushes, r->max_write_ms);
    fprintf(fp, "errors: device_xruns=%" PRIu64 ", device_read_err=%" PRIu64 " (errno=%d), "
                "app_queue_drops=%" PRIu64 ", file_write_err=%" PRIu64 " (errno=%d)\n",
            r->device_xruns, r->device_read_errors, r->last_device_errno,
            r->app_dropped_blocks, r->file_write_errors, r->last_file_errno);
    if (r->kws_enabled) {
        fprintf(fp, "kws: model=%s, stride=%u ms, repeat=%u, inferences=%" PRIu64
                    ", hits=%" PRIu64 ", errors=%" PRIu64
                    ", infer_ms(avg/p95/max)=%.3f/%.3f/%.3f\n",
                r->kws_model ? r->kws_model : "",
                r->kws_stride_ms,
                r->kws_repeat,
                r->kws_inferences,
                r->kws_keyword_hits,
                r->kws_errors,
                r->kws_avg_infer_ms,
                r->kws_p95_infer_ms,
                r->kws_max_infer_ms);
    }
    fprintf(fp, "===============================\n");
}

int audio_diag_write_csv(const char *path, const audio_diag_report_t *r, int append)
{
    FILE *fp;
    int need_header = 1;
    int write_err;

    if (path == NULL || path[0] == '\0' || r == NULL) {
        return -1;
    }

    if (append) {
        FILE *probe = fopen(path, "rb");
        if (probe != NULL) {
            if (fseek(probe, 0L, SEEK_END) == 0 && ftell(probe) > 0L) {
                need_header = 0;
            }
            fclose(probe);
        }
    }

    fp = fopen(path, append ? "a" : "w");
    if (fp == NULL) {
        return -1;
    }

    if (need_header) {
        fputs("backend,mode,source,output_wav,exit_reason,duration_ms,"
              "sample_rate,channels,bits_per_sample,period_frames,queue_capacity,full_policy,slow_write_ms,pace_realtime,"
              "input_blocks,input_frames,written_blocks,written_frames,written_bytes,"
              "app_dropped_blocks,app_dropped_frames,discarded_on_abort_blocks,discarded_on_abort_frames,"
              "queue_peak_depth,queue_blocked_pushes,max_write_ms,"
              "device_xruns,device_read_errors,last_device_errno,file_write_errors,last_file_errno,"
              "kws_enabled,kws_model,kws_stride_ms,kws_repeat,kws_inferences,kws_keyword_hits,"
              "kws_errors,kws_avg_infer_ms,kws_p95_infer_ms,kws_max_infer_ms\n",
              fp);
    }

    write_csv_field(fp, r->backend ? r->backend : "");
    fputc(',', fp);
    write_csv_field(fp, r->threading_mode ? r->threading_mode : "");
    fputc(',', fp);
    write_csv_field(fp, r->source_desc ? r->source_desc : "");
    fputc(',', fp);
    write_csv_field(fp, r->output_wav ? r->output_wav : "");
    fputc(',', fp);
    write_csv_field(fp, r->exit_reason ? r->exit_reason : "");
    fputc(',', fp);
    fprintf(fp, "%" PRId64 ",%u,%u,%u,%u,%u,",
            r->duration_ms,
            r->fmt.sample_rate,
            (unsigned int)r->fmt.channels,
            (unsigned int)r->fmt.bits_per_sample,
            r->fmt.period_frames,
            r->queue_capacity);
    write_csv_field(fp, r->full_policy ? r->full_policy : "");
    fprintf(fp, ",%u,%d,"
                "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
                "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
                "%u,%" PRIu64 ",%" PRId64 ","
                "%" PRIu64 ",%" PRIu64 ",%d,%" PRIu64 ",%d,%d,",
            r->slow_write_ms,
            r->pace_realtime,
            r->input_blocks,
            r->input_frames,
            r->written_blocks,
            r->written_frames,
            r->written_bytes,
            r->app_dropped_blocks,
            r->app_dropped_frames,
            r->discarded_on_abort_blocks,
            r->discarded_on_abort_frames,
            r->queue_peak_depth,
            r->queue_blocked_pushes,
            r->max_write_ms,
            r->device_xruns,
            r->device_read_errors,
            r->last_device_errno,
            r->file_write_errors,
            r->last_file_errno,
            r->kws_enabled ? 1 : 0);
    write_csv_field(fp, (r->kws_enabled && r->kws_model) ? r->kws_model : "");
    fprintf(fp, ",%u,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%.3f,%.3f,%.3f\n",
            r->kws_enabled ? r->kws_stride_ms : 0u,
            r->kws_enabled ? r->kws_repeat : 0u,
            r->kws_inferences,
            r->kws_keyword_hits,
            r->kws_errors,
            r->kws_avg_infer_ms,
            r->kws_p95_infer_ms,
            r->kws_max_infer_ms);

    write_err = ferror(fp);
    if (fclose(fp) != 0 || write_err != 0) {
        return -1;
    }
    return 0;
}
