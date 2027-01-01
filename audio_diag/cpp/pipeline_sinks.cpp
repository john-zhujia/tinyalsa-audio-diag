#include "pipeline_sinks.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace audio_svc {

/* ==================== WavFileSink ==================== */

bool WavFileSink::open(const std::string &path, const audio_format_t &fmt, std::string *err_out) {
    finish();
    if (wav_writer_open(&writer_, path.c_str(), &fmt) != 0) {
        if (err_out) *err_out = "wav_writer_open failed: " + std::string(std::strerror(writer_.last_errno));
        return false;
    }
    open_ = true;
    return true;
}

bool WavFileSink::consume(const uint8_t *pcm,
                          uint32_t frames,
                          uint64_t /*seq*/,
                          int64_t /*capture_ts_us*/,
                          const audio_format_t & /*fmt*/) {
    if (!open_) return false;
    if (wav_writer_write(&writer_, pcm, frames) != 0) {
        ++write_errors_;
        return false;
    }
    return true;
}

void WavFileSink::finish() {
    if (open_) {
        if (wav_writer_close(&writer_) != 0) {
            ++write_errors_;
        }
        open_ = false;
    }
}

/* ==================== UdpAudioStreamSink ==================== */

bool UdpAudioStreamSink::open(const std::string &dest_ip, uint16_t dest_port, std::string *err_out) {
    finish();
    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        if (err_out) *err_out = std::string("udp socket failed: ") + std::strerror(errno);
        return false;
    }
    struct sockaddr_in dst {};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(dest_port);
    if (::inet_pton(AF_INET, dest_ip.c_str(), &dst.sin_addr) != 1) {
        ::close(fd);
        if (err_out) *err_out = "invalid UDP dest_ip: " + dest_ip;
        return false;
    }
    if (::connect(fd, reinterpret_cast<struct sockaddr *>(&dst), sizeof(dst)) < 0) {
        int e = errno;
        ::close(fd);
        if (err_out) *err_out = std::string("udp connect failed: ") + std::strerror(e);
        return false;
    }
    sock_fd_ = fd;
    pkt_buf_.reserve(8192);
    return true;
}

