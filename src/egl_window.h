#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <wayland-client.h>
#include <wayland-egl.h>

#include "xdg-shell-client-protocol.h"
#include "viewporter-client-protocol.h"

struct wl_egl_window;
struct wl_output;
struct xdg_surface;
struct xdg_toplevel;
struct wp_viewport;

/* One EGL context, one surface, one render thread. Everything in here is
 * touched from the render thread only, except the resize path which is
 * signalled in from the Wayland event callbacks on that same thread. */
typedef struct {
    /* Wayland objects owned by the window layer. */
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_seat *seat;
    struct xdg_wm_base *wm_base;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct wl_surface *surface;
    struct wl_egl_window *egl_window;
    struct wp_viewporter *viewporter;
    struct wp_viewport *viewport;

    /* EGL. */
    EGLDisplay egl_display;
    EGLConfig egl_config;
    EGLContext egl_context;
    EGLSurface egl_surface;

    /* Logical (surface-local) size. The buffer is logical * fractional_scale
     * and the viewport destination is the logical size. */
    int width;
    int height;

    /* Size the compositor last proposed via toplevel.configure. */
    uint32_t pending_width;
    uint32_t pending_height;
    bool has_pending_size;

    /* Set by toplevel.configure; main.c consumes it via
     * egl_window_take_pending_size(). */
    bool needs_reshape;

    /* Set once the compositor's initial configure has been acked. Until
     * then the surface must not be committed with a buffer attached. */
    bool configured;
    uint32_t configure_serial;

    /* Fractional scale in 1/120 units (120 == 1.0), from
     * wp_fractional_scale_v1.preferred_scale. */
    int32_t fractional_scale;

    /* Fullscreen state, tracked by the app. */
    bool fullscreen;
} egl_window;

/* Global protocol objects the app registers for; passed into
 * egl_window_init so this module can bind what it needs and leave the rest
 * (idle-inhibit, decoration) to the caller. */
typedef struct {
    struct wl_compositor *compositor;
    struct wl_seat *seat;
    struct xdg_wm_base *wm_base;
    struct wp_viewporter *viewporter;
} window_protocols;

/* Initialize EGL and create the toplevel + surface. Returns false on
 * failure, with a message already logged. */
bool egl_window_init(egl_window *win,
                     struct wl_display *display,
                     const window_protocols *protocols,
                     int width,
                     int height);

/* Tear down EGL and the Wayland objects. Safe to call on a partially
 * initialized window. */
void egl_window_destroy(egl_window *win);

/* Make the context current. Only ever called from the render thread. */
bool egl_window_make_current(egl_window *win);

/* Resize the underlying EGL window and surface for a new buffer size. */
bool egl_window_resize(egl_window *win, int width, int height);

/* Take the size the compositor proposed, applying the fractional scale to
 * compute the buffer size and the viewport destination. Returns true when a
 * new size was applied. Call after every dispatch pass. */
bool egl_window_take_pending_size(egl_window *win);

/* Set the fractional scale (1/120 units) from a fractional-scale event and
 * re-apply the buffer/viewport sizing. */
void egl_window_set_fractional_scale(egl_window *win, int32_t scale_120);

/* Current buffer (pixel) size, i.e. logical * scale. */
void egl_window_buffer_size(const egl_window *win, int *w, int *h);

/* Set or clear fullscreen on the toplevel. */
void egl_window_set_fullscreen(egl_window *win, bool fullscreen);

/* Request a redraw. */
void egl_window_commit(egl_window *win);

/* Swap the back buffer. */
bool egl_window_swap(egl_window *win);

/* Pump the Wayland event queue. The app calls this from its frame loop so
 * that Wayland and rendering share one thread. */
void egl_window_dispatch(egl_window *win);

/* The wl_seat, for keyboard/pointer/touch listeners installed by main.c. */
struct wl_seat *egl_window_seat(egl_window *win);

/* The toplevel, for the close handler. */
struct xdg_toplevel *egl_window_toplevel(egl_window *win);