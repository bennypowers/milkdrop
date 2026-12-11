#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <pipewire/pipewire.h>

#include "ring.h"

/* PipeWire capture, on its own thread.
 *
 * The stream is bound to the default sink's monitor, which is what makes
 * "capture whatever the system is playing" work: PipeWire follows sink
 * changes (HDMI -> headphones) on its own, no extra code here. The monitor
 * is resolved through the registry rather than a hardcoded node id, so a
 * sink being removed and replaced rebinds automatically.
 *
 * Data lands in an SPSC ring that the render thread drains. pcm_add_* is not
 * documented as thread safe, and the ring also decouples the realtime audio
 * thread from a render thread that may stall on the GPU. */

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

    /* Target we are currently bound to. A monitor node is preferred; a sink
     * targeted by object.serial is the fallback for setups that expose no
     * monitors at all. */
    char monitor_name[128];
    char *monitor_serial;
    uint32_t monitor_id;
    bool have_monitor;

    char sink_name[128];
    char *sink_serial;
    uint32_t sink_id;
    bool have_sink;

    /* Sink-override from config, if any. Empty means "default sink". */
    char sink_override[128];

    /* Statistics for the idle throttle. */
    _Atomic uint64_t last_sample_ns;
    _Atomic bool streaming;

    bool running;
    bool quit;
} audio_capture;

/* Start capture. `sink_override` may be NULL. Returns false if the PipeWire
 * connection could not be established; a failed stream connect is not fatal
 * (the monitor may appear later), so this only fails on hard errors. */
bool audio_capture_start(audio_capture *cap, const char *sink_override);

/* Stop and join the thread. */
void audio_capture_stop(audio_capture *cap);

/* Seconds since the last audio sample arrived, or -1 if never. Used by the
 * render loop to decide when to throttle. */
double audio_capture_silence_seconds(const audio_capture *cap);

/* True while a stream is actively producing samples. */
bool audio_capture_is_streaming(const audio_capture *cap);

/* Frames available in the ring right now. */
size_t audio_capture_available(const audio_capture *cap);