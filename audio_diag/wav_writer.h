#ifndef WAV_WRITER_H
#define WAV_WRITER_H

#include <stdint.h>
#include <stdio.h>
#include "audio_format.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WAV_HEADER_BYTES 44u

typedef struct {
    FILE          *fp;
    audio_format_t fmt;
    uint32_t       bytes_per_frame;
    uint64_t       frames_written;
    uint64_t       bytes_written;
    int            last_errno;
} wav_writer_t;

/* Opens output WAV file and reserves the 44-byte RIFF/WAVE header.
 * Returns 0 on success, -1 on error (w->last_errno populated). */
int wav_writer_open(wav_writer_t *w, const char *path, const audio_format_t *fmt);

/* Writes interleaved little-endian PCM frames to the WAV data chunk.
 * Returns 0 on success, -1 on write/overflow error (w->last_errno populated). */
int wav_writer_write(wav_writer_t *w, const void *data, uint32_t frames);

/* Patches final RIFF/data chunk sizes at offset 0 (matching actual written bytes),
 * flushes and closes the file. Safe to call even after partial writes or errors.
 * Returns 0 on success, -1 if header patch/flush/close failed. */
int wav_writer_close(wav_writer_t *w);

/* Packs a 44-byte canonical PCM WAV header in explicit little-endian byte order. */
void wav_pack_header(uint8_t out[WAV_HEADER_BYTES],
                     const audio_format_t *fmt,
                     uint32_t data_bytes);

#ifdef __cplusplus
}
#endif

#endif /* WAV_WRITER_H */
