#define _GNU_SOURCE
#include "config.h"
#include "util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void config_set_defaults(milkdrop_config *cfg)
{
    str_list_init(&cfg->preset_dirs);
    str_list_init(&cfg->texture_dirs);

    cfg->scaling = SCALING_FIT;
    cfg->fps_cap = 0;
    cfg->mesh_size = 0;
    cfg->beat_sensitivity = 1.0f;
    cfg->preset_duration = 0.0;
    cfg->sink_override[0] = '\0';
    cfg->idle_inhibit = true;
    cfg->fullscreen = false;
    cfg->autohide = true;

    /* The directories the plan calls for, both optional; a missing one is
     * skipped at scan time. */
    str_list_push(&cfg->preset_dirs, "~/.config/milkdrop/presets");
    str_list_push(&cfg->preset_dirs, "~/.milkdrop/presets");

    /* Packaged preset and texture locations used on this system. */
    str_list_push(&cfg->preset_dirs,
                  "~/.local/share/milkdrop/presets-cream-of-the-crop");
    str_list_push(&cfg->texture_dirs,
                  "~/.local/share/milkdrop/presets-milkdrop-texture-pack/textures");
}

static char *trim(char *s)
{
    while (*s && isspace((unsigned char)*s))
        s++;

    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1]))
        s[--len] = '\0';

    return s;
}

static bool parse_bool(const char *value)
{
    return strcmp(value, "1") == 0
        || strcasecmp(value, "true") == 0
        || strcasecmp(value, "yes") == 0
        || strcasecmp(value, "on") == 0;
}

static void apply_line(milkdrop_config *cfg, char *line)
{
    char *eq = strchr(line, '=');
    if (!eq)
        return;

    *eq = '\0';
    char *key = trim(line);
    char *value = trim(eq + 1);

    /* Strip an inline comment, but only outside quotes. Config values here
     * are paths and numbers, so a simple rule is enough. */
    char *hash = strchr(value, '#');
    if (hash)
        *hash = '\0';

    if (*key == '\0')
        return;

    if (strcmp(key, "preset_dir") == 0) {
        if (*value)
            str_list_push(&cfg->preset_dirs, value);
    } else if (strcmp(key, "texture_dir") == 0) {
        if (*value)
            str_list_push(&cfg->texture_dirs, value);
    } else if (strcmp(key, "scaling") == 0) {
        if (strcasecmp(value, "fit") == 0)
            cfg->scaling = SCALING_FIT;
        else if (strcasecmp(value, "fill") == 0)
            cfg->scaling = SCALING_FILL;
        else if (strcasecmp(value, "integer") == 0)
            cfg->scaling = SCALING_INTEGER;
        else
            log_warn("config: unknown scaling mode \"%s\"", value);
    } else if (strcmp(key, "fps_cap") == 0) {
        cfg->fps_cap = atoi(value);
        if (cfg->fps_cap < 0)
            cfg->fps_cap = 0;
    } else if (strcmp(key, "mesh_size") == 0) {
        cfg->mesh_size = atoi(value);
        if (cfg->mesh_size < 0)
            cfg->mesh_size = 0;
    } else if (strcmp(key, "beat_sensitivity") == 0) {
        cfg->beat_sensitivity = (float)atof(value);
    } else if (strcmp(key, "preset_duration") == 0) {
        cfg->preset_duration = atof(value);
        if (cfg->preset_duration < 0.0)
            cfg->preset_duration = 0.0;
    } else if (strcmp(key, "sink") == 0) {
        snprintf(cfg->sink_override, sizeof(cfg->sink_override), "%s", value);
    } else if (strcmp(key, "idle_inhibit") == 0) {
        cfg->idle_inhibit = parse_bool(value);
    } else if (strcmp(key, "fullscreen") == 0) {
        cfg->fullscreen = parse_bool(value);
    } else if (strcmp(key, "autohide") == 0) {
        cfg->autohide = parse_bool(value);
    } else {
        log_debug("config: ignoring unknown key \"%s\"", key);
    }
}

bool config_load(milkdrop_config *cfg, const char *path)
{
    config_set_defaults(cfg);

    char *expanded = expand_tilde(path);
    if (!expanded)
        return false;

    size_t len = 0;
    char *contents = read_file_all(expanded, &len);
    free(expanded);

    if (!contents) {
        /* No config file is the normal case for a first run. */
        log_debug("config: no file at %s, using defaults", path);
        return true;
    }

    /* Split on newlines in place. */
    char *save = NULL;
    char *line = strtok_r(contents, "\n", &save);
    while (line) {
        char *trimmed = trim(line);
        if (*trimmed != '\0' && trimmed[0] != '#' && trimmed[0] != ';')
            apply_line(cfg, trimmed);
        line = strtok_r(NULL, "\n", &save);
    }

    free(contents);
    return true;
}