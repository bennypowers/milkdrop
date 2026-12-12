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

/* Per-call render budget while generating: a preset's synthetic song is
 * rendered across several thumb_gen_frame calls (each chunk ~1ms) so the
 * main loop never blocks on a whole song - typing in the browser would
 * otherwise stall the UI on every request. */
#define GENERATE_BUDGET_SECONDS 0.005

/* Cache budget: evict by access time down to the low watermark once the
 * high watermark is crossed. At ~30-90KB per PNG the high watermark bounds
 * the cache at roughly 30-90MB. */
#define CACHE_HIGH_WATERMARK 1000
#define CACHE_LOW_WATERMARK 800

/* Requests we are willing to hold; scrolling faster than generation just
 * drops the excess (they get re-requested when visible again). */
#define MAX_PENDING 256

/* Synthetic-audio length fed before rendering a thumbnail, so presets that
 * react to beats show a representative frame instead of frame zero. The
 * capture point (and the "song" itself) varies per preset; see
 * synth_song(). */
#define SYNTH_MIN_SECONDS 4.0
#define SYNTH_MAX_SECONDS 8.0
#define SYNTH_FPS 30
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

    /* Incremental generation state: the current preset's song is rendered
     * across several thumb_gen_frame calls; all NULL when idle. */
    char *current;
    float *song;
    size_t song_frames;
    size_t song_off;
    double song_time;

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

/* Cache key: sha256 of "version|path|mtime|size". Editing or moving the
 * preset changes the key, so stale images regenerate under a new name.
 * The version prefix invalidates entries produced by older generators
 * (v1/v2: striped by a pixbuf rowstride bug in save_png). */
