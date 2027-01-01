#include "audio_kws.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <onnxruntime_c_api.h>

static const char *const kKwsLabels[KWS_NUM_CLASSES] = {
    "silence", "unknown", "yes", "no", "up", "down",
    "left", "right", "on", "off", "stop", "go"
};

struct audio_kws {
    const OrtApi     *ort;
    OrtEnv           *env;
    OrtSessionOptions *sess_opts;
    OrtSession       *session;
    OrtMemoryInfo    *mem_info;
    char             *input_name;
    char             *output_name;
    OrtAllocator     *allocator;

    audio_format_t    input_fmt;
    kws_mel_t         mel;

    /* 1.0 s 16 kHz mono circular window + pre-allocated scratch buffers (zero hot-path malloc) */
    float             ring[KWS_WINDOW_SAMPLES];
    uint32_t          ring_pos;
    uint64_t          total_16k;
    uint32_t          since_infer;
    uint32_t          stride_samples;
    float             win_buf[KWS_WINDOW_SAMPLES];
    float             feat_buf[KWS_FEAT_LEN];

    /* 48 kHz -> 16 kHz 3:1 integer decimator state + generic linear resampler phase */
    float             decim_acc;
    uint32_t          decim_cnt;
    double            resample_pos;
    float             prev_mono;
    int               has_prev_mono;

    float             threshold;
    uint32_t          repeat_count;
    int               verbose;

    /* Stats & latency samples for exact p95 */
    uint64_t          inferences;
    uint64_t          keyword_hits;
    uint64_t          errors;
    uint64_t          total_infer_us;
    uint64_t          max_infer_us;
    int               last_pred_idx;
    float             last_prob;
    int64_t           lat_samples_us[KWS_LATENCY_CAP];
    uint32_t          lat_count;
    uint32_t          lat_write_idx;
};

static int64_t monotonic_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)(ts.tv_nsec / 1000L);
}

static void set_err(char *buf, size_t cap, const char *msg)
{
    if (buf != NULL && cap > 0u) {
        snprintf(buf, cap, "%s", msg ? msg : "unknown error");
    }
}

static int check_ort(const OrtApi *ort, OrtStatus *st, char *err_buf, size_t err_cap)
{
    if (st == NULL) {
        return 0;
    }
    set_err(err_buf, err_cap, ort->GetErrorMessage(st));
    ort->ReleaseStatus(st);
    return -1;
}

const char *audio_kws_label_name(int idx)
{
    if (idx < 0 || idx >= (int)KWS_NUM_CLASSES) {
        return "invalid";
    }
    return kKwsLabels[idx];
}

