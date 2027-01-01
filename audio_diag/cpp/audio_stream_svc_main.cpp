#include "audio_stream_proto.hpp"
#include "latency_profiler.hpp"
#include "pipeline_sinks.hpp"

#include "../audio_queue.h"
#include "../audio_source.h"
#ifdef AUDIO_DIAG_ENABLE_KWS
#include "../audio_kws.h"
#endif

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

static_assert(std::atomic<int>::is_always_lock_free, "atomic<int> must be lock-free for signal handler");
std::atomic<int> g_stop_sig {0};

void handle_signal(int signo) {
    g_stop_sig.store(signo, std::memory_order_relaxed);
}

struct StopCtx {
    std::atomic<bool> *stop_flag = nullptr;
    int64_t deadline_ms = 0; // 0 = no duration limit
};

int stop_check_cb(void *ctx) {
    auto *sc = static_cast<StopCtx *>(ctx);
    if (g_stop_sig.load(std::memory_order_relaxed) != 0) return 1;
    if (sc && sc->stop_flag && sc->stop_flag->load(std::memory_order_relaxed)) return 1;
    if (sc && sc->deadline_ms > 0 && audio_svc::monotonic_now_ms() >= sc->deadline_ms) return 1;
    return 0;
}

bool parse_i64_range(const char *s, int64_t lo, int64_t hi, int64_t *out) {
    if (!s || *s == '\0') return false;
    errno = 0;
    char *end = nullptr;
    long long v = std::strtoll(s, &end, 10);
    if (errno == ERANGE || end == s || *end != '\0') return false;
    if (v < lo || v > hi) return false;
    *out = static_cast<int64_t>(v);
    return true;
}

bool parse_f32_range(const char *s, float lo, float hi, float *out) {
    if (!s || *s == '\0') return false;
    errno = 0;
    char *end = nullptr;
    float v = std::strtof(s, &end);
    if (errno == ERANGE || end == s || *end != '\0') return false;
    if (v < lo || v > hi) return false;
    *out = v;
    return true;
}

void print_usage(const char *prog) {
    std::cerr << "Usage: " << prog << " [options]\n"
              << "  --backend <alsa|file>       Input backend (default: file)\n"
              << "  --card <n> --device <n>     ALSA card/device (default: 1, 0)\n"
              << "  --in-file <path>            Raw PCM file for file backend\n"
              << "  --pace-realtime             Pace file backend on CLOCK_MONOTONIC\n"
              << "  --rate <Hz> --channels <n> --bits <16|32> --period-frames <n> --period-count <n>\n"
              << "  --duration-ms <ms>          Max capture duration ms (default: 0=EOF/SIGINT)\n"
              << "  --queue-cap <n>             Zero-copy bounded queue capacity (default: 8)\n"
              << "  --full-policy <drop-newest|drop-oldest|block>\n"
              << "  --out-wav <path>            Optional WAV output sink\n"
              << "  --udp-dest <ip:port>        Optional UDP private-protocol audio stream sink\n"
              << "  --ipc-sock <path>           Optional Unix Domain Socket IPC event & STATUS bus\n"
              << "  --kws-model <onnx>          Optional ONNX Runtime INT8/FP32 KWS model\n"
              << "  --kws-stride-ms <ms>        KWS stride ms (default: 100)\n"
              << "  --kws-threshold <f>         KWS hit probability threshold (default: 0.65)\n"
              << "  --report <path>             Write final JSON telemetry & profiling report\n";
}

bool parse_ip_port(const std::string &spec, std::string &ip, uint16_t &port) {
    auto pos = spec.rfind(':');
    if (pos == std::string::npos || pos == 0 || pos + 1 >= spec.size()) return false;
    ip = spec.substr(0, pos);
    int64_t p = 0;
    if (!parse_i64_range(spec.substr(pos + 1).c_str(), 1, 65535, &p)) return false;
    port = static_cast<uint16_t>(p);
    return true;
}

