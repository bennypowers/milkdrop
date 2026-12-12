#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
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

#include <projectM-4/projectM.h>

#include <adwaita.h>
#include <gtk/gtk.h>
#include <gdk/gdkkeysyms.h>

#include "audio.h"
#include "config.h"
#include "gloader.h"
#include "presets.h"
#include "ring.h"
#include "util.h"

#define APP_NAME "milkdrop"
#define APP_ID "dev.bennypowers.Milkdrop"

/* Idle throttle: after this many seconds without audio, drop to a low
 * frame rate. projectM keeps animating on wall-clock time, so a slow frame
 * rate costs nothing visually beyond smoothness. */
#define IDLE_TIMEOUT_SECONDS 5.0
#define IDLE_FPS 10

/* Preset crossfade duration (seconds). The outgoing frame is held in a
 * snapshot texture and dissolved into the incoming preset over this long. */
#define XFADE_DURATION 1.5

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

    /* Preset crossfade: snapshot -> live dissolve in the blit shader. */
    GLuint snap_texture;
    bool xfade_active;
    double xfade_start;

    /* projectM's output texture size (== the window size we set). */
    size_t render_width;
    size_t render_height;

    /* Set once the user adjusts the mesh with the arrow keys. */
    bool user_mesh_adjusted;

    /* Timing. */
    double start_time;
    double last_idle_frame;
    uint64_t frame_count;

    /* Header bar auto-hide state. */
    bool autohide;
    bool header_visible;
    double last_interaction;  /* monotonic seconds of the last input */
    bool want_hide;           /* pointer left the render area */
    bool pointer_over_header; /* pointer is over the header bar */

    /* Lifecycle. */
    volatile bool quit;
    bool init_done;           /* GL/projectM set up on the first render */
    guint tick_source;        /* render/auto-hide pacing timeout */

    /* Current preset label for logging. */
    char status[256];

    /* Path to the config file, so runtime changes (e.g. the auto-hide
     * toggle) can be persisted back to it. */
    char config_path[512];

    /* Control socket (testing IPC). */
    int ctl_fd;
    char ctl_path[192];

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
} app;

static app *g_app = NULL;

/* Forward declarations for the mutually-referencing pieces below. */
static void apply_preset_change(app *a, const char *path);
static void set_header_visible(app *a, bool visible);
static void request_quit(app *a) { a->quit = true; }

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
 * title. Runs on the main thread only (key/ctl/init paths). */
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
    a->blit_prev_loc = p_glGetUniformLocation(a->blit_program, "u_prev");
    a->blit_mix_loc = p_glGetUniformLocation(a->blit_program, "u_mix");

    /* Snapshot texture for the preset crossfade (1x1 placeholder). */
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

    float mix = 0.0f;
    if (a->xfade_active) {
        double progress = (monotonic_seconds() - a->xfade_start) / XFADE_DURATION;
        if (progress >= 1.0) {
            a->xfade_active = false;
        } else {
            mix = (float)(1.0 - (progress > 0.0 ? progress : 0.0));
        }
    }

    p_glUseProgram(a->blit_program);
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
        update_title(a, "idle");
        return;
    }

    projectm_load_preset_file(a->projectm, path, false);
    snprintf(a->status, sizeof(a->status), "%s", path);
    state_save_current(path);
    log_info("preset: %s", path);
    update_title(a, path);
    free(restored);
}

/* Load a preset with our own crossfade (snapshot -> hard cut -> dissolve). */
static void apply_preset_change(app *a, const char *path)
{
    double t0 = monotonic_seconds();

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
        log_info("transition: hard-cut loaded in %.2fs (snapshot unavailable)",
                 monotonic_seconds() - t0);
    }
    snprintf(a->status, sizeof(a->status), "%s", path);
    update_title(a, path);
    state_save_current(path);
    state_add_recent(path);
}