audio_kws_t *audio_kws_create(const char *model_path,
                              const audio_format_t *input_fmt,
                              uint32_t stride_ms,
                              float threshold,
                              uint32_t intra_threads,
                              uint32_t repeat_count,
                              int verbose,
                              char *err_buf,
                              size_t err_cap)
{
    audio_kws_t *kws;
    const OrtApiBase *base;
    OrtStatus *st;

    if (model_path == NULL || model_path[0] == '\0' || input_fmt == NULL) {
        set_err(err_buf, err_cap, "invalid arguments to audio_kws_create");
        return NULL;
    }
    if (audio_format_validate(input_fmt) != 0) {
        set_err(err_buf, err_cap, "invalid input_fmt passed to audio_kws_create");
        return NULL;
    }
    if (stride_ms < 20u || stride_ms > 1000u) {
        set_err(err_buf, err_cap, "kws stride_ms must be in [20, 1000]");
        return NULL;
    }
    if (intra_threads == 0u) {
        intra_threads = 1u;
    }
    if (repeat_count == 0u) {
        repeat_count = 1u;
    }

    kws = (audio_kws_t *)calloc(1u, sizeof(*kws));
    if (kws == NULL) {
        set_err(err_buf, err_cap, "out of memory allocating audio_kws_t");
        return NULL;
    }

    kws->input_fmt = *input_fmt;
    kws->stride_samples = (KWS_SAMPLE_RATE * stride_ms) / 1000u;
    kws->threshold = threshold;
    kws->repeat_count = repeat_count;
    kws->verbose = verbose ? 1 : 0;
    kws->last_pred_idx = -1;
    kws_mel_init(&kws->mel);

    base = OrtGetApiBase();
    kws->ort = base->GetApi(ORT_API_VERSION);
    if (kws->ort == NULL) {
        set_err(err_buf, err_cap, "failed to acquire ONNX Runtime C API");
        audio_kws_destroy(kws);
        return NULL;
    }

    st = kws->ort->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "audio_diag_kws", &kws->env);
    if (check_ort(kws->ort, st, err_buf, err_cap) != 0) {
        audio_kws_destroy(kws);
        return NULL;
    }

    st = kws->ort->CreateSessionOptions(&kws->sess_opts);
    if (check_ort(kws->ort, st, err_buf, err_cap) != 0) {
        audio_kws_destroy(kws);
        return NULL;
    }

    st = kws->ort->SetIntraOpNumThreads(kws->sess_opts, (int)intra_threads);
    if (check_ort(kws->ort, st, err_buf, err_cap) != 0) {
        audio_kws_destroy(kws);
        return NULL;
    }
    st = kws->ort->SetInterOpNumThreads(kws->sess_opts, 1);
    if (check_ort(kws->ort, st, err_buf, err_cap) != 0) {
        audio_kws_destroy(kws);
        return NULL;
    }
    st = kws->ort->SetSessionGraphOptimizationLevel(kws->sess_opts, ORT_ENABLE_ALL);
    if (check_ort(kws->ort, st, err_buf, err_cap) != 0) {
        audio_kws_destroy(kws);
        return NULL;
    }

    st = kws->ort->CreateSession(kws->env, model_path, kws->sess_opts, &kws->session);
    if (check_ort(kws->ort, st, err_buf, err_cap) != 0) {
        audio_kws_destroy(kws);
        return NULL;
    }

    st = kws->ort->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &kws->mem_info);
    if (check_ort(kws->ort, st, err_buf, err_cap) != 0) {
        audio_kws_destroy(kws);
        return NULL;
    }

    st = kws->ort->GetAllocatorWithDefaultOptions(&kws->allocator);
    if (check_ort(kws->ort, st, err_buf, err_cap) != 0) {
        audio_kws_destroy(kws);
        return NULL;
    }

    st = kws->ort->SessionGetInputName(kws->session, 0u, kws->allocator, &kws->input_name);
    if (check_ort(kws->ort, st, err_buf, err_cap) != 0) {
        audio_kws_destroy(kws);
        return NULL;
    }
    st = kws->ort->SessionGetOutputName(kws->session, 0u, kws->allocator, &kws->output_name);
    if (check_ort(kws->ort, st, err_buf, err_cap) != 0) {
        audio_kws_destroy(kws);
        return NULL;
    }

    return kws;
}

void audio_kws_destroy(audio_kws_t *kws)
{
    if (kws == NULL) {
        return;
    }
    if (kws->ort != NULL) {
        if (kws->input_name != NULL && kws->allocator != NULL) {
            OrtStatus *st = kws->ort->AllocatorFree(kws->allocator, kws->input_name);
            if (st != NULL) kws->ort->ReleaseStatus(st);
        }
        if (kws->output_name != NULL && kws->allocator != NULL) {
            OrtStatus *st = kws->ort->AllocatorFree(kws->allocator, kws->output_name);
            if (st != NULL) kws->ort->ReleaseStatus(st);
        }
        if (kws->mem_info != NULL) {
            kws->ort->ReleaseMemoryInfo(kws->mem_info);
        }
        if (kws->session != NULL) {
            kws->ort->ReleaseSession(kws->session);
        }
        if (kws->sess_opts != NULL) {
            kws->ort->ReleaseSessionOptions(kws->sess_opts);
        }
        if (kws->env != NULL) {
            kws->ort->ReleaseEnv(kws->env);
        }
    }
    free(kws);
}

