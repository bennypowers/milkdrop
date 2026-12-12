#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Single-producer / single-consumer ring of interleaved float samples.
 *
 * The PipeWire process callback is the only writer of write_index; the
 * render thread is the only reader and the only writer of read_index.
 * Neither side ever touches the other's index, and the producer only writes
 * into samples the consumer has not claimed yet, so the data buffer itself
 * is race-free (TSan-clean), not just the indices. When the ring is full
 * the producer drops the *incoming* frames rather than stalling the realtime
 * thread: a visualizer that briefly shows slightly old audio beats one that
 * underruns the sound card or reads torn samples. */

typedef struct {
    float *buffer;
    size_t capacity;   /* Power of two, in float samples (interleaved). */
    size_t mask;       /* capacity - 1 */
    size_t channels;   /* Fixed at init; interleaved frames. */

    /* Written by the producer, read by the consumer. */
    _Atomic size_t write_index;
    /* Written by the consumer, read by the producer. */
    _Atomic size_t read_index;
} pcm_ring;

/* Allocate a ring holding at least `min_frames` interleaved frames of
 * `channels` channels. Capacity is rounded up to a power of two.
 * Returns false if allocation failed. */
bool pcm_ring_init(pcm_ring *ring, size_t min_frames, int channels);

void pcm_ring_free(pcm_ring *ring);

/* Producer side. Writes `frame_count` interleaved frames from `samples`,
 * or drops them all and returns 0 when the ring cannot hold them. Never
 * blocks, never overwrites unread samples. */
size_t pcm_ring_push(pcm_ring *ring, const float *samples, size_t frame_count);

/* Consumer side. Copies up to `max_frames` frames into `dst` and returns
 * how many were copied. Never blocks. */
size_t pcm_ring_pop(pcm_ring *ring, float *dst, size_t max_frames);

/* Frames currently buffered. */
size_t pcm_ring_available(const pcm_ring *ring);

/* True when nothing has been written or read since the last reset. */
bool pcm_ring_empty(const pcm_ring *ring);

void pcm_ring_reset(pcm_ring *ring);