/* ------------------------------------------------------------------------ */
/* Control socket (testing IPC)                                              */
/* ------------------------------------------------------------------------ */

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
    hdr[10] = 54;
    hdr[14] = 40;
    hdr[18] = (unsigned char)(w);
    hdr[19] = (unsigned char)(w >> 8);
    hdr[20] = (unsigned char)(w >> 16);
    hdr[21] = (unsigned char)(w >> 24);
    hdr[22] = (unsigned char)(h);
    hdr[23] = (unsigned char)(h >> 8);
    hdr[24] = (unsigned char)(h >> 16);
    hdr[25] = (unsigned char)(h >> 24);
    hdr[26] = 1;
    hdr[28] = 24;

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
            rowbuf[x * 3 + 0] = src[x * 4 + 2];
            rowbuf[x * 3 + 1] = src[x * 4 + 1];
            rowbuf[x * 3 + 2] = src[x * 4 + 0];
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
    bool needs_gl = strcmp(cmd, "next") == 0 || strcmp(cmd, "prev") == 0
                 || strcmp(cmd, "random") == 0 || strcmp(cmd, "state") == 0;
    if (needs_gl && (!a->init_done || !a->projectm)) {
        snprintf(resp, sizeof(resp), "err not ready");
    } else if (strcmp(cmd, "next") == 0 || strcmp(cmd, "prev") == 0 || strcmp(cmd, "random") == 0) {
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
        request_quit(a);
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
    unlink(a->ctl_path);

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
        return false;
    }

    int pm_major = 0, pm_minor = 0, pm_patch = 0;
    projectm_get_version_components(&pm_major, &pm_minor, &pm_patch);
    log_info("projectM %d.%d.%d", pm_major, pm_minor, pm_patch);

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

    /* Keep projectM's window size in sync with the GL area so resizes are
     * picked up without a separate resize handler. */
    size_t pw = 0, ph = 0;
    projectm_get_window_size(a->projectm, &pw, &ph);
    int w, h;
    gl_area_buffer_size(a, &w, &h);
    if (w > 0 && h > 0 && ((size_t)w != pw || (size_t)h != ph))
        projectm_set_window_size(a->projectm, (size_t)w, (size_t)h);

    render_frame(a);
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
        const char *path = preset_playlist_next(&a->playlist);
        if (path)
            apply_preset_change(a, path);
        else
            log_warn("no presets loaded");
        return TRUE;
    }
    case GDK_KEY_p: {
        const char *path = preset_playlist_prev(&a->playlist);
        if (path)
            apply_preset_change(a, path);
        return TRUE;
    }
    case GDK_KEY_r: {
        unsigned seed = (unsigned)(monotonic_seconds() * 1000.0) ^ (unsigned)getpid();
        const char *path = preset_playlist_random(&a->playlist, seed);
        if (path)
            apply_preset_change(a, path);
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
    (void)c; (void)x; (void)y;
    touch_header((app *)user_data);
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

/* Render pacing + header auto-hide + control socket, all frame-synced by a
 * timeout at the monitor refresh interval. */
static gboolean on_tick(gpointer user_data)
{
    app *a = user_data;

    if (a->quit) {
        if (a->window)
            gtk_window_close(GTK_WINDOW(a->window));
        return G_SOURCE_REMOVE;
    }

    if (a->ctl_fd >= 0) {
        struct pollfd pfd = { .fd = a->ctl_fd, .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN))
            ctl_handle(a);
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
            gtk_widget_queue_draw(a->glarea);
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

static void show_preferences(app *a)
{
    AdwPreferencesDialog *dlg = ADW_PREFERENCES_DIALOG(adw_preferences_dialog_new());

    GtkWidget *page = adw_preferences_page_new();
    adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page), "General");

    GtkWidget *group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Interface");

    GtkWidget *row = adw_switch_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Auto-hide header bar");
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row),
                                "Fade the header bar out when idle");
    adw_switch_row_set_active(ADW_SWITCH_ROW(row), a->autohide);
    g_signal_connect(row, "notify::active", G_CALLBACK(on_autohide_toggled), a);

    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                             ADW_PREFERENCES_GROUP(group));

    GtkWidget *playback = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(playback), "Playback");

    GtkWidget *resume_row = adw_switch_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(resume_row),
                                  "Resume last preset");
    adw_action_row_set_subtitle(ADW_ACTION_ROW(resume_row),
                                "Start where you left off; when off, launch on a random preset");
    adw_switch_row_set_active(ADW_SWITCH_ROW(resume_row), a->config.resume_last);
    g_signal_connect(resume_row, "notify::active",
                     G_CALLBACK(on_resume_last_toggled), a);

    adw_preferences_group_add(ADW_PREFERENCES_GROUP(playback), resume_row);
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                             ADW_PREFERENCES_GROUP(playback));
    adw_preferences_dialog_add(dlg, ADW_PREFERENCES_PAGE(page));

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
    adw_about_dialog_set_version(dlg, "0.1.0");
    adw_about_dialog_set_developer_name(dlg, "bennyp");
    adw_about_dialog_set_comments(dlg,
        "A standalone MilkDrop-compatible music visualizer for Wayland, "
        "powered by projectM.");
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