static char *cache_path_for(thumb_gen *g, const char *preset_path)
{
    struct stat st;
    if (stat(preset_path, &st) != 0)
        return NULL;

    char *meta = g_strdup_printf("v3|%s|%lld|%lld", preset_path,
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

/* Small deterministic PRNG (splitmix64): each preset gets its own "song"
 * (tempo, key, drum pattern, capture point), so thumbnails differ per
 * preset while staying stable for a given one. */
typedef struct {
    uint64_t state;
} thumb_rng;

static uint64_t thumb_rng_next(thumb_rng *r)
{
    uint64_t z = (r->state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static double thumb_rng_unit(thumb_rng *r)
{
    return (double)(thumb_rng_next(r) >> 11) * (1.0 / 9007199254740992.0);
}

/* FNV-1a over the path: stable across runs and processes. */
static uint64_t seed_from_path(const char *path)
{
    uint64_t h = 1469598103934665603ULL;
    for (const char *p = path; *p; p++) {
        h ^= (unsigned char)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

/* A short band-limited "song": kick, backbeat snare and hat ticks (sine
 * bursts, not white noise - presets that analyse the waveform alias pure
 * noise into vertical fringes), a sustained bass, and a detuned pad.
 * Filled into `buf` (frames * 2 floats, stereo-interleaved). */
static void synth_song(float *buf, size_t frames, uint64_t seed)
{
    thumb_rng r = { seed ? seed : 1 };
    const double bpm = 75.0 + thumb_rng_unit(&r) * 65.0;
    const double beat = 60.0 / bpm;
    const double bass_f = 45.0 + thumb_rng_unit(&r) * 35.0;
    const int kick_pat = (int)(thumb_rng_next(&r) % 3);
    const double pad_base = 110.0 + thumb_rng_unit(&r) * 110.0;
    static const double pad_mult[4] = { 1.0, 1.2, 1.5, 1.8 };

    for (size_t i = 0; i < frames; i++) {
        const double t = (double)i / SYNTH_RATE;
        const double beat_idx = floor(t / beat);
        const double pos = t - beat_idx * beat;

        double kick = 0.0;
        const int kick_on = kick_pat == 0 ? 1
                          : kick_pat == 1 ? ((int)beat_idx % 2 == 0)
                          : ((int)beat_idx % 4 == 0 ||
                             ((int)beat_idx % 4 == 2 && fmod(t, beat) > beat * 0.5));
        if (kick_on)
            kick = exp(-pos * 9.0) *
                   sin(2.0 * M_PI * (40.0 * pos + 60.0 * pos * exp(-pos * 6.0)));

        double snare = 0.0;
        if ((int)beat_idx % 2 == 1)
            snare = 0.30 * (sin(2.0 * M_PI * 1800.0 * pos) +
                            0.6 * sin(2.0 * M_PI * 3200.0 * pos)) *
                    exp(-pos * 20.0);

        const double hp = fmod(t, beat * 0.5);
        const double hat = 0.10 * sin(2.0 * M_PI * 6000.0 * hp) * exp(-hp * 60.0);

        const double bass = 0.32 * sin(2.0 * M_PI * bass_f * t) *
                            (0.75 + 0.25 * sin(2.0 * M_PI * t / (beat * 8.0)));

        const int chord = (int)(beat_idx / 8) % 4;
        const double f = pad_base * pad_mult[chord];
        const double vib = 1.0 + 0.004 * sin(2.0 * M_PI * 0.35 * t);
        const double pad = 0.10 * (sin(2.0 * M_PI * f * vib * t) +
                                   0.7 * sin(2.0 * M_PI * f * 1.005 * t) +
                                   0.5 * sin(2.0 * M_PI * f * 2.0 * t));

        const float v = (float)(tanh(kick + snare + hat + bass + pad) * 0.9);
        buf[i * 2 + 0] = v;
        buf[i * 2 + 1] = v;
    }
}

/* Capture point for a preset: 4..8 s into its song, seeded by the path. */
static double synth_capture_seconds(uint64_t seed)
{
    return SYNTH_MIN_SECONDS + (double)(seed % (uint64_t)(SYNTH_MAX_SECONDS - SYNTH_MIN_SECONDS + 1));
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
    /* Two pixbuf quirks, both learned the hard way:
     *  - projectM's output alpha is unused (the colors live in RGB with
     *    a=0), so take the RGB bytes as-is;
     *  - its PNG writer packs RGB pixbufs at 3 bytes/pixel and ignores a
     *    4-byte rowstride, so handing it the RGBA readback verbatim
     *    stripes the image into phase-cycled rainbow lines.
     * Unpack to packed RGB here and the pixbuf takes ownership as before. */
    unsigned char *rgb = g_malloc(w * h * 3);
    for (size_t i = 0; i < w * h; i++) {
        rgb[i * 3 + 0] = rgba[i * 4 + 0];
        rgb[i * 3 + 1] = rgba[i * 4 + 1];
        rgb[i * 3 + 2] = rgba[i * 4 + 2];
    }

    GdkPixbuf *pb = gdk_pixbuf_new_from_data(
        rgb, GDK_COLORSPACE_RGB, FALSE, 8,
        (int)w, (int)h, (int)(w * 3), pixbuf_free_cb, NULL);
    if (!pb) {
        g_free(rgb);
        return false;
    }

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
    if (g->current)
        g_hash_table_add(g->failed, g_strdup(g->current));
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

static void continue_generate(thumb_gen *g);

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
    g->current = g_strdup(preset_path);
    projectm_set_window_size(g->projectm, THUMB_WIDTH, THUMB_HEIGHT);
    projectm_load_preset_file(g->projectm, preset_path, false);

    /* Render a preset-seeded "song" from the top at SYNTH_FPS and keep the
     * last frame, so beat-reactive layers show a representative state
     * instead of frame zero. Every frame clears the target first: that is
     * projectM's contract (its own test UI clears before each render), and
     * without it frames accumulate on top of each other in the reused FBO.
     * The song is rendered incrementally by continue_generate() so the main
     * loop stays responsive. */
    const uint64_t seed = seed_from_path(preset_path);
    const double capture = synth_capture_seconds(seed);
    g->song_frames = (size_t)(capture * SYNTH_RATE);
    g->song_off = 0;
    g->song_time = 0.0;
    g->song = g_malloc(g->song_frames * 2 * sizeof(float));
    if (!g->song) {
        log_warn("thumb: out of memory building the synthetic song");
        g_free(cache);
        g_free(g->current);
        g->current = NULL;
        return;
    }
    synth_song(g->song, g->song_frames, seed);
    g_free(cache);

    continue_generate(g);
}

/* Render the current preset's song chunk by chunk, at most
 * GENERATE_BUDGET_SECONDS of GL work per call; when the song is exhausted,
 * capture, save and notify. */
static void continue_generate(thumb_gen *g)
{
    const size_t chunk = SYNTH_RATE / SYNTH_FPS;
    const double t0 = monotonic_seconds();

    while (g->song_off < g->song_frames &&
           monotonic_seconds() - t0 < GENERATE_BUDGET_SECONDS) {
        const size_t n = g->song_frames - g->song_off < chunk
                             ? g->song_frames - g->song_off
                             : chunk;
        projectm_pcm_add_float(g->projectm, g->song + g->song_off * 2,
                               (unsigned)n, PROJECTM_STEREO);
        g->song_time += (double)n / SYNTH_RATE;
        g->song_off += n;
        projectm_set_frame_time(g->projectm, g->song_time);

        p_glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
        p_glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        p_glClear(GL_COLOR_BUFFER_BIT);
        projectm_opengl_render_frame_fbo(g->projectm, g->fbo);
    }

    if (g->song_off < g->song_frames)
        return; /* resume on a later frame */

    /* Done: capture the last frame and save it. */
    char *cache = cache_path_for(g, g->current);
    p_glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);

    unsigned char *rgba = g_malloc((size_t)THUMB_WIDTH * THUMB_HEIGHT * 4);
    p_glReadPixels(0, 0, THUMB_WIDTH, THUMB_HEIGHT, GL_RGBA,
                   GL_UNSIGNED_BYTE, rgba);

    /* Leave GL state where the render loop expects it. */
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    p_glBindTexture(GL_TEXTURE_2D, 0);

    bool saved = cache && save_png(rgba, THUMB_WIDTH, THUMB_HEIGHT, cache);
    log_debug("thumb: saved=%d -> %s", (int)saved, cache ? cache : "?");
    if (saved) {
        g->cache_count++;
        evict_if_needed(g);
        if (g->on_generated)
            g->on_generated(g->current, g->cb_data);
    }

    g_free(rgba);
    free(cache);
    g_free(g->song);
    g->song = NULL;
    g_free(g->current);
    g->current = NULL;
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
    g_free(g->current);
    g_free(g->song);
    free(g->cache_dir);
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
    if (!g)
        return;

    /* An in-flight generation gets first claim on the budget. */
    if (g->current) {
        continue_generate(g);
        return;
    }

    if (g_queue_is_empty(g->pending))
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