#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#include <xkbcommon/xkbcommon.h>

#include <projectM-4/projectM.h>

#include "audio.h"
#include "config.h"
#include "egl_window.h"
#include "gloader.h"
#include "presets.h"
#include "ring.h"
#include "util.h"
#include "fractional-scale-v1-client-protocol.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"

void app_request_quit(void);

#define APP_NAME "milkdrop"

/* Idle throttle: after this many seconds without audio, drop to a low
 * frame rate. projectM keeps animating on wall-clock time, so a slow frame
 * rate costs nothing visually beyond smoothness. */
#define IDLE_TIMEOUT_SECONDS 5.0
#define IDLE_FPS 10

/* Preset crossfade duration (seconds). The outgoing frame is held in a
 * snapshot texture and dissolved into the incoming preset over this long.
 * Kept short: the snapshot is a still, so a long dissolve would linger on a
 * frozen image. */
#define XFADE_DURATION 1.5

/* How much audio to feed projectM per render, in frames. projectM buffers
 * internally (~576 samples/channel), so draining in modest chunks keeps the
 * render thread's work bounded. */
#define MAX_FEED_FRAMES 1024

typedef struct {
    egl_window window;
    milkdrop_config config;
    preset_playlist playlist;
    audio_capture audio;

    projectm_handle projectm;

    /* GL objects for the blit path. */
    GLuint blit_fbo;
    GLuint blit_texture;
    GLuint blit_vbo;
    GLuint blit_vao;
    GLuint blit_program;
    GLint blit_tex_loc;
    GLint blit_prev_loc;
    GLint blit_mix_loc;
    bool has_vbo;

    /* Preset crossfade: the outgoing frame is snapshotted into snap_texture
     * at the moment of the change, projectM hard-cuts to the incoming preset
     * (which is seeded from the outgoing image), and the blit shader dissolves
     * snapshot -> live over XFADE_DURATION. u_mix=1 shows the snapshot, 0 the
     * live frame. */
    GLuint snap_texture;
    bool xfade_active;
    double xfade_start;

    /* projectM's output texture size (== the window size we set). NOT the
     * mesh size: the mesh is the warp grid resolution, capped at 300 inside
     * projectM; the rendered image is viewport-sized. */
    size_t render_width;
    size_t render_height;

    /* Set once the user adjusts the mesh with the arrow keys; stops
     * apply_reshape from overriding their choice on every resize. */
    bool user_mesh_adjusted;

    /* Timing. */
    double start_time;
    double last_frame_time;
    double last_idle_frame;
    uint64_t frame_count;

    /* Input state. */
    struct wl_keyboard *keyboard;
    struct wl_pointer *pointer;
    struct wl_touch *touch;
    uint32_t pointer_x, pointer_y;      /* In surface coordinates. */
    bool pointer_inside;

    /* xkbcommon: wl_keyboard delivers raw keycodes, and the actions are
     * defined on keysyms, so we translate. The keymap arrives with the
     * keyboard and can change (layout switch). */
    struct xkb_context *xkb_context;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;

    /* Idle inhibitor. */
    struct zwp_idle_inhibit_manager_v1 *idle_manager;
    struct zwp_idle_inhibitor_v1 *inhibitor;

    /* Fractional scale. */
    struct wp_fractional_scale_manager_v1 *fractional_manager;
    struct wp_fractional_scale_v1 *fractional_scale;

    /* Lifecycle. */
    volatile bool quit;

    /* Set by the frame callback; drives the render loop. */
    struct wl_callback *frame_callback;
    bool frame_ready;

    /* Current preset label for logging. */
    char status[256];

    /* Control socket (testing IPC): a Unix-domain listener in
     * $XDG_RUNTIME_DIR so presets can be changed and frames dumped without
     * a keyboard or window focus. -1 when disabled. */
    int ctl_fd;
    char ctl_path[192];

    /* xfade diagnostics (MILKDROP_XFADE_TEST=1): auto-change the preset a
     * couple of seconds in, then sample the centre pixel of the render FBO
     * so a log shows whether the transition blends or snaps to black. */
    bool xfade_test;
    bool xfade_changed;
    double xfade_change_at;
    double last_xfade_sample;

    /* Continuous brightness sampling (MILKDROP_SAMPLE=1): log whole-frame
     * brightness twice a second so a log shows exactly when the picture
     * goes blank during an IPC-triggered change. */
    bool sample;
    double last_sample_t;
} app;

static app *g_app = NULL;

/* Defined in the input section below; attached to the seat at bind time
 * because wl_seat pushes capabilities immediately and offers no way to
 * fetch them afterwards. */
static const struct wl_seat_listener seat_listener;

void app_request_quit(void)
{
    if (g_app)
        g_app->quit = true;
}

/* projectM logs through this. Without it, a failed create() gives no
 * indication of why, which makes GL/probe problems very hard to diagnose. */
static void projectm_log(const char *message, projectm_log_level level, void *user_data)
{
    (void)user_data;
    switch (level) {
    case PROJECTM_LOG_LEVEL_FATAL:
    case PROJECTM_LOG_LEVEL_ERROR:
        log_error("projectM: %s", message);
        break;
    case PROJECTM_LOG_LEVEL_WARN:
        log_warn("projectM: %s", message);
        break;
    default:
        log_info("projectM: %s", message);
        break;
    }
}

/* ------------------------------------------------------------------------ */
/* Registry                                                                  */
/* ------------------------------------------------------------------------ */

typedef struct {
    window_protocols protocols;
    struct wl_output *output;
    struct zxdg_decoration_manager_v1 *decoration;
    struct wp_fractional_scale_manager_v1 *fractional;
    struct zwp_idle_inhibit_manager_v1 *idle_manager;
    bool have_output;
} registry_state;

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *interface, uint32_t version)
{
    registry_state *rs = data;

    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        rs->protocols.compositor = wl_registry_bind(registry, name,
                                                    &wl_compositor_interface,
                                                    version < 4 ? version : 4);
    } else if (strcmp(interface, wl_seat_interface.name) == 0) {
        rs->protocols.seat = wl_registry_bind(registry, name, &wl_seat_interface,
                                              version < 5 ? version : 5);
        /* Capabilities are pushed right after the bind; a listener attached
         * later would miss the event and no input objects would exist. */
        if (rs->protocols.seat && g_app)
            wl_seat_add_listener(rs->protocols.seat, &seat_listener, g_app);
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        rs->protocols.wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface,
                                                 version < 1 ? version : 1);
    } else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
        rs->protocols.viewporter = wl_registry_bind(registry, name,
                                                    &wp_viewporter_interface,
                                                    version < 1 ? version : 1);
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        if (!rs->have_output) {
            rs->output = wl_registry_bind(registry, name, &wl_output_interface,
                                          version < 2 ? version : 2);
            rs->have_output = true;
        }
    } else if (strcmp(interface, zxdg_decoration_manager_v1_interface.name) == 0) {
        rs->decoration = wl_registry_bind(registry, name,
                                          &zxdg_decoration_manager_v1_interface,
                                          version < 1 ? version : 1);
    } else if (strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        rs->fractional = wl_registry_bind(registry, name,
                                          &wp_fractional_scale_manager_v1_interface,
                                          version < 1 ? version : 1);
    } else if (strcmp(interface, zwp_idle_inhibit_manager_v1_interface.name) == 0) {
        rs->idle_manager = wl_registry_bind(registry, name,
                                            &zwp_idle_inhibit_manager_v1_interface,
                                            version < 1 ? version : 1);
    }
}

static void registry_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
    /* Globals only disappear on compositor shutdown; there is nothing useful
     * to do mid-run, and tearing down the window here would race the render
     * loop. Let the toplevel close event end the app instead. */
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_remove,
};

/* ------------------------------------------------------------------------ */
/* Keyboard                                                                  */
/* ------------------------------------------------------------------------ */

static void load_current_preset(app *a);

/* Load a preset with our own crossfade, logging the call's timing.
 *
 * projectM's built-in soft-cut transition rendered blank on this setup, so
 * we bypass it: snapshot the outgoing frame, hard-cut to the incoming preset
 * (which projectM seeds from the outgoing image because presetStartClean is
 * false, so both sides of the dissolve begin from the same picture), then
 * dissolve snapshot -> live in the blit shader over XFADE_DURATION. */
