#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_kws.h"
#include "kws_mel.h"

static int load_pcm_16k(const char *path, float out_wav[KWS_WINDOW_SAMPLES])
{
    int16_t raw[KWS_WINDOW_SAMPLES];
    FILE *fp = fopen(path, "rb");
    size_t n;
    uint32_t i;

    if (fp == NULL) {
        fprintf(stderr, "FAIL: cannot open %s\n", path);
        return -1;
    }
    n = fread(raw, sizeof(int16_t), KWS_WINDOW_SAMPLES, fp);
    fclose(fp);
    if (n != KWS_WINDOW_SAMPLES) {
        fprintf(stderr, "FAIL: expected %u samples from %s, got %zu\n",
                KWS_WINDOW_SAMPLES, path, n);
        return -1;
    }
    for (i = 0u; i < KWS_WINDOW_SAMPLES; i++) {
        out_wav[i] = (float)raw[i] / 32768.0f;
    }
    return 0;
}

static int verify_mel_parity(const char *mel_path, const float c_feat[KWS_FEAT_LEN])
{
    float py_feat[KWS_FEAT_LEN];
    FILE *fp = fopen(mel_path, "rb");
    size_t n;
    uint32_t i;
    float max_diff = 0.0f;

    if (fp == NULL) {
        fprintf(stderr, "FAIL: cannot open %s\n", mel_path);
        return -1;
    }
    n = fread(py_feat, sizeof(float), KWS_FEAT_LEN, fp);
    fclose(fp);
    if (n != KWS_FEAT_LEN) {
        fprintf(stderr, "FAIL: expected %u floats from %s, got %zu\n",
                KWS_FEAT_LEN, mel_path, n);
        return -1;
    }
    for (i = 0u; i < KWS_FEAT_LEN; i++) {
        float d = fabsf(py_feat[i] - c_feat[i]);
        if (d > max_diff) {
            max_diff = d;
        }
    }
    printf("  [mel parity] %s: max_abs_diff = %.6f\n", mel_path, (double)max_diff);
    if (max_diff > 5e-3f) {
        fprintf(stderr, "FAIL: mel max_abs_diff %.6f exceeds 5e-3\n", (double)max_diff);
        return -1;
    }
    return 0;
}

int main(void)
{
    const struct {
        const char *word;
        int         expected_idx;
        const char *pcm_path;
        const char *mel_path;
    } cases[] = {
        { "yes",     2,  "models/test_vectors/clip_yes.pcm",     "models/test_vectors/clip_yes.mel.bin" },
        { "stop",    10, "models/test_vectors/clip_stop.pcm",    "models/test_vectors/clip_stop.mel.bin" },
        { "go",      11, "models/test_vectors/clip_go.pcm",      "models/test_vectors/clip_go.mel.bin" },
        { "silence", 0,  "models/test_vectors/clip_silence.pcm", "models/test_vectors/clip_silence.mel.bin" },
    };
    const char *models[2] = { "models/kws_dscnn_fp32.onnx", "models/kws_dscnn_int8.onnx" };
    audio_format_t fmt = { 16000u, 1u, 16u, 320u, 4u };
    int m_idx;

    for (m_idx = 0; m_idx < 2; m_idx++) {
        char err[256];
        audio_kws_t *kws = audio_kws_create(models[m_idx], &fmt, 200u, 0.50f, 1u, 1u, 0,
                                            err, sizeof(err));
        size_t ci;

        if (kws == NULL) {
            fprintf(stderr, "FAIL: audio_kws_create(%s): %s\n", models[m_idx], err);
            return 1;
        }

        for (ci = 0u; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
            float wav[KWS_WINDOW_SAMPLES];
            float c_feat[KWS_FEAT_LEN];
            audio_kws_result_t res;

            if (load_pcm_16k(cases[ci].pcm_path, wav) != 0) {
                audio_kws_destroy(kws);
                return 1;
            }
            if (audio_kws_infer_window(kws, wav, c_feat, &res) != 0) {
                fprintf(stderr, "FAIL: inference failed for %s on %s\n",
                        cases[ci].word, models[m_idx]);
                audio_kws_destroy(kws);
                return 1;
            }
            if (m_idx == 0 && verify_mel_parity(cases[ci].mel_path, c_feat) != 0) {
                audio_kws_destroy(kws);
                return 1;
            }
            printf("  [%s] clip=%-7s -> pred=%-7s (idx=%2d, prob=%.4f, infer=%.3f ms)\n",
                   (m_idx == 0) ? "FP32" : "INT8",
                   cases[ci].word,
                   audio_kws_label_name(res.pred_idx),
                   res.pred_idx,
                   (double)res.prob,
                   (double)res.infer_us / 1000.0);
            if (res.pred_idx != cases[ci].expected_idx) {
                fprintf(stderr, "FAIL: %s predicted %d (%s), expected %d (%s)\n",
                        models[m_idx], res.pred_idx, audio_kws_label_name(res.pred_idx),
                        cases[ci].expected_idx, cases[ci].word);
                audio_kws_destroy(kws);
                return 1;
            }
        }
        audio_kws_destroy(kws);
    }

    printf("ALL C KWS Log-Mel & FP32/INT8 ONNX parity tests PASSED! (4/4 clips x 2 models)\n");
    return 0;
}
