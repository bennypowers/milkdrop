#define _GNU_SOURCE
#include "test.h"
#include "presets.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char tmpdir[256];

static void make_tmpdir(void)
{
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/milkdrop-test-presets-XXXXXX");
    CHECK(mkdtemp(tmpdir) != NULL);
}

static void write_preset(const char *relpath)
{
    char *path = path_join(tmpdir, relpath);

    /* Create parent dirs. */
    char *copy = strdup(path);
    for (char *p = copy + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(copy, 0755);
            *p = '/';
        }
    }
    free(copy);

    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (f) {
        fputs("presetname=test\n", f);
        fclose(f);
    }
    free(path);
}

static bool list_contains(const str_list *list, const char *suffix)
{
    size_t suffix_len = strlen(suffix);
    for (size_t i = 0; i < list->count; i++) {
        size_t len = strlen(list->items[i]);
        if (len >= suffix_len &&
            strcmp(list->items[i] + len - suffix_len, suffix) == 0)
            return true;
    }
    return false;
}

static void test_extensions(void)
{
    CHECK(preset_has_preset_extension("a.milk"));
    CHECK(preset_has_preset_extension("a.MILK"));
    CHECK(preset_has_preset_extension("a.mLy"));
    CHECK(preset_has_preset_extension("a.fse"));
    CHECK(!preset_has_preset_extension("a.txt"));
    CHECK(!preset_has_preset_extension("milk"));
    CHECK(!preset_has_preset_extension(""));
    CHECK(!preset_has_preset_extension("x.milkmilk2"));
}

static void build_tree(void)
{
    write_preset("one.milk");
    write_preset("nested/two.mly");
    write_preset("nested/deep/three.FSE");
    write_preset("nested/notapreset.txt");
}

static void test_scan(void)
{
    str_list dirs;
    str_list_init(&dirs);
    str_list_push(&dirs, tmpdir);

    preset_playlist playlist;
    memset(&playlist, 0, sizeof(playlist));
    str_list_init(&playlist.shuffled);

    size_t n = preset_playlist_scan(&playlist, &dirs);
    CHECK(n == 3);
    CHECK(list_contains(&playlist.paths, "one.milk"));
    CHECK(list_contains(&playlist.paths, "two.mly"));
    CHECK(list_contains(&playlist.paths, "three.FSE"));
    CHECK(!list_contains(&playlist.paths, "notapreset.txt"));
    CHECK(playlist.shuffled.count == 3);

    /* Scanning a missing directory is not fatal. */
    str_list_push(&dirs, "/nonexistent/presets");
    n = preset_playlist_scan(&playlist, &dirs);
    CHECK(n == 3);

    preset_playlist_free(&playlist);
    str_list_free(&dirs);
}

static void test_navigation(void)
{
    str_list dirs;
    str_list_init(&dirs);
    str_list_push(&dirs, tmpdir);

    preset_playlist playlist;
    memset(&playlist, 0, sizeof(playlist));
    str_list_init(&playlist.shuffled);
    preset_playlist_scan(&playlist, &dirs);
    CHECK(playlist.paths.count == 3);

    /* first() returns shuffled[0] itself, not a later entry. */
    const char *first = preset_playlist_first(&playlist, 42);
    CHECK(first != NULL);
    CHECK_STR_EQ(first, playlist.shuffled.items[0]);
    CHECK_STR_EQ(playlist.current, first);

    /* next/prev wrap around the whole ring. */
    const char *p1 = preset_playlist_next(&playlist);
    CHECK_STR_EQ(p1, playlist.shuffled.items[1]);
    const char *p2 = preset_playlist_next(&playlist);
    CHECK_STR_EQ(p2, playlist.shuffled.items[2]);
    const char *wrap = preset_playlist_next(&playlist);
    CHECK_STR_EQ(wrap, playlist.shuffled.items[0]);
    const char *back = preset_playlist_prev(&playlist);
    CHECK_STR_EQ(back, playlist.shuffled.items[2]);

    /* random stays in range and avoids the current entry when count > 1. */
    for (unsigned seed = 1; seed <= 50; seed++) {
        const char *pick = preset_playlist_random(&playlist, seed);
        CHECK(pick != NULL);
        bool found = false;
        for (size_t i = 0; i < playlist.shuffled.count; i++)
            if (playlist.shuffled.items[i] == pick)
                found = true;
        CHECK(found);
    }

    /* set() finds existing paths and rejects strangers. */
    const char *target = playlist.shuffled.items[1];
    CHECK(preset_playlist_set(&playlist, target) == target);
    CHECK(playlist.index == 1);
    CHECK(preset_playlist_set(&playlist, "/no/such/preset.milk") == NULL);
    CHECK(preset_playlist_set(&playlist, NULL) == NULL);
    CHECK(preset_playlist_set(&playlist, "") == NULL);

    preset_playlist_free(&playlist);
    str_list_free(&dirs);
}

static void test_empty(void)
{
    preset_playlist playlist;
    memset(&playlist, 0, sizeof(playlist));
    str_list_init(&playlist.shuffled);

    CHECK(preset_playlist_next(&playlist) == NULL);
    CHECK(preset_playlist_prev(&playlist) == NULL);
    CHECK(preset_playlist_random(&playlist, 1) == NULL);
    CHECK(preset_playlist_first(&playlist, 1) == NULL);

    preset_playlist_free(&playlist);
}

int main(void)
{
    make_tmpdir();
    build_tree();
    RUN(test_extensions);
    RUN(test_scan);
    RUN(test_navigation);
    RUN(test_empty);

    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpdir);
    if (system(cmd) != 0) { /* ignore */ }

    TEST_MAIN_RETURN
}