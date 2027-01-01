#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace audio_svc {

/**
 * Private binary real-time audio streaming packet protocol (explicit big-endian, zero struct-cast).
 *
 * Wire layout (28-byte fixed header + PCM payload + 2-byte CRC16):
 *   [0..1]   uint16 magic          = 0xA15A ("ALSA")
 *   [2]      uint8  version        = 0x01
 *   [3]      uint8  flags          (bit0: EOS end-of-stream marker)
 *   [4..7]   uint32 seq            (monotonic packet sequence number)
 *   [8..15]  uint64 capture_ts_us  (CLOCK_MONOTONIC capture timestamp in microseconds)
 *   [16..19] uint32 sample_rate    (Hz)
 *   [20..21] uint16 channels
 *   [22..23] uint16 bits_per_sample
 *   [24..25] uint16 frames
 *   [26..27] uint16 payload_bytes
 *   [28 .. 28+payload_bytes-1] raw PCM bytes (interleaved little-endian S16_LE / S32_LE)
 *   [end-2..end-1] uint16 crc16    (CRC-16/CCITT-FALSE over [0 .. 28+payload_bytes-1])
 */
constexpr uint16_t kStreamMagic       = 0xA15Au;
constexpr uint8_t  kStreamVersion     = 0x01u;
constexpr uint8_t  kStreamFlagEos     = 0x01u;
constexpr size_t   kStreamHeaderBytes = 28u;
constexpr size_t   kStreamCrcBytes    = 2u;
constexpr size_t   kStreamOverhead    = kStreamHeaderBytes + kStreamCrcBytes;
constexpr size_t   kStreamMaxPayload  = 60000u; // Safe under single UDP IPv4 datagram max

struct AudioPacketHeader {
    uint8_t  version = kStreamVersion;
    uint8_t  flags = 0;
    uint32_t seq = 0;
    uint64_t capture_ts_us = 0;
    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    uint16_t bits_per_sample = 0;
    uint16_t frames = 0;
    uint16_t payload_bytes = 0;
};

inline uint16_t crc16_ccitt_false(const uint8_t *data, size_t len) noexcept {
    uint16_t crc = 0xFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint16_t>(data[i]) << 8u;
        for (int b = 0; b < 8; ++b) {
            if (crc & 0x8000u) {
                crc = static_cast<uint16_t>((crc << 1u) ^ 0x1021u);
            } else {
                crc = static_cast<uint16_t>(crc << 1u);
            }
        }
    }
    return crc;
}

inline void put_be16(uint8_t *p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    p[1] = static_cast<uint8_t>(v & 0xFFu);
}

inline void put_be32(uint8_t *p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

inline void put_be64(uint8_t *p, uint64_t v) noexcept {
    put_be32(p, static_cast<uint32_t>((v >> 32u) & 0xFFFFFFFFu));
    put_be32(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

inline uint16_t get_be16(const uint8_t *p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8u) | p[1]);
}

inline uint32_t get_be32(const uint8_t *p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24u) |
           (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) |
           static_cast<uint32_t>(p[3]);
}

inline uint64_t get_be64(const uint8_t *p) noexcept {
    return (static_cast<uint64_t>(get_be32(p)) << 32u) | get_be32(p + 4);
}

