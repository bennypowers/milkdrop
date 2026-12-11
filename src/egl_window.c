#define _GNU_SOURCE
#include "egl_window.h"
#include "gloader.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Implemented by main.c: called when the compositor closes the toplevel. */
extern void app_request_quit(void);

/* ------------------------------------------------------------------------ */
/* xdg_wm_base: ping/pong                                                 */
/* ------------------------------------------------------------------------ */

static void wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

/* ------------------------------------------------------------------------ */
/* xdg_surface / xdg_toplevel                                              */
/* ------------------------------------------------------------------------ */

static void surface_configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
    egl_window *win = data;
    /* Acknowledge before anything else. Attaching a buffer before the initial
     * configure is acknowledged is a protocol error that kills the
     * connection. */
    xdg_surface_ack_configure(surface, serial);
    win->configured = true;
    win->configure_serial = serial;
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *toplevel,
                               int32_t width, int32_t height,
                               struct wl_array *states)
{
    egl_window *win = data;
    (void)toplevel;
    (void)states;

    if (width > 0 && height > 0) {
        win->pending_width = (uint32_t)width;
        win->pending_height = (uint32_t)height;
        win->has_pending_size = true;
    } else {
        /* Zero means "you decide", which happens while the compositor is
         * still settling. Keep the current size. */
        win->has_pending_size = false;
    }
    win->needs_reshape = true;
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
    (void)data;
    (void)toplevel;
    app_request_quit();
}

static void toplevel_configure_bounds(void *data, struct xdg_toplevel *t,
                                      int32_t w, int32_t h)
{
    (void)data;
    (void)t;
    (void)w;
    (void)h;
}

static void toplevel_wm_capabilities(void *data, struct xdg_toplevel *t,
                                     struct wl_array *caps)
{
    (void)data;
    (void)t;
    (void)caps;
}

static const struct xdg_toplevel_listener xdg_toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities = toplevel_wm_capabilities,
};

/* ------------------------------------------------------------------------ */
/* EGL configuration                                                        */
/* ------------------------------------------------------------------------ */

static const EGLint config_attributes[] = {
    EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
    EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
    EGL_RED_SIZE, 8,
    EGL_GREEN_SIZE, 8,
    EGL_BLUE_SIZE, 8,
    EGL_ALPHA_SIZE, 0,
    EGL_DEPTH_SIZE, 0,
    EGL_STENCIL_SIZE, 0,
    EGL_SAMPLES, 0,
    EGL_NONE,
};

static bool pick_config(egl_window *win)
{
    EGLint num_config = 0;
    if (!eglChooseConfig(win->egl_display, config_attributes, NULL, 0, &num_config)
        || num_config <= 0) {
        log_error("eglChooseConfig found no matching config");
        return false;
    }

    EGLConfig *configs = calloc((size_t)num_config, sizeof(EGLConfig));
    if (!configs)
        return false;

    if (!eglChooseConfig(win->egl_display, config_attributes, configs, num_config, &num_config)) {
        free(configs);
        log_error("eglChooseConfig failed on second pass");
        return false;
    }

    /* Prefer a config with the most color channels, then the fewest
     * samples. A plain RGBA8 window surface is all projectM needs; its own
     * FBO carries the higher-precision attachments. */
    EGLConfig best = NULL;
    EGLint best_size = -1;
    EGLint best_samples = 1 << 30;

    for (EGLint i = 0; i < num_config; i++) {
        EGLint size = 0, samples = 0, red = 0, green = 0, blue = 0, alpha = 0, depth = 0, stencil = 0;
        eglGetConfigAttrib(win->egl_display, configs[i], EGL_BUFFER_SIZE, &size);
        eglGetConfigAttrib(win->egl_display, configs[i], EGL_SAMPLES, &samples);
        eglGetConfigAttrib(win->egl_display, configs[i], EGL_RED_SIZE, &red);
        eglGetConfigAttrib(win->egl_display, configs[i], EGL_GREEN_SIZE, &green);
        eglGetConfigAttrib(win->egl_display, configs[i], EGL_BLUE_SIZE, &blue);
        eglGetConfigAttrib(win->egl_display, configs[i], EGL_ALPHA_SIZE, &alpha);
        eglGetConfigAttrib(win->egl_display, configs[i], EGL_DEPTH_SIZE, &depth);
        eglGetConfigAttrib(win->egl_display, configs[i], EGL_STENCIL_SIZE, &stencil);

        EGLint color = red + green + blue;
        if (best == NULL || color > best_size
            || (color == best_size && samples < best_samples)) {
            best = configs[i];
            best_size = color;
            best_samples = samples;
        }
    }

    free(configs);

    if (!best) {
        log_error("no usable EGL config");
        return false;
    }

    win->egl_config = best;
    return true;
}

/* ------------------------------------------------------------------------ */
/* Lifecycle                                                                */
/* ------------------------------------------------------------------------ */

