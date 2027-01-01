#include "audio_stream_proto.hpp"
#include "latency_profiler.hpp"
#include "../wav_writer.h"

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace {

volatile sig_atomic_t g_stop = 0;
void on_sig(int) { g_stop = 1; }

void print_usage(const char *prog) {
    std::cerr << "Usage: " << prog << " --bind <ip> --port <port> [options]\n"
              << "  --bind <ip>           Listen IP (default: 127.0.0.1)\n"
              << "  --port <port>         UDP port, 0=ephemeral (default: 9200)\n"
              << "  --out-wav <path>      Optional WAV file reconstructed from UDP stream\n"
              << "  --no-plc              Disable zero-fill Packet Loss Concealment on seq gaps\n"
              << "  --idle-timeout-ms <n> Stop after idle ms with no packets (default: 2000)\n"
              << "  --report <path>       Write receiver JSON quality report\n";
}

} // namespace

int main(int argc, char **argv) {
    std::string bind_ip = "127.0.0.1";
    uint16_t port = 9200;
    std::string out_wav;
    bool enable_plc = true;
    int idle_timeout_ms = 2000;
    std::string report_path;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const char *flag) -> const char * {
            if (i + 1 >= argc) { std::cerr << "Missing value for " << flag << "\n"; std::exit(1); }
            return argv[++i];
        };
        if (a == "-h" || a == "--help") { print_usage(argv[0]); return 0; }
        else if (a == "--bind") bind_ip = need("--bind");
        else if (a == "--port") port = static_cast<uint16_t>(std::atoi(need("--port")));
        else if (a == "--out-wav") out_wav = need("--out-wav");
        else if (a == "--no-plc") enable_plc = false;
        else if (a == "--idle-timeout-ms") idle_timeout_ms = std::atoi(need("--idle-timeout-ms"));
        else if (a == "--report") report_path = need("--report");
        else { std::cerr << "Unknown option: " << a << "\n"; return 1; }
    }

    struct sigaction sa {};
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    (void)::sigaction(SIGINT, &sa, nullptr);
    (void)::sigaction(SIGTERM, &sa, nullptr);

    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        std::cerr << "socket failed: " << std::strerror(errno) << "\n";
        return 2;
    }
    int opt = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, bind_ip.c_str(), &addr.sin_addr) != 1 ||
        ::bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        std::cerr << "bind failed: " << std::strerror(errno) << "\n";
        ::close(fd);
        return 2;
    }
    socklen_t alen = sizeof(addr);
    uint16_t bound_port = port;
    if (::getsockname(fd, reinterpret_cast<struct sockaddr *>(&addr), &alen) == 0) {
        bound_port = ntohs(addr.sin_port);
    }

    struct timeval tv {};
    tv.tv_sec = 0;
    tv.tv_usec = 100000; // 100 ms receive slices
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::cout << "[audio-stream-recv] READY udp=" << bind_ip << ":" << bound_port << std::endl;

    std::vector<uint8_t> buf(65536);
    wav_writer_t writer {};
    bool wav_open = false;

    bool have_seq = false;
    uint32_t expected_seq = 0;
    uint64_t packets_ok = 0;
    uint64_t packets_bad = 0;
    uint64_t packets_lost = 0;
    uint64_t packets_ooo = 0;
    uint64_t frames_received = 0;
    uint64_t plc_frames_inserted = 0;
    uint32_t nominal_frames_per_pkt = 0;
    uint32_t nominal_bpf = 0;
    std::vector<uint8_t> plc_zeros;
    bool got_eos = false;
    audio_svc::LatencySeries net_latency_us;
    int64_t last_rx_ms = audio_svc::monotonic_now_ms();

    while (!g_stop) {
        ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if ((audio_svc::monotonic_now_ms() - last_rx_ms) >= idle_timeout_ms) {
                    break;
                }
                continue;
            }
            break;
        }
        last_rx_ms = audio_svc::monotonic_now_ms();
        int64_t rx_us = audio_svc::monotonic_now_us();

        audio_svc::AudioPacketHeader hdr {};
        const uint8_t *pcm = nullptr;
        auto st = audio_svc::decode_audio_packet(buf.data(), static_cast<size_t>(n), hdr, &pcm);
        if (st != audio_svc::PacketDecodeStatus::Ok) {
            ++packets_bad;
            continue;
        }

        if (hdr.flags & audio_svc::kStreamFlagEos) {
            got_eos = true;
            // Handle trailing lost packets right before EOS
            if (have_seq && hdr.seq > expected_seq) {
                uint32_t gap = hdr.seq - expected_seq;
                packets_lost += static_cast<uint64_t>(gap);
                if (enable_plc && wav_open && nominal_frames_per_pkt > 0) {
                    uint32_t capped = gap > 50u ? 50u : gap;
                    for (uint32_t g = 0; g < capped; ++g) {
                        (void)wav_writer_write(&writer, plc_zeros.data(), nominal_frames_per_pkt);
                        plc_frames_inserted += nominal_frames_per_pkt;
                    }
                }
            }
            break;
        }

        if (!out_wav.empty() && !wav_open && hdr.frames > 0) {
            audio_format_t fmt {};
            fmt.sample_rate = hdr.sample_rate;
            fmt.channels = hdr.channels;
            fmt.bits_per_sample = hdr.bits_per_sample;
            fmt.period_frames = hdr.frames;
            fmt.period_count = 4;
            if (wav_writer_open(&writer, out_wav.c_str(), &fmt) == 0) {
                wav_open = true;
                nominal_frames_per_pkt = hdr.frames;
                nominal_bpf = audio_bytes_per_frame(&fmt);
                plc_zeros.assign(static_cast<size_t>(nominal_frames_per_pkt) * nominal_bpf, 0u);
            }
        }

        ++packets_ok;
        bool is_ooo = false;
        if (!have_seq) {
            have_seq = true;
            expected_seq = hdr.seq + 1;
        } else if (hdr.seq == expected_seq) {
            ++expected_seq;
        } else if (hdr.seq > expected_seq) {
            uint32_t gap = hdr.seq - expected_seq;
            packets_lost += static_cast<uint64_t>(gap);
            if (enable_plc && wav_open && nominal_frames_per_pkt > 0) {
                // Bounded Packet Loss Concealment (zero-fill) to preserve WAV timeline synchronization
                uint32_t capped = gap > 50u ? 50u : gap;
                for (uint32_t g = 0; g < capped; ++g) {
                    (void)wav_writer_write(&writer, plc_zeros.data(), nominal_frames_per_pkt);
                    plc_frames_inserted += nominal_frames_per_pkt;
                }
            }
            expected_seq = hdr.seq + 1;
        } else {
            ++packets_ooo;
            is_ooo = true;
        }

        if (rx_us >= static_cast<int64_t>(hdr.capture_ts_us)) {
            net_latency_us.record(rx_us - static_cast<int64_t>(hdr.capture_ts_us));
        }

        // Write in-order payload to WAV (avoid duplicating already PLC-concealed late out-of-order packets)
        if (wav_open && pcm && hdr.frames > 0 && !(enable_plc && is_ooo)) {
            (void)wav_writer_write(&writer, pcm, hdr.frames);
        }
        frames_received += hdr.frames;
    }

    if (wav_open) {
        (void)wav_writer_close(&writer);
    }
    ::close(fd);

    auto lat = net_latency_us.summarize();
    std::ostringstream o;
    o << std::fixed << std::setprecision(1)
      << "{"
      << "\"ok\":true,"
      << "\"got_eos\":" << (got_eos ? "true" : "false") << ","
      << "\"packets_ok\":" << packets_ok << ","
      << "\"packets_bad\":" << packets_bad << ","
      << "\"packets_lost\":" << packets_lost << ","
      << "\"packets_out_of_order\":" << packets_ooo << ","
      << "\"frames_received\":" << frames_received << ","
      << "\"plc_frames_inserted\":" << plc_frames_inserted << ","
      << "\"wav_total_frames\":" << (wav_open ? writer.frames_written : 0ULL) << ","
      << "\"net_latency_us\":{"
      << "\"avg\":" << lat.avg_us
      << ",\"p50\":" << lat.p50_us
      << ",\"p95\":" << lat.p95_us
      << ",\"p99\":" << lat.p99_us
      << ",\"max\":" << lat.max_us << "}"
      << "}";
    std::string report = o.str();

    if (!report_path.empty()) {
        std::ofstream ofs(report_path);
        if (ofs) ofs << report << "\n";
    }
    std::cout << "[audio-stream-recv] EXIT " << report << std::endl;
    return 0;
}
