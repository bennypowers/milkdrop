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
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Ring depth: a few thousand frames absorbs render-thread stalls without
 * adding audible latency to the visualizer's response. */
#define RING_FRAMES 8192

/* ------------------------------------------------------------------------ */
/* Registry                                                                  */
/* ------------------------------------------------------------------------ */

/* Find (or create) the sink_info entry for a node id. */
static sink_info *find_or_add_sink(audio_capture *cap, uint32_t id,
                                   const char *name, const char *serial)
{
    for (size_t i = 0; i < cap->n_sinks; i++) {
        if (cap->sinks[i].id == id)
            return &cap->sinks[i];
    }

    if (cap->n_sinks >= MAX_SINKS)
        return NULL;

    sink_info *s = &cap->sinks[cap->n_sinks++];
    s->id = id;
    snprintf(s->name, sizeof(s->name), "%s", name ? name : "");
    s->serial = serial ? strdup(serial) : NULL;
    s->link_count = 0;
    return s;
}

static void registry_global(void *data, uint32_t id, uint32_t permissions,
                            const char *type, uint32_t version,
                            const struct spa_dict *props)
{
    audio_capture *cap = data;
    (void)permissions;
    (void)version;

    /* Monitor nodes: the classic ALSA-card recording source that mirrors
     * playback. Some configurations (Pulse/PipeWire-pulse, some WirePlumber
     * setups) never create these; the sink path below covers them. */
    if (spa_streq(type, PW_TYPE_INTERFACE_Node)) {
        const char *media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        const char *node_name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        const char *serial = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL);

        if (!media_class || !node_name)
            return;

        size_t name_len = strlen(node_name);
        bool is_monitor = name_len > 8 &&
                          strcmp(node_name + name_len - 8, ".monitor") == 0;

        if (is_monitor && spa_streq(media_class, "Stream/Output/Audio")) {
            if (!cap->have_monitor) {
                snprintf(cap->monitor_name, sizeof(cap->monitor_name),
                         "%s", node_name);
                cap->monitor_serial = serial ? strdup(serial) : NULL;
                cap->monitor_id = id;
                cap->have_monitor = true;
                log_info("audio: found sink monitor \"%s\" (id %u)",
                         node_name, id);
            }
            return;
        }

        if (spa_streq(media_class, "Audio/Sink")) {
            sink_info *s = find_or_add_sink(cap, id, node_name, serial);
            if (s)
                log_debug("audio: found sink \"%s\" (id %u, serial %s)",
                          node_name, id, serial ? serial : "?");
        }
        return;
    }

    /* Links: count them per target sink. The sink with the most playback
     * links is the one actually in use, which is the closest thing to a
     * "default sink" the native API offers. */
    if (spa_streq(type, "PipeWire:Interface:Link")) {
        const char *in_node = spa_dict_lookup(props, "link.input.node");
        if (!in_node)
            return;

        uint32_t sink_id = (uint32_t)strtoul(in_node, NULL, 10);
        for (size_t i = 0; i < cap->n_sinks; i++) {
            if (cap->sinks[i].id == sink_id) {
                cap->sinks[i].link_count++;
                return;
            }
        }
    }
}

static void registry_global_remove(void *data, uint32_t id)
{
    audio_capture *cap = data;

    if (cap->have_monitor && cap->monitor_id == id) {
        log_info("audio: monitor node %u went away", id);
        cap->have_monitor = false;
        free(cap->monitor_serial);
        cap->monitor_serial = NULL;
        atomic_store_explicit(&cap->target_gone, true, memory_order_relaxed);
    }

    for (size_t i = 0; i < cap->n_sinks; i++) {
        if (cap->sinks[i].id == id) {
            log_debug("audio: sink node %u went away", id);
            if (cap->have_target_sink && id == cap->target_sink_id) {
                log_info("audio: target sink %u went away; reconnecting", id);
                atomic_store_explicit(&cap->target_gone, true,
                                      memory_order_relaxed);
            }
            free(cap->sinks[i].serial);
            cap->sinks[i] = cap->sinks[--cap->n_sinks];
            break;
        }
    }
}