static void apply_preset_change(app *a, const char *path)
{
    double t0 = monotonic_seconds();

    /* Snapshot the frame currently on screen. blit_fbo holds the outgoing
     * preset's last render. glReadPixels + upload is used rather than
     * glCopyTexImage2D because the former is already proven on this driver;
     * a silently-failing copy would leave a black snapshot and reproduce the
     * very black flash we are fixing. One capture per change, so the CPU
     * round-trip is negligible next to the dissolve. */
    bool snapshotted = false;
    if (a->render_width > 0 && a->render_height > 0 && p_glReadPixels && p_glTexImage2D) {
        GLsizei w = (GLsizei)a->render_width;
        GLsizei h = (GLsizei)a->render_height;
        unsigned char *buf = malloc((size_t)w * (size_t)h * 4);
        if (buf) {
            p_glBindFramebuffer(GL_FRAMEBUFFER, a->blit_fbo);
            p_glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, buf);
            p_glBindTexture(GL_TEXTURE_2D, a->snap_texture);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA,
                           GL_UNSIGNED_BYTE, buf);
            p_glBindTexture(GL_TEXTURE_2D, 0);
            free(buf);
            snapshotted = true;
        }
    }

    log_info("transition: start -> %s", path);
    projectm_load_preset_file(a->projectm, path, false); /* hard cut */

    if (snapshotted) {
        log_info("transition: hard-cut loaded in %.2fs; dissolving over %.1fs",
                 monotonic_seconds() - t0, XFADE_DURATION);
        a->xfade_active = true;
        a->xfade_start = monotonic_seconds();
    } else {
        /* No usable snapshot: a plain hard cut beats dissolving from a stale
         * or black frame. */
        log_info("transition: hard-cut loaded in %.2fs (snapshot unavailable)",
                 monotonic_seconds() - t0);
    }
    snprintf(a->status, sizeof(a->status), "%s", path);
}

static void handle_key(app *a, uint32_t key, uint32_t state)
{
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED)
        return;

    switch (key) {
    case XKB_KEY_q:
    case XKB_KEY_Escape:
        a->quit = true;
        break;
    case XKB_KEY_f:
        egl_window_set_fullscreen(&a->window, !a->window.fullscreen);
        break;
    case XKB_KEY_n: {
        const char *path = preset_playlist_next(&a->playlist);
        if (path)
            apply_preset_change(a, path);
        else
            log_warn("no presets loaded");
        break;
    }
    case XKB_KEY_p: {
        const char *path = preset_playlist_prev(&a->playlist);
        if (path)
            apply_preset_change(a, path);
        break;
    }
    case XKB_KEY_r: {
        unsigned seed = (unsigned)(monotonic_seconds() * 1000.0) ^ (unsigned)getpid();
        const char *path = preset_playlist_random(&a->playlist, seed);
        if (path)
            apply_preset_change(a, path);
        break;
    }
    case XKB_KEY_Up: {
        float s = projectm_get_beat_sensitivity(a->projectm) + 0.1f;
        if (s > 4.0f)
            s = 4.0f;
        projectm_set_beat_sensitivity(a->projectm, s);
        log_info("beat sensitivity: %.2f", s);
        break;
    }
    case XKB_KEY_Down: {
        float s = projectm_get_beat_sensitivity(a->projectm) - 0.1f;
        if (s < 0.1f)
            s = 0.1f;
        projectm_set_beat_sensitivity(a->projectm, s);
        log_info("beat sensitivity: %.2f", s);
        break;
    }
    case XKB_KEY_Left: {
        size_t w = 0, h = 0;
        projectm_get_mesh_size(a->projectm, &w, &h);
        if (w > 16) {
            projectm_set_mesh_size(a->projectm, w - 16, h);
            a->user_mesh_adjusted = true;
        }
        log_info("mesh size: %zux%zu", w - 16, h);
        break;
    }
    case XKB_KEY_Right: {
        size_t w = 0, h = 0;
        projectm_get_mesh_size(a->projectm, &w, &h);
        if (w < 512) {
            projectm_set_mesh_size(a->projectm, w + 16, h);
            a->user_mesh_adjusted = true;
        }
        log_info("mesh size: %zux%zu", w + 16, h);
        break;
    }
    default:
        break;
    }
}

static void keyboard_keymap(void *data, struct wl_keyboard *kb,
                            uint32_t format, int32_t fd, uint32_t size)
{
    app *a = data;
    (void)kb;

    /* The keymap translates raw keycodes to keysyms; without it, "q" would
     * mean whatever keycode 24 happens to be on this layout. */
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        log_warn("keyboard: unsupported keymap format %u", format);
        if (fd >= 0)
            close(fd);
        return;
    }

    char *map = malloc(size + 1);
    if (!map) {
        if (fd >= 0)
            close(fd);
        return;
    }

    {
        struct stat st;
        if (fstat(fd, &st) == 0)
            log_debug("keymap fd %d: size %lld", fd, (long long)st.st_size);
    }

    /* The keymap fd is a memfd; read it fully. Reset the offset first: the
     * fd arrives shared and some stacks hand it over with the file position
     * already at the end. */
    if (lseek(fd, 0, SEEK_SET) == (off_t)-1)
        log_debug("keymap: lseek failed: %s", strerror(errno));

    size_t done = 0;
    while (done < size) {
        ssize_t got = read(fd, map + done, size - done);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            log_error("keyboard: keymap read failed: %s", strerror(errno));
            free(map);
            close(fd);
            return;
        }
        if (got == 0)
            break;
        done += (size_t)got;
    }
    close(fd);

    if (done != size) {
        log_error("keyboard: short keymap read (%zu of %u)", done, size);
        free(map);
        return;
    }
    map[size] = '\0';

    if (!a->xkb_context)
        a->xkb_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!a->xkb_context) {
        log_error("keyboard: xkb_context_new failed");
        free(map);
        return;
    }

    struct xkb_keymap *keymap =
        xkb_keymap_new_from_string(a->xkb_context, map,
                                   XKB_KEYMAP_FORMAT_TEXT_V1,
                                   XKB_KEYMAP_COMPILE_NO_FLAGS);
    free(map);

    if (!keymap) {
        log_error("keyboard: keymap compile failed");
        return;
    }

    struct xkb_state *state = xkb_state_new(keymap);
    if (!state) {
        log_error("keyboard: xkb_state_new failed");
        xkb_keymap_unref(keymap);
        return;
    }

    xkb_keymap_unref(a->xkb_keymap);
    xkb_state_unref(a->xkb_state);
    a->xkb_keymap = keymap;
    a->xkb_state = state;

    log_info("keyboard: keymap installed");
}

static void keyboard_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                           struct wl_surface *surface, struct wl_array *keys)
{
    (void)data; (void)kb; (void)serial; (void)surface; (void)keys;
    log_info("keyboard: entered");
}

static void keyboard_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                           struct wl_surface *surface)
{
    (void)data; (void)kb; (void)serial; (void)surface;
}

static void keyboard_key(void *data, struct wl_keyboard *kb, uint32_t serial,
                         uint32_t time, uint32_t key, uint32_t state)
{
    app *a = data;
    (void)serial; (void)time; (void)kb;

    /* wl_keyboard delivers the raw kernel keycode; xkbcommon keycodes are
     * kernel + 8. Translating without the offset maps every key to
     * whatever sits eight positions earlier in the map: f became p,
     * n became backtick, arrows became F-keys. */
    xkb_keysym_t keysym = XKB_KEY_NoSymbol;
    if (a->xkb_state)
        keysym = xkb_state_key_get_one_sym(a->xkb_state, key + 8);

    /* Debug-level: useful when chasing input problems, too noisy for normal
     * running (fires on every keypress). */
    char kname[32] = "?";
    if (keysym != XKB_KEY_NoSymbol)
        xkb_keysym_get_name(keysym, kname, sizeof(kname));
    log_debug("key: keycode %u (xkb %u) keysym %u '%s' state %u", key, key + 8,
              (unsigned)keysym, kname, state);

    if (keysym == XKB_KEY_NoSymbol)
        return;

    handle_key(a, keysym, state);
}

static void keyboard_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                               uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group)
{
    (void)data; (void)kb; (void)serial; (void)dep; (void)lat; (void)lock; (void)group;
}

static void keyboard_repeat(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay)
{
    (void)data; (void)kb; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat,
};

