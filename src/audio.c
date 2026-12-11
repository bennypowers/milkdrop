#define _GNU_SOURCE
#include "audio.h"
#include "util.h"

#include <spa/param/audio/format-utils.h>
#include <spa/param/audio/raw.h>
#include <spa/param/format-utils.h>
#include <spa/utils/result.h>
#include <spa/utils/string.h>

#include <pthread.h>

#include <errno.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Ring depth: a few thousand frames absorbs render-thread stalls without
 * adding audible latency to the visualizer's response. */
#define RING_FRAMES 8192

/* How long a monitor node name we are willing to track. */
#define MAX_NAME 128

/* ------------------------------------------------------------------------ */
/* Registry                                                                  */
/* ------------------------------------------------------------------------ */

typedef struct {
    audio_capture *cap;
} registry_data;

static void registry_global(void *data, uint32_t id, uint32_t permissions,
                            const char *type, uint32_t version,
                            const struct spa_dict *props)
{
    audio_capture *cap = data;
    (void)permissions;
    (void)version;

    if (!spa_streq(type, PW_TYPE_INTERFACE_Node))
        return;

    const char *media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
    const char *node_name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
    const char *serial = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL);

    if (!media_class || !node_name)
        return;

    size_t name_len = strlen(node_name);
    bool is_monitor = name_len > 8 &&
                      strcmp(node_name + name_len - 8, ".monitor") == 0;

    /* Two ways to capture system audio, in order of preference:
     *
     * 1. A ".monitor" node. This is the classic ALSA-card behaviour: the
     *    card exposes a recording source that mirrors playback. Some
     *    configurations (notably Pulse/PipeWire-pulse and some WirePlumber
     *    setups) do not create these at all.
     *
     * 2. The sink itself, targeted by its object.serial. A capture stream
     *    aimed at an Audio/Sink taps the sink's input, which is exactly the
     *    audio being played. This works wherever monitors are absent.
     *
     * Monitors are preferred when present because they are unambiguously
     * "whatever is playing", independent of link topology. */
    bool is_sink = spa_streq(media_class, "Audio/Sink");
    bool is_monitor_of_output = is_monitor &&
                                spa_streq(media_class, "Stream/Output/Audio");

    if (!is_monitor_of_output && !is_sink)
        return;

    /* An explicit override wins over automatic discovery. It may name a
     * node or a serial, so match either. */
    if (cap->sink_override[0] != '\0') {
        bool matches = spa_strstartswith(node_name, cap->sink_override);
        if (!matches && serial && strcmp(serial, cap->sink_override) == 0)
            matches = true;
        if (!matches)
            return;
    } else if (is_monitor_of_output) {
        /* Prefer monitors, but remember a sink as a fallback in case no
         * monitor ever shows up. */
        if (cap->have_monitor)
            return;
    } else if (cap->have_sink) {
        return;
    }

    if (is_monitor_of_output) {
        snprintf(cap->monitor_name, sizeof(cap->monitor_name), "%s", node_name);
        cap->monitor_serial = serial ? strdup(serial) : NULL;
        cap->monitor_id = id;
        cap->have_monitor = true;
        log_info("audio: found sink monitor \"%s\" (id %u, serial %s)",
                 node_name, id, serial ? serial : "?");
    } else {
        snprintf(cap->sink_name, sizeof(cap->sink_name), "%s", node_name);
        cap->sink_serial = serial ? strdup(serial) : NULL;
        cap->sink_id = id;
        cap->have_sink = true;
        log_debug("audio: found sink \"%s\" (id %u, serial %s)",
                  node_name, id, serial ? serial : "?");
    }
}

static const struct pw_registry_events registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = registry_global,
};

/* ------------------------------------------------------------------------ */
/* Stream                                                                    */
/* ------------------------------------------------------------------------ */

static void on_stream_state_changed(void *data, enum pw_stream_state old,
                                    enum pw_stream_state state, const char *error)
{
    audio_capture *cap = data;
    (void)old;

    switch (state) {
    case PW_STREAM_STATE_STREAMING:
        atomic_store_explicit(&cap->streaming, true, memory_order_relaxed);
        log_info("audio: streaming");
        break;
    case PW_STREAM_STATE_ERROR:
        log_error("audio: stream error: %s", error ? error : "(unspecified)");
        break;
    case PW_STREAM_STATE_PAUSED:
    case PW_STREAM_STATE_CONNECTING:
    case PW_STREAM_STATE_UNCONNECTED:
        atomic_store_explicit(&cap->streaming, false, memory_order_relaxed);
        break;
    default:
        break;
    }
}

