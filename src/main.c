#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <projectM-4/projectM.h>

#include <adwaita.h>
#include <gtk/gtk.h>
#include <gdk/gdkkeysyms.h>

#include "audio.h"
#include "config.h"
#include "gloader.h"
#include "presets.h"
#include "ring.h"
#include "thumbnails.h"
#include "util.h"

#define APP_NAME "milkdrop"
#define APP_ID "dev.bennypowers.Milkdrop"

/* Idle throttle: after this many seconds without audio, drop to a low
 * frame rate. projectM keeps animating on wall-clock time, so a slow frame
 * rate costs nothing visually beyond smoothness. */
#define IDLE_TIMEOUT_SECONDS 5.0
#define IDLE_FPS 10

/* Preset transition duration (seconds), handed to projectM's built-in
 * soft-cut crossfade, which both auto-advance and manual switches use. */
#define TRANSITION_DURATION 1.5

/* How much audio to feed projectM per render, in frames. */
#define MAX_FEED_FRAMES 1024

/* Header bar auto-hide: seconds of no interaction before it fades out, and
 * the crossfade duration of the reveal. */
#define HEADER_HIDE_DELAY 2.5
#define HEADER_REVEAL_MS 300

typedef struct {
    /* GTK / libadwaita. */
    AdwApplication *gtk_app;
    AdwApplicationWindow *window;
    GtkWidget *glarea;
    GtkWidget *revealer;   /* wraps the header bar so it can fade out */
    GtkWidget *headerbar;
    GtkWidget *title_label;/* current preset name, in the header bar */
    GtkWidget *title_heart;/* shown while favourites mode is on */
    GtkWidget *favourite_button; /* header toggle: favourite the current preset */

    milkdrop_config config;
    preset_playlist playlist;
    audio_capture audio;

    /* Favourites: paths in insertion order, persisted to the state dir.
     * favourites_mode scopes n/p/r and projectM's auto-advance to them. */
    str_list favourites;
    bool favourites_mode;

    /* Lazy preset thumbnails for the browser grid. */
    thumb_gen *thumbs;
    const char **thumb_tex_paths; /* borrowed texture dirs, NULL-terminated */

    projectm_handle projectm;

    /* GL objects for the blit path. */
    GLuint blit_fbo;
    GLuint blit_texture;
    GLuint blit_vbo;
    GLuint blit_vao;
    GLuint blit_program;
    GLint blit_tex_loc;
    bool has_vbo;

    /* Preset requested outside the render callback (key handler, browser).
     * Applied at the top of the next on_render, where the GL context is
     * current and projectM's preset load (shader compilation, texture
     * purging) is safe. */
    char *pending_preset;

    /* projectM's output texture size (== the window size we set). */
    size_t render_width;
    size_t render_height;

    /* Set once the user adjusts the mesh with the arrow keys. */
    bool user_mesh_adjusted;

    /* Timing. */
    double start_time;
    double last_idle_frame;
    double last_capped_frame; /* pacing for the user-configured fps cap */
    uint64_t frame_count;

    /* Header bar auto-hide state. */
    bool autohide;
    bool header_visible;
    double last_interaction;  /* monotonic seconds of the last input */
    bool want_hide;           /* pointer left the render area */
    bool pointer_over_header; /* pointer is over the header bar */

    /* Pointer -> projectM touch forwarding. mouse_down tracks the left
     * button so motion events can drag the spawned waveform. */
    bool mouse_down;

    /* Preset lock is session state (not persisted); held here so a toggle
     * made before GL init still applies once projectM exists. */
    bool preset_locked;

    /* Lifecycle. */
    volatile bool quit;
    bool init_done;           /* GL/projectM set up on the first render */
    guint tick_source;        /* render/auto-hide pacing timeout */

    /* Current preset label for logging. */
    char status[256];

    /* Path to the config file, so runtime changes (e.g. the auto-hide
     * toggle) can be persisted back to it. */
    char config_path[512];

    /* xfade diagnostics (MILKDROP_XFADE_TEST=1). */
    bool xfade_test;
    bool xfade_changed;
    double xfade_change_at;
    double last_xfade_sample;

    /* Continuous brightness sampling (MILKDROP_SAMPLE=1). */
    bool sample;
    double last_sample_t;

    /* The framebuffer object GtkGLArea renders into (not the default fb 0,
     * which is UNDEFINED in the GLArea path). */
    GLuint glarea_fbo;

    /* Open preset browser, if any: lets favourites toggles refresh the
     * grid model while it is on screen. */
    GtkWidget *browser_view;
    GtkWidget *browser_search;
    GtkWidget *browser_filter;
    GtkWidget *browser_scroller;
    GtkWidget *browser_stack;  /* grid <-> empty-state switch */
    GtkWidget *browser_search_revealer; /* search row appears on type */

    /* Paths whose thumbnails are being generated for visible cells,
     * mapped to the widgets to update when generation lands. */
    GHashTable *browser_pending_thumbs; /* path -> ThumbCell* */
} app;

static app *g_app = NULL;

/* Forward declarations for the mutually-referencing pieces below. */
static void apply_preset_change(app *a, const char *path);
static void set_header_visible(app *a, bool visible);
static void request_quit(app *a) { a->quit = true; }
static gboolean browser_refresh_idle(gpointer user_data);
static bool favourites_contains(app *a, const char *path);
static void show_preset_browser(app *a);

/* Defer a preset change to the render callback. apply_preset_change touches
 * the GL context (readPixels snapshot); outside on_render the context is not
 * guaranteed current. */
static void schedule_preset_change(app *a, const char *path)
{
    free(a->pending_preset);
    a->pending_preset = strdup(path);
    if (!a->pending_preset)
        log_warn("transition: out of memory scheduling %s", path);
}

/* projectM logs through this. Without it, a failed create() gives no
 * indication of why. */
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
/* Title / header helpers                                                    */
/* ------------------------------------------------------------------------ */

/* Show the current preset's file name (without extension) as the window
 * title. Runs on the main thread only (key/init/browser paths). */
static void update_title(app *a, const char *path)
{
    if (!a->title_label || !path)
        return;

    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;

    char label[256];
    snprintf(label, sizeof(label), "%s", base);
    char *dot = strrchr(label, '.');
    if (dot && dot != label)
        *dot = '\0';

    gtk_label_set_text(GTK_LABEL(a->title_label), label);
}

static void set_header_visible(app *a, bool visible)
{
    if (visible)
        a->last_interaction = monotonic_seconds();

    if (a->header_visible == visible)
        return;

    a->header_visible = visible;
    gtk_revealer_set_reveal_child(GTK_REVEALER(a->revealer), visible);
}

/* Any input (key, pointer over the render area) brings the header bar back
 * and restarts the idle timer. */
static void touch_header(app *a)
{
    set_header_visible(a, true);
}

/* ------------------------------------------------------------------------ */
/* GL blit setup                                                             */
/* ------------------------------------------------------------------------ */

/* A single fullscreen triangle. */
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
    "out vec4 o_color;\n"
    "void main() {\n"
    "    o_color = texture(u_tex, v_uv);\n"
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

    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1280, 720, 0,
                   GL_RGBA, GL_UNSIGNED_BYTE, NULL);

    p_glBindFramebuffer(GL_FRAMEBUFFER, a->blit_fbo);
    if (p_glFramebufferTexture2D)
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                 GL_TEXTURE_2D, a->blit_texture, 0);

    if (p_glCheckFramebufferStatus) {
        GLenum status = p_glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            log_error("blit: framebuffer incomplete (status 0x%x)", status);
            return false;
        }
    }

    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);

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

/* NOTE: there is deliberately no explicit GL teardown. By the time the
 * application exits the GL context is gone, and projectM/blit objects are
 * reclaimed by the driver on process exit. Tearing them down would require a
 * current context, which no longer exists at shutdown. */

/* The GL surface is sized in physical pixels: the widget allocation times
 * the monitor scale factor. This replaces the old egl_window_buffer_size. */
static void gl_area_buffer_size(app *a, int *w, int *h)
{
    GtkWidget *area = a->glarea;
    int scale = gtk_widget_get_scale_factor(area);
    if (scale < 1)
        scale = 1;
    *w = gtk_widget_get_width(area) * scale;
    *h = gtk_widget_get_height(area) * scale;
}

/* Bind projectM's rendered texture and draw it to the GL area, applying the
 * configured scaling mode. */
static void blit_to_window(app *a)
{
    int buf_w, buf_h;
    gl_area_buffer_size(a, &buf_w, &buf_h);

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

    double scale_x = (double)buf_w / (double)tex_w;
    double scale_y = (double)buf_h / (double)tex_h;
    double scale = scale_x;

    switch (a->config.scaling) {
    case SCALING_FILL:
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

    p_glUseProgram(a->blit_program);
    if (p_glActiveTexture)
        p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, a->blit_texture);
    if (a->blit_tex_loc >= 0)
        p_glUniform1i(a->blit_tex_loc, 0);

    if (p_glBindVertexArray)
        p_glBindVertexArray(a->blit_vao);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 3);
    if (p_glBindVertexArray)
        p_glBindVertexArray(0);
}

/* ------------------------------------------------------------------------ */
/* Audio feeding                                                             */
/* ------------------------------------------------------------------------ */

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

static void xfade_log_frame(app *a, double since_change)
{
    size_t w = a->render_width, h = a->render_height;
    if (w == 0 || h == 0)
        return;

    size_t npix = w * h;
    unsigned char *buf = malloc(npix * 4);
    if (!buf)
        return;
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
            xfade_log_frame(a, now - 2.0);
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

/* Render one frame into the GL area's default framebuffer. GtkGLArea
 * presents (swaps) after the render signal returns, so there is no explicit
 * swap here anymore. */
static void render_frame(app *a)
{
    feed_audio(a);

    projectm_set_frame_time(a->projectm, monotonic_seconds() - a->start_time);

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

    /* Blit into the GL area's framebuffer object; the default fb 0 is
     * undefined in the GtkGLArea path. */
    p_glBindFramebuffer(GL_FRAMEBUFFER, a->glarea_fbo);
    blit_to_window(a);

    a->frame_count++;
}

static void apply_reshape(app *a)
{
    int w, h;
    gl_area_buffer_size(a, &w, &h);

    if (w <= 0 || h <= 0)
        return;

    projectm_set_window_size(a->projectm, (size_t)w, (size_t)h);
}

/* ------------------------------------------------------------------------ */
/* State (last preset + recents, stored in the state home)                   */
/* ------------------------------------------------------------------------ */

#define MAX_RECENTS 100

/* ~/.local/state/milkdrop, or $XDG_STATE_HOME/milkdrop when set. Caller frees. */
static char *state_dir_path(void)
{
    const char *base = getenv("XDG_STATE_HOME");
    char fallback[512];
    if (!base || !*base) {
        const char *home = getenv("HOME");
        if (!home || !*home)
            home = "~";
        snprintf(fallback, sizeof(fallback), "%s/.local/state", home);
        base = fallback;
    }

    char *expanded = expand_tilde(base);
    if (!expanded)
        return NULL;

    char *dir = path_join(expanded, APP_NAME);
    free(expanded);
    return dir;
}

/* mkdir -p. */
static bool mkdir_p(const char *path)
{
    char *copy = strdup(path);
    if (!copy)
        return false;

    bool ok = true;
    for (char *p = copy + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(copy, 0755) != 0 && errno != EEXIST)
                ok = false;
            *p = '/';
        }
    }
    if (mkdir(copy, 0755) != 0 && errno != EEXIST)
        ok = false;

    free(copy);
    return ok;
}

static bool ensure_state_dir(void)
{
    char *dir = state_dir_path();
    if (!dir)
        return false;

    bool ok = mkdir_p(dir);
    if (!ok)
        log_warn("state: cannot create %s", dir);

    free(dir);
    return ok;
}

static void state_save_current(const char *path)
{
    if (!path || !*path || !ensure_state_dir())
        return;

    char *dir = state_dir_path();
    char *file = path_join(dir, "current");
    free(dir);
    if (!file)
        return;

    FILE *f = fopen(file, "w");
    if (f) {
        fprintf(f, "%s\n", path);
        fclose(f);
    } else {
        log_warn("state: cannot write %s: %s", file, strerror(errno));
    }

    free(file);
}