/* ------------------------------------------------------------------------ */
/* Pointer / touch                                                           */
/* ------------------------------------------------------------------------ */

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy)
{
    app *a = data;
    (void)p; (void)serial; (void)surface;
    a->pointer_inside = true;
    a->pointer_x = (uint32_t)wl_fixed_to_double(sx);
    a->pointer_y = (uint32_t)wl_fixed_to_double(sy);
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surface)
{
    app *a = data;
    (void)p; (void)serial; (void)surface;
    a->pointer_inside = false;
    projectm_touch_destroy_all(a->projectm);
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time,
                           wl_fixed_t sx, wl_fixed_t sy)
{
    app *a = data;
    (void)p; (void)time;
    a->pointer_x = (uint32_t)wl_fixed_to_double(sx);
    a->pointer_y = (uint32_t)wl_fixed_to_double(sy);
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial,
                           uint32_t time, uint32_t button, uint32_t state)
{
    app *a = data;
    (void)p; (void)serial; (void)time; (void)button;

    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        double nx = (double)a->pointer_x / (double)a->window.width;
        double ny = (double)a->pointer_y / (double)a->window.height;
        projectm_touch(a->projectm, (float)nx, (float)ny, 500,
                       PROJECTM_TOUCH_TYPE_RANDOM);
    } else {
        projectm_touch_destroy_all(a->projectm);
    }
}

static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time,
                         uint32_t axis, wl_fixed_t value)
{
    (void)data; (void)p; (void)time; (void)axis; (void)value;
}

static void pointer_frame(void *data, struct wl_pointer *p)
{
    (void)data; (void)p;
}

static void pointer_axis_source(void *data, struct wl_pointer *p, uint32_t src)
{
    (void)data; (void)p; (void)src;
}

static void pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis)
{
    (void)data; (void)p; (void)time; (void)axis;
}

static void pointer_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t discrete)
{
    (void)data; (void)p; (void)axis; (void)discrete;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
};

static void touch_down(void *data, struct wl_touch *t, uint32_t serial, uint32_t time,
                       struct wl_surface *surface, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    app *a = data;
    (void)t; (void)serial; (void)time; (void)surface; (void)id;

    double nx = wl_fixed_to_double(x) / (double)a->window.width;
    double ny = wl_fixed_to_double(y) / (double)a->window.height;
    projectm_touch(a->projectm, (float)nx, (float)ny, 500,
                   PROJECTM_TOUCH_TYPE_RANDOM);
}

static void touch_up(void *data, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id)
{
    app *a = data;
    (void)t; (void)serial; (void)time; (void)id;
    projectm_touch_destroy_all(a->projectm);
}

static void touch_motion(void *data, struct wl_touch *t, uint32_t time, int32_t id,
                         wl_fixed_t x, wl_fixed_t y)
{
    app *a = data;
    (void)t; (void)time; (void)id;
    double nx = wl_fixed_to_double(x) / (double)a->window.width;
    double ny = wl_fixed_to_double(y) / (double)a->window.height;
    projectm_touch_drag(a->projectm, (float)nx, (float)ny, 500);
}

static void touch_frame(void *data, struct wl_touch *t) { (void)data; (void)t; }
static void touch_cancel(void *data, struct wl_touch *t) { (void)data; (void)t; }
static void touch_shape(void *data, struct wl_touch *t, int32_t id,
                        wl_fixed_t major, wl_fixed_t minor)
{
    (void)data; (void)t; (void)id; (void)major; (void)minor;
}
static void touch_orientation(void *data, struct wl_touch *t, int32_t id,
                              wl_fixed_t orientation)
{
    (void)data; (void)t; (void)id; (void)orientation;
}

static const struct wl_touch_listener touch_listener = {
    .down = touch_down,
    .up = touch_up,
    .motion = touch_motion,
    .frame = touch_frame,
    .cancel = touch_cancel,
    .shape = touch_shape,
    .orientation = touch_orientation,
};

