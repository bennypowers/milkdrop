#define _GNU_SOURCE
#include "thumbnails.h"
#include "gloader.h"
#include "util.h"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib.h>
#include <projectM-4/projectM.h>

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define THUMB_WIDTH 320
#define THUMB_HEIGHT 180

/* Minimum spacing between thumbnail generations, in seconds. Time-based,
 * not frame-count-based: the compositor throttles an unfocused window to
 * ~1fps, and a per-N-frames budget would crawl at that rate. Shader
 * compilation (~20-40ms) is the real cost; this spacing keeps it from
 * stacking up within a frame burst. */
#define GENERATE_INTERVAL 0.15

/* Cache budget: evict by access time down to the low watermark once the
 * high watermark is crossed. At ~30-90KB per PNG the high watermark bounds
 * the cache at roughly 30-90MB. */
#define CACHE_HIGH_WATERMARK 1000
#define CACHE_LOW_WATERMARK 800

/* Requests we are willing to hold; scrolling faster than generation just
 * drops the excess (they get re-requested when visible again). */
#define MAX_PENDING 256

/* Synthetic-audio length fed before rendering a thumbnail, so presets that
 * react to beats show a representative frame instead of frame zero. */
#define SYNTH_SECONDS 8.0
#define SYNTH_RATE 48000

struct thumb_gen {
    char *cache_dir;

    const char **texture_dirs;  /* borrowed, NULL-terminated */
    size_t texture_dirs_count;

    projectm_handle projectm;
    GLuint fbo;
    GLuint texture;
    bool gl_ready;

    GQueue *pending;        /* char* paths, FIFO */
    GHashTable *queued;     /* path -> TRUE, membership for pending */
    GHashTable *failed;     /* path -> TRUE, in-memory only */
    char *loading;          /* path currently being generated */

    thumb_gen_callback on_generated;
    void *cb_data;

    double last_generate;   /* monotonic seconds of the last generation */

    size_t cache_count;     /* cached since last rescan */
};

/* ------------------------------------------------------------------ */
/* Cache paths                                                         */
/* ------------------------------------------------------------------ */

static char *cache_dir_path(void)
{
    const char *base = getenv("XDG_CACHE_HOME");
    char fallback[512];
    if (!base || !*base) {
        const char *home = getenv("HOME");
        if (!home || !*home)
            home = "~";
        snprintf(fallback, sizeof(fallback), "%s/.cache", home);
        base = fallback;
    }

    char *expanded = expand_tilde(base);
    if (!expanded)
        return NULL;

    char *dir = path_join(expanded, "milkdrop/thumbnails");
    free(expanded);
    return dir;
}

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

/* Cache key: sha256 of "path|mtime|size". Editing or moving the preset
 * changes the key, so stale images regenerate under a new name. */
static char *cache_path_for(thumb_gen *g, const char *preset_path)
{
    struct stat st;
    if (stat(preset_path, &st) != 0)
        return NULL;

    char *meta = g_strdup_printf("%s|%lld|%lld", preset_path,
                                 (long long)st.st_mtime, (long long)st.st_size);
    GChecksum *cs = g_checksum_new(G_CHECKSUM_SHA256);
    g_checksum_update(cs, (const guchar *)meta, strlen(meta));
    const char *hash = g_checksum_get_string(cs);
    char *dup = g_strdup(hash);
    g_checksum_free(cs);
    g_free(meta);

    char *path = g_strdup_printf("%s/%s.png", g->cache_dir, dup);
    g_free(dup);
    return path;
}

/* ------------------------------------------------------------------ */
/* LRU eviction                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char *name;
    time_t mtime;
} cache_entry;

static int entry_cmp(const void *a, const void *b)
{
    const cache_entry *ea = a, *eb = b;
    return (ea->mtime > eb->mtime) - (ea->mtime < eb->mtime);
}

static void evict_if_needed(thumb_gen *g)
{
    if (g->cache_count < CACHE_HIGH_WATERMARK)
        return;

    GDir *dir = g_dir_open(g->cache_dir, 0, NULL);
    if (!dir)
        return;

    cache_entry *entries = NULL;
    size_t n = 0, cap = 0;

    const char *name;
    while ((name = g_dir_read_name(dir)) != NULL) {
        if (!g_str_has_suffix(name, ".png"))
            continue;

        char *full = g_build_filename(g->cache_dir, name, NULL);
        struct stat st;
        time_t mtime = 0;
        if (stat(full, &st) == 0)
            mtime = st.st_mtime; /* creation order: atime is meaningless on
                                  * relatime/noatime mounts */
        g_free(full);

        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            entries = g_renew(cache_entry, entries, cap);
        }
        entries[n].name = g_strdup(name);
        entries[n].mtime = mtime;
        n++;
    }
    g_dir_close(dir);

    if (n > CACHE_LOW_WATERMARK) {
        qsort(entries, n, sizeof(*entries), entry_cmp);
        for (size_t i = 0; i + CACHE_LOW_WATERMARK < n; i++) {
            char *full = g_build_filename(g->cache_dir, entries[i].name, NULL);
            if (unlink(full) == 0)
                g->cache_count--;
            g_free(full);
        }
    }

    for (size_t i = 0; i < n; i++)
        g_free(entries[i].name);
    g_free(entries);
}