/* Malloc'd copy of the saved current preset, or NULL. Caller frees. */
static char *state_load_current(void)
{
    char *dir = state_dir_path();
    if (!dir)
        return NULL;

    char *file = path_join(dir, "current");
    free(dir);
    if (!file)
        return NULL;

    char *contents = read_file_all(file, NULL);
    free(file);
    if (!contents)
        return NULL;

    size_t len = strlen(contents);
    while (len > 0 && (contents[len - 1] == '\n' || contents[len - 1] == '\r'
                       || contents[len - 1] == ' ' || contents[len - 1] == '\t'))
        contents[--len] = '\0';

    if (len == 0) {
        free(contents);
        return NULL;
    }
    return contents;
}

/* Record `path` as the most recent preset (dedup, newest first, capped). */
static void state_add_recent(const char *path)
{
    if (!path || !*path || !ensure_state_dir())
        return;

    char *dir = state_dir_path();
    char *file = path_join(dir, "recents");
    free(dir);
    if (!file)
        return;

    char *contents = read_file_all(file, NULL);

    str_list recents;
    str_list_init(&recents);
    str_list_push(&recents, path);

    if (contents) {
        char *save = NULL;
        char *line = strtok_r(contents, "\n", &save);
        while (line) {
            if (*line && strcmp(line, path) != 0)
                str_list_push(&recents, line);
            line = strtok_r(NULL, "\n", &save);
        }
    }
    free(contents);

    while (recents.count > MAX_RECENTS) {
        free(recents.items[recents.count - 1]);
        recents.count--;
    }

    FILE *f = fopen(file, "w");
    if (f) {
        for (size_t i = 0; i < recents.count; i++)
            fprintf(f, "%s\n", recents.items[i]);
        fclose(f);
    } else {
        log_warn("state: cannot write %s: %s", file, strerror(errno));
    }

    str_list_free(&recents);
    free(file);
}

/* ------------------------------------------------------------------------ */
/* Favourites                                                              */
/* ------------------------------------------------------------------------ */

static bool favourites_contains(app *a, const char *path)
{
    if (!path || !*path)
        return false;
    for (size_t i = 0; i < a->favourites.count; i++)
        if (strcmp(a->favourites.items[i], path) == 0)
            return true;
    return false;
}

/* ~/.local/state/milkdrop/favourites, one path per line, insertion order. */
static void favourites_load(app *a)
{
    str_list_init(&a->favourites);

    char *dir = state_dir_path();
    if (!dir)
        return;
    char *file = path_join(dir, "favourites");
    free(dir);
    if (!file)
        return;

    char *contents = read_file_all(file, NULL);
    free(file);
    if (!contents)
        return;

    char *save = NULL;
    char *line = strtok_r(contents, "\n", &save);
    while (line) {
        if (*line && !favourites_contains(a, line)) {
            if (!str_list_push(&a->favourites, line)) {
                log_warn("favourites: out of memory loading %s", line);
                break;
            }
        }
        line = strtok_r(NULL, "\n", &save);
    }
    free(contents);

    if (a->favourites.count > 0)
        log_info("favourites: loaded %zu", a->favourites.count);
}

/* ~/.local/state/milkdrop/favourites-mode: "true"/"false". Missing or
 * unreadable means off. */
static bool state_load_favourites_mode(void)
{
    char *dir = state_dir_path();
    if (!dir)
        return false;
    char *file = path_join(dir, "favourites-mode");
    free(dir);
    if (!file)
        return false;

    char *contents = read_file_all(file, NULL);
    free(file);
    if (!contents)
        return false;

    bool on = contents[0] == 't' || contents[0] == '1';
    free(contents);
    return on;
}

static void state_save_favourites_mode(bool on)
{
    if (!ensure_state_dir())
        return;

    char *dir = state_dir_path();
    char *file = path_join(dir, "favourites-mode");
    free(dir);
    if (!file)
        return;

    FILE *f = fopen(file, "w");
    if (f) {
        fprintf(f, "%s\n", on ? "true" : "false");
        fclose(f);
    } else {
        log_warn("favourites: cannot write %s: %s", file, strerror(errno));
    }

    free(file);
}

static void favourites_save(app *a)
{
    if (!ensure_state_dir())
        return;

    char *dir = state_dir_path();
    char *file = path_join(dir, "favourites");
    free(dir);
    if (!file)
        return;

    FILE *f = fopen(file, "w");
    if (f) {
        for (size_t i = 0; i < a->favourites.count; i++)
            fprintf(f, "%s\n", a->favourites.items[i]);
        fclose(f);
    } else {
        log_warn("favourites: cannot write %s: %s", file, strerror(errno));
    }

    free(file);
}

static void update_favourite_button(app *a);

static void favourites_toggle(app *a, const char *path)
{
    if (!path || !*path)
        return;

    if (favourites_contains(a, path)) {
        for (size_t i = 0; i < a->favourites.count; i++) {
            if (strcmp(a->favourites.items[i], path) == 0) {
                free(a->favourites.items[i]);
                /* Shift down rather than swap-with-last: the file format is
                 * documented as insertion order, and a swap would scramble
                 * it on every removal. */
                for (size_t j = i; j + 1 < a->favourites.count; j++)
                    a->favourites.items[j] = a->favourites.items[j + 1];
                a->favourites.count--;
                break;
            }
        }
        log_info("favourites: removed %s", path);
    } else {
        if (!str_list_push(&a->favourites, path))
            return;
        log_info("favourites: added %s", path);
    }

    favourites_save(a);
    update_favourite_button(a);

    /* Refresh the browser grid if it is open; deferred so a toggle from a
     * cell button cannot destroy the widget that emitted the signal. */
    if (a->browser_view)
        g_idle_add(browser_refresh_idle, a);
}

/* The preset currently on screen, or NULL. */
static const char *current_preset_path(app *a)
{
    if (a->playlist.current[0])
        return a->playlist.current;
    return NULL;
}

static void on_favourite_button_toggled(GtkToggleButton *button,
                                        gpointer user_data)
{
    /* The toggle flips on click; the membership change below re-sets the
     * active state through update_favourite_button(), which blocks this
     * handler so the two never fight. */
    guint handler = GPOINTER_TO_UINT(
        g_object_get_data(G_OBJECT(button), "fav-handler"));
    if (handler)
        g_signal_handler_block(button, handler);

    app *a = user_data;
    const char *path = current_preset_path(a);
    if (path)
        favourites_toggle(a, path);
    else
        log_warn("favourites: no current preset");

    if (handler)
        g_signal_handler_unblock(button, handler);
}

/* Sync the header toggle with whether the current preset is a favourite.
 * Runs outside the render pass (idle callback, toggles). */
static void update_favourite_button(app *a)
{
    if (!a->favourite_button)
        return;

    const char *path = current_preset_path(a);
    bool fav = path && favourites_contains(a, path);

    GtkToggleButton *button = GTK_TOGGLE_BUTTON(a->favourite_button);
    guint handler = GPOINTER_TO_UINT(
        g_object_get_data(G_OBJECT(button), "fav-handler"));
    if (handler)
        g_signal_handler_block(button, handler);
    gtk_toggle_button_set_active(button, fav);
    if (handler)
        g_signal_handler_unblock(button, handler);

    gtk_button_set_icon_name(GTK_BUTTON(button),
                             fav ? "heart-filled-symbolic"
                                 : "heart-outline-symbolic");
    gtk_widget_set_tooltip_text(
        a->favourite_button,
        fav ? "Remove from favourites (s)" : "Add to favourites (s)");
}

/* Apply the post-load side effects (window title, state files) outside the
 * render pass. These run inside GtkGLArea's render callback, which GTK4
 * fires during the snapshot pass; touching the widget tree from there
 * (gtk_label_set_text -> queue_resize mid-snapshot) draws
 * "Trying to snapshot ... without a current allocation" warnings. Caller
 * passes a g_strdup'd path; this frees it. */
typedef struct {
    char *path;
    bool persist; /* false for the idle pseudo-preset: title only */
} preset_change_args;

static gboolean preset_change_idle(gpointer user_data)
{
    preset_change_args *args = user_data;
    app *a = g_app;
    if (a) {
        update_title(a, args->path);
        update_favourite_button(a);
        if (args->persist) {
            state_save_current(args->path);
            state_add_recent(args->path);
        }
    }
    g_free(args->path);
    g_free(args);
    return G_SOURCE_REMOVE;
}

static void defer_preset_change_effects(const char *path, bool persist)
{
    preset_change_args *args = g_new(preset_change_args, 1);
    args->path = g_strdup(path);
    args->persist = persist;
    g_idle_add(preset_change_idle, args);
}

/* ------------------------------------------------------------------------ */
/* Playlist navigation (favourites-aware)                                  */
/* ------------------------------------------------------------------------ */

static size_t shuffled_index(const preset_playlist *pl, const char *path)
{
    for (size_t i = 0; i < pl->shuffled.count; i++)
        if (strcmp(pl->shuffled.items[i], path) == 0)
            return i;
    return (size_t)-1;
}

static const char *set_playlist_index(app *a, size_t idx)
{
    a->playlist.index = idx;
    const char *path = a->playlist.shuffled.items[idx];
    snprintf(a->playlist.current, sizeof(a->playlist.current), "%s", path);
    return path;
}

/* Count favourites that are still in the playlist. */
static size_t favourites_valid_count(app *a)
{
    size_t n = 0;
    for (size_t i = 0; i < a->favourites.count; i++)
        if (shuffled_index(&a->playlist, a->favourites.items[i]) != (size_t)-1)
            n++;
    return n;
}

/* Step forward (+1) or backward (-1) within the favourites subset, in
 * shuffled order, wrapping around. Returns NULL when no favourite is in
 * the playlist. */
static const char *favourites_step(app *a, int direction)
{
    size_t cur = a->playlist.index;
    ssize_t best = -1;

    for (size_t i = 0; i < a->favourites.count; i++) {
        size_t idx = shuffled_index(&a->playlist, a->favourites.items[i]);
        if (idx == (size_t)-1)
            continue;
        if (direction > 0) {
            if (idx > cur && (best < 0 || (size_t)idx < (size_t)best))
                best = (ssize_t)idx;
        } else {
            if (idx < cur && (best < 0 || (size_t)idx > (size_t)best))
                best = (ssize_t)idx;
        }
    }

    if (best < 0) {
        /* Wrapped: smallest (next) or largest (prev) favourite. */
        for (size_t i = 0; i < a->favourites.count; i++) {
            size_t idx = shuffled_index(&a->playlist, a->favourites.items[i]);
            if (idx == (size_t)-1)
                continue;
            if (direction > 0)
                best = best < 0 ? (ssize_t)idx
                                : ((size_t)best < idx ? best : (ssize_t)idx);
            else
                best = best < 0 ? (ssize_t)idx
                                : ((size_t)best > idx ? best : (ssize_t)idx);
        }
    }

    if (best < 0)
        return NULL;
    return set_playlist_index(a, (size_t)best);
}

static const char *favourites_random(app *a, unsigned seed)
{
    size_t valid = favourites_valid_count(a);
    if (valid == 0)
        return NULL;
    if (valid == 1)
        return favourites_step(a, 1); /* wraps to the only candidate */

    unsigned state = seed ? seed : 0x9e3779b9u;
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    size_t pick = state % (unsigned)valid;

    size_t cur = a->playlist.index;
    size_t seen = 0;
    for (size_t i = 0; i < a->favourites.count; i++) {
        size_t idx = shuffled_index(&a->playlist, a->favourites.items[i]);
        if (idx == (size_t)-1)
            continue;
        if (valid > 1 && idx == cur)
            continue; /* avoid re-selecting what is on screen */
        if (seen == pick)
            return set_playlist_index(a, idx);
        seen++;
    }

    /* Fallback: whatever comes first. */
    for (size_t i = 0; i < a->favourites.count; i++) {
        size_t idx = shuffled_index(&a->playlist, a->favourites.items[i]);
        if (idx != (size_t)-1)
            return set_playlist_index(a, idx);
    }
    return NULL;
}

/* The single funnel every preset advance goes through: n/p/r keys and
 * projectM's own switch requests (auto-advance, hard cuts). Favourites
 * mode scopes it to the favourites subset; with no valid favourites it
 * falls back to the whole playlist. */
