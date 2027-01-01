#include "audio_queue.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define AUDIO_Q_WAIT_SLICE_MS 50L

static void add_ms_monotonic(struct timespec *ts, long ms)
{
    clock_gettime(CLOCK_MONOTONIC, ts);
    ts->tv_sec += ms / 1000L;
    ts->tv_nsec += (ms % 1000L) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

static void recycle_locked(audio_queue_t *q, audio_block_t *blk)
{
    if (blk == NULL) {
        return;
    }
    blk->frames = 0u;
    blk->seq = 0u;
    blk->capture_ts_ms = 0;
    if (q->free_count < q->pool_size) {
        q->free_stack[q->free_count++] = blk;
    }
}

int audio_queue_init(audio_queue_t *q,
                     uint32_t capacity,
                     uint32_t block_bytes,
                     audio_queue_policy_t policy)
{
    pthread_condattr_t cattr;
    uint32_t i;

    if (q == NULL || capacity == 0u || capacity > 4096u || block_bytes == 0u) {
        return -1;
    }
    if (policy != QUEUE_FULL_DROP_NEWEST &&
        policy != QUEUE_FULL_DROP_OLDEST &&
        policy != QUEUE_FULL_BLOCK) {
        return -1;
    }

    memset(q, 0, sizeof(*q));
    q->capacity = capacity;
    q->pool_size = capacity + 2u; /* capacity queued + 1 producer in-flight + 1 consumer in-flight */
    q->policy = policy;

    q->pool = (audio_block_t *)calloc(q->pool_size, sizeof(audio_block_t));
    q->free_stack = (audio_block_t **)calloc(q->pool_size, sizeof(audio_block_t *));
    q->ring = (audio_block_t **)calloc(q->capacity, sizeof(audio_block_t *));
    if (q->pool == NULL || q->free_stack == NULL || q->ring == NULL) {
        goto fail_mem;
    }

    for (i = 0u; i < q->pool_size; i++) {
        q->pool[i].data = (uint8_t *)malloc(block_bytes);
        if (q->pool[i].data == NULL) {
            goto fail_mem;
        }
        q->pool[i].capacity_bytes = block_bytes;
        q->free_stack[i] = &q->pool[i];
    }
    q->free_count = q->pool_size;

    if (pthread_mutex_init(&q->mutex, NULL) != 0) {
        goto fail_mem;
    }

    if (pthread_condattr_init(&cattr) != 0) {
        pthread_mutex_destroy(&q->mutex);
        goto fail_mem;
    }
    if (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) != 0) {
        pthread_condattr_destroy(&cattr);
        pthread_mutex_destroy(&q->mutex);
        goto fail_mem;
    }
    if (pthread_cond_init(&q->not_empty, &cattr) != 0) {
        pthread_condattr_destroy(&cattr);
        pthread_mutex_destroy(&q->mutex);
        goto fail_mem;
    }
    if (pthread_cond_init(&q->not_full, &cattr) != 0) {
        pthread_cond_destroy(&q->not_empty);
        pthread_condattr_destroy(&cattr);
        pthread_mutex_destroy(&q->mutex);
        goto fail_mem;
    }
    pthread_condattr_destroy(&cattr);
    q->initialized = 1;
    return 0;

fail_mem:
    if (q->pool != NULL) {
        for (i = 0u; i < q->pool_size; i++) {
            free(q->pool[i].data);
        }
    }
    free(q->pool);
    free(q->free_stack);
    free(q->ring);
    memset(q, 0, sizeof(*q));
    return -1;
}

void audio_queue_destroy(audio_queue_t *q)
{
    uint32_t i;

    if (q == NULL || !q->initialized) {
        return;
    }

    pthread_cond_destroy(&q->not_full);
    pthread_cond_destroy(&q->not_empty);
    pthread_mutex_destroy(&q->mutex);

    for (i = 0u; i < q->pool_size; i++) {
        free(q->pool[i].data);
    }
    free(q->pool);
    free(q->free_stack);
    free(q->ring);
    memset(q, 0, sizeof(*q));
}

