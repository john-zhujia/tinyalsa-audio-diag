#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "audio_diag.h"
#include "audio_format.h"
#include "audio_queue.h"
#include "audio_source.h"
#include "wav_writer.h"
#ifdef AUDIO_DIAG_ENABLE_KWS
#include "audio_kws.h"
#endif

static volatile sig_atomic_t g_sigint_received = 0;

static void sigint_handler(int sig)
{
    (void)sig;
    g_sigint_received += 1;
    if (g_sigint_received > 3) {
        _exit(130);
    }
}

static int64_t monotonic_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static void ts_add_ms(struct timespec *ts, long ms)
{
    ts->tv_sec += ms / 1000L;
    ts->tv_nsec += (ms % 1000L) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

typedef struct {
    int                  use_file_backend;
    unsigned int         card;
    unsigned int         device;
    const char          *in_file;
    const char          *out_wav;
    const char          *csv_path;
    int                  csv_append;
    audio_format_t       fmt;
    uint32_t             duration_ms;
    uint32_t             queue_capacity;
    audio_queue_policy_t full_policy;
    uint32_t             slow_write_ms;
    uint32_t             fail_write_after;
    int                  pace_realtime;
    int                  pace_explicit;
    int                  single_thread;
    const char          *kws_model;
    uint32_t             kws_stride_ms;
    float                kws_threshold;
    uint32_t             kws_threads;
    uint32_t             kws_repeat;
    int                  kws_verbose;
} cli_config_t;

typedef struct {
    const cli_config_t *cfg;
    audio_source_t      src;
    wav_writer_t        wav;
    audio_queue_t       queue;
#ifdef AUDIO_DIAG_ENABLE_KWS
    audio_kws_t        *kws;
#endif
    int64_t             t_start_ms;

    pthread_mutex_t     state_mutex;
    int                 consumer_aborted;

    /* Producer-owned stats (read by main only after pthread_join) */
    uint64_t            prod_input_blocks;
    uint64_t            prod_input_frames;
    int                 prod_device_error;
    int                 prod_hit_eof;
    int                 prod_hit_duration;

    /* Consumer-owned stats (read by main only after pthread_join) */
    uint64_t            cons_written_blocks;
    uint64_t            cons_file_errors;
    uint64_t            cons_failed_blocks;
    uint64_t            cons_failed_frames;
    int                 cons_last_file_errno;
    int64_t             cons_max_write_ms;
} app_ctx_t;

static int is_consumer_aborted(app_ctx_t *ctx)
{
    int aborted;
    pthread_mutex_lock(&ctx->state_mutex);
    aborted = ctx->consumer_aborted;
    pthread_mutex_unlock(&ctx->state_mutex);
    return aborted;
}

static void mark_consumer_aborted(app_ctx_t *ctx)
{
    pthread_mutex_lock(&ctx->state_mutex);
    ctx->consumer_aborted = 1;
    pthread_mutex_unlock(&ctx->state_mutex);
}

static int producer_stop_check(void *opaque)
{
    app_ctx_t *ctx = (app_ctx_t *)opaque;
    return (g_sigint_received != 0) || is_consumer_aborted(ctx);
}

static int consumer_stop_check(void *opaque)
{
    (void)opaque;
    return (g_sigint_received != 0);
}

/* Interruptible CLOCK_MONOTONIC sleep in 20 ms slices so SIGINT/abort exits promptly */
static void slow_write_sleep_interruptible(uint32_t delay_ms)
{
    int64_t deadline_ms;
    if (delay_ms == 0u || g_sigint_received != 0) {
        return;
    }
    deadline_ms = monotonic_now_ms() + (int64_t)delay_ms;
    while (g_sigint_received == 0) {
        int64_t rem = deadline_ms - monotonic_now_ms();
        struct timespec ts;
        if (rem <= 0) {
            break;
        }
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts_add_ms(&ts, (rem > 20) ? 20L : (long)rem);
        (void)clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    }
}

static const char *policy_to_string(audio_queue_policy_t p)
{
    switch (p) {
    case QUEUE_FULL_DROP_NEWEST: return "drop-newest";
    case QUEUE_FULL_DROP_OLDEST: return "drop-oldest";
    case QUEUE_FULL_BLOCK:       return "block";
    default:                     return "unknown";
    }
}

static uint64_t compute_target_frames(const cli_config_t *cfg)
{
    if (cfg->duration_ms == 0u) {
        return 0u;
    }
    return ((uint64_t)cfg->fmt.sample_rate * (uint64_t)cfg->duration_ms + 999u) / 1000u;
}

static void *producer_thread_fn(void *arg)
{
    app_ctx_t *ctx = (app_ctx_t *)arg;
    uint64_t target_frames = compute_target_frames(ctx->cfg);
    uint64_t seq = 0u;

    while (!producer_stop_check(ctx)) {
        audio_block_t *blk;
        uint32_t req_frames = ctx->cfg->fmt.period_frames;
        uint32_t got_frames = 0u;
        int rstatus;
        int pstatus;

        if (target_frames > 0u) {
            if (ctx->prod_input_frames >= target_frames) {
                ctx->prod_hit_duration = 1;
                break;
            }
            if ((target_frames - ctx->prod_input_frames) < (uint64_t)req_frames) {
                req_frames = (uint32_t)(target_frames - ctx->prod_input_frames);
            }
        }

        blk = audio_queue_acquire(&ctx->queue);
        if (blk == NULL) {
            ctx->prod_device_error = 1;
            break;
        }

        rstatus = audio_source_read(&ctx->src, blk->data, req_frames, &got_frames,
                                    producer_stop_check, ctx);
        if (rstatus == AUDIO_READ_XRUN) {
            /* Real ALSA overrun recovered inside audio_source; recycle unused block and keep going */
            audio_queue_release(&ctx->queue, blk);
            continue;
        }
        if (rstatus == AUDIO_READ_EOF) {
            audio_queue_release(&ctx->queue, blk);
            ctx->prod_hit_eof = 1;
            break;
        }
        if (rstatus == AUDIO_READ_STOP) {
            audio_queue_release(&ctx->queue, blk);
            break;
        }
        if (rstatus != AUDIO_READ_OK || got_frames == 0u) {
            audio_queue_release(&ctx->queue, blk);
            ctx->prod_device_error = 1;
            break;
        }

        blk->frames = got_frames;
        blk->seq = seq++;
        blk->capture_ts_ms = monotonic_now_ms();
        ctx->prod_input_blocks++;
        ctx->prod_input_frames += got_frames;

        pstatus = audio_queue_push(&ctx->queue, blk, producer_stop_check, ctx);
        if (pstatus == AUDIO_Q_ABORTED || pstatus == AUDIO_Q_STOPPED || pstatus == AUDIO_Q_CLOSED) {
            break;
        }
        if (pstatus == AUDIO_Q_ERR) {
            ctx->prod_device_error = 1;
            break;
        }
    }

    audio_queue_close(&ctx->queue);
    return NULL;
}

static void *consumer_thread_fn(void *arg)
{
    app_ctx_t *ctx = (app_ctx_t *)arg;

    while (1) {
        audio_block_t *blk = NULL;
        int pop_st = audio_queue_pop(&ctx->queue, &blk, consumer_stop_check, ctx);
        int64_t t0;
        int64_t elapsed;
        int wrc;

        if (pop_st == AUDIO_Q_CLOSED || pop_st == AUDIO_Q_ABORTED) {
            break;
        }
        if (pop_st != AUDIO_Q_OK || blk == NULL) {
            ctx->cons_file_errors++;
            ctx->cons_last_file_errno = EIO;
            mark_consumer_aborted(ctx);
            audio_queue_abort(&ctx->queue);
            break;
        }

        t0 = monotonic_now_ms();

        /* Skip artificial slow-write sleep during SIGINT shutdown drain for bounded exit */
        if (ctx->cfg->slow_write_ms > 0u && g_sigint_received == 0) {
            slow_write_sleep_interruptible(ctx->cfg->slow_write_ms);
        }

#ifdef AUDIO_DIAG_ENABLE_KWS
        if (ctx->kws != NULL && g_sigint_received == 0) {
            (void)audio_kws_feed_pcm(ctx->kws, blk->data, blk->frames,
                                     monotonic_now_ms() - ctx->t_start_ms);
        }
#endif

        if (ctx->cfg->fail_write_after > 0u &&
            ctx->cons_written_blocks >= (uint64_t)ctx->cfg->fail_write_after) {
            wrc = -1;
            ctx->wav.last_errno = ENOSPC;
        } else {
            wrc = wav_writer_write(&ctx->wav, blk->data, blk->frames);
        }

        elapsed = monotonic_now_ms() - t0;
        if (elapsed > ctx->cons_max_write_ms) {
            ctx->cons_max_write_ms = elapsed;
        }

        if (wrc != 0) {
            ctx->cons_file_errors++;
            ctx->cons_last_file_errno = (ctx->wav.last_errno != 0) ? ctx->wav.last_errno : EIO;
            ctx->cons_failed_blocks++;
            ctx->cons_failed_frames += blk->frames;
            audio_queue_release(&ctx->queue, blk);
            mark_consumer_aborted(ctx);
            audio_queue_abort(&ctx->queue);
            break;
        }

        ctx->cons_written_blocks++;
        audio_queue_release(&ctx->queue, blk);
    }

    if (wav_writer_close(&ctx->wav) != 0) {
        ctx->cons_file_errors++;
        if (ctx->cons_last_file_errno == 0) {
            ctx->cons_last_file_errno = (ctx->wav.last_errno != 0) ? ctx->wav.last_errno : EIO;
        }
    }
    return NULL;
}

static int run_single_thread(app_ctx_t *ctx)
{
    uint32_t blk_bytes = audio_block_bytes(&ctx->cfg->fmt);
    uint8_t *buf = (uint8_t *)malloc(blk_bytes);
    uint64_t target_frames = compute_target_frames(ctx->cfg);

    if (buf == NULL) {
        fprintf(stderr, "ERROR: failed to allocate %u bytes\n", blk_bytes);
        return -1;
    }

    while (g_sigint_received == 0) {
        uint32_t req_frames = ctx->cfg->fmt.period_frames;
        uint32_t got_frames = 0u;
        int rstatus;
        int64_t t0;
        int64_t elapsed;
        int wrc;

        if (target_frames > 0u) {
            if (ctx->prod_input_frames >= target_frames) {
                ctx->prod_hit_duration = 1;
                break;
            }
            if ((target_frames - ctx->prod_input_frames) < (uint64_t)req_frames) {
                req_frames = (uint32_t)(target_frames - ctx->prod_input_frames);
            }
        }

        rstatus = audio_source_read(&ctx->src, buf, req_frames, &got_frames,
                                    consumer_stop_check, ctx);
        if (rstatus == AUDIO_READ_XRUN) {
            continue;
        }
        if (rstatus == AUDIO_READ_EOF) {
            ctx->prod_hit_eof = 1;
            break;
        }
        if (rstatus == AUDIO_READ_STOP) {
            break;
        }
        if (rstatus != AUDIO_READ_OK || got_frames == 0u) {
            ctx->prod_device_error = 1;
            break;
        }

        ctx->prod_input_blocks++;
        ctx->prod_input_frames += got_frames;

        t0 = monotonic_now_ms();
        if (ctx->cfg->slow_write_ms > 0u && g_sigint_received == 0) {
            slow_write_sleep_interruptible(ctx->cfg->slow_write_ms);
        }

#ifdef AUDIO_DIAG_ENABLE_KWS
        if (ctx->kws != NULL && g_sigint_received == 0) {
            (void)audio_kws_feed_pcm(ctx->kws, buf, got_frames,
                                     monotonic_now_ms() - ctx->t_start_ms);
        }
#endif

        if (ctx->cfg->fail_write_after > 0u &&
            ctx->cons_written_blocks >= (uint64_t)ctx->cfg->fail_write_after) {
            wrc = -1;
            ctx->wav.last_errno = ENOSPC;
        } else {
            wrc = wav_writer_write(&ctx->wav, buf, got_frames);
        }

        elapsed = monotonic_now_ms() - t0;
        if (elapsed > ctx->cons_max_write_ms) {
            ctx->cons_max_write_ms = elapsed;
        }

        if (wrc != 0) {
            ctx->cons_file_errors++;
            ctx->cons_last_file_errno = (ctx->wav.last_errno != 0) ? ctx->wav.last_errno : EIO;
            ctx->cons_failed_blocks++;
            ctx->cons_failed_frames += got_frames;
            break;
        }
        ctx->cons_written_blocks++;
    }

    free(buf);
    if (wav_writer_close(&ctx->wav) != 0) {
        ctx->cons_file_errors++;
        if (ctx->cons_last_file_errno == 0) {
            ctx->cons_last_file_errno = (ctx->wav.last_errno != 0) ? ctx->wav.last_errno : EIO;
        }
    }
    return 0;
}

static void print_usage(const char *prog)
{
    printf(
        "Usage: %s --out-wav <file.wav> [OPTIONS]\n"
        "\n"
        "Linux Audio Capture & Anomaly Diagnostic Tool (based on TinyALSA)\n"
        "\n"
        "Input backend:\n"
        "  --backend <alsa|file>        Input backend (default: alsa)\n"
        "  --card <N>                   ALSA sound card index (default: 0)\n"
        "  --device <N>                 ALSA PCM device index (default: 0)\n"
        "  --in-file <path>             Fixed raw PCM input file (interleaved S16_LE/S32_LE)\n"
        "  --pace-realtime              Pace file backend reads at real-time audio rate\n"
        "  --no-pace                    Read file backend as fast as possible\n"
        "\n"
        "Audio format & capture:\n"
        "  --out-wav <path>             Output WAV file path (required)\n"
        "  --rate <Hz>                  Sample rate in Hz, 8000..192000 (default: 48000)\n"
        "  --channels <N>               Channel count, 1..8 (default: 2)\n"
        "  --bits <16|32>               Bits per sample: 16 (S16_LE) or 32 (S32_LE) (default: 16)\n"
        "  --period-frames <N>          Frames per capture block, 16..65536 (default: 1024)\n"
        "  --period-count <N>           ALSA ring buffer periods, 2..32 (default: 4)\n"
        "  --duration-ms <ms>           Stop after duration in ms (0 = until EOF/SIGINT)\n"
        "\n"
        "Queue, threading & fault injection:\n"
        "  --single-thread              Run single-thread capture-and-write baseline\n"
        "  --queue-cap <N>              Bounded queue capacity in blocks, 1..4096 (default: 8)\n"
        "  --full-policy <policy>       drop-newest | drop-oldest | block (default: drop-newest)\n"
        "  --slow-write-ms <ms>         Inject per-block consumer write delay in ms (default: 0)\n"
        "  --fail-write-after <blocks>  Simulate disk write error (ENOSPC) after N blocks\n"
        "\n"
        "On-device KWS inference (v2, ONNX Runtime C API):\n"
        "  --kws-model <path.onnx>      Enable DS-CNN KWS inference in consumer thread\n"
        "  --kws-stride-ms <ms>         Sliding-window stride in ms, 20..1000 (default: 200)\n"
        "  --kws-threshold <0..1>       Keyword hit probability threshold (default: 0.70)\n"
        "  --kws-threads <1..8>         ONNX Runtime intra-op CPU threads (default: 1)\n"
        "  --kws-repeat <1..100>        Repeat inference N times per window for load stress (default: 1)\n"
        "  --kws-verbose                Print every KWS window prediction and latency\n"
        "\n"
        "Reporting:\n"
        "  --csv <path>                 Write CSV diagnostic report to path\n"
        "  --csv-append                 Append row to existing CSV instead of overwriting\n"
        "  -h, --help                   Show this help message\n",
        prog);
}

static int parse_u32(const char *opt, const char *val, uint32_t min_v, uint32_t max_v, uint32_t *out)
{
    char *endptr = NULL;
    unsigned long parsed;

    if (val == NULL || val[0] == '\0' || val[0] == '-') {
        fprintf(stderr, "ERROR: invalid value '%s' for %s\n", val ? val : "", opt);
        return -1;
    }
    errno = 0;
    parsed = strtoul(val, &endptr, 10);
    if (errno != 0 || endptr == val || *endptr != '\0' || parsed < min_v || parsed > max_v) {
        fprintf(stderr, "ERROR: value '%s' for %s out of range [%u, %u]\n",
                val, opt, min_v, max_v);
        return -1;
    }
    *out = (uint32_t)parsed;
    return 0;
}

static int parse_cli(int argc, char **argv, cli_config_t *cfg)
{
    int i;

    memset(cfg, 0, sizeof(*cfg));
    cfg->fmt.sample_rate = 48000u;
    cfg->fmt.channels = 2u;
    cfg->fmt.bits_per_sample = 16u;
    cfg->fmt.period_frames = 1024u;
    cfg->fmt.period_count = 4u;
    cfg->queue_capacity = 8u;
    cfg->full_policy = QUEUE_FULL_DROP_NEWEST;
    cfg->kws_stride_ms = 200u;
    cfg->kws_threshold = 0.70f;
    cfg->kws_threads = 1u;
    cfg->kws_repeat = 1u;

    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];
        const char *next = (i + 1 < argc) ? argv[i + 1] : NULL;

        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage(argv[0]);
            exit(0);
        } else if (strcmp(arg, "--backend") == 0) {
            if (next == NULL) {
                fprintf(stderr, "ERROR: --backend requires alsa or file\n");
                return -1;
            }
            if (strcmp(next, "alsa") == 0) {
                cfg->use_file_backend = 0;
            } else if (strcmp(next, "file") == 0) {
                cfg->use_file_backend = 1;
            } else {
                fprintf(stderr, "ERROR: unknown --backend '%s' (expected alsa or file)\n", next);
                return -1;
            }
            i++;
        } else if (strcmp(arg, "--card") == 0) {
            uint32_t v;
            if (parse_u32(arg, next, 0u, 64u, &v) != 0) return -1;
            cfg->card = v;
            i++;
        } else if (strcmp(arg, "--device") == 0) {
            uint32_t v;
            if (parse_u32(arg, next, 0u, 64u, &v) != 0) return -1;
            cfg->device = v;
            i++;
        } else if (strcmp(arg, "--in-file") == 0) {
            if (next == NULL || next[0] == '\0') {
                fprintf(stderr, "ERROR: --in-file requires a path\n");
                return -1;
            }
            cfg->in_file = next;
            cfg->use_file_backend = 1;
            i++;
        } else if (strcmp(arg, "--out-wav") == 0) {
            if (next == NULL || next[0] == '\0') {
                fprintf(stderr, "ERROR: --out-wav requires a path\n");
                return -1;
            }
            cfg->out_wav = next;
            i++;
        } else if (strcmp(arg, "--csv") == 0) {
            if (next == NULL || next[0] == '\0') {
                fprintf(stderr, "ERROR: --csv requires a path\n");
                return -1;
            }
            cfg->csv_path = next;
            i++;
        } else if (strcmp(arg, "--csv-append") == 0) {
            cfg->csv_append = 1;
        } else if (strcmp(arg, "--rate") == 0) {
            if (parse_u32(arg, next, 8000u, 192000u, &cfg->fmt.sample_rate) != 0) return -1;
            i++;
        } else if (strcmp(arg, "--channels") == 0) {
            uint32_t v;
            if (parse_u32(arg, next, 1u, 8u, &v) != 0) return -1;
            cfg->fmt.channels = (uint16_t)v;
            i++;
        } else if (strcmp(arg, "--bits") == 0) {
            uint32_t v;
            if (parse_u32(arg, next, 16u, 32u, &v) != 0) return -1;
            if (v != 16u && v != 32u) {
                fprintf(stderr, "ERROR: --bits must be 16 or 32\n");
                return -1;
            }
            cfg->fmt.bits_per_sample = (uint16_t)v;
            i++;
        } else if (strcmp(arg, "--period-frames") == 0) {
            if (parse_u32(arg, next, 16u, 65536u, &cfg->fmt.period_frames) != 0) return -1;
            i++;
        } else if (strcmp(arg, "--period-count") == 0) {
            if (parse_u32(arg, next, 2u, 32u, &cfg->fmt.period_count) != 0) return -1;
            i++;
        } else if (strcmp(arg, "--duration-ms") == 0) {
            if (parse_u32(arg, next, 0u, 3600000u, &cfg->duration_ms) != 0) return -1;
            i++;
        } else if (strcmp(arg, "--queue-cap") == 0) {
            if (parse_u32(arg, next, 1u, 4096u, &cfg->queue_capacity) != 0) return -1;
            i++;
        } else if (strcmp(arg, "--full-policy") == 0) {
            if (next == NULL) {
                fprintf(stderr, "ERROR: --full-policy requires a value\n");
                return -1;
            }
            if (strcmp(next, "drop-newest") == 0) {
                cfg->full_policy = QUEUE_FULL_DROP_NEWEST;
            } else if (strcmp(next, "drop-oldest") == 0) {
                cfg->full_policy = QUEUE_FULL_DROP_OLDEST;
            } else if (strcmp(next, "block") == 0) {
                cfg->full_policy = QUEUE_FULL_BLOCK;
            } else {
                fprintf(stderr, "ERROR: unknown --full-policy '%s'\n", next);
                return -1;
            }
            i++;
        } else if (strcmp(arg, "--slow-write-ms") == 0) {
            if (parse_u32(arg, next, 0u, 10000u, &cfg->slow_write_ms) != 0) return -1;
            i++;
        } else if (strcmp(arg, "--fail-write-after") == 0) {
            if (parse_u32(arg, next, 0u, 1000000u, &cfg->fail_write_after) != 0) return -1;
            i++;
        } else if (strcmp(arg, "--pace-realtime") == 0) {
            cfg->pace_realtime = 1;
            cfg->pace_explicit = 1;
        } else if (strcmp(arg, "--no-pace") == 0) {
            cfg->pace_realtime = 0;
            cfg->pace_explicit = 1;
        } else if (strcmp(arg, "--single-thread") == 0) {
            cfg->single_thread = 1;
        } else if (strcmp(arg, "--kws-model") == 0) {
            if (next == NULL || next[0] == '\0') {
                fprintf(stderr, "ERROR: --kws-model requires an ONNX file path\n");
                return -1;
            }
            cfg->kws_model = next;
            i++;
        } else if (strcmp(arg, "--kws-stride-ms") == 0) {
            if (parse_u32(arg, next, 20u, 1000u, &cfg->kws_stride_ms) != 0) return -1;
            i++;
        } else if (strcmp(arg, "--kws-threads") == 0) {
            if (parse_u32(arg, next, 1u, 8u, &cfg->kws_threads) != 0) return -1;
            i++;
        } else if (strcmp(arg, "--kws-repeat") == 0) {
            if (parse_u32(arg, next, 1u, 100u, &cfg->kws_repeat) != 0) return -1;
            i++;
        } else if (strcmp(arg, "--kws-threshold") == 0) {
            char *endptr = NULL;
            double v;
            if (next == NULL || next[0] == '\0') {
                fprintf(stderr, "ERROR: --kws-threshold requires a float in [0, 1]\n");
                return -1;
            }
            errno = 0;
            v = strtod(next, &endptr);
            if (errno != 0 || endptr == next || *endptr != '\0' || v < 0.0 || v > 1.0) {
                fprintf(stderr, "ERROR: invalid --kws-threshold '%s'\n", next);
                return -1;
            }
            cfg->kws_threshold = (float)v;
            i++;
        } else if (strcmp(arg, "--kws-verbose") == 0) {
            cfg->kws_verbose = 1;
        } else {
            fprintf(stderr, "ERROR: unknown option '%s'\n", arg);
            return -1;
        }
    }

    if (cfg->out_wav == NULL) {
        fprintf(stderr, "ERROR: --out-wav is required\n");
        return -1;
    }
    if (cfg->use_file_backend && cfg->in_file == NULL) {
        fprintf(stderr, "ERROR: --in-file is required when --backend file\n");
        return -1;
    }
    if (!cfg->pace_explicit && cfg->use_file_backend && cfg->slow_write_ms > 0u) {
        cfg->pace_realtime = 1;
    }
    if (audio_format_validate(&cfg->fmt) != 0) {
        fprintf(stderr, "ERROR: invalid audio format parameters\n");
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    cli_config_t cfg;
    app_ctx_t ctx;
    struct sigaction sa;
    char src_desc[128];
    int64_t t_start;
    audio_diag_report_t report;
    audio_queue_stats_t qstats;
    int exit_code = 0;

    if (parse_cli(argc, argv, &cfg) != 0) {
        return 1;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigint_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    memset(&ctx, 0, sizeof(ctx));
    ctx.cfg = &cfg;
    pthread_mutex_init(&ctx.state_mutex, NULL);

    if (cfg.use_file_backend) {
        snprintf(src_desc, sizeof(src_desc), "%s", cfg.in_file);
        if (audio_source_open_file(&ctx.src, cfg.in_file, &cfg.fmt, cfg.pace_realtime) != 0) {
            fprintf(stderr, "ERROR: %s\n", ctx.src.last_error_msg);
            pthread_mutex_destroy(&ctx.state_mutex);
            return 2;
        }
    } else {
        snprintf(src_desc, sizeof(src_desc), "hw:%u,%u", cfg.card, cfg.device);
        if (audio_source_open_alsa(&ctx.src, cfg.card, cfg.device, &cfg.fmt) != 0) {
            fprintf(stderr, "ERROR: %s\n", ctx.src.last_error_msg);
            pthread_mutex_destroy(&ctx.state_mutex);
            return 2;
        }
    }

    if (wav_writer_open(&ctx.wav, cfg.out_wav, &cfg.fmt) != 0) {
        fprintf(stderr, "ERROR: failed to open output WAV '%s': %s\n",
                cfg.out_wav, strerror(ctx.wav.last_errno));
        audio_source_close(&ctx.src);
        pthread_mutex_destroy(&ctx.state_mutex);
        return 3;
    }

    if (cfg.kws_model != NULL) {
#ifdef AUDIO_DIAG_ENABLE_KWS
        char kws_err[256];
        ctx.kws = audio_kws_create(cfg.kws_model, &cfg.fmt,
                                   cfg.kws_stride_ms, cfg.kws_threshold,
                                   cfg.kws_threads, cfg.kws_repeat,
                                   cfg.kws_verbose,
                                   kws_err, sizeof(kws_err));
        if (ctx.kws == NULL) {
            fprintf(stderr, "ERROR: failed to init KWS engine ('%s'): %s\n",
                    cfg.kws_model, kws_err);
            wav_writer_close(&ctx.wav);
            audio_source_close(&ctx.src);
            pthread_mutex_destroy(&ctx.state_mutex);
            return 1;
        }
#else
        fprintf(stderr, "ERROR: this build was compiled without ONNX Runtime KWS support\n");
        wav_writer_close(&ctx.wav);
        audio_source_close(&ctx.src);
        pthread_mutex_destroy(&ctx.state_mutex);
        return 1;
#endif
    }

    t_start = monotonic_now_ms();
    ctx.t_start_ms = t_start;
    memset(&qstats, 0, sizeof(qstats));

    if (cfg.single_thread) {
        (void)run_single_thread(&ctx);
    } else {
        pthread_t prod_tid;
        pthread_t cons_tid;
        uint32_t blk_bytes = audio_block_bytes(&cfg.fmt);

        if (audio_queue_init(&ctx.queue, cfg.queue_capacity, blk_bytes, cfg.full_policy) != 0) {
            fprintf(stderr, "ERROR: failed to initialize audio queue (cap=%u, blk=%u B)\n",
                    cfg.queue_capacity, blk_bytes);
#ifdef AUDIO_DIAG_ENABLE_KWS
            audio_kws_destroy(ctx.kws);
#endif
            wav_writer_close(&ctx.wav);
            audio_source_close(&ctx.src);
            pthread_mutex_destroy(&ctx.state_mutex);
            return 1;
        }

        if (pthread_create(&cons_tid, NULL, consumer_thread_fn, &ctx) != 0) {
            fprintf(stderr, "ERROR: failed to create consumer thread\n");
            audio_queue_destroy(&ctx.queue);
#ifdef AUDIO_DIAG_ENABLE_KWS
            audio_kws_destroy(ctx.kws);
#endif
            wav_writer_close(&ctx.wav);
            audio_source_close(&ctx.src);
            pthread_mutex_destroy(&ctx.state_mutex);
            return 1;
        }
        if (pthread_create(&prod_tid, NULL, producer_thread_fn, &ctx) != 0) {
            fprintf(stderr, "ERROR: failed to create producer thread\n");
            audio_queue_abort(&ctx.queue);
            pthread_join(cons_tid, NULL);
            audio_queue_destroy(&ctx.queue);
#ifdef AUDIO_DIAG_ENABLE_KWS
            audio_kws_destroy(ctx.kws);
#endif
            audio_source_close(&ctx.src);
            pthread_mutex_destroy(&ctx.state_mutex);
            return 1;
        }

        /* Deterministic shutdown order: producer exits & closes queue -> consumer drains -> join both */
        pthread_join(prod_tid, NULL);
        pthread_join(cons_tid, NULL);

        audio_queue_get_stats(&ctx.queue, &qstats);
        audio_queue_destroy(&ctx.queue);
    }

    audio_source_close(&ctx.src);
    pthread_mutex_destroy(&ctx.state_mutex);

    memset(&report, 0, sizeof(report));
    report.backend = cfg.use_file_backend ? "file" : "alsa";
    report.threading_mode = cfg.single_thread ? "single-thread" : "dual-thread";
    report.source_desc = src_desc;
    report.output_wav = cfg.out_wav;
    report.full_policy = cfg.single_thread ? "none" : policy_to_string(cfg.full_policy);
    report.fmt = cfg.fmt;
    report.queue_capacity = cfg.single_thread ? 0u : cfg.queue_capacity;
    report.slow_write_ms = cfg.slow_write_ms;
    report.pace_realtime = cfg.use_file_backend ? cfg.pace_realtime : 1;
    report.duration_ms = monotonic_now_ms() - t_start;

    report.input_blocks = ctx.prod_input_blocks;
    report.input_frames = ctx.prod_input_frames;
    report.written_blocks = ctx.cons_written_blocks;
    report.written_frames = ctx.wav.frames_written;
    report.written_bytes = ctx.wav.bytes_written;

    report.app_dropped_blocks = qstats.dropped_blocks;
    report.app_dropped_frames = qstats.dropped_frames;
    report.discarded_on_abort_blocks = qstats.discarded_on_abort_blocks + ctx.cons_failed_blocks;
    report.discarded_on_abort_frames = qstats.discarded_on_abort_frames + ctx.cons_failed_frames;
    report.queue_blocked_pushes = qstats.blocked_pushes;
    report.queue_peak_depth = qstats.peak_depth;

    report.device_xruns = ctx.src.device_xruns;
    report.device_read_errors = ctx.src.device_read_errors;
    report.last_device_errno = ctx.src.last_errno;

    report.file_write_errors = ctx.cons_file_errors;
    report.last_file_errno = ctx.cons_last_file_errno;
    report.max_write_ms = ctx.cons_max_write_ms;

#ifdef AUDIO_DIAG_ENABLE_KWS
    if (ctx.kws != NULL) {
        audio_kws_stats_t kst;
        audio_kws_get_stats(ctx.kws, &kst);
        report.kws_enabled = 1;
        report.kws_model = cfg.kws_model;
        report.kws_stride_ms = cfg.kws_stride_ms;
        report.kws_repeat = cfg.kws_repeat;
        report.kws_inferences = kst.inferences;
        report.kws_keyword_hits = kst.keyword_hits;
        report.kws_errors = kst.errors;
        report.kws_avg_infer_ms = kst.avg_infer_ms;
        report.kws_p95_infer_ms = kst.p95_infer_ms;
        report.kws_max_infer_ms = kst.max_infer_ms;
        audio_kws_destroy(ctx.kws);
        ctx.kws = NULL;
    }
#endif

    if (ctx.cons_file_errors > 0u) {
        report.exit_reason = "write_error";
        exit_code = 3;
    } else if (ctx.prod_device_error) {
        report.exit_reason = "device_error";
        exit_code = 2;
    } else if (g_sigint_received != 0) {
        report.exit_reason = "sigint";
        exit_code = 0;
    } else if (ctx.prod_hit_duration) {
        report.exit_reason = "duration_reached";
        exit_code = 0;
    } else if (ctx.prod_hit_eof) {
        report.exit_reason = "eof";
        exit_code = 0;
    } else {
        report.exit_reason = "normal";
        exit_code = 0;
    }

    audio_diag_print_summary(stdout, &report);

    if (cfg.csv_path != NULL) {
        if (audio_diag_write_csv(cfg.csv_path, &report, cfg.csv_append) != 0) {
            fprintf(stderr, "ERROR: failed to write CSV report '%s': %s\n",
                    cfg.csv_path, strerror(errno));
            if (exit_code == 0) {
                exit_code = 3;
            }
        }
    }

    return exit_code;
}