static const char *pick_next(app *a)
{
    if (a->favourites_mode && favourites_valid_count(a) > 0)
        return favourites_step(a, 1);
    return preset_playlist_next(&a->playlist);
}

static const char *pick_prev(app *a)
{
    if (a->favourites_mode && favourites_valid_count(a) > 0)
        return favourites_step(a, -1);
    return preset_playlist_prev(&a->playlist);
}

static const char *pick_random(app *a)
{
    unsigned seed = (unsigned)(monotonic_seconds() * 1000.0) ^ (unsigned)getpid();
    if (a->favourites_mode && favourites_valid_count(a) > 0)
        return favourites_random(a, seed);
    return preset_playlist_random(&a->playlist, seed);
}

/* projectM asks us for the next preset whenever it wants to switch
 * (preset duration elapsed, or a beat hard cut). Without this callback the
 * request goes nowhere and the visualizer sits on one preset forever. */
static void on_preset_switch_requested(bool is_hard_cut, void *user_data)
{
    app *a = user_data;

    /* Auto-advance is opt-in; hard cuts have their own setting and are
     * already gated inside projectM. */
    if (!is_hard_cut && !a->config.auto_advance) {
        log_debug("auto-advance off; ignoring timer switch");
        return;
    }

    const char *path = pick_next(a);
    if (path)
        schedule_preset_change(a, path);
}

/* ------------------------------------------------------------------------ */
/* Presets                                                                   */
/* ------------------------------------------------------------------------ */

static void load_current_preset(app *a)
{
    unsigned seed = (unsigned)(monotonic_seconds() * 1000.0);
    char *restored = a->config.resume_last ? state_load_current() : NULL;
    const char *path = NULL;

    /* Resume the last preset when asked to and it is still in the playlist. */
    if (restored && restored[0]) {
        str_list_shuffle(&a->playlist.shuffled, seed);
        a->playlist.use_shuffle = true;
        if (preset_playlist_set(&a->playlist, restored))
            path = restored; /* the malloc'd copy stays valid below */
        else
            log_info("state: saved preset is gone; choosing a fresh one");
    }

    if (!path) {
        free(restored);
        restored = NULL;
        if (a->config.resume_last) {
            path = preset_playlist_first(&a->playlist, seed);
        } else {
            str_list_shuffle(&a->playlist.shuffled, seed);
            a->playlist.use_shuffle = true;
            path = preset_playlist_random(&a->playlist, seed);
        }
    }

    if (!path) {
        log_warn("no presets found; loading the built-in idle preset");
        projectm_load_preset_file(a->projectm, "idle://idle.milk", false);
        snprintf(a->status, sizeof(a->status), "idle");
        defer_preset_change_effects("idle", false);
        return;
    }

    projectm_load_preset_file(a->projectm, path, false);
    snprintf(a->status, sizeof(a->status), "%s", path);
    log_info("preset: %s", path);
    defer_preset_change_effects(path, true);
    free(restored);
}

/* Load a preset, letting projectM run its own soft-cut crossfade. This
 * replaces a hand-rolled snapshot/dissolve in the blit shader; the library
 * renders and blends both presets itself. */
static void apply_preset_change(app *a, const char *path)
{
    double t0 = monotonic_seconds();

    log_info("transition: start -> %s", path);
    projectm_load_preset_file(a->projectm, path, true); /* soft cut */
    log_info("transition: loaded in %.2fs; dissolving over %.1fs",
             monotonic_seconds() - t0, TRANSITION_DURATION);

    snprintf(a->status, sizeof(a->status), "%s", path);
    defer_preset_change_effects(path, true);
}

/* ------------------------------------------------------------------------ */
/* GL / projectM initialisation (first render, context current)              */
/* ------------------------------------------------------------------------ */

static bool app_init_gl(app *a)
{
    a->start_time = monotonic_seconds();

    if (!gl_load_app_functions()) {
        log_error("could not load OpenGL functions");
        return false;
    }

    char *gl_desc = gl_describe_context();
    if (gl_desc) {
        log_info("gl: %s", gl_desc);
        free(gl_desc);
    }

    /* GtkGLArea renders to a framebuffer object, not the default fb 0 (which
     * is UNDEFINED in this path). Capture the bound target now, before
     * setup_blit rebinds, so the blit can draw into it. */
    if (p_glGetIntegerv) {
        GLint f = 0;
        p_glGetIntegerv(GL_FRAMEBUFFER_BINDING, &f);
        a->glarea_fbo = (GLuint)f;
    }

    projectm_set_log_callback(projectm_log, true, NULL);
    projectm_set_log_level(PROJECTM_LOG_LEVEL_INFO, true);


    a->projectm = projectm_create_with_opengl_load_proc(gl_resolver_load_proc, NULL);
    if (!a->projectm) {
        log_error("projectm_create failed; is the GL context at least GLES 3.0?");
        /* The commonest cause by far: a desktop-GL libprojectM build, whose
         * GladLoader rejects the GLES context this app's ES shaders need. */
        log_error("hint: a desktop-GL libprojectM build rejects GLES contexts;"
                  " rebuild it with GLES support (on Gentoo: the"
                  " media-libs/libprojectm gles2-only USE flag)");
        return false;
    }

    int pm_major = 0, pm_minor = 0, pm_patch = 0;
    projectm_get_version_components(&pm_major, &pm_minor, &pm_patch);
    log_info("projectM %d.%d.%d", pm_major, pm_minor, pm_patch);

    /* Let the library own preset transitions: its auto-advance and our
     * manual switches (soft cut on load) both dissolve through the same
     * shader-level crossfade. */
    projectm_set_soft_cut_duration(a->projectm, TRANSITION_DURATION);

    /* Route every projectM-initiated switch (auto-advance, hard cuts)
     * through our playlist, so favourites mode scopes it too. */
    projectm_set_preset_switch_requested_event_callback(
        a->projectm, on_preset_switch_requested, a);

    load_current_preset(a);

    if (a->config.mesh_size > 0)
        projectm_set_mesh_size(a->projectm, (size_t)a->config.mesh_size,
                               (size_t)a->config.mesh_size);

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
    else
        /* Always state an interval: projectM's built-in default is 30s and
         * a zero duration makes its progress clock fire switch requests
         * every frame. Auto-advance being off is gated in the switch
         * callback, not here. */
        projectm_set_preset_duration(a->projectm, 300.0);

    projectm_set_hard_cut_enabled(a->projectm, a->config.hard_cuts);
    projectm_set_hard_cut_duration(a->projectm, a->config.hard_cut_duration);
    projectm_set_hard_cut_sensitivity(a->projectm,
                                      a->config.hard_cut_sensitivity);
    projectm_set_aspect_correction(a->projectm, a->config.aspect_correction);
    projectm_set_preset_start_clean(a->projectm, a->config.preset_start_clean);
    projectm_set_texel_offset(a->projectm, a->config.texel_offset_x,
                              a->config.texel_offset_y);
    if (a->config.easter_egg > 0.0f)
        projectm_set_easter_egg(a->projectm, a->config.easter_egg);
    if (a->config.fps > 0)
        projectm_set_fps(a->projectm, a->config.fps);
    if (a->preset_locked)
        projectm_set_preset_locked(a->projectm, true);

    apply_reshape(a);

    if (!setup_blit(a)) {
        log_error("blit setup failed");
        return false;
    }

    log_info("transition: soft_cut=%.2fs hard_cut_enabled=%d",
             projectm_get_soft_cut_duration(a->projectm),
             (int)projectm_get_hard_cut_enabled(a->projectm));

    return true;
}

/* ------------------------------------------------------------------------ */
/* GTK callbacks                                                             */
/* ------------------------------------------------------------------------ */

static gboolean on_render(GtkGLArea *area, GdkGLContext *context, gpointer user_data)
{
    (void)context;
    (void)area;
    app *a = user_data;

    /* Re-capture the GL area's render target each frame; it is not fb 0.
     * No-op on the first frame (loader not up yet); app_init_gl captures it. */
    if (p_glGetIntegerv) {
        GLint f = 0;
        p_glGetIntegerv(GL_FRAMEBUFFER_BINDING, &f);
        a->glarea_fbo = (GLuint)f;
    }

    if (!a->init_done) {
        if (!app_init_gl(a)) {
            log_error("GL initialisation failed; quitting");
            request_quit(a);
            return FALSE;
        }
        a->init_done = true;
    }

    /* Apply a preset requested since the last frame. This is the only place
     * apply_preset_change runs from, so its readPixels snapshot always has a
     * current context. */
    if (a->pending_preset) {
        char *path = a->pending_preset;
        a->pending_preset = NULL;
        apply_preset_change(a, path);
        free(path);
    }

    /* Keep projectM's window size in sync with the GL area so resizes are
     * picked up without a separate resize handler. */
    size_t pw = 0, ph = 0;
    projectm_get_window_size(a->projectm, &pw, &ph);
    int w, h;
    gl_area_buffer_size(a, &w, &h);
    if (w > 0 && h > 0 && ((size_t)w != pw || (size_t)h != ph))
        projectm_set_window_size(a->projectm, (size_t)w, (size_t)h);

    render_frame(a);

    /* Spend a little of this frame's slack generating browser thumbnails;
     * the queue only fills while the browser is open. */
    thumb_gen_frame(a->thumbs);
    return TRUE;
}

static gboolean on_key_pressed(GtkEventControllerKey *controller, guint keyval,
                               guint keycode, GdkModifierType state,
                               gpointer user_data)
{
    (void)controller;
    (void)keycode;
    (void)state;
    app *a = user_data;

    touch_header(a);

    switch (keyval) {
    case GDK_KEY_q:
    case GDK_KEY_Escape:
        request_quit(a);
        return TRUE;
    case GDK_KEY_f:
        if (gtk_window_is_fullscreen(GTK_WINDOW(a->window)))
            gtk_window_unfullscreen(GTK_WINDOW(a->window));
        else
            gtk_window_fullscreen(GTK_WINDOW(a->window));
        return TRUE;
    case GDK_KEY_n: {
        const char *path = pick_next(a);
        if (path)
            schedule_preset_change(a, path);
        else
            log_warn("no presets loaded");
        return TRUE;
    }
    case GDK_KEY_p: {
        const char *path = pick_prev(a);
        if (path)
            schedule_preset_change(a, path);
        return TRUE;
    }
    case GDK_KEY_r: {
        const char *path = pick_random(a);
        if (path)
            schedule_preset_change(a, path);
        return TRUE;
    }
    case GDK_KEY_s: {
        const char *path = current_preset_path(a);
        if (path)
            favourites_toggle(a, path);
        return TRUE;
    }
    case GDK_KEY_Up: {
        float s = projectm_get_beat_sensitivity(a->projectm) + 0.1f;
        if (s > 4.0f)
            s = 4.0f;
        projectm_set_beat_sensitivity(a->projectm, s);
        log_info("beat sensitivity: %.2f", s);
        return TRUE;
    }
    case GDK_KEY_Down: {
        float s = projectm_get_beat_sensitivity(a->projectm) - 0.1f;
        if (s < 0.1f)
            s = 0.1f;
        projectm_set_beat_sensitivity(a->projectm, s);
        log_info("beat sensitivity: %.2f", s);
        return TRUE;
    }
    case GDK_KEY_Left: {
        size_t w = 0, h = 0;
        projectm_get_mesh_size(a->projectm, &w, &h);
        if (w > 16) {
            projectm_set_mesh_size(a->projectm, w - 16, h);
            a->user_mesh_adjusted = true;
        }
        log_info("mesh size: %zux%zu", w - 16, h);
        return TRUE;
    }
    case GDK_KEY_Right: {
        size_t w = 0, h = 0;
        projectm_get_mesh_size(a->projectm, &w, &h);
        if (w < 512) {
            projectm_set_mesh_size(a->projectm, w + 16, h);
            a->user_mesh_adjusted = true;
        }
        log_info("mesh size: %zux%zu", w + 16, h);
        return TRUE;
    }
    default:
        return FALSE;
    }
}

/* Map a pointer position in GL-area coordinates to projectM's touch space:
 * normalized 0..1 with y measured from the bottom (same convention as
 * projectM's SDL test UI). Returns false when forwarding is disabled or
 * projectM is not up yet. */