std::string format_summary_json(const audio_svc::LatencySummary &s) {
    std::ostringstream o;
    o << std::fixed << std::setprecision(1)
      << "{\"count\":" << s.count
      << ",\"avg_us\":" << s.avg_us
      << ",\"p50_us\":" << s.p50_us
      << ",\"p95_us\":" << s.p95_us
      << ",\"p99_us\":" << s.p99_us
      << ",\"max_us\":" << s.max_us << "}";
    return o.str();
}

} // namespace

int main(int argc, char **argv) {
    std::string backend = "file";
    unsigned int card = 1, device = 0;
    std::string in_file;
    bool pace_realtime = false;

    audio_format_t fmt {};
    fmt.sample_rate = 16000;
    fmt.channels = 1;
    fmt.bits_per_sample = 16;
    fmt.period_frames = 320;
    fmt.period_count = 4;

    int64_t duration_ms = 0;
    uint32_t queue_cap = 8;
    audio_queue_policy_t policy = QUEUE_FULL_DROP_NEWEST;
    std::string policy_str = "drop-newest";
    std::string out_wav;
    std::string udp_dest;
    std::string ipc_sock;
    std::string kws_model;
    uint32_t kws_stride_ms = 100;
    float kws_threshold = 0.65f;
    std::string report_path;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const char *flag) -> const char * {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << flag << "\n";
                std::exit(1);
            }
            return argv[++i];
        };
        auto need_i64 = [&](const char *flag, int64_t lo, int64_t hi) -> int64_t {
            const char *raw = need(flag);
            int64_t v = 0;
            if (!parse_i64_range(raw, lo, hi, &v)) {
                std::cerr << "Invalid value for " << flag << ": '" << raw
                          << "' (expected " << lo << ".." << hi << ")\n";
                std::exit(1);
            }
            return v;
        };
        if (a == "-h" || a == "--help") { print_usage(argv[0]); return 0; }
        else if (a == "--backend") {
            backend = need("--backend");
            if (backend != "alsa" && backend != "file") {
                std::cerr << "Invalid --backend: '" << backend << "' (expected alsa|file)\n";
                return 1;
            }
        }
        else if (a == "--card") card = static_cast<unsigned int>(need_i64("--card", 0, 1024));
        else if (a == "--device") device = static_cast<unsigned int>(need_i64("--device", 0, 1024));
        else if (a == "--in-file") in_file = need("--in-file");
        else if (a == "--pace-realtime") pace_realtime = true;
        else if (a == "--rate") fmt.sample_rate = static_cast<uint32_t>(need_i64("--rate", 8000, 192000));
        else if (a == "--channels") fmt.channels = static_cast<uint16_t>(need_i64("--channels", 1, 8));
        else if (a == "--bits") {
            fmt.bits_per_sample = static_cast<uint16_t>(need_i64("--bits", 16, 32));
            if (fmt.bits_per_sample != 16u && fmt.bits_per_sample != 32u) {
                std::cerr << "Invalid --bits: " << fmt.bits_per_sample << " (expected 16|32)\n";
                return 1;
            }
        }
        else if (a == "--period-frames") fmt.period_frames = static_cast<uint32_t>(need_i64("--period-frames", 16, 65535));
        else if (a == "--period-count") fmt.period_count = static_cast<uint32_t>(need_i64("--period-count", 2, 32));
        else if (a == "--duration-ms") duration_ms = need_i64("--duration-ms", 0, 86400000);
        else if (a == "--queue-cap") queue_cap = static_cast<uint32_t>(need_i64("--queue-cap", 1, 4096));
        else if (a == "--full-policy") {
            policy_str = need("--full-policy");
            if (policy_str == "drop-oldest") policy = QUEUE_FULL_DROP_OLDEST;
            else if (policy_str == "block") policy = QUEUE_FULL_BLOCK;
            else if (policy_str == "drop-newest") policy = QUEUE_FULL_DROP_NEWEST;
            else {
                std::cerr << "Invalid --full-policy: '" << policy_str
                          << "' (expected drop-newest|drop-oldest|block)\n";
                return 1;
            }
        }
        else if (a == "--out-wav") out_wav = need("--out-wav");
        else if (a == "--udp-dest") udp_dest = need("--udp-dest");
        else if (a == "--ipc-sock") ipc_sock = need("--ipc-sock");
        else if (a == "--kws-model") kws_model = need("--kws-model");
        else if (a == "--kws-stride-ms") kws_stride_ms = static_cast<uint32_t>(need_i64("--kws-stride-ms", 20, 1000));
        else if (a == "--kws-threshold") {
            const char *raw = need("--kws-threshold");
            if (!parse_f32_range(raw, 0.0f, 1.0f, &kws_threshold)) {
                std::cerr << "Invalid --kws-threshold: '" << raw << "' (expected 0.0..1.0)\n";
                return 1;
            }
        }
        else if (a == "--report") report_path = need("--report");
        else { std::cerr << "Unknown option: " << a << "\n"; return 1; }
    }

    if (audio_format_validate(&fmt) != 0) {
        std::cerr << "Invalid audio format parameters\n";
        return 1;
    }
    if (!udp_dest.empty() && audio_block_bytes(&fmt) > audio_svc::kStreamMaxPayload) {
        std::cerr << "Audio block size (" << audio_block_bytes(&fmt)
                  << " B) exceeds UDP protocol max payload (" << audio_svc::kStreamMaxPayload << " B)\n";
        return 1;
    }

    struct sigaction sa {};
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART; // Prevent clean SIGINT/SIGTERM from turning fwrite/fread into fake I/O error
    (void)::sigaction(SIGINT, &sa, nullptr);
    (void)::sigaction(SIGTERM, &sa, nullptr);
    (void)::signal(SIGPIPE, SIG_IGN);

    // 1. Open pure-C audio_source_t (ALSA hardware or monotonic-paced PCM file)
    audio_source_t src {};
    if (backend == "alsa") {
        if (audio_source_open_alsa(&src, card, device, &fmt) != 0) {
            std::cerr << "ALSA open failed: " << src.last_error_msg << "\n";
            return 2;
        }
    } else {
        if (in_file.empty() || audio_source_open_file(&src, in_file.c_str(), &fmt, pace_realtime ? 1 : 0) != 0) {
            std::cerr << "File source open failed: " << src.last_error_msg << "\n";
            return 2;
        }
    }

    // 2. Initialize pure-C zero-copy bounded queue (capacity + 2 preallocated blocks)
    audio_queue_t queue {};
    if (audio_queue_init(&queue, queue_cap, audio_block_bytes(&fmt), policy) != 0) {
        std::cerr << "audio_queue_init failed\n";
        audio_source_close(&src);
        return 2;
    }

    // 3. Configure C++17 pluggable Sink pipeline (Strategy pattern)
    std::unique_ptr<audio_svc::WavFileSink> wav_sink;
    std::unique_ptr<audio_svc::UdpAudioStreamSink> udp_sink;
    std::vector<audio_svc::IAudioSink *> sinks;
    std::string err;

    if (!out_wav.empty()) {
        wav_sink = std::make_unique<audio_svc::WavFileSink>();
        if (!wav_sink->open(out_wav, fmt, &err)) {
            std::cerr << err << "\n";
            audio_queue_destroy(&queue);
            audio_source_close(&src);
            return 3;
        }
        sinks.push_back(wav_sink.get());
    }
    if (!udp_dest.empty()) {
        std::string ip;
        uint16_t port = 0;
        if (!parse_ip_port(udp_dest, ip, port)) {
            std::cerr << "Invalid --udp-dest (expected ip:port): " << udp_dest << "\n";
            audio_queue_destroy(&queue);
            audio_source_close(&src);
            return 1;
        }
        udp_sink = std::make_unique<audio_svc::UdpAudioStreamSink>();
        if (!udp_sink->open(ip, port, &err)) {
            std::cerr << err << "\n";
            audio_queue_destroy(&queue);
            audio_source_close(&src);
            return 3;
        }
        sinks.push_back(udp_sink.get());
    }

    // 4. Optional v2 ONNX Runtime C API KWS engine