bool UdpAudioStreamSink::consume(const uint8_t *pcm,
                                 uint32_t frames,
                                 uint64_t seq,
                                 int64_t capture_ts_us,
                                 const audio_format_t &fmt) {
    if (sock_fd_ < 0) return false;
    const uint32_t bpf = audio_bytes_per_frame(&fmt);
    const uint64_t total_bytes = static_cast<uint64_t>(frames) * static_cast<uint64_t>(bpf);
    if (frames > UINT16_MAX || total_bytes > kStreamMaxPayload) {
        ++net_dropped_packets_;
        return true; // Non-fatal to capture pipeline
    }

    AudioPacketHeader hdr {};
    hdr.version = kStreamVersion;
    hdr.flags = 0;
    hdr.seq = static_cast<uint32_t>(seq);
    hdr.capture_ts_us = static_cast<uint64_t>(capture_ts_us >= 0 ? capture_ts_us : 0);
    hdr.sample_rate = fmt.sample_rate;
    hdr.channels = fmt.channels;
    hdr.bits_per_sample = fmt.bits_per_sample;
    hdr.frames = static_cast<uint16_t>(frames);
    hdr.payload_bytes = static_cast<uint16_t>(total_bytes);

    if (!encode_audio_packet(hdr, pcm, static_cast<size_t>(total_bytes), pkt_buf_)) {
        ++net_dropped_packets_;
        return true; // Non-fatal to capture pipeline
    }

    ssize_t n = -1;
    do {
        n = ::send(sock_fd_, pkt_buf_.data(), pkt_buf_.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);

    if (n == static_cast<ssize_t>(pkt_buf_.size())) {
        ++packets_sent_;
        bytes_sent_ += static_cast<uint64_t>(n);
    } else {
        ++net_dropped_packets_;
    }
    return true;
}

void UdpAudioStreamSink::send_eos(uint64_t seq, const audio_format_t &fmt) {
    if (sock_fd_ < 0) return;
    AudioPacketHeader hdr {};
    hdr.version = kStreamVersion;
    hdr.flags = kStreamFlagEos;
    hdr.seq = static_cast<uint32_t>(seq);
    hdr.capture_ts_us = static_cast<uint64_t>(monotonic_now_us());
    hdr.sample_rate = fmt.sample_rate;
    hdr.channels = fmt.channels;
    hdr.bits_per_sample = fmt.bits_per_sample;
    hdr.frames = 0;
    hdr.payload_bytes = 0;
    if (encode_audio_packet(hdr, nullptr, 0, pkt_buf_)) {
        // Send redundant EOS marker (2x) to improve UDP delivery without blocking
        for (int attempt = 0; attempt < 2; ++attempt) {
            ssize_t n = -1;
            do {
                n = ::send(sock_fd_, pkt_buf_.data(), pkt_buf_.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
            } while (n < 0 && errno == EINTR);
        }
    }
}

void UdpAudioStreamSink::finish() {
    if (sock_fd_ >= 0) {
        ::close(sock_fd_);
        sock_fd_ = -1;
    }
}

/* ==================== IpcEventBus ==================== */

IpcEventBus::~IpcEventBus() {
    stop();
}

bool IpcEventBus::start(const std::string &socket_path,
                        StatusProvider status_cb,
                        std::string *err_out) {
    stop();
    if (socket_path.empty() || socket_path.size() >= sizeof(sockaddr_un::sun_path)) {
        if (err_out) *err_out = "invalid IPC socket path";
        return false;
    }
    (void)::signal(SIGPIPE, SIG_IGN);

    // Acquire non-blocking exclusive flock on <socket_path>.lock before unlinking stale socket
    std::string lpath = socket_path + ".lock";
    int lfd = ::open(lpath.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lfd < 0) {
        if (err_out) *err_out = std::string("open ipc lockfile failed: ") + std::strerror(errno);
        return false;
    }
    if (::flock(lfd, LOCK_EX | LOCK_NB) < 0) {
        int e = errno;
        ::close(lfd);
        if (err_out) {
            *err_out = (e == EWOULDBLOCK)
                ? ("another audio-stream-svc instance already owns " + socket_path)
                : (std::string("flock failed: ") + std::strerror(e));
        }
        return false;
    }
    lock_fd_ = lfd;
    lock_path_ = lpath;

    (void)::unlink(socket_path.c_str());

    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        if (err_out) *err_out = std::string("unix socket failed: ") + std::strerror(errno);
        return false;
    }
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, socket_path.c_str(), sizeof(addr.sun_path) - 1);
    if (::bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        int e = errno;
        ::close(fd);
        if (err_out) *err_out = std::string("unix bind failed: ") + std::strerror(e);
        return false;
    }
    sock_path_ = socket_path;
    path_created_ = true;
    (void)::chmod(socket_path.c_str(), 0600);
    if (::listen(fd, 16) < 0) {
        int e = errno;
        ::close(fd);
        (void)::unlink(sock_path_.c_str());
        path_created_ = false;
        sock_path_.clear();
        if (err_out) *err_out = std::string("unix listen failed: ") + std::strerror(e);
        return false;
    }
    listen_fd_ = fd;
    status_cb_ = std::move(status_cb);
    return true;
}

