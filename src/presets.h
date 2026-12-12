#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "util.h"

/* Preset playlist.
 *
 * Scans the configured directories recursively at startup and keeps the
 * result in memory. MilkDrop presets are plain text (.milk, plus the
 * projectM-native .mly and .fse presets), so there is no parsing here: the
 * paths are handed straight to projectm_load_preset_file(). */

typedef struct {
    str_list paths;      /* Absolute paths, in scan order. */
    str_list shuffled;   /* The same paths in shuffled order. */
    size_t index;        /* Position in `shuffled`. */
    bool use_shuffle;
    char current[4096];  /* Path of the preset currently loaded. */
} preset_playlist;

/* Scan `dirs` (each may contain "~") recursively for preset files and fill
 * the playlist. Returns the number of presets found. */
size_t preset_playlist_scan(preset_playlist *playlist, const str_list *dirs);

void preset_playlist_free(preset_playlist *playlist);

/* Advance to the next preset. Wraps around. Returns the new path, or NULL
 * when the playlist is empty. */
const char *preset_playlist_next(preset_playlist *playlist);

/* Step back to the previous preset. */
const char *preset_playlist_prev(preset_playlist *playlist);

/* Pick a pseudo-random preset other than the current one. */
const char *preset_playlist_random(preset_playlist *playlist, unsigned seed);

/* Reset the shuffle order and pick the first entry. */
const char *preset_playlist_first(preset_playlist *playlist, unsigned seed);

/* Point the playlist at `path` if it is present (sets index + current).
 * Returns the path on success, NULL if it is not in the playlist. Shuffle
 * first if a random order is wanted. */
const char *preset_playlist_set(preset_playlist *playlist, const char *path);

/* True if `path` looks like a MilkDrop/projectM preset by extension. */
bool preset_has_preset_extension(const char *name);