/* Build a selection model over the playlist paths matching `query`. Each row
 * is a plain GObject carrying its path as data. Caller unrefs the result. */
static GtkSelectionModel *build_preset_selection(const char *query)
{
    app *a = g_app;
    GListStore *store = g_list_store_new(G_TYPE_OBJECT);

    for (size_t i = 0; i < a->playlist.paths.count; i++) {
        const char *path = a->playlist.paths.items[i];
        if (!preset_path_matches(path, query))
            continue;

        GObject *obj = g_object_new(G_TYPE_OBJECT, NULL);
        g_object_set_data_full(obj, "path", strdup(path), g_free);
        g_list_store_append(store, obj);
        g_object_unref(obj); /* the store keeps its own reference */
    }

    /* gtk_single_selection_new() takes ownership of the model (transfer full),
     * so the store must not be unreffed here. */
    GtkSingleSelection *sel =
        GTK_SINGLE_SELECTION(gtk_single_selection_new(G_LIST_MODEL(store)));
    return GTK_SELECTION_MODEL(sel);
}

static void browser_factory_setup(GtkSignalListItemFactory *factory,
                                  GtkListItem *item, gpointer user_data)
{
    (void)factory; (void)user_data;
    gtk_list_item_set_activatable(item, TRUE);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_margin_start(box, 12);
    gtk_widget_set_margin_end(box, 12);
    gtk_widget_set_margin_top(box, 6);
    gtk_widget_set_margin_bottom(box, 6);

    GtkWidget *name = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(name), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);

    GtkWidget *folder = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(folder), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(folder), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(folder, "dim-label");
    gtk_widget_add_css_class(folder, "caption");

    gtk_box_append(GTK_BOX(box), name);
    gtk_box_append(GTK_BOX(box), folder);

    g_object_set_data(G_OBJECT(item), "name-label", name);
    g_object_set_data(G_OBJECT(item), "folder-label", folder);

    gtk_list_item_set_child(item, box);
}

static void browser_factory_bind(GtkSignalListItemFactory *factory,
                                 GtkListItem *item, gpointer user_data)
{
    (void)factory; (void)user_data;
    GObject *preset_obj = gtk_list_item_get_item(item);
    if (!preset_obj)
        return;

    const char *path = g_object_get_data(preset_obj, "path");
    GtkWidget *name_label = g_object_get_data(G_OBJECT(item), "name-label");
    GtkWidget *folder_label = g_object_get_data(G_OBJECT(item), "folder-label");
    if (!path || !name_label || !folder_label)
        return;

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

    g_free(name);
    g_free(folder);
}

static void on_browser_search_changed(GtkSearchEntry *entry, gpointer user_data)
{
    GtkListView *list = GTK_LIST_VIEW(user_data);
    const char *query = gtk_editable_get_text(GTK_EDITABLE(entry));

    GtkSelectionModel *sel = build_preset_selection(query);
    gtk_list_view_set_model(list, sel);
    g_object_unref(sel);
}

static void on_browser_activate(GtkListView *list, guint position, gpointer user_data)
{
    AdwDialog *dialog = ADW_DIALOG(user_data);

    GtkSelectionModel *model = gtk_list_view_get_model(list);
    GObject *obj = g_list_model_get_object(G_LIST_MODEL(model), position); /* new ref */
    if (obj) {
        const char *path = g_object_get_data(obj, "path");
        if (path && g_app)
            apply_preset_change(g_app, path);
        g_object_unref(obj);
    }

    adw_dialog_close(dialog);
}

