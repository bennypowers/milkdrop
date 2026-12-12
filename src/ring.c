#define _GNU_SOURCE
#include "ring.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

/* Round up to the next power of two, clamped so the mask stays valid. */
static size_t round_up_pow2(size_t v)
{
    size_t p = 2;
    while (p < v && p < ((size_t)1 << 28))
        p <<= 1;
    return p;
}

/* Copy `n_samples` floats from a possibly-wrapping region of the ring into
 * a linear destination, then advance `*pos`. */
static void ring_copy_out(const pcm_ring *ring, size_t *pos, float *dst, size_t n_samples)
{
    size_t first = *pos & ring->mask;
    size_t first_chunk = ring->capacity - first;
    size_t n_first = n_samples < first_chunk ? n_samples : first_chunk;

    memcpy(dst, ring->buffer + first, n_first * sizeof(float));
    if (n_samples > n_first)
        memcpy(dst + n_first, ring->buffer, (n_samples - n_first) * sizeof(float));

    *pos += n_samples;
}

/* Same, but writing into the ring from a linear source. */
static void ring_copy_in(pcm_ring *ring, size_t *pos, const float *src, size_t n_samples)
{
    size_t first = *pos & ring->mask;
    size_t first_chunk = ring->capacity - first;
    size_t n_first = n_samples < first_chunk ? n_samples : first_chunk;

    memcpy(ring->buffer + first, src, n_first * sizeof(float));
    if (n_samples > n_first)
        memcpy(ring->buffer, src + n_first, (n_samples - n_first) * sizeof(float));

    *pos += n_samples;
}

bool pcm_ring_init(pcm_ring *ring, size_t min_frames, int channels)
{
    if (!ring || channels <= 0 || min_frames == 0)
        return false;

    size_t frames = round_up_pow2(min_frames);
    size_t samples = frames * (size_t)channels;

    /* Reject overflow rather than wrapping into a tiny buffer. */
    if (channels != 0 && samples / (size_t)channels != frames)
        return false;

    ring->buffer = calloc(samples, sizeof(float));
    if (!ring->buffer)
        return false;

    ring->capacity = samples;
    ring->mask = samples - 1;
    ring->channels = (size_t)channels;

    atomic_store_explicit(&ring->write_index, 0, memory_order_relaxed);
    atomic_store_explicit(&ring->read_index, 0, memory_order_relaxed);

    log_debug("pcm ring: %zu frames x %zu channels (%zu bytes)",
              frames, (size_t)channels, samples * sizeof(float));
    return true;
}

void pcm_ring_free(pcm_ring *ring)
{
    free(ring->buffer);
    ring->buffer = NULL;
    ring->capacity = 0;
    ring->mask = 0;
    ring->channels = 0;
}

size_t pcm_ring_push(pcm_ring *ring, const float *samples, size_t frame_count)
{
    if (!ring->buffer || !samples || frame_count == 0 || ring->channels == 0)
        return 0;

    size_t write = atomic_load_explicit(&ring->write_index, memory_order_relaxed);
    size_t read = atomic_load_explicit(&ring->read_index, memory_order_acquire);

    size_t free_samples = ring->capacity - (write - read);
    size_t want_samples = frame_count * ring->channels;

    /* Full: drop the incoming frames and return. Deliberately NOT
     * drop-oldest: overwriting samples the consumer has claimed but not
     * yet read is a data race on the buffer itself (TSan flags it, and the
     * consumer would see torn frames). Dropping newest keeps the ring
     * strictly single-writer per region. Worst case the consumer drains a
     * backlog of at most `capacity` stale frames after a render stall. */
    if (want_samples > free_samples) {
        log_debug("pcm ring: full, dropping %zu frames",
                  frame_count - free_samples / ring->channels);
        return 0;
    }

    ring_copy_in(ring, &write, samples, want_samples);

    atomic_store_explicit(&ring->write_index, write, memory_order_release);

    return frame_count;
}

size_t pcm_ring_pop(pcm_ring *ring, float *dst, size_t max_frames)
{
    if (!ring->buffer || !dst || max_frames == 0 || ring->channels == 0)
        return 0;

    size_t read = atomic_load_explicit(&ring->read_index, memory_order_relaxed);
    size_t write = atomic_load_explicit(&ring->write_index, memory_order_acquire);

    size_t available_samples = write - read;
    size_t available_frames = available_samples / ring->channels;

    size_t take_frames = available_frames < max_frames ? available_frames : max_frames;
    size_t take_samples = take_frames * ring->channels;

    /* read_index has exactly one writer (this side), so a plain release
     * store is enough; the producer synchronizes on it with an acquire
     * load. */
    ring_copy_out(ring, &read, dst, take_samples);

    atomic_store_explicit(&ring->read_index, read, memory_order_release);

    return take_frames;
}

size_t pcm_ring_available(const pcm_ring *ring)
{
    if (!ring || ring->channels == 0)
        return 0;
    size_t write = atomic_load_explicit(&((pcm_ring *)ring)->write_index, memory_order_acquire);
    size_t read = atomic_load_explicit(&((pcm_ring *)ring)->read_index, memory_order_relaxed);
    return (write - read) / ring->channels;
}

bool pcm_ring_empty(const pcm_ring *ring)
{
    if (!ring)
        return true;
    size_t write = atomic_load_explicit(&((pcm_ring *)ring)->write_index, memory_order_acquire);
    size_t read = atomic_load_explicit(&((pcm_ring *)ring)->read_index, memory_order_relaxed);
    return write == read;
}

void pcm_ring_reset(pcm_ring *ring)
{
    atomic_store_explicit(&ring->write_index, 0, memory_order_relaxed);
    atomic_store_explicit(&ring->read_index, 0, memory_order_relaxed);
}