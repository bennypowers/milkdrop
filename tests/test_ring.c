#define _GNU_SOURCE
#include "ring.h"
#include "test.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>

/* Ring capacity with init(8192, 2): 16384 samples = 8192 stereo frames. */
#define FRAMES 8192

static void test_init_and_empty(void)
{
    pcm_ring ring;
    CHECK(pcm_ring_init(&ring, 8192, 2));
    CHECK(pcm_ring_empty(&ring));
    CHECK(pcm_ring_available(&ring) == 0);
    CHECK(pcm_ring_pop(&ring, NULL, 0) == 0);

    float dst[4];
    CHECK(pcm_ring_pop(&ring, dst, 4) == 0);
    CHECK(pcm_ring_empty(&ring));

    /* Bad arguments. */
    CHECK(!pcm_ring_init(&ring, 0, 2));
    CHECK(!pcm_ring_init(&ring, 8, 0));

    pcm_ring_free(&ring);
    CHECK(ring.buffer == NULL);
}

static void test_roundtrip(void)
{
    pcm_ring ring;
    CHECK(pcm_ring_init(&ring, 8192, 2));

    enum { N = 100 };
    float src[N * 2];
    for (int i = 0; i < N; i++) {
        src[i * 2 + 0] = (float)i;
        src[i * 2 + 1] = (float)i + 0.5f;
    }
    CHECK(pcm_ring_push(&ring, src, N) == N);
    CHECK(pcm_ring_available(&ring) == N);

    float dst[N * 2];
    CHECK(pcm_ring_pop(&ring, dst, N) == N);
    CHECK(memcmp(src, dst, sizeof(src)) == 0);
    CHECK(pcm_ring_empty(&ring));

    /* Partial pop leaves the remainder. */
    CHECK(pcm_ring_push(&ring, src, N) == N);
    CHECK(pcm_ring_pop(&ring, dst, 40) == 40);
    CHECK(pcm_ring_available(&ring) == N - 40);
    CHECK(memcmp(src, dst, 40 * 2 * sizeof(float)) == 0);

    pcm_ring_free(&ring);
}

static void test_wraparound(void)
{
    pcm_ring ring;
    CHECK(pcm_ring_init(&ring, 8192, 2));

    /* Alternate big push/pop cycles so the indices run past the capacity
     * and the copy paths have to handle wrapping. */
    enum { CHUNK = 3000 };
    float buf[CHUNK * 2];
    for (int rep = 0; rep < 6; rep++) {
        for (int i = 0; i < CHUNK; i++) {
            buf[i * 2 + 0] = (float)(rep * CHUNK + i);
            buf[i * 2 + 1] = (float)(rep * CHUNK + i);
        }
        CHECK(pcm_ring_push(&ring, buf, CHUNK) == CHUNK);

        float out[CHUNK * 2];
        CHECK(pcm_ring_pop(&ring, out, CHUNK) == CHUNK);
        for (int i = 0; i < CHUNK; i++)
            CHECK(out[i * 2 + 0] == (float)(rep * CHUNK + i));
    }

    pcm_ring_free(&ring);
}

static void test_drop_newest(void)
{
    pcm_ring ring;
    CHECK(pcm_ring_init(&ring, 8192, 2));

    /* Fill the ring exactly, then push more: the incoming frames must be
     * dropped whole, leaving the buffered (oldest) data intact. */
    float src[FRAMES * 2];
    for (int i = 0; i < FRAMES; i++) {
        src[i * 2 + 0] = (float)i;
        src[i * 2 + 1] = (float)i;
    }
    CHECK(pcm_ring_push(&ring, src, FRAMES) == FRAMES);

    enum { EXTRA = 1024 };
    float extra[EXTRA * 2];
    for (int i = 0; i < EXTRA; i++) {
        extra[i * 2 + 0] = (float)(FRAMES + i);
        extra[i * 2 + 1] = (float)(FRAMES + i);
    }
    CHECK(pcm_ring_push(&ring, extra, EXTRA) == 0); /* dropped */
    CHECK(pcm_ring_available(&ring) == FRAMES);

    float out[FRAMES * 2];
    CHECK(pcm_ring_pop(&ring, out, FRAMES) == FRAMES);
    CHECK(out[0] == 0.0f);                          /* oldest kept */
    CHECK(out[(FRAMES - 1) * 2] == (float)(FRAMES - 1)); /* nothing newer */

    /* Room freed by popping makes the next push succeed again. */
    CHECK(pcm_ring_push(&ring, extra, EXTRA) == EXTRA);

    pcm_ring_free(&ring);
}