/* Downmix an arbitrary channel count to stereo, writing into dst.
 * `src` holds `frame_count` interleaved frames of `channels` channels. */
static void downmix_to_stereo(const float *src, float *dst,
                              size_t frame_count, size_t channels,
                              bool src_is_float, int src_sample_bytes)
{
    if (channels == 2 && src_is_float && src_sample_bytes == 4) {
        memcpy(dst, src, frame_count * 2 * sizeof(float));
        return;
    }

    for (size_t i = 0; i < frame_count; i++) {
        float left = 0.0f, right = 0.0f;

        for (size_t c = 0; c < channels; c++) {
            const float *base = src + i * channels;
            float sample;

            if (src_is_float && src_sample_bytes == 4) {
                sample = base[c];
            } else if (!src_is_float && src_sample_bytes == 2) {
                const int16_t *i16 = (const int16_t *)src;
                sample = (float)i16[i * channels + c] / 32768.0f;
            } else if (!src_is_float && src_sample_bytes == 4) {
                const int32_t *i32 = (const int32_t *)src;
                sample = (float)i32[i * channels + c] / 2147483648.0f;
            } else {
                sample = 0.0f;
            }

            /* Fold everything into both channels. A proper matrix would keep
             * surrounds distinct, but for a visualizer the aggregate energy
             * is what matters, and this keeps the RT path branch-free. */
            left += sample;
            right += sample;
        }

        dst[i * 2 + 0] = left;
        dst[i * 2 + 1] = right;
    }
}

static void on_process(void *data)
{
    audio_capture *cap = data;

    struct pw_buffer *buf = pw_stream_dequeue_buffer(cap->stream);
    if (!buf)
        return;

    struct spa_buffer *spa_buf = buf->buffer;
    if (!spa_buf || spa_buf->n_datas == 0 || !spa_buf->datas[0].data) {
        pw_stream_queue_buffer(cap->stream, buf);
        return;
    }

    struct spa_data *d = &spa_buf->datas[0];
    if (!d->data || !d->chunk)
        return;

    size_t frame_size = (size_t)(cap->channels * cap->sample_bytes);
    if (frame_size == 0)
        return;

    size_t frame_count = d->chunk->size / frame_size;

    if (frame_count == 0) {
        pw_stream_queue_buffer(cap->stream, buf);
        return;
    }

    /* Convert into a scratch stereo float buffer, then hand it to the ring.
     * Allocation happens once per stream, not per buffer. */
    static __thread float *scratch = NULL;
    static __thread size_t scratch_frames = 0;

    if (scratch_frames < frame_count) {
        free(scratch);
        scratch = malloc(frame_count * 2 * sizeof(float));
        scratch_frames = scratch ? frame_count : 0;
        if (!scratch) {
            pw_stream_queue_buffer(cap->stream, buf);
            return;
        }
    }

    /* The chunk offset is relative to the mapped data region. */
    const char *base = (const char *)d->data + d->chunk->offset;

    downmix_to_stereo((const float *)base, scratch,
                      frame_count, cap->channels, cap->is_float, cap->sample_bytes);

    pcm_ring_push(&cap->ring, scratch, frame_count);

    atomic_store_explicit(&cap->last_sample_ns, (uint64_t)monotonic_seconds() * 1000000000ull,
                          memory_order_relaxed);

    buf->size = (uint64_t)frame_count;
    pw_stream_queue_buffer(cap->stream, buf);
}

static void on_param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
    audio_capture *cap = data;

    if (id != SPA_PARAM_Format || !param)
        return;

    struct spa_audio_info_raw info;
    if (spa_format_audio_raw_parse(param, &info) < 0) {
        log_warn("audio: could not parse negotiated format");
        return;
    }

    cap->rate = info.rate;
    cap->channels = info.channels ? info.channels : 2;

    switch (info.format) {
    case SPA_AUDIO_FORMAT_F32P:
    case SPA_AUDIO_FORMAT_F32_LE:
        cap->is_float = true;
        cap->sample_bytes = 4;
        break;
    case SPA_AUDIO_FORMAT_S16P:
    case SPA_AUDIO_FORMAT_S16_LE:
        cap->is_float = false;
        cap->sample_bytes = 2;
        break;
    case SPA_AUDIO_FORMAT_S32P:
    case SPA_AUDIO_FORMAT_S32_LE:
        cap->is_float = false;
        cap->sample_bytes = 4;
        break;
    default:
        log_warn("audio: unsupported format %d, falling back to S16", (int)info.format);
        cap->is_float = false;
        cap->sample_bytes = 2;
        break;
    }

    log_info("audio: negotiated %u Hz, %u channels, %s %d-byte",
             cap->rate, cap->channels,
             cap->is_float ? "float" : "int", cap->sample_bytes);
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_stream_state_changed,
    .param_changed = on_param_changed,
    .process = on_process,
};