static void softmax_argmax(const float logits[KWS_NUM_CLASSES], int *out_idx, float *out_prob)
{
    float max_v = logits[0];
    float sum = 0.0f;
    float exps[KWS_NUM_CLASSES];
    uint32_t i;
    int best = 0;

    for (i = 1u; i < KWS_NUM_CLASSES; i++) {
        if (logits[i] > max_v) {
            max_v = logits[i];
            best = (int)i;
        }
    }
    for (i = 0u; i < KWS_NUM_CLASSES; i++) {
        exps[i] = expf(logits[i] - max_v);
        sum += exps[i];
    }
    *out_idx = best;
    *out_prob = (sum > 0.0f) ? (exps[best] / sum) : 0.0f;
}

int audio_kws_infer_window(audio_kws_t *kws,
                           const float wav_16k[KWS_WINDOW_SAMPLES],
                           float *out_feat,
                           audio_kws_result_t *out_res)
{
    const int64_t input_shape[4] = { 1, 1, (int64_t)KWS_N_FRAMES, (int64_t)KWS_N_MELS };
    const char *input_names[1];
    const char *output_names[1];
    OrtValue *input_tensor = NULL;
    OrtValue *output_tensor = NULL;
    OrtStatus *st;
    float *out_data = NULL;
    int64_t t0_us;
    int64_t elapsed_us;
    uint32_t rep;

    if (kws == NULL || wav_16k == NULL) {
        return -1;
    }

    t0_us = monotonic_now_us();

    if (kws_mel_compute(&kws->mel, wav_16k, kws->feat_buf) != 0) {
        kws->errors++;
        return -1;
    }
    if (out_feat != NULL) {
        memcpy(out_feat, kws->feat_buf, sizeof(kws->feat_buf));
    }

    st = kws->ort->CreateTensorWithDataAsOrtValue(
        kws->mem_info,
        kws->feat_buf,
        sizeof(kws->feat_buf),
        input_shape,
        4u,
        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
        &input_tensor);
    if (st != NULL) {
        kws->ort->ReleaseStatus(st);
        kws->errors++;
        return -1;
    }

    input_names[0] = kws->input_name;
    output_names[0] = kws->output_name;

    for (rep = 0u; rep < kws->repeat_count; rep++) {
        if (output_tensor != NULL) {
            kws->ort->ReleaseValue(output_tensor);
            output_tensor = NULL;
        }
        st = kws->ort->Run(kws->session, NULL,
                           input_names, (const OrtValue *const *)&input_tensor, 1u,
                           output_names, 1u, &output_tensor);
        if (st != NULL) {
            kws->ort->ReleaseStatus(st);
            kws->ort->ReleaseValue(input_tensor);
            kws->errors++;
            return -1;
        }
    }

    {
        OrtTensorTypeAndShapeInfo *out_info = NULL;
        ONNXTensorElementDataType out_type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
        size_t out_elem_count = 0u;
        st = kws->ort->GetTensorTypeAndShape(output_tensor, &out_info);
        if (st != NULL || out_info == NULL) {
            if (st != NULL) kws->ort->ReleaseStatus(st);
            kws->ort->ReleaseValue(output_tensor);
            kws->ort->ReleaseValue(input_tensor);
            kws->errors++;
            return -1;
        }
        st = kws->ort->GetTensorElementType(out_info, &out_type);
        if (st == NULL) {
            st = kws->ort->GetTensorShapeElementCount(out_info, &out_elem_count);
        }
        kws->ort->ReleaseTensorTypeAndShapeInfo(out_info);
        if (st != NULL || out_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
            out_elem_count < (size_t)KWS_NUM_CLASSES) {
            if (st != NULL) kws->ort->ReleaseStatus(st);
            kws->ort->ReleaseValue(output_tensor);
            kws->ort->ReleaseValue(input_tensor);
            kws->errors++;
            return -1;
        }
    }

    st = kws->ort->GetTensorMutableData(output_tensor, (void **)&out_data);
    if (st != NULL || out_data == NULL) {
        if (st != NULL) kws->ort->ReleaseStatus(st);
        kws->ort->ReleaseValue(output_tensor);
        kws->ort->ReleaseValue(input_tensor);
        kws->errors++;
        return -1;
    }

    elapsed_us = monotonic_now_us() - t0_us;
    if (elapsed_us < 0) {
        elapsed_us = 0;
    }

    {
        int pred = 0;
        float prob = 0.0f;
        softmax_argmax(out_data, &pred, &prob);

        kws->inferences++;
        kws->total_infer_us += (uint64_t)elapsed_us;
        if ((uint64_t)elapsed_us > kws->max_infer_us) {
            kws->max_infer_us = (uint64_t)elapsed_us;
        }
        kws->lat_samples_us[kws->lat_write_idx] = elapsed_us;
        kws->lat_write_idx = (kws->lat_write_idx + 1u) % KWS_LATENCY_CAP;
        if (kws->lat_count < KWS_LATENCY_CAP) {
            kws->lat_count++;
        }
        kws->last_pred_idx = pred;
        kws->last_prob = prob;
        if (pred >= 2 && prob >= kws->threshold) {
            kws->keyword_hits++;
        }

        if (out_res != NULL) {
            out_res->pred_idx = pred;
            out_res->prob = prob;
            memcpy(out_res->logits, out_data, sizeof(out_res->logits));
            out_res->infer_us = elapsed_us;
        }
    }

    kws->ort->ReleaseValue(output_tensor);
    kws->ort->ReleaseValue(input_tensor);
    return 0;
}