/* ------------------------------------------------------------------------ */
/* Seat                                                                      */
/* ------------------------------------------------------------------------ */

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t capabilities)
{
    app *a = data;

    log_info("seat: capabilities %s%s%s",
             (capabilities & WL_SEAT_CAPABILITY_POINTER) ? "pointer " : "",
             (capabilities & WL_SEAT_CAPABILITY_KEYBOARD) ? "keyboard " : "",
             (capabilities & WL_SEAT_CAPABILITY_TOUCH) ? "touch" : "");

    if ((capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && !a->keyboard) {
        a->keyboard = wl_seat_get_keyboard(seat);
        if (a->keyboard)
            wl_keyboard_add_listener(a->keyboard, &keyboard_listener, a);
    }
    if ((capabilities & WL_SEAT_CAPABILITY_POINTER) && !a->pointer) {
        a->pointer = wl_seat_get_pointer(seat);
        if (a->pointer)
            wl_pointer_add_listener(a->pointer, &pointer_listener, a);
    }
    if ((capabilities & WL_SEAT_CAPABILITY_TOUCH) && !a->touch) {
        a->touch = wl_seat_get_touch(seat);
        if (a->touch) {
            wl_touch_add_listener(a->touch, &touch_listener, a);
            wl_surface_set_input_region(a->window.surface, NULL);
        }
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

/* ------------------------------------------------------------------------ */
/* Frame callback                                                            */
/* ------------------------------------------------------------------------ */

static void frame_done(void *data, struct wl_callback *callback, uint32_t callback_data)
{
    app *a = data;
    (void)callback;
    (void)callback_data;
    a->frame_ready = true;
    wl_callback_destroy(callback);
    a->frame_callback = NULL;
}

static const struct wl_callback_listener frame_listener = {
    .done = frame_done,
};

/* ------------------------------------------------------------------------ */
/* Fractional scale                                                          */
/* ------------------------------------------------------------------------ */

static void fractional_scale_preferred(void *data,
                                       struct wp_fractional_scale_v1 *fs,
                                       uint32_t scale_120)
{
    app *a = data;
    (void)fs;

    /* The protocol sends the scale as a uint in 1/120 units. */
    if (scale_120 == 0)
        return;

    if ((int32_t)scale_120 != a->window.fractional_scale) {
        log_info("fractional scale: %.2fx", (double)scale_120 / 120.0);
        egl_window_set_fractional_scale(&a->window, scale_120);
    }
}

static const struct wp_fractional_scale_v1_listener fractional_scale_listener = {
    .preferred_scale = fractional_scale_preferred,
};

/* ------------------------------------------------------------------------ */
/* Preset loading                                                            */
/* ------------------------------------------------------------------------ */

static void load_current_preset(app *a)
{
    const char *path = preset_playlist_first(&a->playlist,
                                             (unsigned)(monotonic_seconds() * 1000.0));
    if (!path) {
        /* No presets found. projectM's "idle://" URL loads its built-in
         * idle preset, which is a better first impression than a blank
         * window. The URL must carry a filename with an extension:
         * projectM picks a preset factory by extension, and a bare
         * "idle://" resolves to no factory at all. */
        log_warn("no presets found; loading the built-in idle preset");
        projectm_load_preset_file(a->projectm, "idle://idle.milk", false);
        snprintf(a->status, sizeof(a->status), "idle");
        return;
    }

    projectm_load_preset_file(a->projectm, path, false);
    snprintf(a->status, sizeof(a->status), "%s", path);
    log_info("preset: %s", path);
}

/* ------------------------------------------------------------------------ */
/* GL blit setup                                                             */
/* ------------------------------------------------------------------------ */

/* A single fullscreen triangle. Two triangles would need an index buffer or
 * a seam-prone quad; one triangle covering the viewport avoids both. The
 * texture coordinates are derived in the shader from the clip-space
 * position, so only positions live in the vertex buffer. */
static const float k_triangle[] = {
    -1.0f, -1.0f,
     3.0f, -1.0f,
    -1.0f,  3.0f,
};

static const char k_blit_vs[] =
    "#version 300 es\n"
    "in vec2 a_pos;\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "    v_uv = a_pos * 0.5 + 0.5;\n"
    "    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

static const char k_blit_fs[] =
    "#version 300 es\n"
    "precision mediump float;\n"
    "in vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"   /* live frame (projectM -> blit_texture) */
    "uniform sampler2D u_prev;\n"  /* snapshotted outgoing frame */
    "uniform float u_mix;\n"      /* 1 = all snapshot, 0 = all live */
    "out vec4 o_color;\n"
    "void main() {\n"
    "    vec4 live = texture(u_tex, v_uv);\n"
    "    vec4 prev = texture(u_prev, v_uv);\n"
    "    o_color = mix(live, prev, u_mix);\n"
    "}\n";

/* Compile one shader stage; returns 0 on failure with the log dumped. */
static GLuint compile_stage(GLenum type, const char *src)
{
    GLuint sh = p_glCreateShader(type);
    if (!sh)
        return 0;

    p_glShaderSource(sh, 1, &src, NULL);
    p_glCompileShader(sh);

    GLint ok = GL_FALSE;
    p_glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        if (p_glGetShaderInfoLog) {
            char log[1024];
            GLint len = 0;
            p_glGetShaderInfoLog(sh, sizeof(log), &len, log);
            log_error("blit shader compile failed: %.*s", (int)len, log);
        }
        if (p_glDeleteShader)
            p_glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static bool setup_blit(app *a)
{
    if (!p_glGenFramebuffers || !p_glGenTextures) {
        log_error("blit: missing framebuffer or texture entry points");
        return false;
    }

    p_glGenFramebuffers(1, &a->blit_fbo);
    p_glGenTextures(1, &a->blit_texture);

    if (!a->blit_fbo || !a->blit_texture) {
        log_error("blit: could not generate GL objects");
        return false;
    }

    p_glBindTexture(GL_TEXTURE_2D, a->blit_texture);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    /* Give the texture storage before attaching it. A texture with no level 0
     * allocation makes the framebuffer incomplete (status
     * GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT). The size is a starting guess;
     * update_blit_texture() reallocates it to projectM's mesh on the first
     * frame. */
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1280, 720, 0,
                   GL_RGBA, GL_UNSIGNED_BYTE, NULL);

    /* Attach the texture as this FBO's color target. projectM renders into
     * the framebuffer we hand it, so the FBO must be complete. */
    p_glBindFramebuffer(GL_FRAMEBUFFER, a->blit_fbo);
    if (p_glFramebufferTexture2D)
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                 GL_TEXTURE_2D, a->blit_texture, 0);

    if (p_glCheckFramebufferStatus) {
        GLenum status = p_glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != 0x8CD5 /* GL_FRAMEBUFFER_COMPLETE */) {
            log_error("blit: framebuffer incomplete (status 0x%x)", status);
            return false;
        }
    }

    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);

    /* Shader program. GLES core profiles reject draws with no program bound,
     * so this is not optional: without it the window stays black. */
    GLuint vs = compile_stage(GL_VERTEX_SHADER, k_blit_vs);
    GLuint fs = compile_stage(GL_FRAGMENT_SHADER, k_blit_fs);
    if (!vs || !fs) {
        if (vs && p_glDeleteShader) p_glDeleteShader(vs);
        if (fs && p_glDeleteShader) p_glDeleteShader(fs);
        log_error("blit: shader compilation failed");
        return false;
    }

    a->blit_program = p_glCreateProgram();
    if (!a->blit_program) {
        log_error("blit: glCreateProgram failed");
        return false;
    }

    if (p_glBindAttribLocation)
        p_glBindAttribLocation(a->blit_program, 0, "a_pos");
    p_glAttachShader(a->blit_program, vs);
    p_glAttachShader(a->blit_program, fs);
    p_glLinkProgram(a->blit_program);

    GLint linked = GL_FALSE;
    p_glGetProgramiv(a->blit_program, GL_LINK_STATUS, &linked);
    if (!linked) {
        if (p_glGetProgramInfoLog) {
            char log[1024];
            GLint len = 0;
            p_glGetProgramInfoLog(a->blit_program, sizeof(log), &len, log);
            log_error("blit program link failed: %.*s", (int)len, log);
        }
        return false;
    }

    if (p_glDeleteShader) {
        p_glDeleteShader(vs);
        p_glDeleteShader(fs);
    }

    a->blit_tex_loc = p_glGetUniformLocation(a->blit_program, "u_tex");
    a->blit_prev_loc = p_glGetUniformLocation(a->blit_program, "u_prev");
    a->blit_mix_loc = p_glGetUniformLocation(a->blit_program, "u_mix");

    /* Snapshot texture for the preset crossfade. Allocate a 1x1 placeholder
     * so the blit shader always has a valid u_prev to sample even before the
     * first change (u_mix is 0 then, so it contributes nothing). The first
     * real capture resizes it via glCopyTexImage2D. */
    if (p_glGenTextures) {
        p_glGenTextures(1, &a->snap_texture);
        if (a->snap_texture && p_glBindTexture && p_glTexImage2D) {
            p_glBindTexture(GL_TEXTURE_2D, a->snap_texture);
            static const unsigned char black[4] = {0, 0, 0, 255};
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA,
                           GL_UNSIGNED_BYTE, black);
            p_glBindTexture(GL_TEXTURE_2D, 0);
        }
    }

    /* The fullscreen triangle lives in a VBO + VAO when the driver offers
     * them. GLES core profiles require a bound VAO for attribute state. */
    if (p_glGenBuffers && p_glBindBuffer && p_glBufferData
        && p_glEnableVertexAttribArray && p_glVertexAttribPointer
        && p_glGenVertexArrays && p_glBindVertexArray) {
        p_glGenBuffers(1, &a->blit_vbo);
        p_glGenVertexArrays(1, &a->blit_vao);
        if (a->blit_vbo && a->blit_vao) {
            p_glBindVertexArray(a->blit_vao);
            p_glBindBuffer(GL_ARRAY_BUFFER, a->blit_vbo);
            p_glBufferData(GL_ARRAY_BUFFER, sizeof(k_triangle), k_triangle,
                           GL_STATIC_DRAW);
            p_glEnableVertexAttribArray(0);
            p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
            p_glBindVertexArray(0);
            a->has_vbo = true;
        }
    }

    log_debug("blit: fbo=%u texture=%u program=%u vao=%d",
              a->blit_fbo, a->blit_texture, a->blit_program, (int)a->has_vbo);
    return true;
}

static void free_blit(app *a)
{
    if (p_glDeleteFramebuffers && a->blit_fbo)
        p_glDeleteFramebuffers(1, &a->blit_fbo);
    if (p_glDeleteTextures && a->blit_texture)
        p_glDeleteTextures(1, &a->blit_texture);
    if (p_glDeleteTextures && a->snap_texture)
        p_glDeleteTextures(1, &a->snap_texture);
    if (p_glDeleteBuffers && a->blit_vbo)
        p_glDeleteBuffers(1, &a->blit_vbo);
    if (p_glDeleteVertexArrays && a->blit_vao)
        p_glDeleteVertexArrays(1, &a->blit_vao);
    if (p_glDeleteProgram && a->blit_program)
        p_glDeleteProgram(a->blit_program);

    a->blit_fbo = 0;
    a->blit_texture = 0;
    a->blit_vbo = 0;
    a->blit_vao = 0;
    a->blit_program = 0;
}

/* Bind projectM's rendered texture and draw it to the window, applying the
 * configured scaling mode. The destination is the EGL buffer size (logical
 * size x fractional scale); the viewport maps that back to logical space. */
