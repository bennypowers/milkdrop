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
    int fps_cap;            /* 0 == uncapped, driven by frame callbacks. */
    int mesh_size;          /* 0 == projectM default. */
    float beat_sensitivity; /* Passed to projectm_set_beat_sensitivity. */
    double preset_duration; /* Auto-advance interval in seconds; 0 disables. */
    char sink_override[128];/* PipeWire node name prefix, "" for default. */
    bool idle_inhibit;      /* Hold an idle inhibitor while audio plays. */
    bool fullscreen;        /* Start fullscreen. */
    bool autohide;          /* Auto-hide the header bar when idle. */
    bool resume_last;       /* Resume the last preset on launch; false = random. */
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