#ifdef AUDIO_DIAG_ENABLE_KWS
    audio_kws_t *kws = nullptr;
    if (!kws_model.empty()) {
        char kerr[256] = {};
        kws = audio_kws_create(kws_model.c_str(), &fmt, kws_stride_ms, kws_threshold, 1, 1, 0, kerr, sizeof(kerr));
        if (!kws) {
            std::cerr << "audio_kws_create failed: " << kerr << "\n";
            audio_queue_destroy(&queue);
            audio_source_close(&src);
            return 3;
        }
    }
#else
    (void)kws_stride_ms;
    (void)kws_threshold;
    if (!kws_model.empty()) {
        std::cerr << "WARNING: binary built without AUDIO_DIAG_ENABLE_KWS; ignoring --kws-model\n";
    }
#endif

    audio_svc::PipelineProfiler profiler;
    std::atomic<bool> stop_flag {false};
    std::atomic<uint64_t> input_blocks {0};
    std::atomic<uint64_t> input_frames {0};
    std::atomic<uint64_t> consumed_blocks {0};
    std::atomic<uint64_t> consumed_frames {0};
    std::atomic<uint64_t> device_xruns_atomic {0};
    std::atomic<uint64_t> device_errs_atomic {0};
    std::mutex exit_reason_mu;
    std::string exit_reason = "completed";
    bool exit_reason_fatal = false;
    auto set_exit_reason = [&](const char *r, bool is_fatal = false) {
        std::lock_guard<std::mutex> lk(exit_reason_mu);
        if (exit_reason_fatal && !is_fatal) return; // Never let normal stop overwrite fatal error
        exit_reason = r;
        if (is_fatal) exit_reason_fatal = true;
    };
    auto get_exit_reason = [&]() -> std::string {
        std::lock_guard<std::mutex> lk(exit_reason_mu);
        return exit_reason;
    };
    auto is_exit_fatal = [&]() -> bool {
        std::lock_guard<std::mutex> lk(exit_reason_mu);
        return exit_reason_fatal;
    };

    auto build_json = [&]() -> std::string {
        audio_queue_stats_t qs {};
        audio_queue_get_stats(&queue, &qs);
        uint64_t file_errs = wav_sink ? wav_sink->write_errors() : 0;
        uint64_t udp_pkts = udp_sink ? udp_sink->packets_sent() : 0;
        uint64_t udp_drops = udp_sink ? udp_sink->net_dropped_packets() : 0;

        bool kws_active = false;
        uint64_t kws_infs = 0, kws_hits = 0;
        double kws_avg_ms = 0.0, kws_p95_ms = 0.0, kws_max_ms = 0.0;
#ifdef AUDIO_DIAG_ENABLE_KWS
        if (kws) {
            kws_active = true;
            audio_kws_stats_t ks {};
            audio_kws_get_stats(kws, &ks);
            kws_infs = ks.inferences;
            kws_hits = ks.keyword_hits;
            kws_avg_ms = ks.avg_infer_ms;
            kws_p95_ms = ks.p95_infer_ms;
            kws_max_ms = ks.max_infer_ms;
        }
#endif

        const bool ok_status = !is_exit_fatal() && (file_errs == 0);
        std::ostringstream o;
        o << std::fixed << std::setprecision(3)
          << "{"
          << "\"ok\":" << (ok_status ? "true" : "false") << ","
          << "\"backend\":\"" << backend << "\","
          << "\"exit_reason\":\"" << get_exit_reason() << "\","
          << "\"rss_kb\":" << audio_svc::read_vm_rss_kb() << ","
          << "\"rate\":" << fmt.sample_rate << ","
          << "\"channels\":" << fmt.channels << ","
          << "\"bits\":" << fmt.bits_per_sample << ","
          << "\"period_frames\":" << fmt.period_frames << ","
          << "\"queue_cap\":" << queue_cap << ","
          << "\"full_policy\":\"" << policy_str << "\","
          << "\"input_blocks\":" << input_blocks.load() << ","
          << "\"input_frames\":" << input_frames.load() << ","
          << "\"consumed_blocks\":" << consumed_blocks.load() << ","
          << "\"consumed_frames\":" << consumed_frames.load() << ","
          << "\"errors\":{"
          << "\"device_xruns\":" << device_xruns_atomic.load() << ","
          << "\"device_read_errors\":" << device_errs_atomic.load() << ","
          << "\"app_dropped_blocks\":" << qs.dropped_blocks << ","
          << "\"app_dropped_frames\":" << qs.dropped_frames << ","
          << "\"net_dropped_packets\":" << udp_drops << ","
          << "\"file_write_errors\":" << file_errs
          << "},"
          << "\"queue_peak_depth\":" << qs.peak_depth << ","
          << "\"udp_packets_sent\":" << udp_pkts << ","
          << "\"kws\":{"
          << "\"enabled\":" << (kws_active ? "true" : "false") << ","
          << "\"inferences\":" << kws_infs << ","
          << "\"keyword_hits\":" << kws_hits << ","
          << "\"avg_infer_ms\":" << kws_avg_ms << ","
          << "\"p95_infer_ms\":" << kws_p95_ms << ","
          << "\"max_infer_ms\":" << kws_max_ms
          << "},"
          << "\"profiling\":{"
          << "\"capture_jitter\":" << format_summary_json(profiler.capture_jitter_us.summarize()) << ","
          << "\"queue_wait\":" << format_summary_json(profiler.queue_wait_us.summarize()) << ","
          << "\"sink_exec\":" << format_summary_json(profiler.sink_exec_us.summarize()) << ","
          << "\"io_e2e\":" << format_summary_json(profiler.io_e2e_us.summarize()) << ","
          << "\"e2e\":" << format_summary_json(profiler.e2e_us.summarize())
          << "}"
          << "}";
        return o.str();
    };

    // 5. Optional Unix Domain Socket IPC event & STATUS bus
    audio_svc::IpcEventBus ipc_bus;
    if (!ipc_sock.empty()) {
        if (!ipc_bus.start(ipc_sock, build_json, &err)) {
            std::cerr << err << "\n";
#ifdef AUDIO_DIAG_ENABLE_KWS
            if (kws) audio_kws_destroy(kws);
#endif
            audio_queue_destroy(&queue);
            audio_source_close(&src);
            return 3;
        }
    }

    std::cout << "[audio-stream-svc] READY backend=" << backend
              << " rate=" << fmt.sample_rate
              << " ch=" << fmt.channels
              << " udp=" << (udp_dest.empty() ? "off" : udp_dest)
              << " ipc=" << (ipc_sock.empty() ? "off" : ipc_sock)
              << " kws=" << (kws_model.empty() ? "off" : kws_model)
              << std::endl;

    const int64_t expected_period_us =
        (static_cast<int64_t>(fmt.period_frames) * 1000000LL) / static_cast<int64_t>(fmt.sample_rate);
    const int64_t start_ms = audio_svc::monotonic_now_ms();
    StopCtx stop_ctx {&stop_flag, (duration_ms > 0) ? (start_ms + duration_ms) : 0};

    // 6. Producer thread: captures from ALSA/file into preallocated zero-copy pool & tracks jitter
    std::thread producer([&]() {
        uint64_t seq = 0;
        int64_t prev_cap_us = -1;
        for (;;) {
            int sig = g_stop_sig.load(std::memory_order_relaxed);
            if (sig != 0) {
                set_exit_reason(sig == SIGTERM ? "sigterm" : "sigint");
                break;
            }
            if (stop_flag.load(std::memory_order_relaxed)) {
                break;
            }
            if (stop_ctx.deadline_ms > 0 && audio_svc::monotonic_now_ms() >= stop_ctx.deadline_ms) {
                set_exit_reason("duration_reached");
                break;
            }

            audio_block_t *blk = audio_queue_acquire(&queue);
            if (!blk) break;

            uint32_t got_frames = 0;
            int rc = audio_source_read(&src, blk->data, fmt.period_frames, &got_frames, stop_check_cb, &stop_ctx);
            device_xruns_atomic.store(src.device_xruns, std::memory_order_relaxed);
            device_errs_atomic.store(src.device_read_errors, std::memory_order_relaxed);

            if (rc == AUDIO_READ_XRUN) {
                audio_queue_release(&queue, blk);
                continue;
            }
            if (rc == AUDIO_READ_EOF) {
                audio_queue_release(&queue, blk);
                set_exit_reason("eof");
                break;
            }
            if (rc == AUDIO_READ_STOP) {
                audio_queue_release(&queue, blk);
                int s = g_stop_sig.load(std::memory_order_relaxed);
                if (s != 0) {
                    set_exit_reason(s == SIGTERM ? "sigterm" : "sigint");
                } else if (stop_ctx.deadline_ms > 0 && audio_svc::monotonic_now_ms() >= stop_ctx.deadline_ms) {
                    set_exit_reason("duration_reached");
                }
                break;
            }
            if (rc != AUDIO_READ_OK || got_frames == 0) {
                audio_queue_release(&queue, blk);
                set_exit_reason("device_error", /*is_fatal=*/true);
                break;
            }

            int64_t cap_us = audio_svc::monotonic_now_us();
            if (prev_cap_us >= 0) {
                int64_t dt_us = cap_us - prev_cap_us;
                int64_t jitter = dt_us >= expected_period_us ? (dt_us - expected_period_us)
                                                             : (expected_period_us - dt_us);
                profiler.capture_jitter_us.record(jitter);
            }
            prev_cap_us = cap_us;

            blk->frames = got_frames;
            blk->seq = seq++;
            // Store microsecond monotonic timestamp for fine-grained profiling
            blk->capture_ts_ms = cap_us;

            input_blocks.fetch_add(1, std::memory_order_relaxed);
            input_frames.fetch_add(got_frames, std::memory_order_relaxed);

            int prc = audio_queue_push(&queue, blk, stop_check_cb, &stop_ctx);
            if (prc == AUDIO_Q_STOPPED) {
                int s = g_stop_sig.load(std::memory_order_relaxed);
                if (s != 0) {
                    set_exit_reason(s == SIGTERM ? "sigterm" : "sigint");
                } else if (stop_ctx.deadline_ms > 0 && audio_svc::monotonic_now_ms() >= stop_ctx.deadline_ms) {
                    set_exit_reason("duration_reached");
                }
                break;
            }
            if (prc == AUDIO_Q_ABORTED || prc == AUDIO_Q_CLOSED) {
                break;
            }
        }
        audio_queue_close(&queue);
    });

    // Exception-safe RAII thread guard: guarantees producer is ALWAYS joined before queue teardown
    struct ScopedProducerJoiner {
        std::thread &t;
        std::atomic<bool> &flag;
        audio_queue_t *q;
        ~ScopedProducerJoiner() {
            if (t.joinable()) {
                flag.store(true, std::memory_order_relaxed);
                audio_queue_abort(q);
                t.join();
            }
        }
    } producer_guard {producer, stop_flag, &queue};

    // 7. Consumer loop (on main thread): bounded-timeout pop keeps IPC bus responsive even on empty queue