static bool pointer_normalized(app *a, gdouble x, gdouble y,
                               float *nx, float *ny)
{
    if (!a->init_done || !a->projectm || !a->config.mouse_events)
        return false;

    int w = gtk_widget_get_width(a->glarea);
    int h = gtk_widget_get_height(a->glarea);
    if (w <= 0 || h <= 0)
        return false;

    *nx = (float)(x / (double)w);
    *ny = (float)(1.0 - y / (double)h);
    return true;
}

/* Clicks spawn / destroy touch waveforms; drags move them. Mirrors
 * projectM's SDL UI: left press spawns (pressure stays 0 for a mouse, type
 * defaults to random), right press destroys at the position. */
static void on_gl_pressed(GtkGestureClick *gesture, gint n_press,
                          gdouble x, gdouble y, gpointer user_data)
{
    (void)n_press;
    app *a = user_data;
    guint button = gtk_gesture_single_get_current_button(
        GTK_GESTURE_SINGLE(gesture));

    float nx, ny;
    if (button == GDK_BUTTON_SECONDARY) {
        if (pointer_normalized(a, x, y, &nx, &ny))
            projectm_touch_destroy(a->projectm, nx, ny);
        return;
    }

    a->mouse_down = true;
    if (pointer_normalized(a, x, y, &nx, &ny))
        projectm_touch(a->projectm, nx, ny, 0, PROJECTM_TOUCH_TYPE_RANDOM);
}

static void on_gl_released(GtkGestureClick *gesture, gint n_press,
                           gdouble x, gdouble y, gpointer user_data)
{
    (void)n_press; (void)x; (void)y;
    app *a = user_data;
    if (gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gesture)) ==
        GDK_BUTTON_PRIMARY)
        a->mouse_down = false;
}

/* Pointer over the render area: show the header bar and reset the idle
 * timer. Leaving it only flags a pending hide; the tick decides, so moving
 * onto the header bar does not flicker it away. */
static void on_area_enter(GtkEventControllerMotion *c, gdouble x, gdouble y,
                          gpointer user_data)
{
    (void)c; (void)x; (void)y;
    app *a = user_data;
    a->want_hide = false;
    touch_header(a);
}

static void on_area_motion(GtkEventControllerMotion *c, gdouble x, gdouble y,
                           gpointer user_data)
{
    (void)c;
    app *a = user_data;
    touch_header(a);

    /* Drag the spawned waveform while the left button is held. */
    if (a->mouse_down) {
        float nx, ny;
        if (pointer_normalized(a, x, y, &nx, &ny))
            projectm_touch_drag(a->projectm, nx, ny, 0);
    }
}

static void on_area_leave(GtkEventControllerMotion *c, gpointer user_data)
{
    (void)c;
    ((app *)user_data)->want_hide = true;
}

static void on_header_enter(GtkEventControllerMotion *c, gdouble x, gdouble y,
                            gpointer user_data)
{
    (void)c; (void)x; (void)y;
    app *a = user_data;
    a->pointer_over_header = true;
    a->want_hide = false;
    touch_header(a);
}

static void on_header_leave(GtkEventControllerMotion *c, gpointer user_data)
{
    (void)c;
    ((app *)user_data)->pointer_over_header = false;
}

/* Render pacing + header auto-hide, frame-synced by a
 * timeout at the monitor refresh interval. */
static gboolean on_tick(gpointer user_data)
{
    app *a = user_data;

    if (a->quit) {
        if (a->window)
            gtk_window_close(GTK_WINDOW(a->window));
        return G_SOURCE_REMOVE;
    }

    double now = monotonic_seconds();

    /* Never auto-hide while the pointer is resting on the header bar; then
     * hide on the idle timer or once the pointer has left the render area. */
    if (a->autohide && a->header_visible && !a->pointer_over_header) {
        if (now - a->last_interaction >= HEADER_HIDE_DELAY || a->want_hide)
            set_header_visible(a, false);
    }

    if (a->init_done && a->glarea) {
        double silence = audio_capture_silence_seconds(&a->audio);
        bool slow = silence < 0.0 || silence > IDLE_TIMEOUT_SECONDS;
        if (!slow) {
            /* With a user cap set, pace redraws to it; projectM's own fps
             * value only feeds the constant presets see, it does not
             * throttle anything. */
            if (a->config.fps > 0) {
                double interval = 1.0 / (double)a->config.fps;
                if (now - a->last_capped_frame >= interval) {
                    a->last_capped_frame = now;
                    gtk_widget_queue_draw(a->glarea);
                }
            } else {
                gtk_widget_queue_draw(a->glarea);
            }
        } else {
            double interval = 1.0 / (double)IDLE_FPS;
            if (now - a->last_idle_frame >= interval) {
                a->last_idle_frame = now;
                gtk_widget_queue_draw(a->glarea);
            }
        }
    }

    return G_SOURCE_CONTINUE;
}

static gboolean on_close_request(GtkWindow *window, gpointer user_data)
{
    (void)window;
    app *a = user_data;
    if (a->tick_source) {
        g_source_remove(a->tick_source);
        a->tick_source = 0;
    }
    return FALSE; /* let the window close */
}

static void on_destroy(GtkWidget *widget, gpointer user_data)
{
    (void)widget;
    (void)user_data;
    GApplication *application = g_application_get_default();
    if (application)
        g_application_quit(application);
}

/* ------------------------------------------------------------------------ */
/* Actions and dialogs                                                       */
/* ------------------------------------------------------------------------ */

static void on_autohide_toggled(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    app *a = user_data;
    a->autohide = adw_switch_row_get_active(ADW_SWITCH_ROW(row));
    if (!a->autohide)
        set_header_visible(a, true);
    else
        a->last_interaction = monotonic_seconds();

    config_set_value(a->config_path, "autohide", a->autohide ? "true" : "false");
}

static void on_resume_last_toggled(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    app *a = user_data;
    a->config.resume_last = adw_switch_row_get_active(ADW_SWITCH_ROW(row));
    config_set_value(a->config_path, "resume_last",
                     a->config.resume_last ? "true" : "false");
}

static void on_auto_advance_toggled(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    app *a = user_data;
    a->config.auto_advance = adw_switch_row_get_active(ADW_SWITCH_ROW(row));
    config_set_value(a->config_path, "auto_advance",
                     a->config.auto_advance ? "true" : "false");
}

static void on_advance_interval_value_changed(GtkSpinButton *spin,
                                              gpointer user_data)
{
    app *a = user_data;
    int v = (int)gtk_spin_button_get_value(spin);
    a->config.preset_duration = v;
    if (a->projectm)
        projectm_set_preset_duration(a->projectm, (double)v);
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", v);
    config_set_value(a->config_path, "preset_duration", buf);
}

static void on_mouse_events_toggled(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    app *a = user_data;
    a->config.mouse_events = adw_switch_row_get_active(ADW_SWITCH_ROW(row));
    a->mouse_down = false;
    if (!a->config.mouse_events && a->projectm)
        projectm_touch_destroy_all(a->projectm);
    config_set_value(a->config_path, "mouse_events",
                     a->config.mouse_events ? "true" : "false");
}

/* Session state, not persisted: the lock only matters while the app runs. */
static void on_preset_lock_toggled(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    app *a = user_data;
    a->preset_locked = adw_switch_row_get_active(ADW_SWITCH_ROW(row));
    if (a->projectm)
        projectm_set_preset_locked(a->projectm, a->preset_locked);
    log_info("preset lock: %s", a->preset_locked ? "on" : "off");
}

static void on_hard_cuts_toggled(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    app *a = user_data;
    a->config.hard_cuts = adw_switch_row_get_active(ADW_SWITCH_ROW(row));
    if (a->projectm)
        projectm_set_hard_cut_enabled(a->projectm, a->config.hard_cuts);
    config_set_value(a->config_path, "hard_cuts",
                     a->config.hard_cuts ? "true" : "false");
}

static void on_aspect_correction_toggled(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    app *a = user_data;
    a->config.aspect_correction = adw_switch_row_get_active(ADW_SWITCH_ROW(row));
    if (a->projectm)
        projectm_set_aspect_correction(a->projectm, a->config.aspect_correction);
    config_set_value(a->config_path, "aspect_correction",
                     a->config.aspect_correction ? "true" : "false");
}

static void on_preset_start_clean_toggled(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    app *a = user_data;
    a->config.preset_start_clean =
        adw_switch_row_get_active(ADW_SWITCH_ROW(row));
    if (a->projectm)
        projectm_set_preset_start_clean(a->projectm, a->config.preset_start_clean);
    config_set_value(a->config_path, "preset_start_clean",
                     a->config.preset_start_clean ? "true" : "false");
}

static void on_mesh_value_changed(GtkSpinButton *spin, gpointer user_data)
{
    app *a = user_data;
    int v = (int)gtk_spin_button_get_value(spin);
    a->config.mesh_size = v;
    if (a->projectm) {
        projectm_set_mesh_size(a->projectm, (size_t)v, (size_t)v);
        a->user_mesh_adjusted = true;
    }
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", v);
    config_set_value(a->config_path, "mesh_size", buf);
}

static void on_beat_sensitivity_value_changed(GtkSpinButton *spin, gpointer user_data)
{
    app *a = user_data;
    float v = (float)gtk_spin_button_get_value(spin);
    a->config.beat_sensitivity = v;
    if (a->projectm)
        projectm_set_beat_sensitivity(a->projectm, v);
    char buf[16];
    snprintf(buf, sizeof(buf), "%.2f", v);
    config_set_value(a->config_path, "beat_sensitivity", buf);
}

static void on_hard_cut_duration_value_changed(GtkSpinButton *spin, gpointer user_data)
{
    app *a = user_data;
    double v = gtk_spin_button_get_value(spin);
    a->config.hard_cut_duration = v;
    if (a->projectm)
        projectm_set_hard_cut_duration(a->projectm, v);
    char buf[16];
    snprintf(buf, sizeof(buf), "%.1f", v);
    config_set_value(a->config_path, "hard_cut_duration", buf);
}

static void on_hard_cut_sensitivity_value_changed(GtkSpinButton *spin, gpointer user_data)
{
    app *a = user_data;
    float v = (float)gtk_spin_button_get_value(spin);
    a->config.hard_cut_sensitivity = v;
    if (a->projectm)
        projectm_set_hard_cut_sensitivity(a->projectm, v);
    char buf[16];
    snprintf(buf, sizeof(buf), "%.2f", v);
    config_set_value(a->config_path, "hard_cut_sensitivity", buf);
}

static void on_fps_value_changed(GtkSpinButton *spin, gpointer user_data)
{
    app *a = user_data;
    int v = (int)gtk_spin_button_get_value(spin);
    a->config.fps = v;
    if (a->projectm && v > 0)
        projectm_set_fps(a->projectm, v);
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", v);
    config_set_value(a->config_path, "fps", buf);
}

static void on_texel_x_value_changed(GtkSpinButton *spin, gpointer user_data)
{
    app *a = user_data;
    float v = (float)gtk_spin_button_get_value(spin);
    a->config.texel_offset_x = v;
    if (a->projectm) {
        float y = a->config.texel_offset_y;
        projectm_set_texel_offset(a->projectm, v, y);
    }
    char buf[16];
    snprintf(buf, sizeof(buf), "%.2f", v);
    config_set_value(a->config_path, "texel_offset_x", buf);
}

static void on_texel_y_value_changed(GtkSpinButton *spin, gpointer user_data)
{
    app *a = user_data;
    float v = (float)gtk_spin_button_get_value(spin);
    a->config.texel_offset_y = v;
    if (a->projectm) {
        float x = a->config.texel_offset_x;
        projectm_set_texel_offset(a->projectm, x, v);
    }
    char buf[16];
    snprintf(buf, sizeof(buf), "%.2f", v);
    config_set_value(a->config_path, "texel_offset_y", buf);
}

static void on_easter_egg_value_changed(GtkSpinButton *spin, gpointer user_data)
{
    app *a = user_data;
    float v = (float)gtk_spin_button_get_value(spin);
    a->config.easter_egg = v;
    if (a->projectm && v > 0.0f)
        projectm_set_easter_egg(a->projectm, v);
    char buf[16];
    snprintf(buf, sizeof(buf), "%.2f", v);
    config_set_value(a->config_path, "easter_egg", buf);
}

/* ------------------------------------------------------------------------ */
/* Preferences row builders                                                  */
/* ------------------------------------------------------------------------ */

