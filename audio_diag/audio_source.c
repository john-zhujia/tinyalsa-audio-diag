#include "audio_source.h"

#include <errno.h>
#include <string.h>
#include <tinyalsa/asoundlib.h>

#define ALSA_WAIT_TIMEOUT_MS 100
#define PACE_SLICE_NS        20000000L /* 20 ms interruptible pacing slice */

static void format_errno_msg(int errnum, char *buf, size_t cap)
{
    if (buf == NULL || cap == 0u) {
        return;
    }
    buf[0] = '\0';
    if (strerror_r(errnum, buf, cap) != 0) {
        snprintf(buf, cap, "errno=%d", errnum);
    }
}

static void ts_add_ns(struct timespec *ts, int64_t add_ns)
{
    int64_t total_ns = (int64_t)ts->tv_nsec + add_ns;
    ts->tv_sec += (time_t)(total_ns / 1000000000LL);
    total_ns %= 1000000000LL;
    if (total_ns < 0) {
        ts->tv_sec -= 1;
        total_ns += 1000000000LL;
    }
    ts->tv_nsec = (long)total_ns;
}

static int64_t ts_diff_ns(const struct timespec *a, const struct timespec *b)
{
    return (int64_t)(a->tv_sec - b->tv_sec) * 1000000000LL +
           (int64_t)(a->tv_nsec - b->tv_nsec);
}

static int sleep_until_monotonic_interruptible(const struct timespec *target,
                                               audio_stop_check_fn stop_fn,
                                               void *stop_ctx)
{
    while (1) {
        struct timespec now;
        int64_t rem_ns;
        struct timespec step;

        if (stop_fn != NULL && stop_fn(stop_ctx)) {
            return AUDIO_READ_STOP;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        rem_ns = ts_diff_ns(target, &now);
        if (rem_ns <= 0) {
            return AUDIO_READ_OK;
        }
        step = now;
        ts_add_ns(&step, (rem_ns > PACE_SLICE_NS) ? PACE_SLICE_NS : rem_ns);
        (void)clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &step, NULL);
    }
}

