#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <pthread.h>

#include <pipewire/pipewire.h>

#include "ring.h"

/* PipeWire capture, on its own thread.
 *
 * Captures whatever the system is playing. PipeWire's native API has no
 * "default sink" concept, so sink choice is heuristic:
 *
 *   1. A ".monitor" node wins when one exists (classic ALSA-card behaviour:
 *      a recording source mirroring playback).
 *   2. Otherwise target the sink that playback streams are actually linked
 *      to. Links appear as registry globals, so counting them per sink
 *      identifies the sink in use; when the busiest sink changes (output
 *      device switched mid-song) the stream reconnects to the new one.
 *
 * Data lands in an SPSC ring that the render thread drains. pcm_add_* is not
 * documented as thread safe, and the ring also decouples the realtime audio
 * thread from a render thread that may stall on the GPU. */

#define MAX_SINKS 8

typedef struct {
    uint32_t id;
    char name[128];
    char *serial;
    uint32_t link_count;   /* links from playback streams into this sink */
} sink_info;

typedef struct {
    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_registry *registry;
    struct spa_hook registry_hook;
    struct pw_stream *stream;

    pcm_ring ring;

    /* Negotiated format. */
    uint32_t rate;
    uint32_t channels;
    bool is_float;      /* true for F32, false for integer PCM */
    int sample_bytes;   /* bytes per sample per channel */

    /* Monitor node, when one exists. Preferred capture target. */
    char monitor_name[128];
    char *monitor_serial;
    uint32_t monitor_id;
    bool have_monitor;

    /* All known sinks, with per-sink link counts. */
    sink_info sinks[MAX_SINKS];
    size_t n_sinks;

    /* Sink-override from config, if any. Empty means automatic. */
    char sink_override[128];

    /* The sink id we last targeted, for retarget detection. */
    uint32_t target_sink_id;
    bool have_target_sink;

    /* Set by the registry listener when the global we target (sink or
     * monitor) goes away. The capture thread checks it after every wake and
     * reconnects immediately, instead of waiting out the 1 Hz retry pacing.
     * The pacing remains as backoff for failures we did not see coming
     * (profile switches, daemon restarts). */
    _Atomic bool target_gone;

    /* Timestamp of the last buffer that carried audible signal. Capture
     * streams deliver silence continuously while a sink exists, so sample
     * *arrival* is not a usable idle signal; peak energy is. */
    _Atomic uint64_t last_active_ns;

    /* Capture thread handle; joined on stop so teardown cannot race it. */
    pthread_t thread;
    bool thread_started;

    /* Statistics. */
    _Atomic bool streaming;

    bool running;
    _Atomic bool quit;
} audio_capture;

/* Start capture. `sink_override` may be NULL. Returns false if the PipeWire
 * connection could not be established; a failed stream connect is not fatal
 * (the sink may appear later), so this only fails on hard errors. */
bool audio_capture_start(audio_capture *cap, const char *sink_override);

/* Stop and join the thread. */
void audio_capture_stop(audio_capture *cap);

/* Seconds since the last *audible* buffer, or -1 if nothing audible has
 * ever been captured. Used by the render loop to decide when to throttle. */
double audio_capture_silence_seconds(const audio_capture *cap);

/* True while a stream is actively producing samples. */
bool audio_capture_is_streaming(const audio_capture *cap);

/* Frames available in the ring right now. */
size_t audio_capture_available(const audio_capture *cap);