static void push_16k_sample(audio_kws_t *kws, float s, int64_t timestamp_ms, int *ran_count)
{
    kws->ring[kws->ring_pos] = s;
    kws->ring_pos = (kws->ring_pos + 1u) % KWS_WINDOW_SAMPLES;
    kws->total_16k++;
    kws->since_infer++;

    if (kws->total_16k >= (uint64_t)KWS_WINDOW_SAMPLES && kws->since_infer >= kws->stride_samples) {
        uint32_t tail = KWS_WINDOW_SAMPLES - kws->ring_pos;
        audio_kws_result_t res;

        kws->since_infer = 0u;
        memcpy(kws->win_buf, &kws->ring[kws->ring_pos], (size_t)tail * sizeof(float));
        if (kws->ring_pos > 0u) {
            memcpy(&kws->win_buf[tail], kws->ring, (size_t)kws->ring_pos * sizeof(float));
        }

        if (audio_kws_infer_window(kws, kws->win_buf, NULL, &res) == 0) {
            (*ran_count)++;
            if (kws->verbose || (res.pred_idx >= 2 && res.prob >= kws->threshold)) {
                printf("[KWS] ts=%lld ms pred=%s (idx=%d) prob=%.3f infer=%.2f ms\n",
                       (long long)timestamp_ms,
                       audio_kws_label_name(res.pred_idx),
                       res.pred_idx,
                       (double)res.prob,
                       (double)res.infer_us / 1000.0);
            }
        }
    }
}

