#define _GNU_SOURCE
#include "presets.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Extensions projectM understands. .milk is the classic MilkDrop format,
 * .mly is projectM's native preset, .fse is the shader-preset variant. */
static bool has_extension(const char *name, const char *ext)
{
    size_t name_len = strlen(name);
    size_t ext_len = strlen(ext);
    if (name_len < ext_len)
        return false;

    const char *tail = name + name_len - ext_len;
    /* Compare case-insensitively: preset archives are inconsistent. */
    for (size_t i = 0; i < ext_len; i++)
        if (tolower((unsigned char)tail[i]) != tolower((unsigned char)ext[i]))
            return false;

    return true;
}

bool preset_has_preset_extension(const char *name)
{
    return has_extension(name, ".milk")
        || has_extension(name, ".mly")
        || has_extension(name, ".fse");
}

/* Depth guard so a symlink loop cannot spin forever. */
#define MAX_SCAN_DEPTH 16

static void scan_dir_recursive(preset_playlist *playlist, const char *dir, int depth)
{
    if (depth > MAX_SCAN_DEPTH)
        return;

    DIR *d = opendir(dir);
    if (!d) {
        log_debug("presets: cannot open %s", dir);
        return;
    }

    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        char *full = path_join(dir, entry->d_name);
        if (!full)
            continue;

        if (is_directory(full)) {
            scan_dir_recursive(playlist, full, depth + 1);
        } else if (is_regular_file(full) && preset_has_preset_extension(entry->d_name)) {
            if (!str_list_push(&playlist->paths, full))
                log_warn("presets: out of memory scanning %s", full);
        }

        free(full);
    }

    closedir(d);
}

size_t preset_playlist_scan(preset_playlist *playlist, const str_list *dirs)
{
    /* A rescan replaces the playlist; it does not append to it. (Freeing
     * also releases the previous items, so rescanning cannot leak.) */
    str_list_free(&playlist->paths);
    str_list_free(&playlist->shuffled);
    str_list_init(&playlist->paths);
    str_list_init(&playlist->shuffled);

    for (size_t i = 0; i < dirs->count; i++) {
        char *expanded = expand_tilde(dirs->items[i]);
        if (!expanded)
            continue;

        if (!is_directory(expanded)) {
            log_debug("presets: skipping non-directory %s", expanded);
            free(expanded);
            continue;
        }

        log_info("presets: scanning %s", expanded);
        scan_dir_recursive(playlist, expanded, 0);
        free(expanded);
    }

    /* Copy the paths by value. str_list_free frees every item, so sharing
     * the items array between two lists would double-free on teardown. */
    for (size_t i = 0; i < playlist->paths.count; i++) {
        if (!str_list_push(&playlist->shuffled, playlist->paths.items[i]))
            break;
    }

    playlist->index = 0;
    playlist->current[0] = '\0';

    log_info("presets: found %zu presets", playlist->paths.count);
    return playlist->paths.count;
}

void preset_playlist_free(preset_playlist *playlist)
{
    str_list_free(&playlist->paths);
    str_list_free(&playlist->shuffled);
    playlist->index = 0;
    playlist->current[0] = '\0';
}

static const char *current_entry(preset_playlist *playlist)
{
    if (playlist->shuffled.count == 0)
        return NULL;
    if (playlist->index >= playlist->shuffled.count)
        playlist->index = 0;
    return playlist->shuffled.items[playlist->index];
}

const char *preset_playlist_next(preset_playlist *playlist)
{
    if (playlist->shuffled.count == 0)
        return NULL;

    playlist->index = (playlist->index + 1) % playlist->shuffled.count;
    const char *path = current_entry(playlist);
    if (path)
        snprintf(playlist->current, sizeof(playlist->current), "%s", path);
    return path;
}

const char *preset_playlist_prev(preset_playlist *playlist)
{
    if (playlist->shuffled.count == 0)
        return NULL;

    if (playlist->index == 0)
        playlist->index = playlist->shuffled.count - 1;
    else
        playlist->index--;

    const char *path = current_entry(playlist);
    if (path)
        snprintf(playlist->current, sizeof(playlist->current), "%s", path);
    return path;
}

const char *preset_playlist_random(preset_playlist *playlist, unsigned seed)
{
    if (playlist->shuffled.count == 0)
        return NULL;

    if (playlist->shuffled.count == 1) {
        playlist->index = 0;
    } else {
        /* xorshift32, seeded by the caller from the clock. */
        unsigned state = seed ? seed : 0x9e3779b9u;
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;

        size_t pick = (size_t)(state % (unsigned)playlist->shuffled.count);
        /* Avoid re-selecting what is already on screen when we can. */
        if (pick == playlist->index)
            pick = (pick + 1) % playlist->shuffled.count;
        playlist->index = pick;
    }

    const char *path = current_entry(playlist);
    if (path)
        snprintf(playlist->current, sizeof(playlist->current), "%s", path);
    return path;
}

const char *preset_playlist_first(preset_playlist *playlist, unsigned seed)
{
    playlist->use_shuffle = true;
    str_list_shuffle(&playlist->shuffled, seed);
    playlist->index = 0;

    /* Return element 0 directly: going through preset_playlist_next would
     * advance to index 1 and silently skip the first entry. */
    if (playlist->shuffled.count == 0)
        return NULL;

    const char *path = playlist->shuffled.items[0];
    snprintf(playlist->current, sizeof(playlist->current), "%s", path);
    return path;
}

const char *preset_playlist_set(preset_playlist *playlist, const char *path)
{
    if (!path || !*path)
        return NULL;

    for (size_t i = 0; i < playlist->shuffled.count; i++) {
        if (strcmp(playlist->shuffled.items[i], path) == 0) {
            playlist->index = i;
            snprintf(playlist->current, sizeof(playlist->current), "%s", path);
            return path;
        }
    }
    return NULL;
}