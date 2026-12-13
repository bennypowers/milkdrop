#define _GNU_SOURCE
#include "config.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

void config_set_defaults(milkdrop_config *cfg)
{
    str_list_init(&cfg->preset_dirs);
    str_list_init(&cfg->texture_dirs);

    cfg->scaling = SCALING_FIT;
    cfg->mesh_size = 0;
    cfg->beat_sensitivity = 1.0f;
    cfg->preset_duration = 300.0;
    cfg->auto_advance = false;
    cfg->sink_override[0] = '\0';
    cfg->fullscreen = false;
    cfg->autohide = true;
    cfg->resume_last = true;

    /* projectM defaults (see parameters.h): keep behaviour identical
     * unless the user changes something. */
    cfg->hard_cuts = false;
    cfg->hard_cut_duration = 20.0;
    cfg->hard_cut_sensitivity = 2.0f;
    cfg->aspect_correction = true;
    cfg->preset_start_clean = false;
    cfg->fps = 0; /* Unlimited; projectM's own 35 default only feeds the
                   * fps constant presets see. */
    cfg->texel_offset_x = 0.0f;
    cfg->texel_offset_y = 0.0f;
    cfg->easter_egg = 1.0f;
    cfg->mouse_events = true;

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
    char *value = eq + 1;

    /* Strip an inline comment, then trim: "fill # why" has to end up as
     * "fill", not "fill   ". Values are paths and numbers; a literal '#'
     * inside a path is not supported. */
    char *hash = strchr(value, '#');
    if (hash)
        *hash = '\0';
    value = trim(value);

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
    } else if (strcmp(key, "auto_advance") == 0) {
        cfg->auto_advance = parse_bool(value);
    } else if (strcmp(key, "sink") == 0) {
        snprintf(cfg->sink_override, sizeof(cfg->sink_override), "%s", value);
    } else if (strcmp(key, "fullscreen") == 0) {
        cfg->fullscreen = parse_bool(value);
    } else if (strcmp(key, "autohide") == 0) {
        cfg->autohide = parse_bool(value);
    } else if (strcmp(key, "resume_last") == 0) {
        cfg->resume_last = parse_bool(value);
    } else if (strcmp(key, "hard_cuts") == 0) {
        cfg->hard_cuts = parse_bool(value);
    } else if (strcmp(key, "hard_cut_duration") == 0) {
        cfg->hard_cut_duration = atof(value);
        if (cfg->hard_cut_duration < 0.0)
            cfg->hard_cut_duration = 0.0;
    } else if (strcmp(key, "hard_cut_sensitivity") == 0) {
        cfg->hard_cut_sensitivity = (float)atof(value);
        if (cfg->hard_cut_sensitivity < 0.0f)
            cfg->hard_cut_sensitivity = 0.0f;
    } else if (strcmp(key, "aspect_correction") == 0) {
        cfg->aspect_correction = parse_bool(value);
    } else if (strcmp(key, "preset_start_clean") == 0) {
        cfg->preset_start_clean = parse_bool(value);
    } else if (strcmp(key, "fps") == 0) {
        cfg->fps = atoi(value);
        if (cfg->fps < 0)
            cfg->fps = 0;
    } else if (strcmp(key, "texel_offset_x") == 0) {
        cfg->texel_offset_x = (float)atof(value);
    } else if (strcmp(key, "texel_offset_y") == 0) {
        cfg->texel_offset_y = (float)atof(value);
    } else if (strcmp(key, "easter_egg") == 0) {
        cfg->easter_egg = (float)atof(value);
        if (cfg->easter_egg <= 0.0f)
            cfg->easter_egg = 1.0f; /* API requires > 0 */
    } else if (strcmp(key, "mouse_events") == 0) {
        cfg->mouse_events = parse_bool(value);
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

/* Create every missing parent component of `path` (mkdir -p of the
 * dirname). The final component is the file itself and must not be
 * created as a directory. */
static bool make_parent_dir(const char *path)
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
    /* Deliberately no final mkdir(copy, ...). */

    free(copy);
    return ok;
}

bool config_set_value(const char *path, const char *key, const char *value)
{
    char *expanded = expand_tilde(path);
    if (!expanded || !key || !value)
        return false;

    size_t len = 0;
    char *contents = read_file_all(expanded, &len);

    char *out = NULL;
    size_t out_len = 0;
    FILE *ms = open_memstream(&out, &out_len);
    if (!ms) {
        free(expanded);
        free(contents);
        return false;
    }

    bool found = false;
    if (contents) {
        char *save = NULL;
        char *line = strtok_r(contents, "\n", &save);
        while (line) {
            bool match = false;
            char *eq = strchr(line, '=');
            if (eq && !found) {
                /* Compare the key before the '=' without disturbing the line. */
                char *key_copy = strndup(line, (size_t)(eq - line));
                if (key_copy) {
                    match = strcmp(trim(key_copy), key) == 0;
                    free(key_copy);
                }
            }
            if (match) {
                found = true;
                fprintf(ms, "%s=%s\n", key, value);
            } else {
                fprintf(ms, "%s\n", line);
            }
            line = strtok_r(NULL, "\n", &save);
        }
    }
    if (!found)
        fprintf(ms, "%s=%s\n", key, value);

    fclose(ms);
    free(contents);

    make_parent_dir(expanded);

    /* Write to a sibling temp file and rename: a crash or full disk mid-write
     * must not leave a half-written config behind. */
    char *tmp = malloc(strlen(expanded) + sizeof(".tmp"));
    if (!tmp) {
        free(out);
        free(expanded);
        return false;
    }
    snprintf(tmp, strlen(expanded) + sizeof(".tmp"), "%s.tmp", expanded);

    FILE *f = fopen(tmp, "w");
    if (!f) {
        log_warn("config: cannot write %s: %s", tmp, strerror(errno));
        free(tmp);
        free(out);
        free(expanded);
        return false;
    }
    size_t written = fwrite(out, 1, out_len, f);
    int fc_err = fclose(f);

    bool ok = written == out_len && fc_err == 0 &&
              rename(tmp, expanded) == 0;
    if (!ok)
        log_warn("config: failed to update %s: %s", expanded, strerror(errno));
    remove(tmp);

    free(tmp);
    free(out);
    free(expanded);

    return ok;
}