static float extract_mono_sample(const void *pcm_data, uint32_t frame_idx, const audio_format_t *fmt)
{
    const uint8_t *bytes = (const uint8_t *)pcm_data;
    uint32_t ch;
    double acc = 0.0;

    if (fmt->bits_per_sample == 16u) {
        const uint8_t *p = bytes + (size_t)frame_idx * (size_t)fmt->channels * 2u;
        for (ch = 0u; ch < fmt->channels; ch++) {
            uint16_t raw = (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
            int16_t sample;
            memcpy(&sample, &raw, sizeof(sample));
            acc += (double)sample / 32768.0;
            p += 2u;
        }
    } else {
        const uint8_t *p = bytes + (size_t)frame_idx * (size_t)fmt->channels * 4u;
        for (ch = 0u; ch < fmt->channels; ch++) {
            uint32_t raw = ((uint32_t)p[0]) |
                           ((uint32_t)p[1] << 8u) |
                           ((uint32_t)p[2] << 16u) |
                           ((uint32_t)p[3] << 24u);
            int32_t sample;
            memcpy(&sample, &raw, sizeof(sample));
            acc += (double)sample / 2147483648.0;
            p += 4u;
        }
    }
    return (float)(acc / (double)fmt->channels);
}

int audio_kws_feed_pcm(audio_kws_t *kws,
                       const void *pcm_data,
                       uint32_t frames,
                       int64_t timestamp_ms)
{
    uint32_t i;
    int ran = 0;

    if (kws == NULL || (frames > 0u && pcm_data == NULL)) {
        return -1;
    }

    if (kws->input_fmt.sample_rate == KWS_SAMPLE_RATE) {
        for (i = 0u; i < frames; i++) {
            float s = extract_mono_sample(pcm_data, i, &kws->input_fmt);
            push_16k_sample(kws, s, timestamp_ms, &ran);
        }
    } else if (kws->input_fmt.sample_rate == 48000u) {
        /* Exact 3:1 boxcar anti-aliasing decimation for real 48 kHz ALSA hardware (hw:1,0) */
        for (i = 0u; i < frames; i++) {
            kws->decim_acc += extract_mono_sample(pcm_data, i, &kws->input_fmt);
            kws->decim_cnt++;
            if (kws->decim_cnt == 3u) {
                push_16k_sample(kws, kws->decim_acc / 3.0f, timestamp_ms, &ran);
                kws->decim_acc = 0.0f;
                kws->decim_cnt = 0u;
            }
        }
    } else {
        /* Generic linear interpolation resampler to 16 kHz */
        double step = (double)kws->input_fmt.sample_rate / (double)KWS_SAMPLE_RATE;
        for (i = 0u; i < frames; i++) {
            float cur = extract_mono_sample(pcm_data, i, &kws->input_fmt);
            if (!kws->has_prev_mono) {
                kws->prev_mono = cur;
                kws->has_prev_mono = 1;
                push_16k_sample(kws, cur, timestamp_ms, &ran);
                kws->resample_pos = step;
                continue;
            }
            while (kws->resample_pos <= 1.0) {
                float frac = (float)kws->resample_pos;
                float interp = kws->prev_mono + frac * (cur - kws->prev_mono);
                push_16k_sample(kws, interp, timestamp_ms, &ran);
                kws->resample_pos += step;
            }
            kws->resample_pos -= 1.0;
            kws->prev_mono = cur;
        }
    }

    return ran;
}

static int cmp_i64(const void *a, const void *b)
{
    int64_t va = *(const int64_t *)a;
    int64_t vb = *(const int64_t *)b;
    return (va > vb) - (va < vb);
}

void audio_kws_get_stats(const audio_kws_t *kws, audio_kws_stats_t *out_stats)
{
    if (kws == NULL || out_stats == NULL) {
        return;
    }
    memset(out_stats, 0, sizeof(*out_stats));
    out_stats->inferences = kws->inferences;
    out_stats->keyword_hits = kws->keyword_hits;
    out_stats->errors = kws->errors;
    out_stats->last_pred_idx = kws->last_pred_idx;
    out_stats->last_prob = kws->last_prob;
    out_stats->max_infer_ms = (double)kws->max_infer_us / 1000.0;
    if (kws->inferences > 0u) {
        out_stats->avg_infer_ms = ((double)kws->total_infer_us / (double)kws->inferences) / 1000.0;
    }
    if (kws->lat_count > 0u) {
        int64_t *sorted = (int64_t *)malloc((size_t)kws->lat_count * sizeof(int64_t));
        if (sorted != NULL) {
            uint32_t idx95;
            memcpy(sorted, kws->lat_samples_us, (size_t)kws->lat_count * sizeof(int64_t));
            qsort(sorted, kws->lat_count, sizeof(int64_t), cmp_i64);
            idx95 = (uint32_t)(((uint64_t)(kws->lat_count - 1u) * 95u) / 100u);
            out_stats->p95_infer_ms = (double)sorted[idx95] / 1000.0;
            free(sorted);
        }
    }
}