audio_block_t *audio_queue_acquire(audio_queue_t *q)
{
    audio_block_t *blk = NULL;

    if (q == NULL || !q->initialized) {
        return NULL;
    }

    pthread_mutex_lock(&q->mutex);
    if (q->free_count > 0u) {
        blk = q->free_stack[--q->free_count];
        blk->frames = 0u;
        blk->seq = 0u;
        blk->capture_ts_ms = 0;
    }
    pthread_mutex_unlock(&q->mutex);
    return blk;
}

void audio_queue_release(audio_queue_t *q, audio_block_t *blk)
{
    if (q == NULL || !q->initialized || blk == NULL) {
        return;
    }

    pthread_mutex_lock(&q->mutex);
    recycle_locked(q, blk);
    pthread_mutex_unlock(&q->mutex);
}

int audio_queue_push(audio_queue_t *q,
                     audio_block_t *blk,
                     audio_stop_check_fn stop_fn,
                     void *stop_ctx)
{
    int status = AUDIO_Q_OK;

    if (q == NULL || !q->initialized || blk == NULL) {
        return AUDIO_Q_ERR;
    }

    pthread_mutex_lock(&q->mutex);

    if (q->aborted) {
        q->stats.discarded_on_abort_blocks++;
        q->stats.discarded_on_abort_frames += blk->frames;
        recycle_locked(q, blk);
        pthread_mutex_unlock(&q->mutex);
        return AUDIO_Q_ABORTED;
    }
    if (q->closed) {
        recycle_locked(q, blk);
        pthread_mutex_unlock(&q->mutex);
        return AUDIO_Q_CLOSED;
    }

    if (q->count == q->capacity) {
        if (q->policy == QUEUE_FULL_DROP_NEWEST) {
            q->stats.dropped_blocks++;
            q->stats.dropped_frames += blk->frames;
            recycle_locked(q, blk);
            pthread_mutex_unlock(&q->mutex);
            return AUDIO_Q_DROPPED_NEWEST;
        } else if (q->policy == QUEUE_FULL_DROP_OLDEST) {
            audio_block_t *oldest = q->ring[q->head];
            q->ring[q->head] = NULL;
            q->head = (q->head + 1u) % q->capacity;
            q->count--;
            q->stats.dropped_blocks++;
            q->stats.dropped_frames += oldest->frames;
            recycle_locked(q, oldest);
            status = AUDIO_Q_DROPPED_OLDEST;
        } else {
            /* QUEUE_FULL_BLOCK: bounded CLOCK_MONOTONIC wait so SIGINT/abort wakes cleanly.
             * Invoke stop_fn OUTSIDE q->mutex to eliminate any lock-inversion hazard. */
            q->stats.blocked_pushes++;
            while (q->count == q->capacity && !q->closed && !q->aborted) {
                if (stop_fn != NULL) {
                    int should_stop;
                    pthread_mutex_unlock(&q->mutex);
                    should_stop = stop_fn(stop_ctx);
                    pthread_mutex_lock(&q->mutex);
                    if (should_stop && q->count == q->capacity && !q->closed && !q->aborted) {
                        q->stats.discarded_on_abort_blocks++;
                        q->stats.discarded_on_abort_frames += blk->frames;
                        recycle_locked(q, blk);
                        pthread_mutex_unlock(&q->mutex);
                        return AUDIO_Q_STOPPED;
                    }
                    if (q->count < q->capacity || q->closed || q->aborted) {
                        break;
                    }
                }
                struct timespec ts;
                add_ms_monotonic(&ts, AUDIO_Q_WAIT_SLICE_MS);
                (void)pthread_cond_timedwait(&q->not_full, &q->mutex, &ts);
            }
            if (q->aborted) {
                q->stats.discarded_on_abort_blocks++;
                q->stats.discarded_on_abort_frames += blk->frames;
                recycle_locked(q, blk);
                pthread_mutex_unlock(&q->mutex);
                return AUDIO_Q_ABORTED;
            }
            if (q->closed) {
                recycle_locked(q, blk);
                pthread_mutex_unlock(&q->mutex);
                return AUDIO_Q_CLOSED;
            }
        }
    }

    q->ring[q->tail] = blk;
    q->tail = (q->tail + 1u) % q->capacity;
    q->count++;
    q->stats.enqueued_blocks++;
    if (q->count > q->stats.peak_depth) {
        q->stats.peak_depth = q->count;
    }

    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->mutex);
    return status;
}