#ifdef AUDIO_DIAG_ENABLE_KWS
    uint64_t prev_kws_hits = 0;
#endif
    uint64_t last_seq = 0;
    for (;;) {
        ipc_bus.poll_once();
        audio_block_t *blk = nullptr;
        int rc = audio_queue_pop_timed(&queue, &blk, 25L);
        if (rc == AUDIO_Q_TIMEOUT) {
            continue;
        }
        if (rc != AUDIO_Q_OK || !blk) {
            break;
        }

        int64_t pop_us = audio_svc::monotonic_now_us();
        int64_t cap_us = blk->capture_ts_ms;
        profiler.queue_wait_us.record(pop_us - cap_us);

        bool fatal_sink_err = false;
        for (audio_svc::IAudioSink *s : sinks) {
            if (!s->consume(blk->data, blk->frames, blk->seq, cap_us, fmt)) {
                fatal_sink_err = true;
            }
        }
        int64_t io_done_us = audio_svc::monotonic_now_us();
        profiler.sink_exec_us.record(io_done_us - pop_us);
        profiler.io_e2e_us.record(io_done_us - cap_us);

#ifdef AUDIO_DIAG_ENABLE_KWS
        if (kws && !fatal_sink_err) {
            int n_inf = audio_kws_feed_pcm(kws, blk->data, blk->frames, cap_us / 1000LL);
            if (n_inf > 0) {
                audio_kws_stats_t ks {};
                audio_kws_get_stats(kws, &ks);
                if (ks.keyword_hits > prev_kws_hits) {
                    prev_kws_hits = ks.keyword_hits;
                    std::ostringstream ev;
                    ev << std::fixed << std::setprecision(4)
                       << "{\"event\":\"kws_hit\""
                       << ",\"keyword\":\"" << audio_kws_label_name(ks.last_pred_idx) << "\""
                       << ",\"prob\":" << ks.last_prob
                       << ",\"avg_infer_ms\":" << ks.avg_infer_ms
                       << ",\"ts_ms\":" << (cap_us / 1000LL) << "}";
                    ipc_bus.broadcast_event(ev.str());
                }
            }
        }
#endif

        int64_t done_us = audio_svc::monotonic_now_us();
        profiler.e2e_us.record(done_us - cap_us);

        consumed_blocks.fetch_add(1, std::memory_order_relaxed);
        consumed_frames.fetch_add(blk->frames, std::memory_order_relaxed);
        last_seq = blk->seq + 1;

        audio_queue_release(&queue, blk);

        if (fatal_sink_err) {
            set_exit_reason("write_error", /*is_fatal=*/true);
            stop_flag.store(true, std::memory_order_relaxed);
            audio_queue_abort(&queue);
            break;
        }
    }

    // Strict join order: join producer BEFORE destroying queue or closing sinks!
    if (producer.joinable()) {
        producer.join();
    }

    if (udp_sink) {
        udp_sink->send_eos(last_seq, fmt);
        udp_sink->finish();
    }
    if (wav_sink) {
        wav_sink->finish();
        if (wav_sink->write_errors() > 0) {
            set_exit_reason("write_error", /*is_fatal=*/true);
        }
    }

    std::string final_json = build_json();
    ipc_bus.broadcast_event("{\"event\":\"session_end\",\"summary\":" + final_json + "}");
    ipc_bus.poll_once();
    ipc_bus.stop();

    if (!report_path.empty()) {
        std::ofstream ofs(report_path);
        if (ofs) ofs << final_json << "\n";
    }
    std::cout << "[audio-stream-svc] EXIT " << final_json << std::endl;

#ifdef AUDIO_DIAG_ENABLE_KWS
    if (kws) audio_kws_destroy(kws);
#endif
    audio_queue_destroy(&queue);
    audio_source_close(&src);
    return is_exit_fatal() ? 3 : 0;
}
