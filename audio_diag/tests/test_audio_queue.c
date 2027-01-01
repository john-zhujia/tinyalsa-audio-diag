#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "audio_queue.h"

#define EXPECT_EQ(actual, expected, msg)                                       \
    do {                                                                       \
        if ((actual) != (expected)) {                                          \
            fprintf(stderr, "FAIL: %s (actual=%lld, expected=%lld)\n",         \
                    (msg), (long long)(actual), (long long)(expected));        \
            return 1;                                                          \
        }                                                                      \
    } while (0)

static void sleep_ms(long ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000L;
    ts.tv_nsec = (ms % 1000L) * 1000000L;
    (void)nanosleep(&ts, NULL);
}

static int test_init_validation_and_pool_recycle(void)
{
    audio_queue_t q;
    int i;

    EXPECT_EQ(audio_queue_init(NULL, 4u, 64u, QUEUE_FULL_DROP_NEWEST), -1, "NULL q");
    EXPECT_EQ(audio_queue_init(&q, 0u, 64u, QUEUE_FULL_DROP_NEWEST), -1, "cap=0");
    EXPECT_EQ(audio_queue_init(&q, 4u, 0u, QUEUE_FULL_DROP_NEWEST), -1, "block_bytes=0");
    EXPECT_EQ(audio_queue_init(&q, 4u, 64u, (audio_queue_policy_t)99), -1, "bad policy");

    EXPECT_EQ(audio_queue_init(&q, 2u, 128u, QUEUE_FULL_DROP_NEWEST), 0, "valid init");
    for (i = 0; i < 500; i++) {
        audio_block_t *blk = audio_queue_acquire(&q);
        audio_block_t *popped = NULL;
        if (blk == NULL) {
            fprintf(stderr, "FAIL: acquire returned NULL at iter %d\n", i);
            audio_queue_destroy(&q);
            return 1;
        }
        blk->frames = 32u;
        blk->seq = (uint64_t)i;
        blk->data[0] = (uint8_t)(i & 0xFF);
        EXPECT_EQ(audio_queue_push(&q, blk, NULL, NULL), AUDIO_Q_OK, "push");
        EXPECT_EQ(audio_queue_pop(&q, &popped, NULL, NULL), AUDIO_Q_OK, "pop");
        EXPECT_EQ(popped->seq, (uint64_t)i, "seq match");
        EXPECT_EQ(popped->data[0], (uint8_t)(i & 0xFF), "payload match");
        audio_queue_release(&q, popped);
    }
    audio_queue_destroy(&q);
    return 0;
}

static int test_drop_newest_policy(void)
{
    audio_queue_t q;
    audio_queue_stats_t st;
    uint64_t i;

    EXPECT_EQ(audio_queue_init(&q, 3u, 64u, QUEUE_FULL_DROP_NEWEST), 0, "init drop-newest");
    for (i = 0u; i < 5u; i++) {
        audio_block_t *blk = audio_queue_acquire(&q);
        int rc;
        blk->frames = 100u;
        blk->seq = i;
        rc = audio_queue_push(&q, blk, NULL, NULL);
        if (i < 3u) {
            EXPECT_EQ(rc, AUDIO_Q_OK, "first 3 enqueued");
        } else {
            EXPECT_EQ(rc, AUDIO_Q_DROPPED_NEWEST, "last 2 dropped newest");
        }
    }
    audio_queue_close(&q);

    for (i = 0u; i < 3u; i++) {
        audio_block_t *popped = NULL;
        EXPECT_EQ(audio_queue_pop(&q, &popped, NULL, NULL), AUDIO_Q_OK, "drain oldest 3");
        EXPECT_EQ(popped->seq, i, "expected seq 0,1,2");
        audio_queue_release(&q, popped);
    }
    {
        audio_block_t *popped = NULL;
        EXPECT_EQ(audio_queue_pop(&q, &popped, NULL, NULL), AUDIO_Q_CLOSED, "closed after drain");
    }

    audio_queue_get_stats(&q, &st);
    EXPECT_EQ(st.dropped_blocks, 2u, "dropped_blocks=2");
    EXPECT_EQ(st.dropped_frames, 200u, "dropped_frames=200");
    EXPECT_EQ(st.peak_depth, 3u, "peak_depth=3");
    audio_queue_destroy(&q);
    return 0;
}