static void blit_to_window(app *a)
{
    int buf_w, buf_h;
    egl_window_buffer_size(&a->window, &buf_w, &buf_h);

    if (buf_w <= 0 || buf_h <= 0)
        return;

    size_t tex_w = a->render_width;
    size_t tex_h = a->render_height;
    if (tex_w == 0 || tex_h == 0) {
        projectm_get_mesh_size(a->projectm, &tex_w, &tex_h);
        a->render_width = tex_w;
        a->render_height = tex_h;
    }
    if (tex_w == 0 || tex_h == 0)
        return;

    /* Letterbox / stretch / integer-scale the source rectangle inside the
     * buffer. This is the whole point of rendering to our own FBO instead of
     * letting projectM draw to the default framebuffer. */
    double scale_x = (double)buf_w / (double)tex_w;
    double scale_y = (double)buf_h / (double)tex_h;
    double scale = scale_x;

    switch (a->config.scaling) {
    case SCALING_FILL:
        /* Stretch: use both axes independently. Approximated by scaling to
         * the larger axis and letting the viewport mapping correct it;
         * exact stretch needs a source rectangle, which we do not set. */
        scale = scale_x > scale_y ? scale_x : scale_y;
        break;
    case SCALING_INTEGER:
        scale = floor(scale_x < scale_y ? scale_x : scale_y);
        if (scale < 1.0)
            scale = 1.0;
        break;
    case SCALING_FIT:
    default:
        scale = scale_x < scale_y ? scale_x : scale_y;
        break;
    }

    int draw_w = (int)((double)tex_w * scale);
    int draw_h = (int)((double)tex_h * scale);
    int offset_x = (buf_w - draw_w) / 2;
    int offset_y = (buf_h - draw_h) / 2;

    p_glViewport(offset_x, offset_y, draw_w, draw_h);
    p_glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    p_glClear(GL_COLOR_BUFFER_BIT);

    if (!a->has_vbo || !a->blit_program)
        return;

    /* Crossfade mix: 1 = snapshot (outgoing preset), 0 = live (incoming).
     * Ramps 1 -> 0 over XFADE_DURATION once a change is in flight. */
    float mix = 0.0f;
    if (a->xfade_active) {
        double progress = (monotonic_seconds() - a->xfade_start) / XFADE_DURATION;
        if (progress >= 1.0) {
            a->xfade_active = false;
        } else {
            mix = (float)(1.0 - (progress > 0.0 ? progress : 0.0));
        }
    }

    /* Draw through the shader program: GLES core profiles refuse draws with
     * no program bound, which would otherwise leave the window black. */
    p_glUseProgram(a->blit_program);
    /* Bind explicitly to unit 0: projectM's render leaves the active texture
     * unit unspecified, but u_tex points at unit 0. */
    if (p_glActiveTexture)
        p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, a->blit_texture);
    if (a->blit_tex_loc >= 0)
        p_glUniform1i(a->blit_tex_loc, 0);

    if (a->snap_texture && p_glActiveTexture) {
        p_glActiveTexture(GL_TEXTURE1);
        p_glBindTexture(GL_TEXTURE_2D, a->snap_texture);
        p_glActiveTexture(GL_TEXTURE0);
    }
    if (a->blit_prev_loc >= 0)
        p_glUniform1i(a->blit_prev_loc, 1);
    if (a->blit_mix_loc >= 0)
        p_glUniform1f(a->blit_mix_loc, mix);

    if (p_glBindVertexArray)
        p_glBindVertexArray(a->blit_vao);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 3);
    if (p_glBindVertexArray)
        p_glBindVertexArray(0);
}
/* ------------------------------------------------------------------------ */
/* Audio feeding                                                             */
/* ------------------------------------------------------------------------ */

/* Drain the ring into projectM. Called on the render thread, which is the
 * only place pcm_add_* is allowed to run: the headers document callback
 * threading but not pcm_add_* thread safety, so the ring is the only
 * cross-thread surface. */
static void feed_audio(app *a)
{
    static float scratch[MAX_FEED_FRAMES * 2];

    size_t available = pcm_ring_available(&a->audio.ring);
    if (available == 0)
        return;

    size_t want = available < MAX_FEED_FRAMES ? available : MAX_FEED_FRAMES;

    size_t got = pcm_ring_pop(&a->audio.ring, scratch, want);
    if (got == 0)
        return;

    projectm_pcm_add_float(a->projectm, scratch, (unsigned)got, PROJECTM_STEREO);
}

/* ------------------------------------------------------------------------ */
/* Render                                                                    */
/* ------------------------------------------------------------------------ */

/* Reallocate the blit texture to match projectM's output size, which is the
 * window size we set (not the mesh size — that is the warp grid). MilkDrop
 * presets and window resizes change it, so this runs every frame. */
static void update_blit_texture(app *a)
{
    size_t tex_w = 0, tex_h = 0;
    projectm_get_window_size(a->projectm, &tex_w, &tex_h);

    if (tex_w == 0 || tex_h == 0)
        return;

    if (tex_w != a->render_width || tex_h != a->render_height) {
        a->render_width = tex_w;
        a->render_height = tex_h;

        p_glBindTexture(GL_TEXTURE_2D, a->blit_texture);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA,
                       (GLsizei)tex_w, (GLsizei)tex_h, 0,
                       GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
}

/* Diagnostics for MILKDROP_XFADE_TEST=1: fire one smooth preset change a
 * couple of seconds in, then sample whole-frame brightness so the log shows
 * whether the transition blends, snaps to black, or the preset is simply
 * dark at the sampled point. */
static void xfade_log_frame(app *a, double since_change)
{
    size_t w = a->render_width, h = a->render_height;
    if (w == 0 || h == 0)
        return;

    size_t npix = w * h;
    unsigned char *buf = malloc(npix * 4);
    if (!buf)
        return;
    /* projectM's render leaves an unknown framebuffer bound; read from ours. */
    p_glBindFramebuffer(GL_FRAMEBUFFER, a->blit_fbo);
    p_glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, buf);

    unsigned long sum = 0;
    unsigned char maxc = 0;
    size_t nonzero = 0;
    for (size_t i = 0; i < npix; i++) {
        unsigned r = buf[i*4], g = buf[i*4+1], b = buf[i*4+2];
        unsigned v = r + g + b;
        sum += v;
        if (v) nonzero++;
        unsigned char m = r > g ? r : g;
        if (b > m) m = b;
        if (m > maxc) maxc = m;
    }
    free(buf);

    log_info("xfade-sample t=%+.2fs frame %zux%zu avg=%.1f max=%u nonblack=%.1f%%",
             since_change, w, h, (double)sum / (double)(npix * 3),
             (unsigned)maxc, 100.0 * (double)nonzero / (double)npix);
}

static void xfade_probe(app *a)
{
    double now = monotonic_seconds() - a->start_time;

    if (!a->xfade_changed) {
        if (now - a->last_xfade_sample >= 0.5) {
            a->last_xfade_sample = now;
            xfade_log_frame(a, now - 2.0); /* negative = before the change */
        }
        if (now >= 2.0) {
            const char *path = preset_playlist_next(&a->playlist);
            if (path) {
                projectm_load_preset_file(a->projectm, path, true);
                log_info("xfade-test: switching to %s at t=%.2fs", path, now);
            } else {
                log_warn("xfade-test: no presets to switch to");
            }
            a->xfade_changed = true;
            a->xfade_change_at = now;
            a->last_xfade_sample = now;
            xfade_log_frame(a, 0.0);
        }
        return;
    }

    double since = now - a->xfade_change_at;
    if (since > 6.0)
        return;
    if (now - a->last_xfade_sample < 0.4)
        return;
    a->last_xfade_sample = now;
    xfade_log_frame(a, since);
}

static void render_frame(app *a)
{
    /* 1. Hand any buffered audio to projectM. */
    feed_audio(a);

    /* 2. Always feed wall-clock seconds. projectM uses this for preset
     *    transitions and time-based effects, so it must keep advancing in
     *    real time even when the frame rate drops while idle. */
    projectm_set_frame_time(a->projectm, monotonic_seconds() - a->start_time);

    /* 3. Render projectM into our FBO, which owns blit_texture as its color
     *    attachment. Keeping the render target ours is what buys letterboxing
     *    and integer scaling in the blit pass.
     *
     *    Unbind the texture first: blit_texture is attached to blit_fbo, and
     *    leaving it bound to the active texture unit while projectM renders
     *    into that FBO is a read/write feedback loop (GL_INVALID_OPERATION
     *    on strict drivers, garbage on lenient ones). */
    update_blit_texture(a);

    p_glBindTexture(GL_TEXTURE_2D, 0);
    p_glBindFramebuffer(GL_FRAMEBUFFER, a->blit_fbo);
    projectm_opengl_render_frame_fbo(a->projectm, a->blit_fbo);

    if (a->xfade_test)
        xfade_probe(a);

    if (a->sample) {
        double now = monotonic_seconds() - a->start_time;
        if (now - a->last_sample_t >= 0.5) {
            a->last_sample_t = now;
            xfade_log_frame(a, now);
        }
    }

    GLenum err = gl_drain_errors();
    if (err != GL_NO_ERROR)
        log_debug("GL error after projectM render: 0x%x", err);

    /* 4. Draw that texture to the window surface and present. */
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    blit_to_window(a);

    if (!egl_window_swap(&a->window)) {
        /* A lost surface usually means the window is gone. */
        a->quit = true;
    }

    a->frame_count++;
}

/* ------------------------------------------------------------------------ */
/* Reshape                                                                    */
/* ------------------------------------------------------------------------ */