/* The sink we should be capturing: most playback links wins; on a tie or
 * with no links at all, the first sink seen. Returns NULL when there are no
 * sinks at all. */
static const sink_info *pick_best_sink(const audio_capture *cap)
{
    const sink_info *best = NULL;

    for (size_t i = 0; i < cap->n_sinks; i++) {
        const sink_info *s = &cap->sinks[i];

        /* An explicit config override wins, matched by name prefix or
         * serial. */
        if (cap->sink_override[0] != '\0') {
            bool matches = spa_strstartswith(s->name, cap->sink_override);
            if (!matches && s->serial &&
                strcmp(s->serial, cap->sink_override) == 0)
                matches = true;
            if (matches)
                return s;
            continue;
        }

        if (best == NULL || s->link_count > best->link_count)
            best = s;
    }

    return best;
}

static const struct pw_registry_events registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = registry_global,
    .global_remove = registry_global_remove,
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

/* Per-thread downmix scratch, allocated on first use in on_process and
 * freed when the capture thread exits. */
static __thread float *g_scratch = NULL;
static __thread size_t g_scratch_frames = 0;

static void free_thread_scratch(void)
{
    free(g_scratch);
    g_scratch = NULL;
    g_scratch_frames = 0;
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
    if (!d->chunk) {
        pw_stream_queue_buffer(cap->stream, buf);
        return;
    }

    size_t frame_size = (size_t)(cap->channels * cap->sample_bytes);
    if (frame_size == 0) {
        pw_stream_queue_buffer(cap->stream, buf);
        return;
    }

    size_t frame_count = d->chunk->size / frame_size;

    if (frame_count == 0) {
        pw_stream_queue_buffer(cap->stream, buf);
        return;
    }

    /* Convert into a scratch stereo float buffer, then hand it to the ring.
     * Allocation happens once per stream, not per buffer. */
    if (g_scratch_frames < frame_count) {
        free(g_scratch);
        g_scratch = malloc(frame_count * 2 * sizeof(float));
        g_scratch_frames = g_scratch ? frame_count : 0;
        if (!g_scratch) {
            pw_stream_queue_buffer(cap->stream, buf);
            return;
        }
    }

    /* The chunk offset is relative to the mapped data region. */
    if (!d->data) {
        pw_stream_queue_buffer(cap->stream, buf);
        return;
    }
    const char *base = (const char *)d->data + d->chunk->offset;

    downmix_to_stereo((const float *)base, g_scratch,
                      frame_count, cap->channels, cap->is_float, cap->sample_bytes);

    pcm_ring_push(&cap->ring, g_scratch, frame_count);

    /* Track audible signal, not buffer arrival. A capture stream keeps
     * delivering zeros while the sink is idle or suspended, so the idle
     * throttle keys off peak energy. */
    {
        float peak = 0.0f;
        for (size_t i = 0; i < frame_count * 2; i++) {
            float v = g_scratch[i] < 0 ? -g_scratch[i] : g_scratch[i];
            if (v > peak)
                peak = v;
        }
        if (peak > 1e-4f) {
            atomic_store_explicit(&cap->last_active_ns,
                                  (uint64_t)monotonic_seconds() * 1000000000ull,
                                  memory_order_relaxed);
        }
    }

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

/* Tear the stream down. Caller holds the loop lock. */
static void destroy_stream(audio_capture *cap)
{
    if (!cap->stream)
        return;
    pw_stream_disconnect(cap->stream);
    pw_stream_destroy(cap->stream);
    cap->stream = NULL;
    atomic_store_explicit(&cap->streaming, false, memory_order_relaxed);
}

/* Create and connect the capture stream against the currently discovered
 * target. Caller holds the loop lock. Returns true on success.
 *
 * Target preference:
 *   1. a monitor node, by serial (or name);
 *   2. the sink itself, by object.serial.
 *
 * Targeting by serial matters: PipeWire resolves target.object against
 * object.serial and object.path, and a bare sink *name* is not resolvable
 * for a capture stream on every backend. With nothing discovered we fall
 * back to autoconnect. */
static bool connect_stream(audio_capture *cap)
{
    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_NAME, "milkdrop capture",
        PW_KEY_NODE_NAME, "milkdrop",
        NULL);

    const char *target = NULL;
    if (cap->have_monitor) {
        target = cap->monitor_serial ? cap->monitor_serial : cap->monitor_name;
        log_info("audio: targeting monitor %s", target);
        cap->have_target_sink = false;
    } else {
        const sink_info *best = pick_best_sink(cap);
        if (best) {
            /* Serial, not name: PipeWire resolves target.object against
             * object.serial and object.path, and a bare sink *name* is not
             * resolvable for a capture stream on every backend. */
            target = best->serial ? best->serial : best->name;
            cap->target_sink_id = best->id;
            cap->have_target_sink = true;
            log_info("audio: targeting sink \"%s\" (id %u, %u link%s)",
                     best->name, best->id, best->link_count,
                     best->link_count == 1 ? "" : "s");
        }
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
        return false;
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
        return false;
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
        return false;
    }

    log_info("audio: capture stream connected");
    return true;
}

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

    if (!cap->have_monitor && cap->n_sinks == 0) {
        log_warn("audio: no audio sink found yet; will keep watching");
    }

    connect_stream(cap);
    cap->running = true;

    /* Run until told to stop.
     *
     * Locking contract: pw_thread_loop_wait() and timed_wait() must be
     * called with the loop locked; they release it while waiting and
     * return holding it. Calling them unlocked corrupts the loop state
     * and aborts in spa's poll bookkeeping at teardown, so we stay locked
     * across the whole loop.
     *
     * Sink-follow: when the targeted sink disappears (unplug, profile
     * switch) the registry drops its global, which sets target_gone; the
     * stream also goes to ERROR/UNCONNECTED. We rebuild against whatever
     * sink now looks busiest. Playback migrating to a different sink while
     * this one keeps working is caught by the retarget check. A removal we
     * saw coming (target_gone) reconnects immediately; anything else is
     * paced at ~1 Hz so a sink-less system does not spin. */
    double next_retry = 0.0;

    while (!atomic_load_explicit(&cap->quit, memory_order_relaxed)) {
        pw_thread_loop_wait(cap->loop);

        enum pw_stream_state state = cap->stream
            ? pw_stream_get_state(cap->stream, NULL)
            : PW_STREAM_STATE_UNCONNECTED;

        bool broken =
            !cap->stream ||
            state == PW_STREAM_STATE_ERROR ||
            state == PW_STREAM_STATE_UNCONNECTED;

        /* Retarget when the busiest sink is no longer the one we target. */
        bool retarget = false;
        if (!broken && !cap->have_monitor && cap->have_target_sink) {
            const sink_info *best = pick_best_sink(cap);
            retarget = best && best->id != cap->target_sink_id;
        }

        if (!broken && !retarget) {
            /* Not broken by our reckoning, but the registry may have just
             * told us our target vanished before the stream noticed. */
            if (!atomic_exchange_explicit(&cap->target_gone, false,
                                          memory_order_relaxed))
                continue;
            log_info("audio: target gone per registry; reconnecting");
        } else {
            atomic_store_explicit(&cap->target_gone, false,
                                  memory_order_relaxed);
            double now = monotonic_seconds();
            if (now < next_retry)
                continue;
            next_retry = now + 1.0;
        }

        /* Let the registry deliver pending removal/addition events before
         * re-picking a target. */
        pw_thread_loop_timed_wait(cap->loop, 0);

        if (atomic_load_explicit(&cap->quit, memory_order_relaxed))
            break;

        if (broken)
            log_info("audio: stream broken, reconnecting");
        else
            log_info("audio: playback moved to another sink, retargeting");

        destroy_stream(cap);
        connect_stream(cap);
    }

    cap->running = false;
    destroy_stream(cap);
    if (cap->registry) {
        spa_hook_remove(&cap->registry_hook);
        pw_proxy_destroy((struct pw_proxy *)cap->registry);
        cap->registry = NULL;
    }
    pw_thread_loop_unlock(cap->loop);

    /* Release the per-thread downmix scratch before exiting. */
    free_thread_scratch();

    return NULL;
}