static int test_drop_oldest_policy(void)
{
    audio_queue_t q;
    audio_queue_stats_t st;
    uint64_t i;

    EXPECT_EQ(audio_queue_init(&q, 3u, 64u, QUEUE_FULL_DROP_OLDEST), 0, "init drop-oldest");
    for (i = 0u; i < 5u; i++) {
        audio_block_t *blk = audio_queue_acquire(&q);
        int rc;
        blk->frames = 100u;
        blk->seq = i;
        rc = audio_queue_push(&q, blk, NULL, NULL);
        if (i < 3u) {
            EXPECT_EQ(rc, AUDIO_Q_OK, "first 3 enqueued");
        } else {
            EXPECT_EQ(rc, AUDIO_Q_DROPPED_OLDEST, "last 2 evicted oldest");
        }
    }
    audio_queue_close(&q);

    for (i = 2u; i < 5u; i++) {
        audio_block_t *popped = NULL;
        EXPECT_EQ(audio_queue_pop(&q, &popped, NULL, NULL), AUDIO_Q_OK, "drain freshest 3");
        EXPECT_EQ(popped->seq, i, "expected freshest seq 2,3,4");
        audio_queue_release(&q, popped);
    }

    audio_queue_get_stats(&q, &st);
    EXPECT_EQ(st.dropped_blocks, 2u, "dropped_blocks=2");
    EXPECT_EQ(st.dropped_frames, 200u, "dropped_frames=200");
    EXPECT_EQ(st.peak_depth, 3u, "peak_depth=3");
    audio_queue_destroy(&q);
    return 0;
}

typedef struct {
    audio_queue_t *q;
    int            total;
    int            push_rc_on_stop;
} thread_test_ctx_t;

static void *block_producer_fn(void *arg)
{
    thread_test_ctx_t *t = (thread_test_ctx_t *)arg;
    int i;
    for (i = 0; i < t->total; i++) {
        audio_block_t *blk = audio_queue_acquire(t->q);
        int rc;
        blk->frames = 50u;
        blk->seq = (uint64_t)i;
        rc = audio_queue_push(t->q, blk, NULL, NULL);
        if (rc != AUDIO_Q_OK) {
            t->push_rc_on_stop = rc;
            return NULL;
        }
    }
    audio_queue_close(t->q);
    return NULL;
}

static int test_block_policy_multithread_and_abort_wakeup(void)
{
    audio_queue_t q;
    audio_queue_stats_t st;
    thread_test_ctx_t tctx;
    pthread_t tid;
    int received = 0;

    /* 4a. Lossless backpressure under QUEUE_FULL_BLOCK */
    EXPECT_EQ(audio_queue_init(&q, 2u, 64u, QUEUE_FULL_BLOCK), 0, "init block");
    tctx.q = &q;
    tctx.total = 16;
    tctx.push_rc_on_stop = 0;
    EXPECT_EQ(pthread_create(&tid, NULL, block_producer_fn, &tctx), 0, "create prod");

    while (1) {
        audio_block_t *blk = NULL;
        int rc = audio_queue_pop(&q, &blk, NULL, NULL);
        if (rc == AUDIO_Q_CLOSED) {
            break;
        }
        EXPECT_EQ(rc, AUDIO_Q_OK, "pop ok");
        EXPECT_EQ(blk->seq, (uint64_t)received, "exact FIFO order");
        received++;
        sleep_ms(3); /* slower than producer to force blocking */
        audio_queue_release(&q, blk);
    }
    pthread_join(tid, NULL);
    audio_queue_get_stats(&q, &st);
    EXPECT_EQ(received, 16, "all 16 blocks received");
    EXPECT_EQ(st.dropped_blocks, 0u, "0 drops in block mode");
    EXPECT_EQ(st.blocked_pushes > 0u, 1, "producer actually blocked on full queue");
    audio_queue_destroy(&q);

    /* 4b. Abort wakes a producer blocked in QUEUE_FULL_BLOCK immediately */
    EXPECT_EQ(audio_queue_init(&q, 2u, 64u, QUEUE_FULL_BLOCK), 0, "init block abort");
    tctx.q = &q;
    tctx.total = 100;
    tctx.push_rc_on_stop = 0;
    EXPECT_EQ(pthread_create(&tid, NULL, block_producer_fn, &tctx), 0, "create prod abort");

    sleep_ms(30); /* let producer fill cap=2 and block on 3rd push */
    audio_queue_abort(&q);
    pthread_join(tid, NULL);

    audio_queue_get_stats(&q, &st);
    EXPECT_EQ(tctx.push_rc_on_stop, AUDIO_Q_ABORTED, "blocked producer woke with AUDIO_Q_ABORTED");
    EXPECT_EQ(st.discarded_on_abort_blocks, 3u, "2 queued + 1 blocked in-flight accounted on abort");
    EXPECT_EQ(st.discarded_on_abort_frames, 150u, "150 frames accounted on abort");
    audio_queue_destroy(&q);
    return 0;
}