bool IpcEventBus::flush_session(IpcSession &sess) {
    while (!sess.tx_queue.empty()) {
        const std::string &front = sess.tx_queue.front();
        const char *ptr = front.data() + sess.tx_offset;
        size_t rem = front.size() - sess.tx_offset;
        ssize_t n = ::send(sess.fd.get(), ptr, rem, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            sess.tx_offset += static_cast<size_t>(n);
            if (sess.tx_offset >= front.size()) {
                sess.tx_queue.pop_front();
                sess.tx_offset = 0;
            }
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true; // Keep alive, retry next tick
        return false; // Peer disconnected / broken pipe
    }
    return true;
}

void IpcEventBus::enqueue_line(IpcSession &sess, std::string line) {
    constexpr size_t kMaxQueuedLines = 64u;
    if (line.empty() || line.back() != '\n') line.push_back('\n');
    // Preserve partially sent front line if tx_offset > 0; drop oldest complete unsent line on overflow
    if (sess.tx_queue.size() >= kMaxQueuedLines) {
        if (sess.tx_offset > 0 && sess.tx_queue.size() >= 2) {
            sess.tx_queue.erase(sess.tx_queue.begin() + 1);
        } else if (sess.tx_offset == 0) {
            sess.tx_queue.pop_front();
        }
        ++ipc_slow_drops_;
    }
    sess.tx_queue.push_back(std::move(line));
}

void IpcEventBus::poll_once() {
    if (listen_fd_ < 0) return;
    constexpr size_t kMaxIpcClients = 16u;
    constexpr size_t kMaxIpcRxBytes = 4096u;
    constexpr int    kMaxRecvChunksPerTick = 4;

    // 1. Accept any newly connecting IPC clients without blocking (bounded to kMaxIpcClients)
    for (int accepts = 0; accepts < 16; ++accepts) {
        int cfd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) break;
        if (clients_.size() >= kMaxIpcClients) {
            ::close(cfd);
            ++ipc_clients_rejected_;
            continue;
        }
        IpcSession sess;
        sess.fd.reset(cfd);
        clients_.push_back(std::move(sess));
    }

    // 2. Bounded-work non-blocking command servicing so a STATUS flood NEVER starves RT audio!
    std::vector<IpcSession> alive;
    alive.reserve(clients_.size());
    for (auto &sess : clients_) {
        bool keep = true;
        bool peer_eof = false;
        bool served_status_this_tick = false;
        char buf[256];
        for (int iter = 0; iter < kMaxRecvChunksPerTick; ++iter) {
            ssize_t n = ::recv(sess.fd.get(), buf, sizeof(buf), MSG_DONTWAIT);
            if (n > 0) {
                if (sess.rx_buf.size() + static_cast<size_t>(n) > kMaxIpcRxBytes) {
                    keep = false;
                    break;
                }
                sess.rx_buf.append(buf, static_cast<size_t>(n));
                continue;
            }
            if (n == 0) {
                peer_eof = true;
                break;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            keep = false;
            break;
        }
        // Parse newline-delimited commands (even if peer half-closed via SHUT_WR right after sending!)
        while (keep) {
            size_t nl = sess.rx_buf.find('\n');
            if (nl == std::string::npos) break;
            std::string cmd = sess.rx_buf.substr(0, nl);
            sess.rx_buf.erase(0, nl + 1);
            while (!cmd.empty() && (cmd.back() == '\r' || cmd.back() == ' ')) {
                cmd.pop_back();
            }
            if (cmd == "STATUS" && status_cb_) {
                if (!served_status_this_tick) {
                    enqueue_line(sess, status_cb_());
                    ++status_queries_served_;
                    served_status_this_tick = true;
                }
            }
        }
        if (keep && !flush_session(sess)) {
            keep = false;
        }
        if (peer_eof && sess.tx_queue.empty()) {
            keep = false;
        }
        if (keep) {
            alive.push_back(std::move(sess));
        }
        // Dead IpcSession RAII ScopedFd automatically closes on scope exit!
    }
    clients_.swap(alive);
}

void IpcEventBus::broadcast_event(const std::string &json_line) {
    if (listen_fd_ < 0) return;
    poll_once();
    std::vector<IpcSession> alive;
    alive.reserve(clients_.size());
    for (auto &sess : clients_) {
        enqueue_line(sess, json_line);
        if (flush_session(sess)) {
            alive.push_back(std::move(sess));
        }
    }
    clients_.swap(alive);
    ++events_published_;
}

void IpcEventBus::stop() {
    for (auto &sess : clients_) {
        (void)flush_session(sess);
        sess.fd.reset();
    }
    clients_.clear();
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (path_created_ && !sock_path_.empty()) {
        (void)::unlink(sock_path_.c_str());
        path_created_ = false;
    }
    // Unlink lockfile while still holding LOCK_EX to close concurrent restart inode races
    if (!lock_path_.empty()) {
        (void)::unlink(lock_path_.c_str());
        lock_path_.clear();
    }
    if (lock_fd_ >= 0) {
        (void)::flock(lock_fd_, LOCK_UN);
        ::close(lock_fd_);
        lock_fd_ = -1;
    }
}

} // namespace audio_svc