/* ------------------------------------------------------------------------ */
/* Format proposal                                                           */
/* ------------------------------------------------------------------------ */

/* Ask for 32-bit float stereo first, then 16-bit. projectM wants float, and
 * PipeWire converts from the sink's native format when float is unavailable.
 * A zero rate means "whatever the sink runs at". */
static bool build_formats(const struct spa_pod **params, uint32_t n_params,
                          struct spa_pod_builder *builder,
                          uint8_t *buffer, size_t buffer_size)
{
    spa_pod_builder_init(builder, buffer, buffer_size);

    struct spa_audio_info_raw formats[] = {
        SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_F32P,
                                .rate = 0,
                                .channels = 2,
                                .position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR }),
        SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16P,
                                .rate = 0,
                                .channels = 2,
                                .position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR }),
    };

    for (size_t i = 0; i < 2; i++) {
        const struct spa_pod *pod =
            spa_format_audio_raw_build(builder, SPA_PARAM_EnumFormat, &formats[i]);
        if (!pod)
            return false;
        if (i < n_params)
            params[i] = pod;
    }

    return true;
}

/* ------------------------------------------------------------------------ */
/* Lifecycle                                                                 */
/* ------------------------------------------------------------------------ */

static void *capture_thread(void *user_data)
{
    audio_capture *cap = user_data;

    pw_thread_loop_lock(cap->loop);

    /* Bind the registry listener before connecting anything so monitors that
     * already exist are seen. */
    cap->registry = pw_core_get_registry(cap->core, PW_VERSION_REGISTRY, 0);
    if (cap->registry)
        pw_registry_add_listener(cap->registry, &cap->registry_hook,
                                 &registry_events, cap);

    /* Wait briefly for the registry to enumerate before connecting. */
    if (pw_thread_loop_timed_wait(cap->loop, 1) < 0 && errno != EAGAIN) {
        log_debug("audio: registry wait returned early");
    }

    if (!cap->have_monitor && !cap->have_sink) {
        log_warn("audio: no audio sink found yet; will keep watching");
    }

    /* Build the stream. Target preference:
     *   1. a monitor node, by name;
     *   2. the sink itself, by object.serial.
     *
     * Targeting by serial matters: PipeWire resolves target.object against
     * object.serial and object.path, and a bare sink *name* is not
     * resolvable for a capture stream on every backend. With neither found
     * we fall back to autoconnect. */
    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_NAME, "milkdrop capture",
        PW_KEY_NODE_NAME, "milkdrop",
        NULL);

    const char *target = NULL;
    if (cap->have_monitor) {
        target = cap->monitor_serial ? cap->monitor_serial : cap->monitor_name;
        log_info("audio: targeting monitor %s", target);
    } else if (cap->have_sink && cap->sink_serial) {
        target = cap->sink_serial;
        log_info("audio: no monitor nodes; targeting sink %s by serial",
                 cap->sink_name);
    } else if (cap->have_sink) {
        target = cap->sink_name;
        log_info("audio: targeting sink %s by name", target);
    }

    if (target)
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, target);

    cap->stream = pw_stream_new_simple(pw_thread_loop_get_loop(cap->loop),
                                       "milkdrop-capture",
                                       props,
                                       &stream_events,
                                       cap);
    if (!cap->stream) {
        log_error("audio: pw_stream_new_simple failed");
        pw_properties_free(props);
        pw_thread_loop_unlock(cap->loop);
        return NULL;
    }

    /* Default to stereo float for the downmix path until negotiation says
     * otherwise. */
    cap->channels = 2;
    cap->is_float = true;
    cap->sample_bytes = 4;
    cap->rate = 48000;

    uint8_t pod_buffer[512];
    struct spa_pod_builder builder;
    const struct spa_pod *params[2] = { NULL, NULL };

    if (!build_formats(params, 2, &builder, pod_buffer, sizeof(pod_buffer))) {
        log_error("audio: could not build format params");
        pw_stream_destroy(cap->stream);
        cap->stream = NULL;
        pw_thread_loop_unlock(cap->loop);
        return NULL;
    }

    int res = pw_stream_connect(cap->stream,
                                PW_DIRECTION_INPUT,
                                PW_ID_ANY,
                                (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT |
                                                       PW_STREAM_FLAG_MAP_BUFFERS),
                                params, 2);
    if (res < 0) {
        log_error("audio: pw_stream_connect failed: %s", spa_strerror(res));
        pw_stream_destroy(cap->stream);
        cap->stream = NULL;
    } else {
        cap->running = true;
        log_info("audio: capture stream connected");
    }

    pw_thread_loop_unlock(cap->loop);

    /* Run until told to stop. */
    while (!atomic_load_explicit(&cap->quit, memory_order_relaxed)) {
        pw_thread_loop_wait(cap->loop);
    }

    pw_thread_loop_lock(cap->loop);
    cap->running = false;
    if (cap->stream) {
        pw_stream_disconnect(cap->stream);
        pw_stream_destroy(cap->stream);
        cap->stream = NULL;
    }
    pw_thread_loop_unlock(cap->loop);

    return NULL;
}

