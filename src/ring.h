#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Single-producer / single-consumer ring of interleaved float samples.
 *
 * The PipeWire process callback is the only writer; the render thread is the
 * only reader. Indices are plain size_t with one-way release/acquire style
 * ordering via __atomic, so the producer never blocks on the consumer and
 * vice versa. When the ring is full the producer drops the oldest audio
 * rather than stalling the realtime thread: a visualizer that skips a few
 * milliseconds is far better than one that underruns the sound card. */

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

/* Producer side. Writes `frame_count` interleaved frames from `samples`.
 * Drops the oldest data when full and reports how many frames were
 * discarded. Never blocks. */
size_t pcm_ring_push(pcm_ring *ring, const float *samples, size_t frame_count);

/* Consumer side. Copies up to `max_frames` frames into `dst` and returns
 * how many were copied. Never blocks. */
size_t pcm_ring_pop(pcm_ring *ring, float *dst, size_t max_frames);

/* Frames currently buffered. */
size_t pcm_ring_available(const pcm_ring *ring);

/* True when nothing has been written or read since the last reset. */
bool pcm_ring_empty(const pcm_ring *ring);

void pcm_ring_reset(pcm_ring *ring);