/* Switch row: sets `active` before connecting, so building the dialog never
 * fires the toggle callback. `group` is a preferences group or an expander
 * row (both hold rows). */
static GtkWidget *add_switch_row(GtkWidget *group, const char *title,
                                 const char *subtitle, bool active,
                                 GCallback on_toggled, gpointer user_data)
{
    GtkWidget *row = adw_switch_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
    if (subtitle)
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
    adw_switch_row_set_active(ADW_SWITCH_ROW(row), active);
    g_signal_connect(row, "notify::active", on_toggled, user_data);
    if (ADW_IS_EXPANDER_ROW(group))
        adw_expander_row_add_row(ADW_EXPANDER_ROW(group), row);
    else
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
    return row;
}

/* Number row: an action row with a spin button suffix, clamped to
 * [min, max]. Sets the initial value before connecting. Returns the spin. */
static GtkWidget *add_number_row(GtkWidget *group, const char *title,
                                 const char *subtitle, double min, double max,
                                 double step, int digits, double value,
                                 GCallback on_value, gpointer user_data)
{
    GtkWidget *row = adw_action_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
    if (subtitle)
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);

    GtkWidget *spin = gtk_spin_button_new_with_range(min, max, step);
    gtk_spin_button_set_digits(GTK_SPIN_BUTTON(spin), digits);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), value);
    gtk_widget_set_valign(spin, GTK_ALIGN_CENTER);
    adw_action_row_add_suffix(ADW_ACTION_ROW(row), spin);
    if (ADW_IS_EXPANDER_ROW(group))
        adw_expander_row_add_row(ADW_EXPANDER_ROW(group), row);
    else
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);

    g_signal_connect(spin, "value-changed", on_value, user_data);
    return spin;
}

static void show_preferences(app *a)
{
    /* Live values when projectM is up, config values otherwise (the dialog
     * can only be opened before the first frame in a race; either way the
     * config is the source of truth until GL init applies it). */
    size_t mw = 0, mh = 0;
    if (a->projectm)
        projectm_get_mesh_size(a->projectm, &mw, &mh);
    double mesh = a->projectm ? (double)mw
                              : (a->config.mesh_size > 0 ? a->config.mesh_size : 32);
    double beat = a->projectm ? (double)projectm_get_beat_sensitivity(a->projectm)
                              : (double)a->config.beat_sensitivity;
    bool hard_cuts = a->projectm ? projectm_get_hard_cut_enabled(a->projectm)
                                 : a->config.hard_cuts;
    double hard_cut_duration =
        a->projectm ? projectm_get_hard_cut_duration(a->projectm)
                    : a->config.hard_cut_duration;
    double hard_cut_sensitivity =
        a->projectm ? (double)projectm_get_hard_cut_sensitivity(a->projectm)
                    : (double)a->config.hard_cut_sensitivity;
    bool aspect = a->projectm ? projectm_get_aspect_correction(a->projectm)
                              : a->config.aspect_correction;
    bool start_clean = a->projectm ? projectm_get_preset_start_clean(a->projectm)
                                   : a->config.preset_start_clean;
    bool locked = a->projectm ? projectm_get_preset_locked(a->projectm)
                              : a->preset_locked;
    float texel_x = a->config.texel_offset_x;
    float texel_y = a->config.texel_offset_y;
    if (a->projectm)
        projectm_get_texel_offset(a->projectm, &texel_x, &texel_y);
    double egg = a->projectm ? (double)projectm_get_easter_egg(a->projectm)
                             : (double)a->config.easter_egg;

    AdwPreferencesDialog *dlg =
        ADW_PREFERENCES_DIALOG(adw_preferences_dialog_new());

    GtkWidget *page = adw_preferences_page_new();
    adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page), "General");
    adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                       "preferences-system-symbolic");

    GtkWidget *group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Interface");

    add_switch_row(group, "Auto-hide header bar",
                   "Fade the header bar out when idle", a->autohide,
                   G_CALLBACK(on_autohide_toggled), a);
    add_switch_row(group, "Pointer events",
                   "Click and drag on the visualizer to spawn interactive "
                   "waveforms; right-click removes one", a->config.mouse_events,
                   G_CALLBACK(on_mouse_events_toggled), a);

    adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                             ADW_PREFERENCES_GROUP(group));

    GtkWidget *playback = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(playback), "Playback");

    add_switch_row(playback, "Resume last preset",
                   "Start where you left off; when off, launch on a random "
                   "preset", a->config.resume_last,
                   G_CALLBACK(on_resume_last_toggled), a);
    add_switch_row(playback, "Lock current preset",
                   "Hold the current preset; disables auto-advance",
                   locked, G_CALLBACK(on_preset_lock_toggled), a);
    add_switch_row(playback, "Auto-advance presets",
                   "Switch presets on a timer", a->config.auto_advance,
                   G_CALLBACK(on_auto_advance_toggled), a);

    GtkWidget *advance_timing = adw_expander_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(advance_timing),
                                  "Auto-advance timing");
    adw_action_row_set_subtitle(ADW_ACTION_ROW(advance_timing),
                                "Seconds between switches");
    add_number_row(advance_timing, "Interval", NULL,
                   15, 3600, 5, 0,
                   a->config.preset_duration > 0 ? a->config.preset_duration : 300.0,
                   G_CALLBACK(on_advance_interval_value_changed), a);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(playback), advance_timing);

    adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                             ADW_PREFERENCES_GROUP(playback));
    adw_preferences_dialog_add(dlg, ADW_PREFERENCES_PAGE(page));

    /* ---- Visualizer page ---- */
    GtkWidget *viz = adw_preferences_page_new();
    adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(viz), "Visualizer");
    adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(viz),
                                       "applications-graphics-symbolic");

    GtkWidget *mesh_group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(mesh_group),
                                    "Mesh and sampling");
    add_number_row(mesh_group, "Mesh size", "Warp mesh resolution",
                   16, 512, 16, 0, mesh,
                   G_CALLBACK(on_mesh_value_changed), a);
    add_switch_row(mesh_group, "Aspect correction",
                   "Correct for non-square pixels (classic 4:3 look)",
                   aspect, G_CALLBACK(on_aspect_correction_toggled), a);
    add_number_row(mesh_group, "Texel offset X",
                   "Texture sampling offset, in texels (MilkDrop uses 0.5)",
                   -1.0, 1.0, 0.05, 2, texel_x,
                   G_CALLBACK(on_texel_x_value_changed), a);
    add_number_row(mesh_group, "Texel offset Y",
                   "Texture sampling offset, in texels",
                   -1.0, 1.0, 0.05, 2, texel_y,
                   G_CALLBACK(on_texel_y_value_changed), a);
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(viz),
                             ADW_PREFERENCES_GROUP(mesh_group));

    GtkWidget *beat_group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(beat_group),
                                    "Audio reactivity");
    add_number_row(beat_group, "Beat sensitivity",
                   "How strongly the audio drives the visuals",
                   0.1, 4.0, 0.1, 1, beat,
                   G_CALLBACK(on_beat_sensitivity_value_changed), a);
    add_switch_row(beat_group, "Hard cuts",
                   "Switch presets instantly on strong beats", hard_cuts,
                   G_CALLBACK(on_hard_cuts_toggled), a);
    add_number_row(beat_group, "Hard cut duration",
                   "Minimum seconds between hard cuts", 0, 600, 1, 1,
                   hard_cut_duration,
                   G_CALLBACK(on_hard_cut_duration_value_changed), a);
    add_number_row(beat_group, "Hard cut sensitivity",
                   "Beat volume difference that triggers a hard cut",
                   0, 20, 0.1, 1, hard_cut_sensitivity,
                   G_CALLBACK(on_hard_cut_sensitivity_value_changed), a);
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(viz),
                             ADW_PREFERENCES_GROUP(beat_group));

    GtkWidget *timing = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(timing),
                                    "Timing");
    add_switch_row(timing, "Start presets clean",
                   "Begin each preset on a blank canvas instead of the "
                   "previous frame", start_clean,
                   G_CALLBACK(on_preset_start_clean_toggled), a);
    add_number_row(timing, "Frame rate cap",
                   "0 = unlimited", 0, 240, 5, 0, (double)a->config.fps,
                   G_CALLBACK(on_fps_value_changed), a);
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(viz),
                             ADW_PREFERENCES_GROUP(timing));

    GtkWidget *misc = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(misc), "Misc");
    add_number_row(misc, "Easter egg",
                   "Waveform spread sigma (must be greater than zero)",
                   0.1, 10.0, 0.1, 1, egg,
                   G_CALLBACK(on_easter_egg_value_changed), a);
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(viz),
                             ADW_PREFERENCES_GROUP(misc));

    adw_preferences_dialog_add(dlg, ADW_PREFERENCES_PAGE(viz));

    adw_dialog_present(ADW_DIALOG(dlg), GTK_WIDGET(a->window));
}

static void add_shortcut(GtkWidget *group, const char *desc, const char *keys)
{
    GtkWidget *row = adw_action_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), desc);
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), keys);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
}

static void show_shortcuts(app *a)
{
    AdwPreferencesDialog *dlg = ADW_PREFERENCES_DIALOG(adw_preferences_dialog_new());

    GtkWidget *page = adw_preferences_page_new();
    adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page), "Keyboard");

    GtkWidget *group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Shortcuts");

    add_shortcut(group, "Next preset", "n");
    add_shortcut(group, "Previous preset", "p");
    add_shortcut(group, "Random preset", "r");
    add_shortcut(group, "Favourite current preset", "s");
    add_shortcut(group, "Toggle fullscreen", "f");
    add_shortcut(group, "Beat sensitivity", "\u2191 / \u2193");
    add_shortcut(group, "Mesh (warp grid) size", "\u2190 / \u2192");
    add_shortcut(group, "Quit", "q / Esc");

    adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                             ADW_PREFERENCES_GROUP(group));
    adw_preferences_dialog_add(dlg, ADW_PREFERENCES_PAGE(page));

    adw_dialog_present(ADW_DIALOG(dlg), GTK_WIDGET(a->window));
}

static void show_about(app *a)
{
    AdwAboutDialog *dlg = ADW_ABOUT_DIALOG(adw_about_dialog_new());
    adw_about_dialog_set_application_name(dlg, APP_NAME);
    adw_about_dialog_set_version(dlg, APP_VERSION);
    adw_about_dialog_set_developer_name(dlg, "bennyp");
    adw_about_dialog_set_comments(dlg,
        "A standalone MilkDrop-compatible music visualizer for Wayland, "
        "powered by projectM.");
    /* Credit the engine we render with. */
    adw_about_dialog_add_legal_section(dlg, "projectM (visualizer engine)",
                                       NULL, GTK_LICENSE_LGPL_2_1, NULL);
    adw_dialog_present(ADW_DIALOG(dlg), GTK_WIDGET(a->window));
}

/* ------------------------------------------------------------------------ */
/* Preset browser                                                            */
/* ------------------------------------------------------------------------ */

/* Case-insensitive substring match on the full path, so both preset names and
 * parent folders are searchable. */
static bool preset_path_matches(const char *path, const char *query)
{
    if (!query || !*query)
        return true;
    return strcasestr(path, query) != NULL;
}

/* Build a selection model over playlist paths matching `query` and, when
 * favourites_only, favourited. Each row is a plain GObject carrying its path
 * as data. Caller unrefs the result. */
static GtkSelectionModel *build_preset_selection(const char *query,
                                                 bool favourites_only)
{
    app *a = g_app;
    GListStore *store = g_list_store_new(G_TYPE_OBJECT);

    for (size_t i = 0; i < a->playlist.paths.count; i++) {
        const char *path = a->playlist.paths.items[i];
        if (!preset_path_matches(path, query))
            continue;
        if (favourites_only && !favourites_contains(a, path))
            continue;

        GObject *obj = g_object_new(G_TYPE_OBJECT, NULL);
        g_object_set_data_full(obj, "path", strdup(path), g_free);
        g_list_store_append(store, obj);
        g_object_unref(obj); /* the store keeps its own reference */
    }

    /* gtk_single_selection_new() takes ownership of the model (transfer
     * full), so the store must not be unreffed here. */
    GtkSingleSelection *sel =
        GTK_SINGLE_SELECTION(gtk_single_selection_new(G_LIST_MODEL(store)));
    return GTK_SELECTION_MODEL(sel);
}