bool egl_window_init(egl_window *win,
                     struct wl_display *display,
                     const window_protocols *protocols,
                     int width,
                     int height)
{
    memset(win, 0, sizeof(*win));

    win->display = display;
    win->compositor = protocols->compositor;
    win->seat = protocols->seat;
    win->wm_base = protocols->wm_base;
    win->viewporter = protocols->viewporter;
    win->width = width;
    win->height = height;
    win->fractional_scale = 120;

    if (!win->compositor || !win->wm_base) {
        log_error("compositor and xdg_wm_base are required");
        return false;
    }

    xdg_wm_base_add_listener(win->wm_base, &wm_base_listener, NULL);

    /* EGL: bind to the wl_display so eglGetPlatformDisplay can create a
     * Wayland-native display. EGL_PLATFORM_WAYLAND is the same value as the
     * _EXT/_KHR spellings; use the numeric constant so we do not depend on
     * which eglext.h revision defines the bare name. */
    const EGLint platform_wayland = 0x31D8;

    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_ext =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)gl_get_proc_address("eglGetPlatformDisplayEXT");

    EGLDisplay egl_display = EGL_NO_DISPLAY;

    if (get_platform_ext)
        egl_display = get_platform_ext(platform_wayland, display, NULL);

    if (egl_display == EGL_NO_DISPLAY) {
        /* Fallback for stacks that only expose the base EGL 1.5 entry point. */
        PFNEGLGETPLATFORMDISPLAYPROC get_platform_base =
            (PFNEGLGETPLATFORMDISPLAYPROC)gl_get_proc_address("eglGetPlatformDisplay");
        if (get_platform_base)
            egl_display = get_platform_base(platform_wayland, display, NULL);
    }

    if (egl_display == EGL_NO_DISPLAY) {
        log_error("eglGetPlatformDisplay(WAYLAND) failed; no EGL display");
        return false;
    }

    win->egl_display = egl_display;

    EGLint major = 0, minor = 0;
    if (!eglInitialize(egl_display, &major, &minor)) {
        log_error("eglInitialize failed: %s", eglGetError() == EGL_SUCCESS ? "?" : "error");
        return false;
    }
    log_debug("EGL %d.%d: %s", major, minor, eglQueryString(egl_display, EGL_VERSION));

    if (!pick_config(win))
        return false;

    /* Surface first: wl_egl_window needs the wl_surface to exist. */
    win->surface = wl_compositor_create_surface(win->compositor);
    if (!win->surface) {
        log_error("wl_compositor_create_surface failed");
        return false;
    }

    win->egl_window = wl_egl_window_create(win->surface, width, height);
    if (!win->egl_window) {
        log_error("wl_egl_window_create failed");
        return false;
    }

    win->xdg_surface = xdg_wm_base_get_xdg_surface(win->wm_base, win->surface);
    if (!win->xdg_surface) {
        log_error("xdg_wm_base_get_xdg_surface failed");
        return false;
    }
    xdg_surface_add_listener(win->xdg_surface, &xdg_surface_listener, win);

    win->toplevel = xdg_surface_get_toplevel(win->xdg_surface);
    if (!win->toplevel) {
        log_error("xdg_surface_get_toplevel failed");
        return false;
    }
    xdg_toplevel_add_listener(win->toplevel, &xdg_toplevel_listener, win);
    xdg_toplevel_set_title(win->toplevel, "milkdrop");
    xdg_toplevel_set_app_id(win->toplevel, "milkdrop");

    if (win->viewporter) {
        win->viewport = wp_viewporter_get_viewport(win->viewporter, win->surface);
        if (win->viewport)
            wp_viewport_set_destination(win->viewport, width, height);
    }

    /* A context with no specific version request: ask for the highest the
     * driver offers. projectM requires 3.3+/GLES 3.0+ and probes it itself. */
    const EGLint context_attributes[] = {
        EGL_CONTEXT_CLIENT_VERSION, 3,
        EGL_NONE,
    };

    win->egl_context = eglCreateContext(egl_display, win->egl_config, EGL_NO_CONTEXT,
                                        context_attributes);
    if (win->egl_context == EGL_NO_CONTEXT) {
        log_error("eglCreateContext failed");
        return false;
    }

    /* No EGL_RENDER_BUFFER attribute: the default (back buffer with driver
     * implicit buffering) gives the compositor a queue of buffers to work
     * with. Explicitly requesting EGL_SINGLE_BUFFER exposes each buffer the
     * moment it is drawn, which shows up as jitter/tearing on Wayland. */
    win->egl_surface = eglCreateWindowSurface(egl_display, win->egl_config,
                                              (EGLNativeWindowType)win->egl_window,
                                              NULL);
    if (win->egl_surface == EGL_NO_SURFACE) {
        log_error("eglCreateWindowSurface failed");
        return false;
    }

    if (!egl_window_make_current(win))
        return false;

    /* Kick the configure sequence off with an empty commit.
     *
     * The compositor only sends xdg_surface.configure after the surface has
     * been committed at least once, and the ack for that first configure is
     * a prerequisite for attaching any buffer. Committing here with no buffer
     * attached is legal and unblocks the configure wait in the main loop. */
    wl_surface_commit(win->surface);

    /* Triple buffering: the compositor drives frame callbacks, and an extra
     * back buffer keeps the GPU from stalling on a late commit. */
    eglSwapInterval(egl_display, 1);

    return true;
}