inline bool encode_audio_packet(const AudioPacketHeader &hdr,
                                const uint8_t *pcm,
                                size_t pcm_bytes,
                                std::vector<uint8_t> &out) {
    if (pcm_bytes > kStreamMaxPayload) return false;
    if (pcm_bytes > 0 && pcm == nullptr) return false;
    if (hdr.flags & kStreamFlagEos) {
        if (pcm_bytes != 0 || hdr.frames != 0) return false;
    } else {
        if (hdr.sample_rate < 8000u || hdr.sample_rate > 192000u) return false;
        if (hdr.channels < 1u || hdr.channels > 8u) return false;
        if (hdr.bits_per_sample != 16u && hdr.bits_per_sample != 32u) return false;
        const uint64_t expected_bytes =
            static_cast<uint64_t>(hdr.frames) *
            static_cast<uint64_t>(hdr.channels) *
            static_cast<uint64_t>(hdr.bits_per_sample / 8u);
        if (expected_bytes != static_cast<uint64_t>(pcm_bytes)) return false;
    }

    out.resize(kStreamOverhead + pcm_bytes);
    uint8_t *buf = out.data();
    put_be16(buf + 0, kStreamMagic);
    buf[2] = hdr.version;
    buf[3] = hdr.flags;
    put_be32(buf + 4, hdr.seq);
    put_be64(buf + 8, hdr.capture_ts_us);
    put_be32(buf + 16, hdr.sample_rate);
    put_be16(buf + 20, hdr.channels);
    put_be16(buf + 22, hdr.bits_per_sample);
    put_be16(buf + 24, hdr.frames);
    put_be16(buf + 26, static_cast<uint16_t>(pcm_bytes));
    if (pcm_bytes > 0) {
        std::memcpy(buf + kStreamHeaderBytes, pcm, pcm_bytes);
    }
    uint16_t crc = crc16_ccitt_false(buf, kStreamHeaderBytes + pcm_bytes);
    put_be16(buf + kStreamHeaderBytes + pcm_bytes, crc);
    return true;
}

enum class PacketDecodeStatus {
    Ok = 0,
    TooShort,
    BadMagic,
    BadVersion,
    BadLength,
    BadCrc,
    BadFormat,
};

inline PacketDecodeStatus decode_audio_packet(const uint8_t *buf,
                                              size_t len,
                                              AudioPacketHeader &out_hdr,
                                              const uint8_t **out_pcm) {
    if (!buf || len < kStreamOverhead) return PacketDecodeStatus::TooShort;
    if (get_be16(buf + 0) != kStreamMagic) return PacketDecodeStatus::BadMagic;
    if (buf[2] != kStreamVersion) return PacketDecodeStatus::BadVersion;

    uint16_t plen = get_be16(buf + 26);
    if (static_cast<size_t>(plen) > kStreamMaxPayload ||
        len != kStreamOverhead + static_cast<size_t>(plen)) {
        return PacketDecodeStatus::BadLength;
    }
    uint16_t expected_crc = crc16_ccitt_false(buf, kStreamHeaderBytes + plen);
    uint16_t actual_crc = get_be16(buf + kStreamHeaderBytes + plen);
    if (expected_crc != actual_crc) {
        return PacketDecodeStatus::BadCrc;
    }

    AudioPacketHeader hdr {};
    hdr.version = buf[2];
    hdr.flags = buf[3];
    hdr.seq = get_be32(buf + 4);
    hdr.capture_ts_us = get_be64(buf + 8);
    hdr.sample_rate = get_be32(buf + 16);
    hdr.channels = get_be16(buf + 20);
    hdr.bits_per_sample = get_be16(buf + 22);
    hdr.frames = get_be16(buf + 24);
    hdr.payload_bytes = plen;

    // Validate PCM geometry so a crafted valid-CRC packet with inflated frames/channels
    // can NEVER trigger a heap buffer over-read in downstream consumers/WAV writers!
    if (hdr.sample_rate < 8000u || hdr.sample_rate > 192000u ||
        hdr.channels < 1u || hdr.channels > 8u ||
        (hdr.bits_per_sample != 16u && hdr.bits_per_sample != 32u)) {
        return PacketDecodeStatus::BadFormat;
    }
    if (hdr.flags & kStreamFlagEos) {
        if (hdr.frames != 0u || plen != 0u) {
            return PacketDecodeStatus::BadLength;
        }
    } else {
        const uint64_t expected_bytes =
            static_cast<uint64_t>(hdr.frames) *
            static_cast<uint64_t>(hdr.channels) *
            static_cast<uint64_t>(hdr.bits_per_sample / 8u);
        if (expected_bytes != static_cast<uint64_t>(plen)) {
            return PacketDecodeStatus::BadLength;
        }
    }

    out_hdr = hdr;
    if (out_pcm) {
        *out_pcm = (plen > 0) ? (buf + kStreamHeaderBytes) : nullptr;
    }
    return PacketDecodeStatus::Ok;
}

} // namespace audio_svc
