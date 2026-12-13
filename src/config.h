#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "util.h"

/* Plain key=value config in ~/.config/milkdrop/config.
 *
 * Deliberately minimal: no session restore, no validation beyond ranges.
 * Unknown keys are ignored so old config files keep working. */

typedef enum {
    SCALING_FIT,        /* Scale to fill the window, preserving aspect. */
    SCALING_FILL,       /* Stretch to fill, ignoring aspect. */
    SCALING_INTEGER,    /* Largest integer multiple that fits. */
} scaling_mode;

typedef struct {
    str_list preset_dirs;   /* Directories to scan for presets. */
    str_list texture_dirs;  /* Directories searched for preset textures. */
    scaling_mode scaling;
    int mesh_size;          /* 0 == projectM default. */
    float beat_sensitivity; /* Passed to projectm_set_beat_sensitivity. */
    double preset_duration; /* Auto-advance interval in seconds; only
                               meaningful when auto_advance is on. */
    bool auto_advance;      /* Switch presets on a timer; opt-in. */
    char sink_override[128];/* PipeWire node name prefix, "" for default. */
    bool fullscreen;        /* Start fullscreen. */
    bool autohide;          /* Auto-hide the header bar when idle. */
    bool resume_last;       /* Resume the last preset on launch; false = random. */

    /* Visualizer settings, all defaulting to projectM's own defaults so
     * behaviour is unchanged unless the user tweaks them. */
    bool hard_cuts;             /* Beat-triggered instant preset switches. */
    double hard_cut_duration;   /* Min seconds between hard cuts. */
    float hard_cut_sensitivity; /* Beat volume delta that triggers one. */
    bool aspect_correction;     /* Correct for non-square pixels. */
    bool preset_start_clean;    /* Start presets on a blank canvas. */
    int fps;                    /* Frame cap; 0 = unlimited. */
    float texel_offset_x;       /* Texture sampling offset, in texels. */
    float texel_offset_y;
    float easter_egg;           /* Waveform spread sigma; must be > 0. */
    bool mouse_events;          /* Forward pointer to projectM touch API. */
} milkdrop_config;

/* Load config from `path`. Missing file is not an error: defaults are
 * applied. Returns false only on a malformed file. */
bool config_load(milkdrop_config *cfg, const char *path);

/* Apply built-in defaults. Called by config_load before parsing. */
void config_set_defaults(milkdrop_config *cfg);

/* Update or append a single key=value in the config file at `path`, leaving
 * every other line (comments, unknown keys, ordering) untouched. Creates the
 * file and its parent directory when they do not exist yet. Used to persist
 * settings changed at runtime (e.g. the auto-hide toggle). */
bool config_set_value(const char *path, const char *key, const char *value);