void egl_window_destroy(egl_window *win)
{
    if (win->egl_display == EGL_NO_DISPLAY && !win->egl_display)
        return;

    if (win->egl_surface != EGL_NO_SURFACE) {
        eglDestroySurface(win->egl_display, win->egl_surface);
        win->egl_surface = EGL_NO_SURFACE;
    }
    if (win->egl_context != EGL_NO_CONTEXT) {
        eglDestroyContext(win->egl_display, win->egl_context);
        win->egl_context = EGL_NO_CONTEXT;
    }
    if (win->egl_display != EGL_NO_DISPLAY) {
        eglTerminate(win->egl_display);
        win->egl_display = EGL_NO_DISPLAY;
    }

    if (win->viewport) {
        wp_viewport_destroy(win->viewport);
        win->viewport = NULL;
    }
    if (win->toplevel) {
        xdg_toplevel_destroy(win->toplevel);
        win->toplevel = NULL;
    }
    if (win->xdg_surface) {
        xdg_surface_destroy(win->xdg_surface);
        win->xdg_surface = NULL;
    }
    if (win->egl_window) {
        wl_egl_window_destroy(win->egl_window);
        win->egl_window = NULL;
    }
    if (win->surface) {
        wl_surface_destroy(win->surface);
        win->surface = NULL;
    }
}

bool egl_window_make_current(egl_window *win)
{
    if (!eglMakeCurrent(win->egl_display, win->egl_surface, win->egl_surface,
                        win->egl_context)) {
        log_error("eglMakeCurrent failed");
        return false;
    }
    return true;
}

bool egl_window_resize(egl_window *win, int width, int height)
{
    if (width <= 0 || height <= 0)
        return false;

    if (width == win->width && height == win->height)
        return true;

    win->width = width;
    win->height = height;

    /* Buffer size follows the fractional scale; the viewport maps the buffer
     * back down to logical coordinates for the compositor. Without the
     * viewport the compositor would show a cropped corner at scale > 1. */
    int buf_w, buf_h;
    egl_window_buffer_size(win, &buf_w, &buf_h);

    wl_egl_window_resize(win->egl_window, buf_w, buf_h, 0, 0);

    if (win->viewport)
        wp_viewport_set_destination(win->viewport, width, height);

    return true;
}

void egl_window_buffer_size(const egl_window *win, int *w, int *h)
{
    int32_t scale = win->fractional_scale > 0 ? win->fractional_scale : 120;
    *w = (win->width * scale + 60) / 120;   /* round to nearest */
    *h = (win->height * scale + 60) / 120;
}

bool egl_window_take_pending_size(egl_window *win)
{
    if (!win->needs_reshape)
        return false;

    win->needs_reshape = false;

    if (!win->has_pending_size)
        return false;

    win->has_pending_size = false;
    return egl_window_resize(win, (int)win->pending_width,
                             (int)win->pending_height);
}

void egl_window_set_fractional_scale(egl_window *win, int32_t scale_120)
{
    if (scale_120 <= 0 || scale_120 == win->fractional_scale)
        return;

    win->fractional_scale = scale_120;

    /* Re-apply: buffer size and viewport both depend on the scale. Passing
     * the current logical size forces egl_window_resize to recompute even
     * though the logical size is unchanged. */
    int w = win->width, h = win->height;
    win->width = 0;
    win->height = 0;
    egl_window_resize(win, w, h);
}

void egl_window_set_fullscreen(egl_window *win, bool fullscreen)
{
    if (fullscreen == win->fullscreen)
        return;

    win->fullscreen = fullscreen;

    if (fullscreen)
        xdg_toplevel_set_fullscreen(win->toplevel, NULL);
    else
        xdg_toplevel_unset_fullscreen(win->toplevel);
}

void egl_window_commit(egl_window *win)
{
    wl_surface_commit(win->surface);
}

bool egl_window_swap(egl_window *win)
{
    if (!eglSwapBuffers(win->egl_display, win->egl_surface)) {
        EGLint err = eglGetError();
        if (err != EGL_SUCCESS && err != EGL_BAD_SURFACE && err != EGL_NATIVE_VISUAL_ID)
            log_error("eglSwapBuffers failed (EGL error 0x%x)", err);
        return false;
    }
    return true;
}

void egl_window_dispatch(egl_window *win)
{
    (void)win;
    wl_display_dispatch(win->display);
}

struct wl_seat *egl_window_seat(egl_window *win)
{
    return win->seat;
}

struct xdg_toplevel *egl_window_toplevel(egl_window *win)
{
    return win->toplevel;
}