static void refresh_browser_model(app *a, bool reset_scroll)
{
    if (!a->browser_view)
        return;

    const char *query = a->browser_search
        ? gtk_editable_get_text(GTK_EDITABLE(a->browser_search))
        : "";
    bool favourites_only = a->browser_filter
        ? gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->browser_filter))
        : false;

    /* Rebuilding the model resets the scroll to the top. Favourite toggles
     * keep the viewport where it was; search/filter changes go to the top,
     * which is what people expect from a filter change. */
    GtkAdjustment *vadj = a->browser_scroller
        ? gtk_scrolled_window_get_vadjustment(
              GTK_SCROLLED_WINDOW(a->browser_scroller))
        : NULL;
    double vpos = vadj ? gtk_adjustment_get_value(vadj) : 0.0;

    GtkSelectionModel *sel = build_preset_selection(query, favourites_only);
    gtk_grid_view_set_model(GTK_GRID_VIEW(a->browser_view), sel);

    /* Rebuilding destroys every cell; drop pending thumbnail references
     * whose widgets just died (the weak refs in the hash make this
     * belt-and-braces, but stale keys would only leak entries). */
    if (a->browser_pending_thumbs)
        g_hash_table_remove_all(a->browser_pending_thumbs);

    if (a->browser_stack)
        gtk_stack_set_visible_child_name(
            GTK_STACK(a->browser_stack),
            g_list_model_get_n_items(G_LIST_MODEL(sel)) > 0 ? "grid"
                                                            : "empty");
    g_object_unref(sel);

    if (!reset_scroll && vadj)
        gtk_adjustment_set_value(vadj, vpos);
}

/* Favourites toggles rebuild the grid model on an idle: a toggle emitted
 * from a cell button must not destroy that button mid-signal. */
static gboolean browser_refresh_idle(gpointer user_data)
{
    refresh_browser_model((app *)user_data, false);
    return G_SOURCE_REMOVE;
}

static void on_tile_heart_toggled(GtkToggleButton *button, gpointer user_data)
{
    (void)user_data;
    const char *path = g_object_get_data(G_OBJECT(button), "preset-path");
    if (!path || !g_app)
        return;

    /* Flip this button's icon immediately; the model rebuild that follows
     * will rebind it consistently. */
    bool now_fav = !gtk_toggle_button_get_active(button);
    gtk_button_set_icon_name(GTK_BUTTON(button),
                             now_fav ? "heart-filled-symbolic"
                                     : "heart-outline-symbolic");

    favourites_toggle(g_app, path);
}

/* Widgets to update when a pending thumbnail lands, keyed by preset path.
 * The picture is held as a weak reference: a model rebuild (every search
 * keystroke) destroys the cells, and a raw pointer would be a use-after-
 * free by the time the generation callback fires. The placeholder is a
 * sibling of the picture in the same item box, so it lives and dies with
 * it and is reached through data on the picture. */

/* Generation happens inside the render callback, so widget updates are
 * deferred to an idle like every other UI side effect. The bound-path
 * check guards against cells that were recycled to another row in the
 * meantime. */
static gboolean thumb_update_idle(gpointer user_data)
{
    char *path = user_data;
    app *a = g_app;
    if (a && a->browser_pending_thumbs) {
        GWeakRef *wr = g_hash_table_lookup(a->browser_pending_thumbs, path);
        if (wr) {
            GtkWidget *picture = g_weak_ref_get(wr);
            if (picture) {
                const char *bound = g_object_get_data(
                    G_OBJECT(picture), "bound-path");
                GtkWidget *placeholder = g_object_get_data(
                    G_OBJECT(picture), "placeholder");
                if (bound && strcmp(bound, path) == 0) {
                    char *cache = thumb_gen_cache_path(a->thumbs, path);
                    if (cache) {
                        log_debug("thumb: updated bound cell for %s", path);
                        gtk_picture_set_filename(GTK_PICTURE(picture), cache);
                        gtk_widget_set_visible(placeholder, FALSE);
                        g_free(cache);
                    }
                }
                g_object_unref(picture);
            }
            /* One-shot: on a later bind the cache hit path takes over. */
            g_hash_table_remove(a->browser_pending_thumbs, path);
        }
    }
    g_free(path);
    return G_SOURCE_REMOVE;
}

static void on_thumb_generated(const char *preset_path, void *user_data)
{
    (void)user_data;
    g_idle_add(thumb_update_idle, g_strdup(preset_path));
}

static void browser_factory_setup(GtkSignalListItemFactory *factory,
                                  GtkListItem *item, gpointer user_data)
{
    (void)factory; (void)user_data;
    gtk_list_item_set_activatable(item, TRUE);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_margin_start(box, 8);
    gtk_widget_set_margin_end(box, 8);
    gtk_widget_set_margin_top(box, 8);
    gtk_widget_set_margin_bottom(box, 8);

    /* Thumbnail tile. The picture is the overlay's *main child*, so it
     * defines the tile size — overlays do not contribute to allocation,
     * which is why an earlier version collapsed every cell to the tiny
     * placeholder icon. Placeholder and heart ride on top as overlays. */
    GtkWidget *overlay = gtk_overlay_new();

    GtkWidget *picture = gtk_picture_new();
    gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_COVER);
    gtk_widget_set_size_request(picture, 190, 107); /* 16:9 */
    gtk_widget_add_css_class(picture, "preset-tile");

    GtkWidget *placeholder =
        gtk_image_new_from_icon_name("image-x-generic-symbolic");
    gtk_widget_add_css_class(placeholder, "dim-label");
    gtk_widget_set_halign(placeholder, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(placeholder, GTK_ALIGN_CENTER);

    GtkWidget *heart = gtk_toggle_button_new();
    gtk_widget_add_css_class(heart, "preset-heart");
    gtk_widget_set_halign(heart, GTK_ALIGN_END);
    gtk_widget_set_valign(heart, GTK_ALIGN_START);
    gtk_widget_set_margin_top(heart, 6);
    gtk_widget_set_margin_end(heart, 6);

    gtk_overlay_set_child(GTK_OVERLAY(overlay), picture);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), placeholder);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), heart);
    g_object_set_data(G_OBJECT(picture), "placeholder", placeholder);

    GtkWidget *name = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(name), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);

    GtkWidget *folder = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(folder), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(folder), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(folder, "dim-label");
    gtk_widget_add_css_class(folder, "caption");

    gtk_box_append(GTK_BOX(box), overlay);
    gtk_box_append(GTK_BOX(box), name);
    gtk_box_append(GTK_BOX(box), folder);

    g_object_set_data(G_OBJECT(item), "box", box);
    g_object_set_data(G_OBJECT(item), "picture", picture);
    g_object_set_data(G_OBJECT(item), "placeholder", placeholder);
    g_object_set_data(G_OBJECT(item), "heart", heart);
    g_object_set_data(G_OBJECT(item), "name-label", name);
    g_object_set_data(G_OBJECT(item), "folder-label", folder);

    g_object_set_data(G_OBJECT(item), "heart-handler",
                      GUINT_TO_POINTER(g_signal_connect(
                          heart, "toggled",
                          G_CALLBACK(on_tile_heart_toggled), NULL)));

    gtk_list_item_set_child(item, box);
}

static void browser_factory_bind(GtkSignalListItemFactory *factory,
                                 GtkListItem *item, gpointer user_data)
{
    (void)factory; (void)user_data;
    app *a = g_app;
    GObject *preset_obj = gtk_list_item_get_item(item);
    if (!a || !preset_obj)
        return;

    const char *path = g_object_get_data(preset_obj, "path");
    GtkWidget *picture = g_object_get_data(G_OBJECT(item), "picture");
    GtkWidget *placeholder = g_object_get_data(G_OBJECT(item), "placeholder");
    GtkWidget *heart = g_object_get_data(G_OBJECT(item), "heart");
    GtkWidget *name_label = g_object_get_data(G_OBJECT(item), "name-label");
    GtkWidget *folder_label = g_object_get_data(G_OBJECT(item), "folder-label");
    if (!path || !picture || !heart || !name_label || !folder_label)
        return;

    /* Thumbnail: cached image if present, otherwise queue generation and
     * show the placeholder. The placeholder sits over the picture, so it
     * must be hidden once a real thumbnail lands. */
    if (a->thumbs) {
        char *cache = thumb_gen_cache_path(a->thumbs, path);
        if (cache) {
            gtk_picture_set_filename(GTK_PICTURE(picture), cache);
            gtk_widget_set_visible(placeholder, FALSE);
            g_free(cache);
        } else {
            gtk_picture_set_filename(GTK_PICTURE(picture), NULL);
            gtk_widget_set_visible(placeholder, TRUE);
            thumb_gen_request(a->thumbs, path);

            /* Track the cell so the generation callback can swap the
             * placeholder for the real image when it lands. */
            if (!a->browser_pending_thumbs)
                a->browser_pending_thumbs = g_hash_table_new_full(
                    g_str_hash, g_str_equal, g_free,
                    (GDestroyNotify)g_weak_ref_clear);
            g_object_set_data_full(G_OBJECT(picture), "bound-path",
                                   g_strdup(path), g_free);
            GWeakRef *wr = g_new0(GWeakRef, 1);
            g_weak_ref_init(wr, picture);
            g_hash_table_replace(a->browser_pending_thumbs,
                                 g_strdup(path), wr);
        }
    } else {
        gtk_picture_set_filename(GTK_PICTURE(picture), NULL);
        gtk_widget_set_visible(placeholder, TRUE);
    }

    /* Heart: block the handler while setting state so rebinding a recycled
     * cell does not look like a user toggle. */
    guint handler = GPOINTER_TO_UINT(
        g_object_get_data(G_OBJECT(item), "heart-handler"));
    if (handler)
        g_signal_handler_block(G_OBJECT(heart), handler);

    bool fav = favourites_contains(a, path);
    gtk_button_set_icon_name(GTK_BUTTON(heart),
                             fav ? "heart-filled-symbolic"
                                 : "heart-outline-symbolic");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(heart), fav);
    gtk_widget_set_tooltip_text(
        heart, fav ? "Remove from favourites" : "Add to favourites");

    if (handler)
        g_signal_handler_unblock(G_OBJECT(heart), handler);

    g_object_set_data(G_OBJECT(heart), "preset-path", (gpointer)path);

    /* Name: basename with the extension stripped. */
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char *name = strdup(base);
    char *dot = strrchr(name, '.');
    if (dot && dot != name)
        *dot = '\0';

    /* Folder: the immediate parent directory. */
    char *dir = g_path_get_dirname(path);
    char *folder = g_path_get_basename(dir);
    g_free(dir);

    gtk_label_set_text(GTK_LABEL(name_label), name);
    gtk_label_set_text(GTK_LABEL(folder_label), folder);

    GtkWidget *box = g_object_get_data(G_OBJECT(item), "box");
    if (box)
        gtk_widget_set_tooltip_text(box, path);

    g_free(name);
    g_free(folder);
}

static void on_browser_activate(GtkGridView *grid, guint position,
                                gpointer user_data)
{
    AdwDialog *dialog = ADW_DIALOG(user_data);

    GtkSelectionModel *model = gtk_grid_view_get_model(grid);
    GObject *obj = g_list_model_get_object(G_LIST_MODEL(model), position);
    if (obj) {
        const char *path = g_object_get_data(obj, "path");
        if (path && g_app) {
            /* Keep the playlist cursor in sync *now*, not when the render
             * callback applies the change: the header heart button and the
             * `s` key read playlist.current, and a stale cursor would make
             * them act on the previous preset. */
            preset_playlist_set(&g_app->playlist, path);
            schedule_preset_change(g_app, path);
        }
        g_object_unref(obj);
    }

    adw_dialog_close(dialog);
}

static void on_browser_closed(GtkWidget *dialog, gpointer user_data)
{
    (void)dialog;
    app *a = user_data;
    a->browser_view = NULL;
    a->browser_search = NULL;
    a->browser_filter = NULL;
    a->browser_scroller = NULL;
    a->browser_stack = NULL;
    a->browser_search_revealer = NULL;
    if (a->browser_pending_thumbs) {
        g_hash_table_destroy(a->browser_pending_thumbs);
        a->browser_pending_thumbs = NULL;
    }
}

