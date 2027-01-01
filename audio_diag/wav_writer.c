#include "wav_writer.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

static void put_le16(uint8_t *dst, uint16_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_le32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

void wav_pack_header(uint8_t out[WAV_HEADER_BYTES],
                     const audio_format_t *fmt,
                     uint32_t data_bytes)
{
    uint16_t block_align;
    uint32_t byte_rate;
    uint32_t max_data = UINT32_MAX - (WAV_HEADER_BYTES - 8u);
    uint32_t clamped_data;
    uint32_t riff_size;

    if (out == NULL || fmt == NULL) {
        return;
    }
    clamped_data = (data_bytes > max_data) ? max_data : data_bytes;
    block_align = (uint16_t)(fmt->channels * (fmt->bits_per_sample / 8u));
    byte_rate = fmt->sample_rate * (uint32_t)block_align;
    riff_size = clamped_data + (WAV_HEADER_BYTES - 8u);

    memcpy(&out[0], "RIFF", 4u);
    put_le32(&out[4], riff_size);
    memcpy(&out[8], "WAVE", 4u);

    memcpy(&out[12], "fmt ", 4u);
    put_le32(&out[16], 16u);                  /* PCM fmt chunk size */
    put_le16(&out[20], 1u);                   /* AudioFormat = 1 (PCM) */
    put_le16(&out[22], fmt->channels);
    put_le32(&out[24], fmt->sample_rate);
    put_le32(&out[28], byte_rate);
    put_le16(&out[32], block_align);
    put_le16(&out[34], fmt->bits_per_sample);

    memcpy(&out[36], "data", 4u);
    put_le32(&out[40], clamped_data);
}

int wav_writer_open(wav_writer_t *w, const char *path, const audio_format_t *fmt)
{
    uint8_t hdr[WAV_HEADER_BYTES];

    if (w == NULL || path == NULL || path[0] == '\0' || audio_format_validate(fmt) != 0) {
        if (w != NULL) {
            w->last_errno = EINVAL;
        }
        return -1;
    }

    memset(w, 0, sizeof(*w));
    w->fmt = *fmt;
    w->bytes_per_frame = audio_bytes_per_frame(fmt);

    w->fp = fopen(path, "wb");
    if (w->fp == NULL) {
        w->last_errno = errno;
        return -1;
    }

    wav_pack_header(hdr, fmt, 0u);
    if (fwrite(hdr, 1u, WAV_HEADER_BYTES, w->fp) != WAV_HEADER_BYTES) {
        w->last_errno = (errno != 0) ? errno : EIO;
        fclose(w->fp);
        w->fp = NULL;
        return -1;
    }
    return 0;
}

int wav_writer_write(wav_writer_t *w, const void *data, uint32_t frames)
{
    uint64_t bytes;

    if (w == NULL || w->fp == NULL || (frames > 0u && data == NULL)) {
        if (w != NULL) {
            w->last_errno = EINVAL;
        }
        return -1;
    }
    if (frames == 0u) {
        return 0;
    }

    bytes = (uint64_t)frames * (uint64_t)w->bytes_per_frame;
    if (w->bytes_written + bytes > (uint64_t)UINT32_MAX - (WAV_HEADER_BYTES - 8u)) {
        w->last_errno = EFBIG;
        return -1;
    }

    errno = 0;
    {
        size_t written = fwrite(data, 1u, (size_t)bytes, w->fp);
        if (written != (size_t)bytes) {
            int saved_err = (errno != 0) ? errno : EIO;
            if (written > 0u) {
                /* Best-effort rollback on regular files so WAV header matches actual size */
                (void)fflush(w->fp);
                if (ftruncate(fileno(w->fp), (off_t)(WAV_HEADER_BYTES + w->bytes_written)) != 0) {
                    /* Non-regular file (e.g. /dev/full or pipe): preserve original fwrite errno */
                }
            }
            w->last_errno = saved_err;
            return -1;
        }
    }

    w->frames_written += frames;
    w->bytes_written += bytes;
    return 0;
}

int wav_writer_close(wav_writer_t *w)
{
    uint8_t hdr[WAV_HEADER_BYTES];
    int rc = 0;

    if (w == NULL || w->fp == NULL) {
        return 0;
    }

    wav_pack_header(hdr, &w->fmt, (uint32_t)w->bytes_written);
    errno = 0;
    if (fseek(w->fp, 0L, SEEK_SET) != 0) {
        w->last_errno = (errno != 0) ? errno : EIO;
        rc = -1;
    } else if (fwrite(hdr, 1u, WAV_HEADER_BYTES, w->fp) != WAV_HEADER_BYTES) {
        w->last_errno = (errno != 0) ? errno : EIO;
        rc = -1;
    } else if (fflush(w->fp) != 0) {
        w->last_errno = (errno != 0) ? errno : EIO;
        rc = -1;
    }

    errno = 0;
    if (fclose(w->fp) != 0 && rc == 0) {
        w->last_errno = (errno != 0) ? errno : EIO;
        rc = -1;
    }
    w->fp = NULL;
    return rc;
}