int audio_queue_pop(audio_queue_t *q,
                    audio_block_t **out_blk,
                    audio_stop_check_fn stop_fn,
                    void *stop_ctx)
{
    audio_block_t *blk;

    /* Producer closes queue promptly on stop_fn so consumer drains queued blocks FIFO. */
    (void)stop_fn;
    (void)stop_ctx;

    if (q == NULL || !q->initialized || out_blk == NULL) {
        return AUDIO_Q_ERR;
    }
    *out_blk = NULL;

    pthread_mutex_lock(&q->mutex);

    while (q->count == 0u && !q->closed && !q->aborted) {
        struct timespec ts;
        add_ms_monotonic(&ts, AUDIO_Q_WAIT_SLICE_MS);
        (void)pthread_cond_timedwait(&q->not_empty, &q->mutex, &ts);
    }

    if (q->aborted) {
        pthread_mutex_unlock(&q->mutex);
        return AUDIO_Q_ABORTED;
    }
    if (q->count == 0u && q->closed) {
        pthread_mutex_unlock(&q->mutex);
        return AUDIO_Q_CLOSED;
    }

    blk = q->ring[q->head];
    q->ring[q->head] = NULL;
    q->head = (q->head + 1u) % q->capacity;
    q->count--;
    q->stats.dequeued_blocks++;

    pthread_cond_signal(&q->not_full);
    pthread_mutex_unlock(&q->mutex);

    *out_blk = blk;
    return AUDIO_Q_OK;
}

int audio_queue_pop_timed(audio_queue_t *q,
                          audio_block_t **out_blk,
                          long timeout_ms)
{
    audio_block_t *blk;
    struct timespec deadline;

    if (q == NULL || !q->initialized || out_blk == NULL) {
        return AUDIO_Q_ERR;
    }
    *out_blk = NULL;
    if (timeout_ms < 0L) {
        timeout_ms = 0L;
    }
    add_ms_monotonic(&deadline, timeout_ms);

    pthread_mutex_lock(&q->mutex);

    while (q->count == 0u && !q->closed && !q->aborted) {
        int rc = pthread_cond_timedwait(&q->not_empty, &q->mutex, &deadline);
        if (rc == ETIMEDOUT) {
            break;
        }
    }

    if (q->aborted) {
        pthread_mutex_unlock(&q->mutex);
        return AUDIO_Q_ABORTED;
    }
    if (q->count == 0u && q->closed) {
        pthread_mutex_unlock(&q->mutex);
        return AUDIO_Q_CLOSED;
    }
    if (q->count == 0u) {
        pthread_mutex_unlock(&q->mutex);
        return AUDIO_Q_TIMEOUT;
    }

    blk = q->ring[q->head];
    q->ring[q->head] = NULL;
    q->head = (q->head + 1u) % q->capacity;
    q->count--;
    q->stats.dequeued_blocks++;

    pthread_cond_signal(&q->not_full);
    pthread_mutex_unlock(&q->mutex);

    *out_blk = blk;
    return AUDIO_Q_OK;
}

void audio_queue_close(audio_queue_t *q)
{
    if (q == NULL || !q->initialized) {
        return;
    }

    pthread_mutex_lock(&q->mutex);
    q->closed = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->mutex);
}

void audio_queue_abort(audio_queue_t *q)
{
    if (q == NULL || !q->initialized) {
        return;
    }

    pthread_mutex_lock(&q->mutex);
    q->aborted = 1;
    /* Reclaim any queued blocks immediately and account for them so frame math balances */
    while (q->count > 0u) {
        audio_block_t *blk = q->ring[q->head];
        q->ring[q->head] = NULL;
        q->head = (q->head + 1u) % q->capacity;
        q->count--;
        q->stats.discarded_on_abort_blocks++;
        q->stats.discarded_on_abort_frames += blk->frames;
        recycle_locked(q, blk);
    }
    pthread_cond_broadcast(&q->not_empty);
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->mutex);
}

void audio_queue_get_stats(audio_queue_t *q, audio_queue_stats_t *out_stats)
{
    if (q == NULL || !q->initialized || out_stats == NULL) {
        return;
    }

    pthread_mutex_lock(&q->mutex);
    *out_stats = q->stats;
    pthread_mutex_unlock(&q->mutex);
}