int audio_source_open_alsa(audio_source_t *src,
                           unsigned int card,
                           unsigned int device,
                           const audio_format_t *fmt)
{
    struct pcm_config cfg;
    enum pcm_format pcm_fmt;

    if (src == NULL || audio_format_validate(fmt) != 0) {
        return -1;
    }

    memset(src, 0, sizeof(*src));
    src->kind = AUDIO_SRC_ALSA;
    src->fmt = *fmt;
    src->bytes_per_frame = audio_bytes_per_frame(fmt);
    src->card = card;
    src->device = device;

    if (fmt->bits_per_sample == 16u) {
        pcm_fmt = PCM_FORMAT_S16_LE;
    } else if (fmt->bits_per_sample == 32u) {
        pcm_fmt = PCM_FORMAT_S32_LE;
    } else {
        snprintf(src->last_error_msg, sizeof(src->last_error_msg),
                 "unsupported bit depth %u (supported: 16, 32)",
                 (unsigned int)fmt->bits_per_sample);
        src->last_errno = EINVAL;
        return -1;
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.channels = fmt->channels;
    cfg.rate = fmt->sample_rate;
    cfg.period_size = fmt->period_frames;
    cfg.period_count = fmt->period_count;
    cfg.format = pcm_fmt;

    /* PCM_NORESTART exposes real kernel XRUNs (-EPIPE) so we count and recover explicitly */
    src->pcm = pcm_open(card, device, PCM_IN | PCM_NORESTART | PCM_MONOTONIC, &cfg);
    if (src->pcm == NULL || !pcm_is_ready(src->pcm)) {
        src->last_errno = (errno != 0) ? errno : EIO;
        snprintf(src->last_error_msg, sizeof(src->last_error_msg),
                 "pcm_open(hw:%u,%u) failed: %s",
                 card, device,
                 (src->pcm != NULL) ? pcm_get_error(src->pcm) : "out of memory");
        if (src->pcm != NULL) {
            pcm_close(src->pcm);
            src->pcm = NULL;
        }
        return -1;
    }

    if (pcm_prepare(src->pcm) != 0 || pcm_start(src->pcm) != 0) {
        src->last_errno = (errno != 0) ? errno : EIO;
        snprintf(src->last_error_msg, sizeof(src->last_error_msg),
                 "pcm_prepare/start(hw:%u,%u) failed: %s",
                 card, device, pcm_get_error(src->pcm));
        pcm_close(src->pcm);
        src->pcm = NULL;
        return -1;
    }

    return 0;
}

int audio_source_open_file(audio_source_t *src,
                           const char *path,
                           const audio_format_t *fmt,
                           int pace_realtime)
{
    if (src == NULL || path == NULL || path[0] == '\0' || audio_format_validate(fmt) != 0) {
        return -1;
    }

    memset(src, 0, sizeof(*src));
    src->kind = AUDIO_SRC_FILE;
    src->fmt = *fmt;
    src->bytes_per_frame = audio_bytes_per_frame(fmt);
    src->pace_realtime = pace_realtime ? 1 : 0;

    src->fp = fopen(path, "rb");
    if (src->fp == NULL) {
        char ebuf[128];
        src->last_errno = errno;
        format_errno_msg(src->last_errno, ebuf, sizeof(ebuf));
        snprintf(src->last_error_msg, sizeof(src->last_error_msg),
                 "fopen('%s') failed: %s", path, ebuf);
        return -1;
    }

    return 0;
}

static int read_alsa_once(audio_source_t *src,
                          void *buf,
                          uint32_t max_frames,
                          uint32_t *out_frames,
                          audio_stop_check_fn stop_fn,
                          void *stop_ctx)
{
    int wret;
    int rret;

    while (1) {
        if (stop_fn != NULL && stop_fn(stop_ctx)) {
            return AUDIO_READ_STOP;
        }

        wret = pcm_wait(src->pcm, ALSA_WAIT_TIMEOUT_MS);
        if (wret == 0) {
            /* Bounded timeout: loop back to check stop_fn */
            continue;
        }
        if (wret < 0) {
            int err = -wret;
            if (err == EINTR) {
                if (stop_fn != NULL && stop_fn(stop_ctx)) {
                    return AUDIO_READ_STOP;
                }
                continue;
            }
            if (err == EPIPE) {
                /* Real ALSA kernel capture overrun (XRUN) */
                src->device_xruns++;
                if (pcm_prepare(src->pcm) != 0 || pcm_start(src->pcm) != 0) {
                    src->device_read_errors++;
                    src->last_errno = (errno != 0) ? errno : EPIPE;
                    snprintf(src->last_error_msg, sizeof(src->last_error_msg),
                             "ALSA XRUN recovery failed: %s", pcm_get_error(src->pcm));
                    return AUDIO_READ_ERR;
                }
                return AUDIO_READ_XRUN;
            }
            {
                char ebuf[128];
                src->device_read_errors++;
                src->last_errno = err;
                format_errno_msg(err, ebuf, sizeof(ebuf));
                snprintf(src->last_error_msg, sizeof(src->last_error_msg),
                         "pcm_wait failed: %s (%d)", ebuf, err);
                return AUDIO_READ_ERR;
            }
        }

        rret = pcm_readi(src->pcm, buf, max_frames);
        if (rret < 0) {
            int err = errno;
            if (err == EINTR) {
                if (stop_fn != NULL && stop_fn(stop_ctx)) {
                    return AUDIO_READ_STOP;
                }
                continue;
            }
            if (err == EPIPE) {
                src->device_xruns++;
                if (pcm_prepare(src->pcm) != 0 || pcm_start(src->pcm) != 0) {
                    src->device_read_errors++;
                    src->last_errno = (errno != 0) ? errno : EPIPE;
                    snprintf(src->last_error_msg, sizeof(src->last_error_msg),
                             "ALSA XRUN recovery after readi failed: %s",
                             pcm_get_error(src->pcm));
                    return AUDIO_READ_ERR;
                }
                return AUDIO_READ_XRUN;
            }
            src->device_read_errors++;
            src->last_errno = (err != 0) ? err : EIO;
            snprintf(src->last_error_msg, sizeof(src->last_error_msg),
                     "pcm_readi failed: %s", pcm_get_error(src->pcm));
            return AUDIO_READ_ERR;
        }

        *out_frames = (uint32_t)rret;
        return AUDIO_READ_OK;
    }
}

static int read_file_once(audio_source_t *src,
                          void *buf,
                          uint32_t max_frames,
                          uint32_t *out_frames,
                          audio_stop_check_fn stop_fn,
                          void *stop_ctx)
{
    size_t want_bytes;
    size_t got_bytes;
    uint32_t got_frames;

    if (src->bytes_per_frame == 0u ||
        (size_t)max_frames > (SIZE_MAX / (size_t)src->bytes_per_frame)) {
        src->device_read_errors++;
        src->last_errno = EINVAL;
        return AUDIO_READ_ERR;
    }
    want_bytes = (size_t)max_frames * (size_t)src->bytes_per_frame;
    if (stop_fn != NULL && stop_fn(stop_ctx)) {
        return AUDIO_READ_STOP;
    }

    errno = 0;
    got_bytes = fread(buf, 1u, want_bytes, src->fp);
    if (got_bytes == 0u) {
        if (ferror(src->fp)) {
            char ebuf[128];
            src->device_read_errors++;
            src->last_errno = (errno != 0) ? errno : EIO;
            format_errno_msg(src->last_errno, ebuf, sizeof(ebuf));
            snprintf(src->last_error_msg, sizeof(src->last_error_msg),
                     "file input fread failed: %s", ebuf);
            return AUDIO_READ_ERR;
        }
        return AUDIO_READ_EOF;
    }

    got_frames = (uint32_t)(got_bytes / src->bytes_per_frame);
    src->file_partial_tail_bytes += (uint64_t)(got_bytes % src->bytes_per_frame);
    if (got_frames == 0u) {
        return AUDIO_READ_EOF;
    }

    if (src->pace_realtime) {
        int64_t block_ns = ((int64_t)got_frames * 1000000000LL) / (int64_t)src->fmt.sample_rate;
        if (!src->pacing_started) {
            clock_gettime(CLOCK_MONOTONIC, &src->next_tick_mono);
            src->pacing_started = 1;
        }
        ts_add_ns(&src->next_tick_mono, block_ns);
        if (sleep_until_monotonic_interruptible(&src->next_tick_mono, stop_fn, stop_ctx) == AUDIO_READ_STOP) {
            return AUDIO_READ_STOP;
        }
    }

    *out_frames = got_frames;
    return AUDIO_READ_OK;
}

int audio_source_read(audio_source_t *src,
                      void *buf,
                      uint32_t max_frames,
                      uint32_t *out_frames,
                      audio_stop_check_fn stop_fn,
                      void *stop_ctx)
{
    if (src == NULL || buf == NULL || max_frames == 0u || out_frames == NULL) {
        return AUDIO_READ_ERR;
    }
    *out_frames = 0u;

    if (src->kind == AUDIO_SRC_ALSA) {
        if (src->pcm == NULL) {
            return AUDIO_READ_ERR;
        }
        return read_alsa_once(src, buf, max_frames, out_frames, stop_fn, stop_ctx);
    }

    if (src->fp == NULL) {
        return AUDIO_READ_ERR;
    }
    return read_file_once(src, buf, max_frames, out_frames, stop_fn, stop_ctx);
}

void audio_source_close(audio_source_t *src)
{
    if (src == NULL) {
        return;
    }

    if (src->kind == AUDIO_SRC_ALSA && src->pcm != NULL) {
        pcm_stop(src->pcm);
        pcm_close(src->pcm);
        src->pcm = NULL;
    } else if (src->kind == AUDIO_SRC_FILE && src->fp != NULL) {
        fclose(src->fp);
        src->fp = NULL;
    }
}