static void show_preset_browser(app *a)
{
    AdwDialog *dialog = ADW_DIALOG(adw_dialog_new());
    adw_dialog_set_title(dialog, "Presets");
    adw_dialog_set_content_width(dialog, 480);
    adw_dialog_set_content_height(dialog, 640);
    adw_dialog_set_follows_content_size(dialog, FALSE);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    GtkWidget *search = gtk_search_entry_new();
    gtk_widget_set_margin_start(search, 12);
    gtk_widget_set_margin_end(search, 12);
    gtk_widget_set_margin_top(search, 12);
    gtk_widget_set_margin_bottom(search, 12);

    GtkWidget *scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroller, TRUE);

    GtkSignalListItemFactory *factory =
        GTK_SIGNAL_LIST_ITEM_FACTORY(gtk_signal_list_item_factory_new());
    g_signal_connect(factory, "setup", G_CALLBACK(browser_factory_setup), NULL);
    g_signal_connect(factory, "bind", G_CALLBACK(browser_factory_bind), NULL);

    GtkSelectionModel *sel = build_preset_selection("");
    /* gtk_list_view_new() takes ownership of both the model and the factory
     * (transfer full), so neither is unreffed here. */
    GtkListView *list = GTK_LIST_VIEW(gtk_list_view_new(sel, GTK_LIST_ITEM_FACTORY(factory)));

    gtk_list_view_set_single_click_activate(list, FALSE);
    gtk_widget_set_vexpand(GTK_WIDGET(list), TRUE);
    gtk_widget_set_hexpand(GTK_WIDGET(list), TRUE);

    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), GTK_WIDGET(list));

    gtk_box_append(GTK_BOX(box), search);
    gtk_box_append(GTK_BOX(box), scroller);

    adw_dialog_set_child(dialog, box);

    g_signal_connect(search, "search-changed", G_CALLBACK(on_browser_search_changed), list);
    g_signal_connect(list, "activate", G_CALLBACK(on_browser_activate), dialog);

    adw_dialog_present(dialog, GTK_WIDGET(a->window));
}

static void on_browser_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    show_preset_browser((app *)user_data);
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

static const GActionEntry win_actions[] = {
    { .name = "preferences", .activate = on_action_preferences },
    { .name = "shortcuts", .activate = on_action_shortcuts },
    { .name = "about", .activate = on_action_about },
    { .name = "quit", .activate = on_action_quit },
};

/* ------------------------------------------------------------------------ */
/* Window construction                                                       */
/* ------------------------------------------------------------------------ */

static void load_css(app *a)
{
    GtkCssProvider *css = gtk_css_provider_new();
    static const char css_text[] =
        ".main-window { background-color: transparent; }\n"
        ".main-window .milkdrop-header { background-color: transparent; background-image: none; box-shadow: none; }\n";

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
    gtk_gl_area_set_required_version(GTK_GL_AREA(a->glarea), 3, 2);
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
    adw_header_bar_set_title_widget(ADW_HEADER_BAR(a->headerbar), a->title_label);

    adw_header_bar_pack_start(ADW_HEADER_BAR(a->headerbar), build_menu_button(a));

    GtkWidget *browser_button = gtk_button_new_from_icon_name("view-list-symbolic");
    gtk_widget_set_tooltip_text(browser_button, "Preset Browser");
    gtk_widget_add_css_class(browser_button, "flat");
    g_signal_connect(browser_button, "clicked", G_CALLBACK(on_browser_clicked), a);
    adw_header_bar_pack_end(ADW_HEADER_BAR(a->headerbar), browser_button);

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

    build_ui(a);

    a->autohide = a->config.autohide;
    a->header_visible = true;
    a->last_interaction = monotonic_seconds();

    a->xfade_test = getenv("MILKDROP_XFADE_TEST") != NULL;
    if (a->xfade_test)
        log_info("xfade-test mode: auto preset change + brightness sampling");

    a->sample = getenv("MILKDROP_SAMPLE") != NULL;
    if (a->sample)
        log_info("sample mode: logging frame brightness every 0.5s");

    /* Audio. */
    if (!audio_capture_start(&a->audio,
                             a->config.sink_override[0] ? a->config.sink_override : NULL)) {
        log_warn("audio capture unavailable; running without input");
    }

    /* Control socket. */
    a->ctl_fd = ctl_create(a);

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
    a->ctl_fd = -1;

    /* PipeWire must be initialized before any of its API is used. */
    pw_init(&argc, &argv);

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
     * them. Audio and the control socket are ours to clean up. */
    if (a->tick_source) {
        g_source_remove(a->tick_source);
        a->tick_source = 0;
    }
    ctl_destroy(a);
    audio_capture_stop(&a->audio);

    preset_playlist_free(&a->playlist);
    str_list_free(&a->config.preset_dirs);
    str_list_free(&a->config.texture_dirs);

    g_object_unref(gtk_app);
    pw_deinit();

    g_app = NULL;
    return status;
}