#include "audio_stream_proto.hpp"
#include "latency_profiler.hpp"
#include "pipeline_sinks.hpp"

#include <arpa/inet.h>
#include <cassert>
#include <cmath>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

using namespace audio_svc;

namespace {

void test_stream_packet_proto() {
    const uint8_t check_vec[] = "123456789";
    assert(crc16_ccitt_false(check_vec, 9) == 0x29B1u);

    std::vector<uint8_t> pcm(640);
    for (size_t i = 0; i < pcm.size(); ++i) {
        pcm[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
    }

    AudioPacketHeader hdr {};
    hdr.version = kStreamVersion;
    hdr.flags = 0;
    hdr.seq = 42;
    hdr.capture_ts_us = 1234567890123ULL;
    hdr.sample_rate = 16000;
    hdr.channels = 1;
    hdr.bits_per_sample = 16;
    hdr.frames = 320;
    hdr.payload_bytes = static_cast<uint16_t>(pcm.size());

    std::vector<uint8_t> wire;
    assert(encode_audio_packet(hdr, pcm.data(), pcm.size(), wire));
    assert(wire.size() == kStreamOverhead + pcm.size());

    AudioPacketHeader decoded {};
    const uint8_t *out_pcm = nullptr;
    assert(decode_audio_packet(wire.data(), wire.size(), decoded, &out_pcm) == PacketDecodeStatus::Ok);
    assert(decoded.seq == 42);
    assert(decoded.capture_ts_us == 1234567890123ULL);
    assert(decoded.sample_rate == 16000 && decoded.channels == 1 && decoded.frames == 320);
    assert(decoded.payload_bytes == pcm.size());
    assert(out_pcm != nullptr && std::memcmp(out_pcm, pcm.data(), pcm.size()) == 0);

    // Corrupt 1 bit in payload -> must fail CRC
    std::vector<uint8_t> bad_crc = wire;
    bad_crc[kStreamHeaderBytes + 10] ^= 0x01u;
    assert(decode_audio_packet(bad_crc.data(), bad_crc.size(), decoded, nullptr) == PacketDecodeStatus::BadCrc);

    // Corrupt magic
    std::vector<uint8_t> bad_magic = wire;
    bad_magic[0] ^= 0xFFu;
    assert(decode_audio_packet(bad_magic.data(), bad_magic.size(), decoded, nullptr) == PacketDecodeStatus::BadMagic);

    // Truncated packet
    assert(decode_audio_packet(wire.data(), wire.size() - 1, decoded, nullptr) == PacketDecodeStatus::BadLength);
    std::cout << "[PASS] test_stream_packet_proto\n";
}

void test_latency_profiler_threaded() {
    LatencySeries series(256);
    std::thread t1([&]() {
        for (int i = 1; i <= 100; ++i) series.record(i * 10);
    });
    std::thread t2([&]() {
        for (int i = 1; i <= 100; ++i) series.record(i * 10);
    });
    t1.join();
    t2.join();

    auto s = series.summarize();
    assert(s.count == 200);
    assert(std::fabs(s.p50_us - 505.0) < 20.0);
    assert(s.p95_us >= 940.0 && s.p99_us >= 980.0);
    assert(s.max_us == 1000.0);
    assert(read_vm_rss_kb() > 0);
    std::cout << "[PASS] test_latency_profiler_threaded (p95=" << s.p95_us << "us, rss=" << read_vm_rss_kb() << "KiB)\n";
}

void test_udp_sink_and_ipc_bus() {
    // 1. Bind ephemeral UDP receiver
    int rfd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    assert(rfd >= 0);
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(0);
    assert(::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(::bind(rfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0);
    socklen_t alen = sizeof(addr);
    assert(::getsockname(rfd, reinterpret_cast<struct sockaddr *>(&addr), &alen) == 0);
    uint16_t port = ntohs(addr.sin_port);

    UdpAudioStreamSink sink;
    std::string err;
    assert(sink.open("127.0.0.1", port, &err));

    audio_format_t fmt {16000, 1, 16, 160, 4};
    std::vector<uint8_t> pcm(320, 0x5Au);
    assert(sink.consume(pcm.data(), 160, 7, 987654, fmt));
    assert(sink.packets_sent() == 1);

    uint8_t rx[1024] = {};
    ssize_t n = ::recv(rfd, rx, sizeof(rx), 0);
    assert(n == static_cast<ssize_t>(kStreamOverhead + pcm.size()));
    AudioPacketHeader dh {};
    assert(decode_audio_packet(rx, static_cast<size_t>(n), dh, nullptr) == PacketDecodeStatus::Ok);
    assert(dh.seq == 7 && dh.frames == 160);
    ::close(rfd);

    // 2. Test Unix Domain Socket IPC event broadcast & STATUS query
    std::string spath = "/tmp/test_audio_ipc_" + std::to_string(::getpid()) + ".sock";
    {
        IpcEventBus bus;
        assert(bus.start(spath, []() { return std::string("{\"ok\":true,\"rss_kb\":1234}"); }, &err));

        // Second bus instance on the same path MUST fail cleanly via flock without hijacking bus #1
        IpcEventBus bus2;
        std::string err2;
        assert(!bus2.start(spath, []() { return std::string("{}"); }, &err2));
        assert(err2.find("already owns") != std::string::npos);

        int cfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        assert(cfd >= 0);
        struct sockaddr_un uaddr {};
        uaddr.sun_family = AF_UNIX;
        std::strncpy(uaddr.sun_path, spath.c_str(), sizeof(uaddr.sun_path) - 1);
        int rc = ::connect(cfd, reinterpret_cast<struct sockaddr *>(&uaddr), sizeof(uaddr));
        assert(rc == 0 || errno == EINPROGRESS);

        bus.poll_once();
        assert(bus.subscriber_count() == 1);

        bus.broadcast_event("{\"event\":\"kws_hit\",\"keyword\":\"yes\"}");
        // Test fragmented IPC command arrival ("STA" then "TUS\n")
        assert(::send(cfd, "STA", 3, 0) == 3);
        bus.poll_once();
        assert(bus.status_queries_served() == 0);
        assert(::send(cfd, "TUS\n", 4, 0) == 4);
        bus.poll_once();
        assert(bus.status_queries_served() == 1);

        char ibuf[2048] = {};
        ssize_t rn = ::recv(cfd, ibuf, sizeof(ibuf) - 1, 0);
        assert(rn > 0);
        std::string rstr(ibuf);
        assert(rstr.find("\"keyword\":\"yes\"") != std::string::npos);
        assert(rstr.find("\"rss_kb\":1234") != std::string::npos);
        ::close(cfd);
    }
    // Verify RAII unlink cleaned socket file
    assert(::access(spath.c_str(), F_OK) != 0);
    std::cout << "[PASS] test_udp_sink_and_ipc_bus (fragmented IPC reassembly verified)\n";
}

void test_round4_proto_security_and_limits() {
    // 1. Compile-time Rule-of-Five guarantee (non-copyable sinks prevent double fclose/close UB)
    static_assert(!std::is_copy_constructible<WavFileSink>::value, "WavFileSink must be non-copyable");
    static_assert(!std::is_copy_assignable<WavFileSink>::value, "WavFileSink must be non-copy-assignable");
    static_assert(!std::is_copy_constructible<UdpAudioStreamSink>::value, "UdpAudioStreamSink must be non-copyable");
    static_assert(!std::is_copy_assignable<UdpAudioStreamSink>::value, "UdpAudioStreamSink must be non-copy-assignable");

    // 2. CRITICAL-2 defense: crafted valid-CRC UDP packet with inflated frames=65535 & payload_bytes=2
    // MUST be rejected with BadLength so receiver NEVER reads past packet buffer!
    {
        std::vector<uint8_t> evil(kStreamOverhead + 2u, 0u);
        put_be16(evil.data() + 0, kStreamMagic);
        evil[2] = kStreamVersion;
        evil[3] = 0; // data packet
        put_be32(evil.data() + 4, 1);
        put_be64(evil.data() + 8, 0x8000000000000000ULL); // also tests crafted INT64_MIN timestamp
        put_be32(evil.data() + 16, 16000);
        put_be16(evil.data() + 20, 8);     // 8 channels
        put_be16(evil.data() + 22, 32);    // 32-bit
        put_be16(evil.data() + 24, 65535); // claims 2 MB frames!
        put_be16(evil.data() + 26, 2);     // actual payload only 2 bytes!
        uint16_t crc = crc16_ccitt_false(evil.data(), kStreamHeaderBytes + 2u);
        put_be16(evil.data() + kStreamHeaderBytes + 2u, crc);

        AudioPacketHeader dh {};
        assert(decode_audio_packet(evil.data(), evil.size(), dh, nullptr) == PacketDecodeStatus::BadLength);

        // Also reject invalid format (channels=0)
        put_be16(evil.data() + 20, 0);
        crc = crc16_ccitt_false(evil.data(), kStreamHeaderBytes + 2u);
        put_be16(evil.data() + kStreamHeaderBytes + 2u, crc);
        assert(decode_audio_packet(evil.data(), evil.size(), dh, nullptr) == PacketDecodeStatus::BadFormat);
    }

    // 3. LatencySeries(0) must clamp capacity to >=1 (no SIGFPE / OOB write)
    {
        LatencySeries zero_cap(0);
        zero_cap.record(120);
        zero_cap.record(240);
        auto s = zero_cap.summarize();
        assert(s.count == 2 && s.max_us == 240.0);
    }

    // 4. IpcEventBus exact STATUS matching + flood rate limit (<=1 STATUS per client per tick)
    {
        std::string spath = "/tmp/test_audio_r4_ipc_" + std::to_string(::getpid()) + ".sock";
        IpcEventBus bus;
        std::string err;
        assert(bus.start(spath, []() { return std::string("{\"ok\":true}"); }, &err));

        int cfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        assert(cfd >= 0);
        struct sockaddr_un uaddr {};
        uaddr.sun_family = AF_UNIX;
        std::strncpy(uaddr.sun_path, spath.c_str(), sizeof(uaddr.sun_path) - 1);
        int rc = ::connect(cfd, reinterpret_cast<struct sockaddr *>(&uaddr), sizeof(uaddr));
        assert(rc == 0 || errno == EINPROGRESS);

        bus.poll_once();
        const char *flood = "NOT_STATUS\nSTATUS\nSTATUS\nSTATUS\n";
        assert(::send(cfd, flood, std::strlen(flood), 0) == static_cast<ssize_t>(std::strlen(flood)));
        bus.poll_once();
        // NOT_STATUS ignored; 3 pipelined STATUS capped to 1 reply per tick to protect RT audio!
        assert(bus.status_queries_served() == 1);
        ::close(cfd);
        bus.stop();
    }

    std::cout << "[PASS] test_round4_proto_security_and_limits\n";
}

} // namespace

int main() {
    test_stream_packet_proto();
    test_latency_profiler_threaded();
    test_udp_sink_and_ipc_bus();
    test_round4_proto_security_and_limits();
    std::cout << "ALL C++17 AUDIO STREAMING & IPC UNIT TESTS PASSED\n";
    return 0;
}
