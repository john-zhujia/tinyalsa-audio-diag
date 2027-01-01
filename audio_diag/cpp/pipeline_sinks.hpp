#pragma once

#include "audio_stream_proto.hpp"
#include "latency_profiler.hpp"
#include "../audio_format.h"
#include "../wav_writer.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>

namespace audio_svc {

/**
 * Strategy pattern: pluggable real-time audio consumer sink interface.
 */
class IAudioSink {
public:
    virtual ~IAudioSink() = default;
    virtual const char *name() const noexcept = 0;
    virtual bool consume(const uint8_t *pcm,
                         uint32_t frames,
                         uint64_t seq,
                         int64_t capture_ts_us,
                         const audio_format_t &fmt) = 0;
    virtual void finish() {}
};

/**
 * RAII WAV file sink wrapping pure-C wav_writer_t (explicit little-endian 44B header patching).
 */
class WavFileSink final : public IAudioSink {
public:
    WavFileSink() = default;
    ~WavFileSink() override { finish(); }

    WavFileSink(const WavFileSink &) = delete;
    WavFileSink &operator=(const WavFileSink &) = delete;

    bool open(const std::string &path, const audio_format_t &fmt, std::string *err_out = nullptr);
    const char *name() const noexcept override { return "wav-file"; }
    bool consume(const uint8_t *pcm,
                 uint32_t frames,
                 uint64_t seq,
                 int64_t capture_ts_us,
                 const audio_format_t &fmt) override;
    void finish() override;

    uint64_t frames_written() const noexcept { return writer_.frames_written; }
    uint64_t bytes_written() const noexcept { return writer_.bytes_written; }
    uint64_t write_errors() const noexcept { return write_errors_; }
    int last_errno() const noexcept { return writer_.last_errno; }

private:
    wav_writer_t writer_ {};
    bool open_ = false;
    uint64_t write_errors_ = 0;
};

/**
 * Non-blocking UDP real-time audio streaming sink using our 28B big-endian private packet protocol.
 * Isolates network backpressure (EAGAIN/ENOBUFS) into net_dropped_packets (4th error layer)
 * so network stalls NEVER block audio capture or trigger ALSA XRUN.
 */
class UdpAudioStreamSink final : public IAudioSink {
public:
    UdpAudioStreamSink() = default;
    ~UdpAudioStreamSink() override { finish(); }

    UdpAudioStreamSink(const UdpAudioStreamSink &) = delete;
    UdpAudioStreamSink &operator=(const UdpAudioStreamSink &) = delete;

    bool open(const std::string &dest_ip, uint16_t dest_port, std::string *err_out = nullptr);
    const char *name() const noexcept override { return "udp-stream"; }
    bool consume(const uint8_t *pcm,
                 uint32_t frames,
                 uint64_t seq,
                 int64_t capture_ts_us,
                 const audio_format_t &fmt) override;
    void send_eos(uint64_t seq, const audio_format_t &fmt);
    void finish() override;

    uint64_t packets_sent() const noexcept { return packets_sent_; }
    uint64_t bytes_sent() const noexcept { return bytes_sent_; }
    uint64_t net_dropped_packets() const noexcept { return net_dropped_packets_; }

private:
    int sock_fd_ = -1;
    std::vector<uint8_t> pkt_buf_;
    uint64_t packets_sent_ = 0;
    uint64_t bytes_sent_ = 0;
    uint64_t net_dropped_packets_ = 0;
};

/**
 * Lightweight Unix Domain Socket IPC event & telemetry bus.
 * - Broadcasts JSON lines (e.g. real-time KWS wake-up events, anomaly alerts) to connected subscribers
 * - Answers on-demand "STATUS" queries from control clients with a live JSON health/profiling snapshot
 */
class IpcEventBus {
public:
    using StatusProvider = std::function<std::string()>;

    IpcEventBus() = default;
    ~IpcEventBus();

    IpcEventBus(const IpcEventBus &) = delete;
    IpcEventBus &operator=(const IpcEventBus &) = delete;

    bool start(const std::string &socket_path,
               StatusProvider status_cb,
               std::string *err_out = nullptr);

    /** Non-blocking poll tick: accepts pending subscribers and serves STATUS queries. */
    void poll_once();

    /** Broadcasts one JSON event line (trailing '\n' added automatically) to all subscribers. */
    void broadcast_event(const std::string &json_line);

    void stop();

    uint64_t events_published() const noexcept { return events_published_; }
    uint64_t status_queries_served() const noexcept { return status_queries_served_; }
    uint64_t ipc_slow_drops() const noexcept { return ipc_slow_drops_; }
    size_t subscriber_count() const noexcept { return clients_.size(); }

private:
    struct ScopedFd {
        int fd = -1;
        ScopedFd() noexcept = default;
        explicit ScopedFd(int raw) noexcept : fd(raw) {}
        ~ScopedFd() noexcept { reset(); }
        ScopedFd(const ScopedFd &) = delete;
        ScopedFd &operator=(const ScopedFd &) = delete;
        ScopedFd(ScopedFd &&o) noexcept : fd(o.fd) { o.fd = -1; }
        ScopedFd &operator=(ScopedFd &&o) noexcept {
            if (this != &o) {
                reset();
                fd = o.fd;
                o.fd = -1;
            }
            return *this;
        }
        void reset(int nfd = -1) noexcept {
            if (fd == nfd) return;
            if (fd >= 0) ::close(fd);
            fd = nfd;
        }
        int get() const noexcept { return fd; }
    };

    struct IpcSession {
        ScopedFd fd;
        std::string rx_buf;
        std::deque<std::string> tx_queue;
        size_t tx_offset = 0;
    };

    bool flush_session(IpcSession &sess);
    void enqueue_line(IpcSession &sess, std::string line);

    std::string sock_path_;
    std::string lock_path_;
    int lock_fd_ = -1;
    int listen_fd_ = -1;
    bool path_created_ = false;
    StatusProvider status_cb_;
    std::vector<IpcSession> clients_;
    uint64_t events_published_ = 0;
    uint64_t status_queries_served_ = 0;
    uint64_t ipc_slow_drops_ = 0;
    uint64_t ipc_clients_rejected_ = 0;
};

} // namespace audio_svc