static void apply_reshape(app *a)
{
    int w = a->window.width;
    int h = a->window.height;

    if (w <= 0 || h <= 0)
        return;

    log_debug("reshape: %dx%d (fullscreen=%d)", w, h, (int)a->window.fullscreen);

    /* The mesh is the warp grid, not the image size: projectM clamps it to
     * 300 internally and its default (32x24, the classic MilkDrop value) is
     * authentic. Arrow keys tune it live; nothing here touches it. */

    /* The window size is what matters visually: projectM sets its viewport
     * from it and blits the final image at that size into whatever
     * framebuffer we hand it. Our blit texture must match. */
    projectm_set_window_size(a->projectm, (size_t)w, (size_t)h);
}

/* ------------------------------------------------------------------------ */
/* Idle inhibitor                                                            */
/* ------------------------------------------------------------------------ */

static void update_idle_inhibitor(app *a)
{
    if (!a->config.idle_inhibit || !a->idle_manager)
        return;

    bool should_inhibit = audio_capture_is_streaming(&a->audio);

    if (should_inhibit && !a->inhibitor) {
        a->inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(
            a->idle_manager, a->window.surface);
        log_debug("idle inhibitor: created");
    } else if (!should_inhibit && a->inhibitor) {
        zwp_idle_inhibitor_v1_destroy(a->inhibitor);
        a->inhibitor = NULL;
        log_debug("idle inhibitor: destroyed");
    }
}

/* ------------------------------------------------------------------------ */
/* Main loop                                                                 */
/* ------------------------------------------------------------------------ */

/* ------------------------------------------------------------------------ */
/* Control socket (testing IPC)                                              */
/* ------------------------------------------------------------------------ */

/* A tiny Unix-domain listener so presets can be changed and frames dumped
 * from a script, with no keyboard and no window focus. Wayland has no
 * X11-style synthetic-input story that works across compositors (and niri
 * exposes none), so the app talking for itself is the portable option.
 *
 * Line protocol, one command per connection:
 *   next | prev | random        smooth-change the preset
 *   state                       report current preset + render size
 *   dump [path.bmp]             write the current frame as a 24-bit BMP
 *   quit                        shut down
 */

static bool dump_frame_bmp(app *a, const char *path)
{
    size_t w = a->render_width, h = a->render_height;
    if (w == 0 || h == 0)
        return false;

    unsigned char *rgba = malloc(w * h * 4);
    if (!rgba)
        return false;

    p_glBindFramebuffer(GL_FRAMEBUFFER, a->blit_fbo);
    p_glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);

    /* glReadPixels hands back the bottom row first; a positive-height BMP
     * also stores the bottom row first, so no vertical flip is needed. */
    uint32_t row = (uint32_t)(w * 3);
    uint32_t pad = (4 - (row % 4)) % 4;
    uint32_t img_sz = (row + pad) * (uint32_t)h;
    uint32_t file_sz = 14 + 40 + img_sz;

    unsigned char hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B';
    hdr[1] = 'M';
    hdr[2] = (unsigned char)(file_sz);
    hdr[3] = (unsigned char)(file_sz >> 8);
    hdr[4] = (unsigned char)(file_sz >> 16);
    hdr[5] = (unsigned char)(file_sz >> 24);
    hdr[10] = 54; /* pixel-data offset */
    hdr[14] = 40; /* DIB header size */
    hdr[18] = (unsigned char)(w);
    hdr[19] = (unsigned char)(w >> 8);
    hdr[20] = (unsigned char)(w >> 16);
    hdr[21] = (unsigned char)(w >> 24);
    hdr[22] = (unsigned char)(h);
    hdr[23] = (unsigned char)(h >> 8);
    hdr[24] = (unsigned char)(h >> 16);
    hdr[25] = (unsigned char)(h >> 24);
    hdr[26] = 1;  /* planes */
    hdr[28] = 24; /* bits per pixel */

    FILE *f = fopen(path, "wb");
    if (!f) {
        free(rgba);
        return false;
    }

    unsigned char *rowbuf = malloc(row + pad);
    if (!rowbuf) {
        free(rgba);
        fclose(f);
        return false;
    }

    fwrite(hdr, 1, sizeof(hdr), f);
    for (uint32_t y = 0; y < h; y++) {
        const unsigned char *src = rgba + (size_t)y * w * 4;
        for (uint32_t x = 0; x < w; x++) {
            rowbuf[x * 3 + 0] = src[x * 4 + 2]; /* B */
            rowbuf[x * 3 + 1] = src[x * 4 + 1]; /* G */
            rowbuf[x * 3 + 2] = src[x * 4 + 0]; /* R */
        }
        memset(rowbuf + row, 0, pad);
        fwrite(rowbuf, 1, row + pad, f);
    }

    free(rowbuf);
    free(rgba);
    fclose(f);
    return true;
}

static void ctl_change(app *a, const char *which, char *resp, size_t resp_sz)
{
    const char *path = NULL;
    if (strcmp(which, "next") == 0)
        path = preset_playlist_next(&a->playlist);
    else if (strcmp(which, "prev") == 0)
        path = preset_playlist_prev(&a->playlist);
    else if (strcmp(which, "random") == 0) {
        unsigned seed = (unsigned)(monotonic_seconds() * 1000.0) ^ (unsigned)getpid();
        path = preset_playlist_random(&a->playlist, seed);
    }

    if (!path) {
        snprintf(resp, resp_sz, "err no presets");
        return;
    }
    apply_preset_change(a, path);
    snprintf(resp, resp_sz, "ok %s", path);
}

static void ctl_handle(app *a)
{
    int cfd = accept(a->ctl_fd, NULL, NULL);
    if (cfd < 0)
        return;

    /* Bound the read: this runs on the main thread, so a client that connects
     * but never sends must not stall the render loop. */
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    char cmd[512];
    ssize_t n = read(cfd, cmd, sizeof(cmd) - 1);
    if (n <= 0) {
        close(cfd);
        return;
    }
    cmd[n] = '\0';
    cmd[strcspn(cmd, "\r\n")] = '\0';
    log_info("ctl: received '%s'", cmd);

    char resp[1024];
    if (strcmp(cmd, "next") == 0 || strcmp(cmd, "prev") == 0 || strcmp(cmd, "random") == 0) {
        ctl_change(a, cmd, resp, sizeof(resp));
    } else if (strcmp(cmd, "state") == 0) {
        size_t tw = 0, th = 0;
        projectm_get_window_size(a->projectm, &tw, &th);
        snprintf(resp, sizeof(resp), "ok preset=%s render=%zux%zu frames=%llu",
                 a->status, tw, th, (unsigned long long)a->frame_count);
    } else if (strncmp(cmd, "dump", 4) == 0) {
        const char *path = cmd + 4;
        while (*path == ' ') path++;
        if (*path == '\0')
            path = "/tmp/milkdrop-dump.bmp";
        if (dump_frame_bmp(a, path))
            snprintf(resp, sizeof(resp), "ok %s", path);
        else
            snprintf(resp, sizeof(resp), "err dump failed");
    } else if (strcmp(cmd, "quit") == 0) {
        a->quit = true;
        snprintf(resp, sizeof(resp), "ok bye");
    } else {
        snprintf(resp, sizeof(resp), "err unknown command '%s'", cmd);
    }

    size_t rl = strlen(resp);
    if (rl && resp[rl - 1] != '\n')
        strncat(resp, "\n", sizeof(resp) - rl - 1);
    ssize_t ignored = write(cfd, resp, strlen(resp));
    (void)ignored;
    close(cfd);
}

static int ctl_create(app *a)
{
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !*rt)
        rt = "/tmp";
    snprintf(a->ctl_path, sizeof(a->ctl_path), "%s/milkdrop.ctl", rt);
    unlink(a->ctl_path); /* remove a stale socket from a previous run */

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        log_warn("ctl: socket() failed: %s", strerror(errno));
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t plen = strlen(a->ctl_path);
    if (plen >= sizeof(addr.sun_path)) {
        log_warn("ctl: socket path too long: %s", a->ctl_path);
        close(fd);
        return -1;
    }
    memcpy(addr.sun_path, a->ctl_path, plen + 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        log_warn("ctl: bind(%s) failed: %s", a->ctl_path, strerror(errno));
        close(fd);
        return -1;
    }
    if (listen(fd, 8) < 0) {
        log_warn("ctl: listen() failed: %s", strerror(errno));
        close(fd);
        return -1;
    }

    log_info("ctl: listening on %s", a->ctl_path);
    return fd;
}

