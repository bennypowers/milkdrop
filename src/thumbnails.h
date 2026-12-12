#pragma once

#include <stdbool.h>
#include <stddef.h>

/* Lazy preset thumbnail generation.
 *
 * A second, small projectM instance renders each requested preset into a
 * 320x180 framebuffer while fed a per-preset seeded synthetic song (see
 * synth_song in thumbnails.c), and the last frame is saved as a PNG in
 * ~/.cache/milkdrop/thumbnails. Generation is strictly lazy: the browser
 * enqueues what is on screen, and the render loop spends a small per-frame
 * budget on it - a preset's song is rendered across several frames so the
 * live visualizer (and typing in the browser) never blocks on a whole
 * generation.
 *
 * All functions must be called from the main thread; the generate step from
 * the render callback (needs a current GL context). */

typedef struct thumb_gen thumb_gen;

/* Create/destroy the generator. `texture_dirs` is a NULL-terminated array
 * of preset texture search paths (borrowed). Creating the GL side is lazy
 * and happens on the first generate, inside a current context. */
thumb_gen *thumb_gen_new(const char **texture_dirs);
void thumb_gen_free(thumb_gen *g);

/* Cache file for `preset_path`, or NULL when no valid cache entry exists.
 * Validity is path+mtime+size, so an edited preset regenerates. */
char *thumb_gen_cache_path(thumb_gen *g, const char *preset_path);

/* Queue `preset_path` for generation (no-ops when cached, queued, failed,
 * or the queue is full). */
void thumb_gen_request(thumb_gen *g, const char *preset_path);

/* Called once per render frame. Spends the time-based budget: at most one
 * thumbnail per short interval. Safe to call before any requests. */
void thumb_gen_frame(thumb_gen *g);

/* Notified (same thread, inside thumb_gen_frame) after a preset's cache
 * file lands, so the browser can update already-bound cells. */
typedef void (*thumb_gen_callback)(const char *preset_path, void *user_data);
void thumb_gen_set_callback(thumb_gen *g, thumb_gen_callback cb,
                            void *user_data);

/* Number of cache entries; for diagnostics. */
size_t thumb_gen_cache_count(thumb_gen *g);