bool audio_capture_start(audio_capture *cap, const char *sink_override)
{
    memset(cap, 0, sizeof(*cap));
    atomic_store(&cap->quit, false);
    atomic_store(&cap->streaming, false);
    atomic_store(&cap->last_active_ns, 0);
    atomic_store(&cap->target_gone, false);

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
        goto fail_ring;
    }

    pw_thread_loop_lock(cap->loop);

    cap->context = pw_context_new(pw_thread_loop_get_loop(cap->loop), NULL, 0);
    if (!cap->context) {
        log_error("audio: pw_context_new failed");
        pw_thread_loop_unlock(cap->loop);
        goto fail_loop;
    }

    cap->core = pw_context_connect(cap->context, NULL, 0);
    if (!cap->core) {
        log_error("audio: pw_context_connect failed (is the PipeWire daemon running?)");
        pw_thread_loop_unlock(cap->loop);
        goto fail_loop;
    }

    pw_thread_loop_unlock(cap->loop);

    /* The capture thread owns the stream and the registry listener. */
    if (pthread_create(&cap->thread, NULL, capture_thread, cap) != 0) {
        log_error("audio: could not start capture thread");
        cap->thread = (pthread_t)0;
        cap->thread_started = false;
        goto fail_core;
    }
    cap->thread_started = true;

    return true;