/* ------------------------------------------------------------------ */
/* Synthetic audio                                                     */
/* ------------------------------------------------------------------ */

/* A decaying pulse train with a bass tone: enough structure for beat
 * detection and motion in the preset to produce a lively frame. Built once
 * per process (identical content every time) and freed with the module. */
static float *synth_buf = NULL;
static size_t synth_frames = 0;

static float *synth_audio(void)
{
    if (synth_buf)
        return synth_buf;

    size_t frames = (size_t)(SYNTH_SECONDS * SYNTH_RATE);
    float *buf = g_malloc0(frames * 2 * sizeof(float));
    if (!buf)
        return NULL;

    const double beat_period = 0.5; /* 120 BPM */
    for (size_t i = 0; i < frames; i++) {
        double t = (double)i / SYNTH_RATE;
        double frac = fmod(t, beat_period) / beat_period;
        double beat = exp(-frac * 8.0);
        double bass = 0.6 * sin(2.0 * M_PI * 55.0 * t)
                    + 0.3 * sin(2.0 * M_PI * 220.0 * t);
        float v = (float)(beat * bass * 0.8);
        buf[i * 2 + 0] = v;
        buf[i * 2 + 1] = v;
    }

    synth_buf = buf;
    synth_frames = frames;
    return buf;
}

static void feed_synth_audio(thumb_gen *g)
{
    float *buf = synth_audio();
    if (!buf)
        return;

    size_t chunk = 4800;
    for (size_t off = 0; off < synth_frames; off += chunk) {
        size_t n = synth_frames - off < chunk ? synth_frames - off : chunk;
        projectm_pcm_add_float(g->projectm, buf + off * 2, (unsigned)n,
                               PROJECTM_STEREO);
    }
    /* buf is the process-wide cache; freed in thumb_gen_free. */
}

/* ------------------------------------------------------------------ */
/* PNG saving                                                          */
/* ------------------------------------------------------------------ */

static void pixbuf_free_cb(guchar *data, gpointer user_data)
{
    (void)user_data;
    g_free(data);
}

static bool save_png(const unsigned char *rgba, size_t w, size_t h,
                     const char *path)
{
    /* The pixbuf takes ownership of `data` and frees it through the destroy
     * notify, so hand it a copy and keep `rgba` ours to free. */
    GdkPixbuf *pb = gdk_pixbuf_new_from_data(
        g_memdup2(rgba, w * h * 4), GDK_COLORSPACE_RGB, FALSE, 8,
        (int)w, (int)h, (int)(w * 4), pixbuf_free_cb, NULL);
    if (!pb)
        return false;

    /* Write next to the target and rename, so a crash never leaves a
     * half-written cache entry that would read as valid. */
    char *tmp = g_strdup_printf("%s.tmp", path);
    bool ok = gdk_pixbuf_save(pb, tmp, "png", NULL, NULL) && rename(tmp, path) == 0;
    unlink(tmp);
    g_free(tmp);

    g_object_unref(pb);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Failure callback                                                    */
/* ------------------------------------------------------------------ */

static void on_preset_failed(const char *filename, const char *message,
                             void *user_data)
{
    (void)filename;
    thumb_gen *g = user_data;
    log_debug("thumb: preset failed: %s", message ? message : "?");
    if (g->loading)
        g_hash_table_add(g->failed, g_strdup(g->loading));
}

/* ------------------------------------------------------------------ */
/* GL setup (lazy, needs a current context)                            */
/* ------------------------------------------------------------------ */

static bool ensure_gl(thumb_gen *g)
{
    if (g->gl_ready)
        return true;

    g->projectm = projectm_create_with_opengl_load_proc(gl_resolver_load_proc, NULL);
    if (!g->projectm) {
        log_warn("thumb: could not create the thumbnail projectM instance");
        return false;
    }

    projectm_set_log_level(PROJECTM_LOG_LEVEL_WARN, true);
    projectm_set_window_size(g->projectm, THUMB_WIDTH, THUMB_HEIGHT);
    projectm_set_preset_duration(g->projectm, 0.0);

    if (g->texture_dirs_count > 0)
        projectm_set_texture_search_paths(g->projectm, g->texture_dirs,
                                          g->texture_dirs_count);

    projectm_set_preset_switch_failed_event_callback(g->projectm,
                                                     on_preset_failed, g);

    p_glGenFramebuffers(1, &g->fbo);
    p_glGenTextures(1, &g->texture);
    if (!g->fbo || !g->texture) {
        log_warn("thumb: could not generate GL objects");
        return false;
    }

    p_glBindTexture(GL_TEXTURE_2D, g->texture);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, THUMB_WIDTH, THUMB_HEIGHT, 0,
                   GL_RGBA, GL_UNSIGNED_BYTE, NULL);

    p_glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_TEXTURE_2D, g->texture, 0);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);

    g->gl_ready = true;
    return true;
}

