#include "pipeline_sinks.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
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
        (void)wav_writer_close(&writer_);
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
    const size_t total_bytes = static_cast<size_t>(frames) * bpf;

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

    if (!encode_audio_packet(hdr, pcm, total_bytes, pkt_buf_)) {
        ++net_dropped_packets_;
        return true; // Non-fatal to capture pipeline
    }

    ssize_t n = ::send(sock_fd_, pkt_buf_.data(), pkt_buf_.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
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
        (void)::send(sock_fd_, pkt_buf_.data(), pkt_buf_.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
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
    path_created_ = true;
    if (::listen(fd, 16) < 0) {
        int e = errno;
        ::close(fd);
        if (err_out) *err_out = std::string("unix listen failed: ") + std::strerror(e);
        return false;
    }
    listen_fd_ = fd;
    sock_path_ = socket_path;
    status_cb_ = std::move(status_cb);
    return true;
}

void IpcEventBus::poll_once() {
    if (listen_fd_ < 0) return;

    // 1. Accept any newly connecting IPC clients without blocking
    for (;;) {
        int cfd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) break;
        clients_.push_back(cfd);
    }

    // 2. Service non-blocking STATUS commands or prune disconnected clients
    std::vector<int> alive;
    alive.reserve(clients_.size());
    for (int cfd : clients_) {
        char buf[128];
        ssize_t n = ::recv(cfd, buf, sizeof(buf) - 1, MSG_DONTWAIT);
        if (n == 0) {
            ::close(cfd);
            continue;
        }
        if (n > 0) {
            buf[n] = '\0';
            std::string cmd(buf);
            if (cmd.find("STATUS") != std::string::npos && status_cb_) {
                std::string reply = status_cb_() + "\n";
                (void)::send(cfd, reply.data(), reply.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
                ++status_queries_served_;
            }
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            ::close(cfd);
            continue;
        }
        alive.push_back(cfd);
    }
    clients_.swap(alive);
}

void IpcEventBus::broadcast_event(const std::string &json_line) {
    if (listen_fd_ < 0) return;
    poll_once();
    std::string wire = json_line;
    if (wire.empty() || wire.back() != '\n') wire.push_back('\n');

    std::vector<int> alive;
    alive.reserve(clients_.size());
    for (int cfd : clients_) {
        ssize_t n = ::send(cfd, wire.data(), wire.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            ::close(cfd);
            continue;
        }
        alive.push_back(cfd);
    }
    clients_.swap(alive);
    ++events_published_;
}

void IpcEventBus::stop() {
    for (int cfd : clients_) {
        ::close(cfd);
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
}

} // namespace audio_svc
