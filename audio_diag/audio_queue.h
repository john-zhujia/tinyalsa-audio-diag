#ifndef AUDIO_QUEUE_H
#define AUDIO_QUEUE_H

#include <pthread.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    QUEUE_FULL_DROP_NEWEST = 0, /* Reject incoming block when full (non-blocking producer) */
    QUEUE_FULL_DROP_OLDEST = 1, /* Evict oldest queued block to keep freshest audio */
    QUEUE_FULL_BLOCK       = 2  /* Backpressure producer until consumer frees a slot */
} audio_queue_policy_t;

typedef enum {
    AUDIO_Q_OK             =  0, /* Enqueued / dequeued normally */
    AUDIO_Q_DROPPED_NEWEST =  1, /* Full: incoming block dropped and recycled */
    AUDIO_Q_DROPPED_OLDEST =  2, /* Full: oldest block evicted, incoming block enqueued */
    AUDIO_Q_CLOSED         =  3, /* Graceful EOF/stop (empty after close) or aborted */
    AUDIO_Q_ABORTED        =  4, /* Consumer/system aborted queue immediately */
    AUDIO_Q_STOPPED        =  5, /* External stop predicate fired while waiting */
    AUDIO_Q_TIMEOUT        =  6, /* Timed pop expired with queue still empty */
    AUDIO_Q_ERR            = -1  /* Invalid argument or OS error */
} audio_queue_status_t;

/* Callback checked periodically during bounded waits so SIGINT wakes blocked threads safely. */
typedef int (*audio_stop_check_fn)(void *ctx);

/* Pre-allocated fixed-capacity audio block with explicit single-owner lifecycle:
 *   FREE_POOL -> PRODUCER (acquire) -> READY_QUEUE (push) -> CONSUMER (pop) -> FREE_POOL (release)
 */
typedef struct {
    uint8_t *data;
    uint32_t capacity_bytes;
    uint32_t frames;
    uint64_t seq;
    int64_t  capture_ts_ms;
} audio_block_t;

typedef struct {
    uint64_t enqueued_blocks;
    uint64_t dequeued_blocks;
    uint64_t dropped_blocks;            /* Application-layer drops (NEVER ALSA XRUN) */
    uint64_t dropped_frames;
    uint64_t discarded_on_abort_blocks; /* Remaining queued blocks discarded on consumer abort */
    uint64_t discarded_on_abort_frames;
    uint64_t blocked_pushes;            /* Times producer waited under QUEUE_FULL_BLOCK */
    uint32_t peak_depth;                /* High-water mark of queued blocks */
} audio_queue_stats_t;

typedef struct {
    audio_block_t      *pool;        /* Total pool_size = capacity + 2 blocks */
    uint32_t            pool_size;
    audio_block_t     **free_stack;  /* Stack of currently free blocks */
    uint32_t            free_count;

    audio_block_t     **ring;        /* Ready ring buffer of size `capacity` */
    uint32_t            capacity;
    uint32_t            head;
    uint32_t            tail;
    uint32_t            count;

    audio_queue_policy_t policy;
    int                  closed;     /* Producer finished; consumer drains remaining blocks */
    int                  aborted;    /* Fatal consumer/system abort; wake everyone immediately */

    audio_queue_stats_t  stats;

    pthread_mutex_t      mutex;
    pthread_cond_t       not_empty;  /* Uses CLOCK_MONOTONIC */
    pthread_cond_t       not_full;   /* Uses CLOCK_MONOTONIC */
    int                  initialized;
} audio_queue_t;

/* Initializes bounded queue with `capacity` ready slots and `capacity + 2` pre-allocated blocks.
 * Returns 0 on success, -1 on invalid arguments or OOM. */
int audio_queue_init(audio_queue_t *q,
                     uint32_t capacity,
                     uint32_t block_bytes,
                     audio_queue_policy_t policy);

/* Frees all buffers and destroys mutex/condvars. Caller must join worker threads first. */
void audio_queue_destroy(audio_queue_t *q);

/* Producer acquires an exclusive block from the free pool (non-blocking, O(1)).
 * Returns NULL only if queue is invalid or protocol invariant is violated. */
audio_block_t *audio_queue_acquire(audio_queue_t *q);

/* Returns a block directly to the free pool (used by consumer after writing,
 * or by producer if capture failed before pushing). */
void audio_queue_release(audio_queue_t *q, audio_block_t *blk);

/* Producer transfers ownership of `blk` into the ready queue.
 * - On AUDIO_Q_OK / AUDIO_Q_DROPPED_OLDEST: queue now owns `blk`.
 * - On AUDIO_Q_DROPPED_NEWEST / AUDIO_Q_CLOSED / AUDIO_Q_ABORTED / AUDIO_Q_STOPPED:
 *   queue automatically recycles `blk` back into the free pool (caller must NOT touch `blk`).
 */
int audio_queue_push(audio_queue_t *q,
                     audio_block_t *blk,
                     audio_stop_check_fn stop_fn,
                     void *stop_ctx);

/* Consumer dequeues the next ready block (transfers ownership to consumer).
 * Blocks in bounded CLOCK_MONOTONIC slices until a block arrives, queue closes & empties,
 * or queue is aborted. Consumer MUST call audio_queue_release(q, blk) when finished. */
int audio_queue_pop(audio_queue_t *q,
                    audio_block_t **out_blk,
                    audio_stop_check_fn stop_fn,
                    void *stop_ctx);

/* Bounded-timeout variant of audio_queue_pop() so consumers servicing an event/IPC bus
 * never starve control queries while waiting on an empty queue.
 * Returns AUDIO_Q_OK, AUDIO_Q_TIMEOUT, AUDIO_Q_CLOSED, AUDIO_Q_ABORTED, or AUDIO_Q_ERR. */
int audio_queue_pop_timed(audio_queue_t *q,
                          audio_block_t **out_blk,
                          long timeout_ms);

/* Graceful close by producer: no more pushes; consumer drains remaining queued blocks. */
void audio_queue_close(audio_queue_t *q);

/* Immediate abort (e.g. consumer file write failure): wakes producer & consumer immediately
 * and records any remaining queued blocks as discarded_on_abort. */
void audio_queue_abort(audio_queue_t *q);

/* Thread-safe snapshot of queue statistics. */
void audio_queue_get_stats(audio_queue_t *q, audio_queue_stats_t *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_QUEUE_H */