/* Producer fills the ring with exactly FRAMES frames (no overflow can
 * occur because nothing is popped until the end), while a consumer thread
 * spins on pcm_ring_available. Exact content continuity is then
 * deterministic even with two threads running. */
static pcm_ring conc_ring;
static _Atomic int conc_done = 0;

static void *conc_producer(void *unused)
{
    (void)unused;
    float frame[2];
    for (int i = 0; i < FRAMES; i++) {
        frame[0] = (float)i;
        frame[1] = (float)i;
        pcm_ring_push(&conc_ring, frame, 1);
        if ((i & 127) == 0)
            sched_yield();
    }
    atomic_store(&conc_done, 1);
    return NULL;
}

static void *conc_consumer(void *unused)
{
    (void)unused;
    float out[FRAMES * 2];
    size_t got = 0;
    while (got < FRAMES) {
        if (pcm_ring_available(&conc_ring) > 0) {
            size_t n = pcm_ring_pop(&conc_ring, out + got * 2, FRAMES - got);
            got += n;
        } else {
            sched_yield();
        }
    }
    for (size_t i = 0; i < FRAMES; i++) {
        if (out[i * 2 + 0] != (float)i || out[i * 2 + 1] != (float)i) {
            fprintf(stderr, "FAIL: frame %zu corrupted (%g, %g)\n",
                    i, out[i * 2 + 0], out[i * 2 + 1]);
            test_failures++;
            break;
        }
    }
    return NULL;
}

static void test_concurrency(void)
{
    CHECK(pcm_ring_init(&conc_ring, 8192, 2));

    pthread_t prod, cons;
    pthread_create(&prod, NULL, conc_producer, NULL);
    pthread_create(&cons, NULL, conc_consumer, NULL);
    pthread_join(prod, NULL);
    pthread_join(cons, NULL);

    CHECK(atomic_load(&conc_done) == 1);
    CHECK(pcm_ring_empty(&conc_ring));

    pcm_ring_free(&conc_ring);
}

/* Hammer both sides concurrently with overflow; assert only the invariants
 * (no crash, no torn index state). Mainly here to give TSan something to
 * chew on. */
static _Atomic int hammer_stop = 0;

static void *hammer_producer(void *unused)
{
    (void)unused;
    float frame[2];
    int seq = 0;
    while (!atomic_load_explicit(&hammer_stop, memory_order_relaxed)) {
        frame[0] = (float)(seq % 1000);
        frame[1] = (float)(seq % 1000);
        pcm_ring_push(&conc_ring, frame, 1);
        seq++;
    }
    return NULL;
}

static void *hammer_consumer(void *unused)
{
    (void)unused;
    float out[2];
    while (!atomic_load_explicit(&hammer_stop, memory_order_relaxed)) {
        pcm_ring_pop(&conc_ring, out, 1);
        sched_yield();
    }
    return NULL;
}

static void test_concurrency_hammer(void)
{
    CHECK(pcm_ring_init(&conc_ring, 8192, 2));

    pthread_t prod, cons;
    pthread_create(&prod, NULL, hammer_producer, NULL);
    pthread_create(&cons, NULL, hammer_consumer, NULL);
    usleep(200000);
    atomic_store(&hammer_stop, 1);
    pthread_join(prod, NULL);
    pthread_join(cons, NULL);

    size_t avail = pcm_ring_available(&conc_ring);
    CHECK(avail <= FRAMES); /* never more than capacity */

    pcm_ring_free(&conc_ring);
}

int main(void)
{
    RUN(test_init_and_empty);
    RUN(test_roundtrip);
    RUN(test_wraparound);
    RUN(test_drop_newest);
    RUN(test_concurrency);
    RUN(test_concurrency_hammer);
    TEST_MAIN_RETURN
}