static void on_browser_search_changed(GtkSearchEntry *entry, gpointer user_data)
{
    (void)entry;
    refresh_browser_model((app *)user_data, true);
}

static void on_browser_filter_toggled(GtkToggleButton *button,
                                      gpointer user_data)
{
    (void)button;
    refresh_browser_model((app *)user_data, true);
}

static void on_browser_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    show_preset_browser((app *)user_data);
}

/* Type-to-search, captive-modal style (the pattern shuk uses): while the
 * browser is open, any printable keystroke that isn't already going into
 * the entry lands in it and focuses it, so the grid never swallows keys. */
static gboolean on_browser_key_pressed(GtkEventControllerKey *controller,
                                       guint keyval, guint keycode,
                                       GdkModifierType state,
                                       gpointer user_data)
{
    (void)controller; (void)keycode;
    app *a = user_data;

    if (state & ~(GDK_NO_MODIFIER_MASK | GDK_SHIFT_MASK))
        return FALSE;
    gunichar ch = gdk_keyval_to_unicode(keyval);
    if (!ch || !g_unichar_isgraph(ch))
        return FALSE;
    if (!a->browser_search)
        return FALSE;

    char buf[8];
    g_unichar_to_utf8(ch, buf);
    gtk_editable_set_text(GTK_EDITABLE(a->browser_search), buf);
    if (a->browser_search_revealer)
        gtk_revealer_set_reveal_child(
            GTK_REVEALER(a->browser_search_revealer), TRUE);
    gtk_widget_grab_focus(a->browser_search);
    return TRUE;
}

/* The search row follows the GNOME pattern: hidden until the user types.
 * Text appearing reveals it; focus leaving an empty row hides it again. */
static void on_browser_search_text_changed(GObject *entry, GParamSpec *pspec,
                                           gpointer user_data)
{
    (void)pspec;
    if (gtk_editable_get_text(GTK_EDITABLE(entry))[0] != '\0' &&
        user_data)
        gtk_revealer_set_reveal_child(GTK_REVEALER(user_data), TRUE);
}

static void on_browser_search_focus_leave(GtkEventControllerFocus *c,
                                          gpointer user_data)
{
    (void)c;
    app *a = user_data;
    if (a->browser_search && a->browser_search_revealer &&
        gtk_editable_get_text(GTK_EDITABLE(a->browser_search))[0] == '\0')
        gtk_revealer_set_reveal_child(
            GTK_REVEALER(a->browser_search_revealer), FALSE);
}

static void show_preset_browser(app *a)
{
    AdwDialog *dialog = ADW_DIALOG(adw_dialog_new());
    adw_dialog_set_title(dialog, "Presets");
    adw_dialog_set_content_width(dialog, 780);
    adw_dialog_set_content_height(dialog, 640);
    adw_dialog_set_follows_content_size(dialog, FALSE);

    GtkWidget *header = adw_header_bar_new();
    adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(header), FALSE);

    GtkWidget *search = gtk_search_entry_new();
    GtkWidget *search_revealer = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(search_revealer),
                                     GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    gtk_revealer_set_transition_duration(GTK_REVEALER(search_revealer), 150);
    gtk_revealer_set_reveal_child(GTK_REVEALER(search_revealer), FALSE);
    gtk_revealer_set_child(GTK_REVEALER(search_revealer), search);

    GtkWidget *filter = gtk_toggle_button_new();
    gtk_button_set_icon_name(GTK_BUTTON(filter), "heart-outline-symbolic");
    gtk_widget_set_tooltip_text(filter, "Show favourites only");

    adw_header_bar_pack_end(ADW_HEADER_BAR(header), filter);

    /* AdwToolbarView is the canonical dialog chrome: top bar slot for the
     * header, content slot below. */
    GtkWidget *toolbar_view = adw_toolbar_view_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar_view), header);

    /* Content: a search row (the shuk layout keeps search out of the header
     * bar), then the grid / empty-state stack. */
    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_start(search, 12);
    gtk_widget_set_margin_end(search, 12);
    gtk_widget_set_margin_top(search, 8);
    gtk_widget_set_margin_bottom(search, 8);
    gtk_box_append(GTK_BOX(content), search_revealer);

    GtkWidget *scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroller, TRUE);

    GtkSignalListItemFactory *factory =
        GTK_SIGNAL_LIST_ITEM_FACTORY(gtk_signal_list_item_factory_new());
    g_signal_connect(factory, "setup", G_CALLBACK(browser_factory_setup), NULL);
    g_signal_connect(factory, "bind", G_CALLBACK(browser_factory_bind), NULL);

    GtkSelectionModel *sel = build_preset_selection("", false);
    /* gtk_grid_view_new() takes ownership of both the model and the factory
     * (transfer full), so neither is unreffed here. */
    GtkWidget *grid = gtk_grid_view_new(sel, GTK_LIST_ITEM_FACTORY(factory));
    /* GtkGridView is not a GtkListView (the hierarchy changed in GTK 4.22);
     * use its own setters. */
    gtk_grid_view_set_single_click_activate(GTK_GRID_VIEW(grid), TRUE);
    gtk_widget_set_vexpand(grid, TRUE);
    gtk_widget_set_hexpand(grid, TRUE);

    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), grid);

    /* Adw-style empty state for queries with no matches. */
    GtkWidget *empty = adw_status_page_new();
    adw_status_page_set_icon_name(ADW_STATUS_PAGE(empty),
                                  "system-search-symbolic");
    adw_status_page_set_title(ADW_STATUS_PAGE(empty), "No presets found");
    adw_status_page_set_description(ADW_STATUS_PAGE(empty),
                                    "Try a different search query.");
    GtkWidget *stack = gtk_stack_new();
    gtk_stack_add_named(GTK_STACK(stack), scroller, "grid");
    gtk_stack_add_named(GTK_STACK(stack), empty, "empty");
    gtk_box_append(GTK_BOX(content), stack);

    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar_view), content);
    adw_dialog_set_child(dialog, toolbar_view);

    /* Captive modal: keys typed anywhere in the dialog go to search. */
    GtkEventController *key = gtk_event_controller_key_new();
    g_signal_connect(key, "key-pressed", G_CALLBACK(on_browser_key_pressed), a);
    gtk_widget_add_controller(GTK_WIDGET(dialog), key);

    /* Track the open browser so favourites toggles can refresh the grid. */
    a->browser_view = grid;
    a->browser_search = search;
    a->browser_filter = filter;
    a->browser_scroller = scroller;
    a->browser_stack = stack;
    a->browser_search_revealer = search_revealer;

    g_signal_connect(search, "search-changed",
                     G_CALLBACK(on_browser_search_changed), a);
    g_signal_connect(search, "notify::text",
                     G_CALLBACK(on_browser_search_text_changed),
                     search_revealer);
    {
        GtkEventController *focus = gtk_event_controller_focus_new();
        g_signal_connect(focus, "leave",
                         G_CALLBACK(on_browser_search_focus_leave), a);
        gtk_widget_add_controller(search, focus);
    }
    g_signal_connect(filter, "toggled",
                     G_CALLBACK(on_browser_filter_toggled), a);
    g_signal_connect(grid, "activate", G_CALLBACK(on_browser_activate), dialog);
    g_signal_connect(dialog, "closed", G_CALLBACK(on_browser_closed), a);

    adw_dialog_present(dialog, GTK_WIDGET(a->window));
}

static void on_action_preferences(GSimpleAction *action, GVariant *param,
                                  gpointer user_data)
{
    (void)action; (void)param; (void)user_data;
    if (g_app)
        show_preferences(g_app);
}

static void on_action_shortcuts(GSimpleAction *action, GVariant *param,
                                gpointer user_data)
{
    (void)action; (void)param; (void)user_data;
    if (g_app)
        show_shortcuts(g_app);
}

static void on_action_about(GSimpleAction *action, GVariant *param,
                            gpointer user_data)
{
    (void)action; (void)param; (void)user_data;
    if (g_app)
        show_about(g_app);
}

static void on_action_quit(GSimpleAction *action, GVariant *param,
                           gpointer user_data)
{
    (void)action; (void)param; (void)user_data;
    if (g_app && g_app->window)
        gtk_window_close(GTK_WINDOW(g_app->window));
}

static void on_favourites_mode_changed(GSimpleAction *action, GVariant *value,
                                       gpointer user_data)
{
    (void)user_data;
    app *a = g_app;
    if (!a)
        return;

    bool on = g_variant_get_boolean(value);
    a->favourites_mode = on;
    g_simple_action_set_state(action, value);

    if (a->title_heart)
        gtk_widget_set_visible(a->title_heart, on);

    state_save_favourites_mode(on);
    log_info("favourites mode: %s", on ? "on" : "off");
}

static const GActionEntry win_actions[] = {
    { .name = "preferences", .activate = on_action_preferences },
    { .name = "shortcuts", .activate = on_action_shortcuts },
    { .name = "about", .activate = on_action_about },
    { .name = "quit", .activate = on_action_quit },
    { .name = "favourites-mode", .change_state = on_favourites_mode_changed,
      .parameter_type = "b", .state = "false" },
};

/* ------------------------------------------------------------------------ */
/* Window construction                                                       */
/* ------------------------------------------------------------------------ */

static void load_css(app *a)
{
    GtkCssProvider *css = gtk_css_provider_new();
    static const char css_text[] =
        ".main-window { background-color: transparent; }\n"
        ".main-window .milkdrop-header { background-color: transparent; background-image: none; box-shadow: none; }\n"
        /* Preset browser tiles: rounded image, and a scrim-backed heart so
         * it stays readable over any thumbnail. */
        ".preset-tile { border-radius: 12px; }\n"
        ".preset-heart {\n"
        "    background-color: rgba(0, 0, 0, 0.5);\n"
        "    color: #ffffff;\n"
        "    border-radius: 999px;\n"
        "    padding: 7px;\n"
        "    min-width: 14px;\n"
        "    min-height: 14px;\n"
        "    border: none;\n"
        "    box-shadow: none;\n"
        "}\n"
        ".preset-heart:hover { background-color: rgba(0, 0, 0, 0.7); }\n"
        ".preset-heart:checked { background-color: rgba(0, 0, 0, 0.65); }\n";

    gtk_css_provider_load_from_string(css, css_text);

    GdkDisplay *display = gtk_widget_get_display(GTK_WIDGET(a->window));
    if (!display)
        display = gdk_display_get_default();
    if (display)
        gtk_style_context_add_provider_for_display(display,
                                                   GTK_STYLE_PROVIDER(css),
                                                   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);
}

static GtkWidget *build_menu_button(app *a)
{
    GMenu *menu = g_menu_new();
    g_menu_append(menu, "Preferences", "win.preferences");
    g_menu_append(menu, "Keyboard Shortcuts", "win.shortcuts");
    g_menu_append(menu, "About " APP_NAME, "win.about");
    g_menu_append(menu, "Quit", "win.quit");
    /* Stateful boolean action: GMenu renders the checkmark itself. */
    g_menu_append(menu, "Play favourites only", "win.favourites-mode");

    GtkWidget *button = gtk_menu_button_new();
    gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(button), "open-menu-symbolic");
    gtk_widget_set_tooltip_text(button, "Main Menu");
    gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(button), G_MENU_MODEL(menu));
    gtk_widget_add_css_class(button, "flat");

    g_object_unref(menu);
    (void)a;
    return button;
}