typedef struct {
    pthread_mutex_t mu;
    int             flag;
} stop_flag_t;

static int check_stop_flag(void *ctx)
{
    stop_flag_t *sf = (stop_flag_t *)ctx;
    int v;
    pthread_mutex_lock(&sf->mu);
    v = sf->flag;
    pthread_mutex_unlock(&sf->mu);
    return v;
}

typedef struct {
    audio_queue_t *q;
    stop_flag_t   *sf;
    int            rc;
} stop_wait_ctx_t;

static void *blocked_push_with_stop_fn(void *arg)
{
    stop_wait_ctx_t *sc = (stop_wait_ctx_t *)arg;
    audio_block_t *blk = audio_queue_acquire(sc->q);
    blk->frames = 80u;
    sc->rc = audio_queue_push(sc->q, blk, check_stop_flag, sc->sf);
    return NULL;
}

static int test_stop_predicate_wakes_blocked_producer(void)
{
    audio_queue_t q;
    stop_flag_t sf;
    stop_wait_ctx_t sc;
    audio_block_t *b0;
    pthread_t tid;
    audio_queue_stats_t st;

    pthread_mutex_init(&sf.mu, NULL);
    sf.flag = 0;

    EXPECT_EQ(audio_queue_init(&q, 1u, 64u, QUEUE_FULL_BLOCK), 0, "init cap=1 block");
    b0 = audio_queue_acquire(&q);
    b0->frames = 80u;
    EXPECT_EQ(audio_queue_push(&q, b0, NULL, NULL), AUDIO_Q_OK, "fill cap=1");

    sc.q = &q;
    sc.sf = &sf;
    sc.rc = -99;
    EXPECT_EQ(pthread_create(&tid, NULL, blocked_push_with_stop_fn, &sc), 0, "spawn blocked pusher");

    sleep_ms(30);
    pthread_mutex_lock(&sf.mu);
    sf.flag = 1;
    pthread_mutex_unlock(&sf.mu);

    pthread_join(tid, NULL);
    EXPECT_EQ(sc.rc, AUDIO_Q_STOPPED, "stop predicate woke blocked push");

    audio_queue_get_stats(&q, &st);
    EXPECT_EQ(st.discarded_on_abort_frames, 80u, "stopped in-flight block accounted");

    audio_queue_close(&q);
    {
        audio_block_t *drained = NULL;
        EXPECT_EQ(audio_queue_pop(&q, &drained, NULL, NULL), AUDIO_Q_OK, "drain b0");
        audio_queue_release(&q, drained);
    }
    audio_queue_destroy(&q);
    pthread_mutex_destroy(&sf.mu);
    return 0;
}

static int test_pop_timed_empty_then_ready(void)
{
    audio_queue_t q;
    audio_block_t *blk = NULL;
    audio_block_t *in_blk = NULL;

    EXPECT_EQ(audio_queue_init(&q, 2u, 64u, QUEUE_FULL_DROP_NEWEST), 0, "init timed");
    /* Empty open queue must return AUDIO_Q_TIMEOUT after bounded wait */
    EXPECT_EQ(audio_queue_pop_timed(&q, &blk, 15L), AUDIO_Q_TIMEOUT, "timed pop empty timeout");
    EXPECT_EQ(blk == NULL, 1, "out_blk NULL on timeout");

    in_blk = audio_queue_acquire(&q);
    in_blk->frames = 16u;
    in_blk->seq = 77u;
    EXPECT_EQ(audio_queue_push(&q, in_blk, NULL, NULL), AUDIO_Q_OK, "push timed");
    EXPECT_EQ(audio_queue_pop_timed(&q, &blk, 50L), AUDIO_Q_OK, "timed pop ok");
    EXPECT_EQ(blk->seq, 77u, "timed pop seq");
    audio_queue_release(&q, blk);

    audio_queue_close(&q);
    EXPECT_EQ(audio_queue_pop_timed(&q, &blk, 15L), AUDIO_Q_CLOSED, "timed pop closed");
    audio_queue_destroy(&q);
    return 0;
}

int main(void)
{
    if (test_init_validation_and_pool_recycle() != 0) return 1;
    if (test_drop_newest_policy() != 0) return 1;
    if (test_drop_oldest_policy() != 0) return 1;
    if (test_block_policy_multithread_and_abort_wakeup() != 0) return 1;
    if (test_stop_predicate_wakes_blocked_producer() != 0) return 1;
    if (test_pop_timed_empty_then_ready() != 0) return 1;

    printf("ALL audio_queue tests PASSED! (6/6 suites)\n");
    return 0;
}