bool audio_capture_start(audio_capture *cap, const char *sink_override)
{
    memset(cap, 0, sizeof(*cap));
    atomic_store(&cap->quit, false);
    atomic_store(&cap->streaming, false);
    atomic_store(&cap->last_sample_ns, 0);

    if (sink_override && *sink_override)
        snprintf(cap->sink_override, sizeof(cap->sink_override), "%s", sink_override);

    if (!pcm_ring_init(&cap->ring, RING_FRAMES, 2)) {
        log_error("audio: could not allocate PCM ring");
        return false;
    }

    cap->loop = pw_thread_loop_new("milkdrop-audio", NULL);
    if (!cap->loop) {
        log_error("audio: pw_thread_loop_new failed");
        pcm_ring_free(&cap->ring);
        return false;
    }

    if (pw_thread_loop_start(cap->loop) < 0) {
        log_error("audio: pw_thread_loop_start failed");
        pw_thread_loop_destroy(cap->loop);
        cap->loop = NULL;
        pcm_ring_free(&cap->ring);
        return false;
    }

    pw_thread_loop_lock(cap->loop);

    cap->context = pw_context_new(pw_thread_loop_get_loop(cap->loop), NULL, 0);
    if (!cap->context) {
        log_error("audio: pw_context_new failed");
        pw_thread_loop_unlock(cap->loop);
        return false;
    }

    cap->core = pw_context_connect(cap->context, NULL, 0);
    if (!cap->core) {
        log_error("audio: pw_context_connect failed (is the PipeWire daemon running?)");
        pw_thread_loop_unlock(cap->loop);
        return false;
    }

    pw_thread_loop_unlock(cap->loop);

    /* The capture thread owns the stream and the registry listener. */
    pthread_t thread;
    if (pthread_create(&thread, NULL, capture_thread, cap) != 0) {
        log_error("audio: could not start capture thread");
        return false;
    }
    pthread_detach(thread);

    return true;
}

void audio_capture_stop(audio_capture *cap)
{
    atomic_store_explicit(&cap->quit, true, memory_order_relaxed);

    if (cap->loop) {
        pw_thread_loop_signal(cap->loop, false);
        /* Give the capture thread a moment to tear the stream down. */
        for (int i = 0; i < 50 && cap->loop && cap->running; i++)
            sleep_ms(20);
    }

    if (cap->loop) {
        pw_thread_loop_stop(cap->loop);
        pw_thread_loop_destroy(cap->loop);
        cap->loop = NULL;
    }

    if (cap->core) {
        pw_core_disconnect(cap->core);
        cap->core = NULL;
    }
    if (cap->context) {
        pw_context_destroy(cap->context);
        cap->context = NULL;
    }

    free(cap->monitor_serial);
    cap->monitor_serial = NULL;
    free(cap->sink_serial);
    cap->sink_serial = NULL;

    pcm_ring_free(&cap->ring);
}

double audio_capture_silence_seconds(const audio_capture *cap)
{
    uint64_t last = atomic_load_explicit(&((audio_capture *)cap)->last_sample_ns,
                                         memory_order_relaxed);
    if (last == 0)
        return -1.0;

    double now = monotonic_seconds();
    return now - (double)last * 1e-9;
}

bool audio_capture_is_streaming(const audio_capture *cap)
{
    return atomic_load_explicit(&((audio_capture *)cap)->streaming, memory_order_relaxed);
}

size_t audio_capture_available(const audio_capture *cap)
{
    return pcm_ring_available(&cap->ring);
}