fail_core:
    /* Same teardown contract as audio_capture_stop: core and context must
     * go before the loop stops, while the loop is locked. */
    pw_thread_loop_lock(cap->loop);
    if (cap->core) {
        pw_core_disconnect(cap->core);
        cap->core = NULL;
    }
    if (cap->context) {
        pw_context_destroy(cap->context);
        cap->context = NULL;
    }
    pw_thread_loop_unlock(cap->loop);
fail_loop:
    pw_thread_loop_stop(cap->loop);
    pw_thread_loop_destroy(cap->loop);
    cap->loop = NULL;
fail_ring:
    pcm_ring_free(&cap->ring);
    return false;
}

void audio_capture_stop(audio_capture *cap)
{
    atomic_store_explicit(&cap->quit, true, memory_order_relaxed);

    if (cap->loop) {
        /* Wake the capture thread out of pw_thread_loop_wait so it can
         * observe the quit flag and tear the stream down. */
        pw_thread_loop_signal(cap->loop, false);
    }

    /* Join before touching the loop, core, or context: the thread uses all
     * three, and freeing them underneath it is a use-after-free. */
    if (cap->thread_started) {
        pthread_join(cap->thread, NULL);
        cap->thread_started = false;
    }

    /* Disconnect the core and destroy the context BEFORE stopping the loop.
     * Both remove sources from the loop's poll set; doing it after
     * pw_thread_loop_destroy removes sources from a freed loop and aborts
     * in spa's bookkeeping. */
    if (cap->loop) {
        pw_thread_loop_lock(cap->loop);
        if (cap->core) {
            pw_core_disconnect(cap->core);
            cap->core = NULL;
        }
        if (cap->context) {
            pw_context_destroy(cap->context);
            cap->context = NULL;
        }
        pw_thread_loop_unlock(cap->loop);

        pw_thread_loop_stop(cap->loop);
        pw_thread_loop_destroy(cap->loop);
        cap->loop = NULL;
    }

    free(cap->monitor_serial);
    cap->monitor_serial = NULL;
    for (size_t i = 0; i < cap->n_sinks; i++)
        free(cap->sinks[i].serial);
    cap->n_sinks = 0;

    pcm_ring_free(&cap->ring);
}

double audio_capture_silence_seconds(const audio_capture *cap)
{
    /* Time since the last *audible* buffer, not the last buffer. Capture
     * streams keep delivering zeros while idle, so arrival time would never
     * cross the idle threshold. */
    uint64_t last = atomic_load_explicit(&((audio_capture *)cap)->last_active_ns,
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