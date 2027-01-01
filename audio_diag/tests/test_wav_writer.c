#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "wav_writer.h"

#define EXPECT_EQ(actual, expected, msg)                                       \
    do {                                                                       \
        if ((actual) != (expected)) {                                          \
            fprintf(stderr, "FAIL: %s (actual=%lld, expected=%lld)\n",         \
                    (msg), (long long)(actual), (long long)(expected));        \
            return 1;                                                          \
        }                                                                      \
    } while (0)

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int test_pack_header_variants(void)
{
    uint8_t hdr[WAV_HEADER_BYTES];
    audio_format_t fmt = { 48000u, 2u, 16u, 1024u, 4u };

    wav_pack_header(hdr, &fmt, 192000u);
    EXPECT_EQ(memcmp(&hdr[0], "RIFF", 4u), 0, "RIFF magic");
    EXPECT_EQ(get_le32(&hdr[4]), 192000u + 36u, "riff_size");
    EXPECT_EQ(memcmp(&hdr[8], "WAVE", 4u), 0, "WAVE magic");
    EXPECT_EQ(memcmp(&hdr[12], "fmt ", 4u), 0, "fmt magic");
    EXPECT_EQ(get_le32(&hdr[16]), 16u, "fmt_size=16");
    EXPECT_EQ(get_le16(&hdr[20]), 1u, "audio_format=PCM(1)");
    EXPECT_EQ(get_le16(&hdr[22]), 2u, "channels=2");
    EXPECT_EQ(get_le32(&hdr[24]), 48000u, "rate=48000");
    EXPECT_EQ(get_le32(&hdr[28]), 192000u, "byte_rate=192000");
    EXPECT_EQ(get_le16(&hdr[32]), 4u, "block_align=4");
    EXPECT_EQ(get_le16(&hdr[34]), 16u, "bits=16");
    EXPECT_EQ(memcmp(&hdr[36], "data", 4u), 0, "data magic");
    EXPECT_EQ(get_le32(&hdr[40]), 192000u, "data_size=192000");

    /* 16 kHz mono S32_LE check */
    fmt.sample_rate = 16000u;
    fmt.channels = 1u;
    fmt.bits_per_sample = 32u;
    wav_pack_header(hdr, &fmt, 6400u);
    EXPECT_EQ(get_le32(&hdr[28]), 64000u, "mono 32-bit byte_rate=64000");
    EXPECT_EQ(get_le16(&hdr[32]), 4u, "mono 32-bit block_align=4");
    EXPECT_EQ(get_le16(&hdr[34]), 32u, "bits=32");

    /* Overflow-safe RIFF size clamp & NULL guard */
    wav_pack_header(NULL, &fmt, 0u);
    wav_pack_header(hdr, NULL, 0u);
    wav_pack_header(hdr, &fmt, UINT32_MAX);
    EXPECT_EQ(get_le32(&hdr[4]), UINT32_MAX, "clamped riff_size == UINT32_MAX");
    EXPECT_EQ(get_le32(&hdr[40]), UINT32_MAX - 36u, "clamped data_size");
    return 0;
}

static int test_write_and_patch_header(void)
{
    const char *path = "/tmp/test_audio_diag_wav.wav";
    audio_format_t fmt = { 16000u, 1u, 16u, 320u, 4u };
    wav_writer_t w;
    int16_t samples[320];
    uint8_t raw[WAV_HEADER_BYTES + 640];
    FILE *fp;
    size_t n;
    size_t i;

    for (i = 0u; i < 320u; i++) {
        samples[i] = (int16_t)((int)i - 160);
    }

    EXPECT_EQ(wav_writer_open(NULL, path, &fmt), -1, "open NULL writer");
    EXPECT_EQ(wav_writer_open(&w, "/no_such_dir_xyz/bad.wav", &fmt), -1, "open bad dir");

    EXPECT_EQ(wav_writer_open(&w, path, &fmt), 0, "open valid wav");
    EXPECT_EQ(wav_writer_write(&w, samples, 320u), 0, "write 320 frames");
    EXPECT_EQ(w.frames_written, 320u, "frames_written=320");
    EXPECT_EQ(w.bytes_written, 640u, "bytes_written=640");
    EXPECT_EQ(wav_writer_close(&w), 0, "close wav");

    fp = fopen(path, "rb");
    if (fp == NULL) {
        fprintf(stderr, "FAIL: cannot reopen %s\n", path);
        return 1;
    }
    n = fread(raw, 1u, sizeof(raw), fp);
    fclose(fp);
    unlink(path);

    EXPECT_EQ(n, WAV_HEADER_BYTES + 640u, "total file size == 44 + 640");
    EXPECT_EQ(get_le32(&raw[4]), 640u + 36u, "patched riff_size");
    EXPECT_EQ(get_le32(&raw[40]), 640u, "patched data_size");
    EXPECT_EQ(memcmp(&raw[WAV_HEADER_BYTES], samples, 640u), 0, "PCM payload exact match");
    return 0;
}

int main(void)
{
    if (test_pack_header_variants() != 0) return 1;
    if (test_write_and_patch_header() != 0) return 1;
    printf("ALL wav_writer tests PASSED! (2/2 suites)\n");
    return 0;
}
