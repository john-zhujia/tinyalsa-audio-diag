#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "audio_diag.h"

#define EXPECT_EQ(actual, expected, msg)                                       \
    do {                                                                       \
        if ((actual) != (expected)) {                                          \
            fprintf(stderr, "FAIL: %s (actual=%lld, expected=%lld)\n",         \
                    (msg), (long long)(actual), (long long)(expected));        \
            return 1;                                                          \
        }                                                                      \
    } while (0)

static int count_lines(const char *s)
{
    int lines = 0;
    const char *p;
    for (p = s; *p != '\0'; p++) {
        if (*p == '\n') {
            lines++;
        }
    }
    return lines;
}

int main(void)
{
    const char *csv_path = "/tmp/test_audio_diag_report.csv";
    audio_diag_report_t r;
    FILE *fp;
    char buf[4096];
    size_t n;

    memset(&r, 0, sizeof(r));
    r.backend = "file";
    r.threading_mode = "dual-thread";
    r.source_desc = "input,with,\"quotes\".pcm";
    r.output_wav = "/tmp/out.wav";
    r.full_policy = "drop-newest";
    r.exit_reason = "eof";
    r.fmt.sample_rate = 16000u;
    r.fmt.channels = 1u;
    r.fmt.bits_per_sample = 16u;
    r.fmt.period_frames = 320u;
    r.fmt.period_count = 4u;
    r.queue_capacity = 4u;
    r.slow_write_ms = 35u;
    r.pace_realtime = 1;
    r.duration_ms = 650;
    r.input_blocks = 30u;
    r.input_frames = 9600u;
    r.written_blocks = 20u;
    r.written_frames = 6400u;
    r.written_bytes = 12800u;
    r.app_dropped_blocks = 10u;
    r.app_dropped_frames = 3200u;
    r.queue_peak_depth = 4u;
    r.device_xruns = 0u;
    r.file_write_errors = 0u;

    EXPECT_EQ(audio_diag_write_csv(NULL, &r, 0), -1, "NULL path rejected");
    EXPECT_EQ(audio_diag_write_csv("/no_such_dir_xyz/r.csv", &r, 0), -1, "bad dir rejected");

    unlink(csv_path);
    EXPECT_EQ(audio_diag_write_csv(csv_path, &r, 0), 0, "write first CSV row");
    r.queue_capacity = 8u;
    EXPECT_EQ(audio_diag_write_csv(csv_path, &r, 1), 0, "append second CSV row");

    fp = fopen(csv_path, "r");
    if (fp == NULL) {
        fprintf(stderr, "FAIL: cannot reopen %s\n", csv_path);
        return 1;
    }
    n = fread(buf, 1u, sizeof(buf) - 1u, fp);
    fclose(fp);
    unlink(csv_path);
    buf[n] = '\0';

    EXPECT_EQ(count_lines(buf), 3, "1 header + 2 data rows");
    if (strstr(buf, "\"input,with,\"\"quotes\"\".pcm\"") == NULL ||
        strstr(buf, "app_dropped_blocks") == NULL ||
        strstr(buf, "device_xruns") == NULL) {
        fprintf(stderr, "FAIL: unexpected CSV content:\n%s\n", buf);
        return 1;
    }

    printf("ALL audio_diag CSV tests PASSED! (1/1 suite)\n");
    return 0;
}