static void build_ui(app *a)
{
    a->window = ADW_APPLICATION_WINDOW(adw_application_window_new(GTK_APPLICATION(a->gtk_app)));
    gtk_window_set_title(GTK_WINDOW(a->window), APP_NAME);
    gtk_window_set_default_size(GTK_WINDOW(a->window), 1280, 720);
    gtk_window_set_decorated(GTK_WINDOW(a->window), FALSE);
    gtk_widget_add_css_class(GTK_WIDGET(a->window), "main-window");

    /* The GL area fills the window; the header bar floats over it. */
    a->glarea = gtk_gl_area_new();
    gtk_gl_area_set_allowed_apis(GTK_GL_AREA(a->glarea), GDK_GL_API_GLES);
    /* ES 3.0 is the lowest common denominator: projectM requires shader
     * language 3.00 and emits "#version 300 es" everywhere, and the blit
     * path (300 es shaders, VAOs) needs nothing more. Asking for more only
     * fails startup on drivers that legitimately meet the real requirement. */
    gtk_gl_area_set_required_version(GTK_GL_AREA(a->glarea), 3, 0);
    gtk_gl_area_set_auto_render(GTK_GL_AREA(a->glarea), TRUE);
    g_signal_connect(a->glarea, "render", G_CALLBACK(on_render), a);

    GtkWidget *overlay = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(overlay), a->glarea);

    /* Header bar in a revealer so it can fade out. */
    a->revealer = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(a->revealer),
                                     GTK_REVEALER_TRANSITION_TYPE_CROSSFADE);
    gtk_revealer_set_transition_duration(GTK_REVEALER(a->revealer),
                                         HEADER_REVEAL_MS);
    gtk_revealer_set_reveal_child(GTK_REVEALER(a->revealer), TRUE);

    a->headerbar = adw_header_bar_new();
    gtk_widget_add_css_class(a->headerbar, "milkdrop-header");
    adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(a->headerbar), FALSE);
    adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(a->headerbar), TRUE);

    a->title_label = gtk_label_new("");
    gtk_label_set_ellipsize(GTK_LABEL(a->title_label), PANGO_ELLIPSIZE_END);
    gtk_widget_set_halign(a->title_label, GTK_ALIGN_CENTER);

    /* Title with a heart indicator while favourites mode is on. */
    GtkWidget *title_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_halign(title_box, GTK_ALIGN_CENTER);
    a->title_heart = gtk_image_new_from_icon_name("heart-filled-symbolic");
    gtk_widget_set_visible(a->title_heart, FALSE);
    gtk_widget_set_tooltip_text(a->title_heart,
                                "Playing favourites only");
    gtk_box_append(GTK_BOX(title_box), a->title_label);
    gtk_box_append(GTK_BOX(title_box), a->title_heart);
    adw_header_bar_set_title_widget(ADW_HEADER_BAR(a->headerbar), title_box);

    GtkWidget *browser_button = gtk_button_new_from_icon_name("view-list-symbolic");
    gtk_widget_set_tooltip_text(browser_button, "Preset Browser");
    gtk_widget_add_css_class(browser_button, "flat");
    g_signal_connect(browser_button, "clicked", G_CALLBACK(on_browser_clicked), a);
    adw_header_bar_pack_start(ADW_HEADER_BAR(a->headerbar), browser_button);

    /* Favourite the currently playing preset; a toggle button whose active
     * state mirrors membership (the regular header-bar pattern), synced by
     * update_favourite_button(). */
    a->favourite_button = gtk_toggle_button_new();
    gtk_button_set_icon_name(GTK_BUTTON(a->favourite_button),
                             "heart-outline-symbolic");
    gtk_widget_set_tooltip_text(a->favourite_button, "Add to favourites (s)");
    gtk_widget_add_css_class(a->favourite_button, "flat");
    {
        guint favh = g_signal_connect(a->favourite_button, "toggled",
                                      G_CALLBACK(on_favourite_button_toggled),
                                      a);
        g_object_set_data(G_OBJECT(a->favourite_button), "fav-handler",
                          GUINT_TO_POINTER(favh));
    }
    adw_header_bar_pack_start(ADW_HEADER_BAR(a->headerbar), a->favourite_button);

    adw_header_bar_pack_end(ADW_HEADER_BAR(a->headerbar), build_menu_button(a));

    gtk_revealer_set_child(GTK_REVEALER(a->revealer), a->headerbar);

    gtk_widget_set_valign(a->revealer, GTK_ALIGN_START);
    gtk_widget_set_hexpand(a->revealer, TRUE);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), a->revealer);

    adw_application_window_set_content(a->window, overlay);

    /* Window actions referenced by the menu ("win.*"). */
    g_action_map_add_action_entries(G_ACTION_MAP(a->window), win_actions,
                                    G_N_ELEMENTS(win_actions), a);

    /* Keyboard. */
    GtkEventController *key = gtk_event_controller_key_new();
    g_signal_connect(key, "key-pressed", G_CALLBACK(on_key_pressed), a);
    gtk_widget_add_controller(GTK_WIDGET(a->window), key);

    /* Pointer over the render area. */
    GtkEventController *area_motion = gtk_event_controller_motion_new();
    g_signal_connect(area_motion, "enter", G_CALLBACK(on_area_enter), a);
    g_signal_connect(area_motion, "motion", G_CALLBACK(on_area_motion), a);
    g_signal_connect(area_motion, "leave", G_CALLBACK(on_area_leave), a);
    gtk_widget_add_controller(a->glarea, area_motion);

    /* Pointer -> projectM touch waveforms (config.mouse_events). Left
     * click spawns / drags, right click destroys. */
    GtkGestureClick *click = GTK_GESTURE_CLICK(gtk_gesture_click_new());
    g_signal_connect(click, "pressed", G_CALLBACK(on_gl_pressed), a);
    g_signal_connect(click, "released", G_CALLBACK(on_gl_released), a);
    gtk_widget_add_controller(a->glarea, GTK_EVENT_CONTROLLER(click));

    /* Pointer over the header bar (keeps it from hiding out from under the
     * cursor). */
    GtkEventController *header_motion = gtk_event_controller_motion_new();
    g_signal_connect(header_motion, "enter", G_CALLBACK(on_header_enter), a);
    g_signal_connect(header_motion, "leave", G_CALLBACK(on_header_leave), a);
    gtk_widget_add_controller(a->revealer, header_motion);

    /* Lifecycle. */
    g_signal_connect(a->window, "close-request", G_CALLBACK(on_close_request), a);
    g_signal_connect(a->window, "destroy", G_CALLBACK(on_destroy), a);

    load_css(a);

    if (a->config.fullscreen)
        gtk_window_fullscreen(GTK_WINDOW(a->window));
}

static void on_activate(GApplication *application, gpointer user_data)
{
    (void)user_data;
    app *a = g_app;
    a->gtk_app = ADW_APPLICATION(application);

    /* Single-instance: a second launch lands here with the UI already
     * built. Rebuilding would stack a second window, tick source, and
     * capture stream on the same app struct — just refocus the window. */
    if (a->window) {
        gtk_window_present(GTK_WINDOW(a->window));
        return;
    }

    build_ui(a);

    /* Expose the embedded heart icons to this display's icon theme. */
    GdkDisplay *icon_display = gdk_display_get_default();
    if (icon_display) {
        GtkIconTheme *icon_theme =
            gtk_icon_theme_get_for_display(icon_display);
        gtk_icon_theme_add_resource_path(icon_theme,
                                         "/dev/bennypowers/Milkdrop/icons");
    }

    favourites_load(a);

    /* Restore the favourites-only mode from the state dir, syncing both
     * the menu action's checkmark and the title heart. */
    a->favourites_mode = state_load_favourites_mode();
    if (a->title_heart)
        gtk_widget_set_visible(a->title_heart, a->favourites_mode);
    GAction *mode_action =
        g_action_map_lookup_action(G_ACTION_MAP(a->window), "favourites-mode");
    if (G_IS_SIMPLE_ACTION(mode_action))
        g_simple_action_set_state(
            G_SIMPLE_ACTION(mode_action),
            g_variant_new_boolean(a->favourites_mode));
    if (a->favourites_mode)
        log_info("favourites mode: on (restored)");

    /* Thumbnail texture search paths: expanded and validated once, kept
     * for the process lifetime (thumb_gen borrows them). */
    {
        GPtrArray *dirs = g_ptr_array_new_with_free_func(g_free);
        for (size_t i = 0; i < a->config.texture_dirs.count; i++) {
            char *exp = expand_tilde(a->config.texture_dirs.items[i]);
            if (exp && is_directory(exp))
                g_ptr_array_add(dirs, exp);
            else
                free(exp);
        }
        size_t n = dirs->len;
        const char **arr = g_new(const char *, n + 1);
        for (size_t i = 0; i < n; i++)
            arr[i] = g_ptr_array_index(dirs, i);
        arr[n] = NULL;
        g_ptr_array_free(dirs, FALSE); /* strings transferred to arr */
        a->thumb_tex_paths = arr;
        a->thumbs = thumb_gen_new(arr);
        if (a->thumbs)
            thumb_gen_set_callback(a->thumbs, on_thumb_generated, NULL);
    }

    a->autohide = a->config.autohide;
    a->header_visible = true;
    a->last_interaction = monotonic_seconds();

    a->xfade_test = getenv("MILKDROP_XFADE_TEST") != NULL;
    if (a->xfade_test)
        log_info("xfade-test mode: auto preset change + brightness sampling");

    a->sample = getenv("MILKDROP_SAMPLE") != NULL;
    if (a->sample)
        log_info("sample mode: logging frame brightness every 0.5s");

    /* Preset thumbnail diagnostics (MILKDROP_THUMB_TEST=1): request the
     * first few playlist presets for generation. */
    /* TEMP TEST HOOK */
    if (getenv("MILKDROP_THUMB_TEST")) {
        size_t n = a->playlist.paths.count < 5 ? a->playlist.paths.count : 5;
        for (size_t i = 0; i < n; i++)
            thumb_gen_request(a->thumbs, a->playlist.paths.items[i]);
        log_info("thumb-test: requested %zu", n);
    }

    /* Audio. */
    if (!audio_capture_start(&a->audio,
                             a->config.sink_override[0] ? a->config.sink_override : NULL)) {
        log_warn("audio capture unavailable; running without input");
    }

    /* Render pacing at the monitor refresh rate. */
    guint frame_interval_ms = 16;
    GdkDisplay *display = gdk_display_get_default();
    if (display) {
        GListModel *monitors = gdk_display_get_monitors(display);
        if (monitors && g_list_model_get_n_items(monitors) > 0) {
            GdkMonitor *mon = g_list_model_get_item(monitors, 0);
            if (mon) {
                int hz = gdk_monitor_get_refresh_rate(mon);
                if (hz > 0)
                    frame_interval_ms = (guint)(1000 / hz);
                g_object_unref(mon);
            }
        }
    }
    if (frame_interval_ms < 4)
        frame_interval_ms = 4;
    a->tick_source = g_timeout_add(frame_interval_ms, on_tick, a);

    log_info("running. press q to quit");

    gtk_window_present(GTK_WINDOW(a->window));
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
            "  s                     Favourite the current preset\n"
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

    /* Embedded icons (hearts): register the gresource; the display's icon
     * theme picks the resource path up in on_activate. */
    extern GResource *milkdrop_get_resource(void);
    g_resources_register(milkdrop_get_resource());

    /* Config. */
    char default_config[512];
    if (!config_path) {
        snprintf(default_config, sizeof(default_config), "%s/.config/%s/config",
                 getenv("HOME") ? getenv("HOME") : "~", APP_NAME);
        config_path = default_config;
    }
    snprintf(a->config_path, sizeof(a->config_path), "%s", config_path);

    if (!config_load(&a->config, config_path)) {
        log_error("failed to load config from %s", config_path);
        pw_deinit();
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
        pw_deinit();
        return 0;
    }

    /* Presets are scanned here (no GL needed); projectM and the first frame
     * come up on the GL area's first render. */
    preset_playlist_scan(&a->playlist, &a->config.preset_dirs);

    AdwApplication *gtk_app = adw_application_new(APP_ID, G_APPLICATION_DEFAULT_FLAGS);
    a->gtk_app = gtk_app;
    g_signal_connect(gtk_app, "activate", G_CALLBACK(on_activate), NULL);

    /* Run with only argv[0]: our own options were parsed above, and handing
     * them to GApplication would make it reject the unknown flags. */
    char *run_argv[1] = { argv[0] };
    int status = g_application_run(G_APPLICATION(gtk_app), 1, run_argv);

    /* Teardown. GL objects are intentionally not freed here: the GL context
     * is gone by now and the process is exiting, so the driver reclaims
     * them. Audio is ours to clean up. */
    if (a->tick_source) {
        g_source_remove(a->tick_source);
        a->tick_source = 0;
    }
    audio_capture_stop(&a->audio);

    thumb_gen_free(a->thumbs);
    g_free((void *)a->thumb_tex_paths);
    free(a->pending_preset);
    preset_playlist_free(&a->playlist);
    str_list_free(&a->favourites);
    str_list_free(&a->config.preset_dirs);
    str_list_free(&a->config.texture_dirs);

    g_object_unref(gtk_app);
    pw_deinit();

    g_app = NULL;
    return status;
}