/* ------------------------------------------------------------------ */
/* Generation                                                          */
/* ------------------------------------------------------------------ */

static void generate_one(thumb_gen *g, const char *preset_path)
{
    char *cache = cache_path_for(g, preset_path);
    if (!cache)
        return;

    if (g_file_test(cache, G_FILE_TEST_EXISTS)) {
        g_free(cache);
        return;
    }

    if (!ensure_gl(g)) {
        g_free(cache);
        return;
    }

    log_debug("thumb: generating %s", preset_path);
    g->loading = (char *)preset_path;
    projectm_set_window_size(g->projectm, THUMB_WIDTH, THUMB_HEIGHT);
    projectm_load_preset_file(g->projectm, preset_path, false);

    /* Fixed point in time with synthetic beat history: the same preset
     * always produces the same frame. */
    feed_synth_audio(g);
    projectm_set_frame_time(g->projectm, SYNTH_SECONDS);

    p_glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    projectm_opengl_render_frame_fbo(g->projectm, g->fbo);

    unsigned char *rgba = g_malloc((size_t)THUMB_WIDTH * THUMB_HEIGHT * 4);
    p_glReadPixels(0, 0, THUMB_WIDTH, THUMB_HEIGHT, GL_RGBA,
                   GL_UNSIGNED_BYTE, rgba);

    /* Leave GL state where the render loop expects it. */
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    p_glBindTexture(GL_TEXTURE_2D, 0);

    bool saved = save_png(rgba, THUMB_WIDTH, THUMB_HEIGHT, cache);
    log_debug("thumb: saved=%d -> %s", (int)saved, cache);
    if (saved) {
        g->cache_count++;
        evict_if_needed(g);
        if (g->on_generated)
            g->on_generated(preset_path, g->cb_data);
    }

    g_free(rgba);
    g->loading = NULL;
    g_free(cache);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

thumb_gen *thumb_gen_new(const char **texture_dirs)
{
    thumb_gen *g = g_new0(thumb_gen, 1);

    g->cache_dir = cache_dir_path();
    if (!g->cache_dir || !mkdir_p(g->cache_dir)) {
        log_warn("thumb: cannot use cache directory");
        free(g->cache_dir);
        g_free(g);
        return NULL;
    }

    g->pending = g_queue_new();
    g->queued = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g->failed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    if (texture_dirs) {
        size_t n = 0;
        while (texture_dirs[n])
            n++;
        g->texture_dirs = (const char **)texture_dirs;
        g->texture_dirs_count = n;
    }

    return g;
}

void thumb_gen_free(thumb_gen *g)
{
    if (!g)
        return;

    /* No projectm_destroy(): by teardown time the GL context is gone, and
     * destroying the instance would issue GL deletes against nothing — the
     * same contract main.c applies to its own instance. The driver reclaims
     * everything on process exit. */

    g_queue_free_full(g->pending, g_free);
    g_hash_table_destroy(g->queued);
    g_hash_table_destroy(g->failed);
    g_free(g->loading);
    free(g->cache_dir);
    g_free(synth_buf);
    synth_buf = NULL;
    g_free(g);
}

char *thumb_gen_cache_path(thumb_gen *g, const char *preset_path)
{
    char *cache = cache_path_for(g, preset_path);
    if (!cache)
        return NULL;

    if (!g_file_test(cache, G_FILE_TEST_EXISTS)) {
        g_free(cache);
        return NULL;
    }
    return cache;
}

void thumb_gen_request(thumb_gen *g, const char *preset_path)
{
    if (!g || !preset_path || !*preset_path)
        return;

    if (g_hash_table_contains(g->queued, preset_path))
        return;
    if (g_hash_table_contains(g->failed, preset_path))
        return;

    char *cache = cache_path_for(g, preset_path);
    if (cache && g_file_test(cache, G_FILE_TEST_EXISTS)) {
        g_free(cache);
        return;
    }
    g_free(cache);

    if (g_queue_get_length(g->pending) >= MAX_PENDING)
        return;

    g_queue_push_tail(g->pending, g_strdup(preset_path));
    g_hash_table_add(g->queued, g_strdup(preset_path));
}

void thumb_gen_frame(thumb_gen *g)
{
    if (!g || g_queue_is_empty(g->pending))
        return;

    double now = monotonic_seconds();
    if (g->last_generate != 0.0 && now - g->last_generate < GENERATE_INTERVAL)
        return;
    g->last_generate = now;

    char *path = g_queue_pop_head(g->pending);
    if (!path)
        return;

    g_hash_table_remove(g->queued, path);
    generate_one(g, path);
    g_free(path);
}

void thumb_gen_set_callback(thumb_gen *g, thumb_gen_callback cb,
                            void *user_data)
{
    if (!g)
        return;
    g->on_generated = cb;
    g->cb_data = user_data;
}

size_t thumb_gen_cache_count(thumb_gen *g)
{
    return g ? g->cache_count : 0;
}