static void ctl_destroy(app *a)
{
    if (a->ctl_fd >= 0) {
        close(a->ctl_fd);
        a->ctl_fd = -1;
    }
    if (a->ctl_path[0])
        unlink(a->ctl_path);
}

static void run(app *a)
{
    a->start_time = monotonic_seconds();
    a->last_frame_time = a->start_time;
    a->last_idle_frame = 0.0;

    /* Wait for the compositor's initial configure before drawing anything.
     *
     * Two orderings matter here and getting either wrong is fatal:
     *
     *  - Attaching a buffer before acking the initial xdg_surface configure
     *    is a protocol error that tears down the connection.
     *  - A wl_surface_frame callback is only delivered once the compositor
     *    has something to present, which needs the surface to own a buffer.
     *    That buffer arrives from the first eglSwapBuffers.
     *
     * So: dispatch until configured, render one frame, commit, and only then
     * start asking for frames. */
    while (!a->quit && !a->window.configured) {
        if (wl_display_dispatch(a->window.display) == -1) {
            log_error("Wayland connection lost before first configure");
            return;
        }
    }

    if (a->quit)
        return;

    /* Pick up the size the compositor proposed. */
    apply_reshape(a);

    /* First frame: creates the EGL surface buffer and swaps it. */
    render_frame(a);

    /* Request the next frame *before* committing. wl_surface.frame delivers
     * its callback when the compositor is ready for the next buffer, which is
     * tied to the commit that follows; registering it afterwards leaves the
     * first dispatch waiting on an event that was never requested. */
    a->frame_callback = wl_surface_frame(a->window.surface);
    wl_callback_add_listener(a->frame_callback, &frame_listener, a);
    egl_window_commit(&a->window);

    while (!a->quit) {
        /* Wait for Wayland events, with a timeout while throttled.
         *
         * Plain wl_display_dispatch would deadlock the slow path: it blocks
         * until an event arrives, the only event source is the frame
         * callback, and the callback only comes after a commit we refuse to
         * make until the idle interval elapses. So poll the display fd with
         * a deadline instead. */
        double now = monotonic_seconds();
        double silence = audio_capture_silence_seconds(&a->audio);
        bool slow = silence < 0.0 || silence > IDLE_TIMEOUT_SECONDS;

        int timeout_ms = -1;
        if (slow) {
            double interval = 1.0 / (double)IDLE_FPS;
            double due = a->last_idle_frame + interval - now;
            timeout_ms = due <= 0 ? 0 : (int)(due * 1000.0);
            if (timeout_ms > 100) /* coalesce: do not spin on tiny sleeps */
                timeout_ms = 100;
        }

        int fd = wl_display_get_fd(a->window.display);
        while (wl_display_prepare_read(a->window.display) != 0) {
            wl_display_dispatch_pending(a->window.display);
        }
        wl_display_flush(a->window.display);

        struct pollfd pfds[2];
        int npfds = 0;
        pfds[npfds++] = (struct pollfd){ .fd = fd, .events = POLLIN, .revents = 0 };
        if (a->ctl_fd >= 0)
            pfds[npfds++] = (struct pollfd){ .fd = a->ctl_fd, .events = POLLIN, .revents = 0 };
        int pres = poll(pfds, (nfds_t)npfds, timeout_ms);

        /* Control socket first: a command may change the preset or dump the
         * current frame, both of which should land before this iteration's
         * render decision. */
        if (a->ctl_fd >= 0 && pres > 0 && (pfds[1].revents & POLLIN))
            ctl_handle(a);

        if (pres > 0 && (pfds[0].revents & POLLIN)) {
            wl_display_read_events(a->window.display);
            wl_display_dispatch_pending(a->window.display);
        } else {
            wl_display_cancel_read(a->window.display);
            if (pres < 0 && errno != EINTR) {
                log_error("Wayland connection lost (poll error)");
                break;
            }
        }

        /* Apply a compositor-proposed resize (window drag, fullscreen
         * toggle) before rendering. */
        if (egl_window_take_pending_size(&a->window))
            apply_reshape(a);

        /* Decide whether to render this iteration.
         *
         * While there is no audible signal (never played, or silent for
         * IDLE_TIMEOUT_SECONDS) we pace by the clock at IDLE_FPS. The frame
         * callback must not override that, or the compositor's rate would
         * win and we would render at full rate no matter what the audio is
         * doing. */
        now = monotonic_seconds();
        silence = audio_capture_silence_seconds(&a->audio);
        slow = silence < 0.0 || silence > IDLE_TIMEOUT_SECONDS;

        bool render_now = false;

        if (slow) {
            double interval = 1.0 / (double)IDLE_FPS;
            if (now - a->last_idle_frame >= interval) {
                a->last_idle_frame = now;
                render_now = true;
                /* A pending frame callback is stale at this pace; drop the
                 * flag so the next render re-arms cleanly. */
                a->frame_ready = false;
            }
        } else if (a->frame_ready) {
            a->frame_ready = false;
            render_now = true;
        }

        if (render_now) {
            render_frame(a);
            update_idle_inhibitor(a);

            /* Re-arm the frame callback for the next compositor-driven
             * frame. */
            if (!a->frame_callback) {
                a->frame_callback = wl_surface_frame(a->window.surface);
                wl_callback_add_listener(a->frame_callback, &frame_listener, a);
            }
            egl_window_commit(&a->window);
        } else {
            /* Nothing to do and no frame due: sleep briefly rather than
             * burning a core. Wayland events still arrive on the next
             * dispatch, so input latency is unaffected in practice. */
            sleep_ms(2);
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Cleanup                                                                   */
/* ------------------------------------------------------------------------ */

static void app_destroy(app *a)
{
    ctl_destroy(a);
    audio_capture_stop(&a->audio);

    if (a->inhibitor) {
        zwp_idle_inhibitor_v1_destroy(a->inhibitor);
        a->inhibitor = NULL;
    }

    if (a->projectm) {
        projectm_destroy(a->projectm);
        a->projectm = NULL;
    }

    free_blit(a);
    egl_window_destroy(&a->window);
    preset_playlist_free(&a->playlist);
    str_list_free(&a->config.preset_dirs);
    str_list_free(&a->config.texture_dirs);

    if (a->fractional_scale)
        wp_fractional_scale_v1_destroy(a->fractional_scale);
    if (a->fractional_manager)
        wp_fractional_scale_manager_v1_destroy(a->fractional_manager);
    if (a->idle_manager)
        zwp_idle_inhibit_manager_v1_destroy(a->idle_manager);

    xkb_state_unref(a->xkb_state);
    xkb_keymap_unref(a->xkb_keymap);
    xkb_context_unref(a->xkb_context);

    g_app = NULL;
}

/* ------------------------------------------------------------------------ */
/* Entry point                                                               */
/* ------------------------------------------------------------------------ */

static void print_usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [options]\n"
            "\n"
            "A standalone MilkDrop-compatible visualizer for Wayland.\n"
            "\n"
            "Options:\n"
            "  -c, --config PATH     Config file (default ~/.config/milkdrop/config)\n"
            "  -p, --preset DIR      Extra directory to scan for presets\n"
            "  -l, --list            List available presets and exit\n"
            "  -f, --fullscreen      Start fullscreen\n"
            "  -h, --help            Show this help\n"
            "\n"
            "Keys (when running):\n"
            "  n / p / r             Next / previous / random preset\n"
            "  f                     Toggle fullscreen\n"
            "  Up / Down             Beat sensitivity\n"
            "  Left / Right          Mesh (warp grid) size\n"
            "  q / Esc               Quit\n\n"
            "Presets are .milk/.mly/.fse files found recursively in:\n"
            "  ~/.config/milkdrop/presets  ~/.milkdrop/presets  (and -p dirs)\n",
            argv0);
}

int main(int argc, char **argv)
{
    log_info("build: %s %s", __DATE__, __TIME__);
    const char *config_path = NULL;
    const char *extra_preset_dir = NULL;
    bool force_fullscreen = false;
    bool list_presets = false;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if ((strcmp(arg, "-c") == 0 || strcmp(arg, "--config") == 0) && i + 1 < argc) {
            config_path = argv[++i];
        } else if ((strcmp(arg, "-p") == 0 || strcmp(arg, "--preset") == 0) && i + 1 < argc) {
            extra_preset_dir = argv[++i];
        } else if (strcmp(arg, "-l") == 0 || strcmp(arg, "--list") == 0) {
            list_presets = true;
        } else if (strcmp(arg, "-f") == 0 || strcmp(arg, "--fullscreen") == 0) {
            force_fullscreen = true;
        } else if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "%s: unknown option \"%s\"\n", argv[0], arg);
            print_usage(argv[0]);
            return 1;
        }
    }

    app local_app;
    app *a = &local_app;
    memset(a, 0, sizeof(*a));
    g_app = a;

    /* PipeWire must be initialized before any of its API is used. */
    pw_init(&argc, &argv);

    /* Config. */
    char default_config[512];
    if (!config_path) {
        snprintf(default_config, sizeof(default_config), "%s/.config/%s/config",
                 getenv("HOME") ? getenv("HOME") : "~", APP_NAME);
        config_path = default_config;
    }

    if (!config_load(&a->config, config_path)) {
        log_error("failed to load config from %s", config_path);
        return 1;
    }

    if (force_fullscreen)
        a->config.fullscreen = true;

    if (extra_preset_dir)
        str_list_push(&a->config.preset_dirs, extra_preset_dir);

    /* --list: scan and print, no window, no audio, no GL. */
    if (list_presets) {
        preset_playlist playlist;
        memset(&playlist, 0, sizeof(playlist));
        str_list_init(&playlist.shuffled);

        size_t n = preset_playlist_scan(&playlist, &a->config.preset_dirs);
        if (n == 0) {
            printf("no presets found in configured directories\n");
        } else {
            for (size_t i = 0; i < playlist.paths.count; i++)
                printf("%s\n", playlist.paths.items[i]);
            printf("%zu presets\n", n);
        }

        preset_playlist_free(&playlist);
        str_list_free(&a->config.preset_dirs);
        str_list_free(&a->config.texture_dirs);
        return 0;
    }

    /* Wayland. */
    struct wl_display *display = wl_display_connect(NULL);
    if (!display) {
        log_error("cannot connect to a Wayland compositor (is WAYLAND_DISPLAY set?)");
        return 1;
    }

    struct wl_registry *registry = wl_display_get_registry(display);

    registry_state rs;
    memset(&rs, 0, sizeof(rs));
    wl_registry_add_listener(registry, &registry_listener, &rs);

    /* Two round trips: the first enumerates globals, the second is needed
     * for the compositor to finish sending them. */
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);

    if (!rs.protocols.compositor || !rs.protocols.wm_base) {
        log_error("compositor does not provide a wl_compositor or xdg_wm_base");
        wl_registry_destroy(registry);
        wl_display_disconnect(display);
        return 1;
    }

    log_info("wayland: compositor bound, viewporter=%s fractional-scale=%s idle-inhibit=%s",
             rs.protocols.viewporter ? "yes" : "no",
             rs.fractional ? "yes" : "no",
             rs.idle_manager ? "yes" : "no");

    a->idle_manager = rs.idle_manager;
    a->fractional_manager = rs.fractional;

    /* Window + EGL. */
    if (!egl_window_init(&a->window, display, &rs.protocols, 1280, 720)) {
        log_error("window initialization failed");
        wl_registry_destroy(registry);
        wl_display_disconnect(display);
        return 1;
    }

    /* Fractional scaling: ask for preferred-scale events on our surface.
     * Without this a scaled output (e.g. 150%) shows a cropped corner,
     * because the compositor maps buffer pixels 1:1. */
    if (a->fractional_manager) {
        a->fractional_scale = wp_fractional_scale_manager_v1_get_fractional_scale(
            a->fractional_manager, a->window.surface);
        if (a->fractional_scale)
            wp_fractional_scale_v1_add_listener(a->fractional_scale,
                                                &fractional_scale_listener, a);
    }

    if (a->config.fullscreen)
        egl_window_set_fullscreen(&a->window, true);

    /* GL. projectM resolves its own symbols through our loader, so the
     * context must be current before we create it. */
    if (!egl_window_make_current(&a->window)) {
        log_error("no current GL context");
        egl_window_destroy(&a->window);
        wl_registry_destroy(registry);
        wl_display_disconnect(display);
        return 1;
    }

    if (!gl_load_app_functions()) {
        log_error("could not load OpenGL functions");
        egl_window_destroy(&a->window);
        wl_registry_destroy(registry);
        wl_display_disconnect(display);
        return 1;
    }

    char *gl_desc = gl_describe_context();
    if (gl_desc) {
        log_info("gl: %s", gl_desc);
        free(gl_desc);
    }

    /* projectM. The resolver is initialized on the first create call and
     * shared by all instances, so this must happen after the context is
     * current. Route its logging into ours first: a silent failure here is
     * otherwise impossible to diagnose. */
    projectm_set_log_callback(projectm_log, true, NULL);
    projectm_set_log_level(PROJECTM_LOG_LEVEL_INFO, true);

    a->projectm = projectm_create_with_opengl_load_proc(gl_resolver_load_proc, NULL);
    if (!a->projectm) {
        log_error("projectm_create failed; is the GL context at least 3.3 / GLES 3.0?");
        egl_window_destroy(&a->window);
        wl_registry_destroy(registry);
        wl_display_disconnect(display);
        return 1;
    }

    int pm_major = 0, pm_minor = 0, pm_patch = 0;
    projectm_get_version_components(&pm_major, &pm_minor, &pm_patch);
    log_info("projectM %d.%d.%d", pm_major, pm_minor, pm_patch);

    /* Presets. */
    preset_playlist_scan(&a->playlist, &a->config.preset_dirs);
    load_current_preset(a);

    if (a->config.mesh_size > 0)
        projectm_set_mesh_size(a->projectm, (size_t)a->config.mesh_size,
                               (size_t)a->config.mesh_size);

    /* Preset textures: many presets reference shared texture files. Hand
     * projectM the configured search paths (expanded, existing only). */
    if (a->config.texture_dirs.count > 0) {
        const char **paths = calloc(a->config.texture_dirs.count, sizeof(*paths));
        char **owned = calloc(a->config.texture_dirs.count, sizeof(*owned));
        size_t n = 0;
        if (paths && owned) {
            for (size_t i = 0; i < a->config.texture_dirs.count; i++) {
                char *exp = expand_tilde(a->config.texture_dirs.items[i]);
                if (exp && is_directory(exp)) {
                    paths[n] = exp;
                    owned[n] = exp;
                    n++;
                } else {
                    free(exp);
                }
            }
        }
        if (n > 0) {
            projectm_set_texture_search_paths(a->projectm, paths, n);
            log_info("textures: %zu search path%s", n, n == 1 ? "" : "s");
        }
        for (size_t i = 0; i < n; i++)
            free(owned[i]);
        free(paths);
        free(owned);
    }

    projectm_set_beat_sensitivity(a->projectm, a->config.beat_sensitivity);

    if (a->config.preset_duration > 0.0)
        projectm_set_preset_duration(a->projectm, a->config.preset_duration);

    /* Audio. */
    if (!audio_capture_start(&a->audio,
                             a->config.sink_override[0] ? a->config.sink_override : NULL)) {
        log_warn("audio capture unavailable; running without input");
    }

    /* Input. The seat listener is attached at bind time in the registry
     * handler: wl_seat pushes capabilities immediately after the client
     * binds it, and there is no request to fetch them after the fact, so a
     * listener attached later misses the event entirely and no keyboard is
     * ever created. */
    apply_reshape(a);
    setup_blit(a);

    log_info("transition: soft_cut=%.2fs hard_cut_enabled=%d",
             projectm_get_soft_cut_duration(a->projectm),
             (int)projectm_get_hard_cut_enabled(a->projectm));

    a->xfade_test = getenv("MILKDROP_XFADE_TEST") != NULL;
    if (a->xfade_test)
        log_info("xfade-test mode: auto preset change + centre-pixel sampling");

    a->sample = getenv("MILKDROP_SAMPLE") != NULL;
    if (a->sample)
        log_info("sample mode: logging frame brightness every 0.5s");

    a->ctl_fd = ctl_create(a);

    log_info("running. press q to quit");

    run(a);

    app_destroy(a);

    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    pw_deinit();

    return 0;
}
