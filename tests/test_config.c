#define _GNU_SOURCE
#include "test.h"
#include "config.h"
#include "util.h"

#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static char tmpdir[256];

static void make_tmpdir(void)
{
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/milkdrop-test-config-XXXXXX");
    CHECK(mkdtemp(tmpdir) != NULL);
}

static void write_config(const char *name, const char *contents)
{
    char *path = path_join(tmpdir, name);
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (f) {
        fputs(contents, f);
        fclose(f);
    }
    free(path);
}

static char *config_path(const char *name)
{
    return path_join(tmpdir, name);
}

static void cleanup_tmpdir(void)
{
    char *cmd = malloc(strlen(tmpdir) + 32);
    sprintf(cmd, "rm -rf '%s'", tmpdir);
    if (system(cmd) != 0) { /* ignore */ }
    free(cmd);
}

static void test_defaults(void)
{
    milkdrop_config cfg;
    CHECK(config_load(&cfg, "/nonexistent/milkdrop-test-config"));

    CHECK(cfg.scaling == SCALING_FIT);
    CHECK(cfg.mesh_size == 0);
    CHECK(cfg.beat_sensitivity == 1.0f);
    CHECK(cfg.preset_duration == 300.0);
    CHECK(!cfg.auto_advance);
    CHECK(!cfg.fullscreen);
    CHECK(cfg.autohide);
    CHECK(cfg.resume_last);
    CHECK(cfg.sink_override[0] == '\0');
    CHECK(!cfg.hard_cuts);
    CHECK(cfg.hard_cut_duration == 20.0);
    CHECK(cfg.hard_cut_sensitivity == 2.0f);
    CHECK(cfg.aspect_correction);
    CHECK(!cfg.preset_start_clean);
    CHECK(cfg.fps == 0);
    CHECK(cfg.texel_offset_x == 0.0f);
    CHECK(cfg.texel_offset_y == 0.0f);
    CHECK(cfg.easter_egg == 1.0f);
    CHECK(cfg.mouse_events);
    CHECK(cfg.preset_dirs.count >= 2);
    CHECK(is_directory(cfg.preset_dirs.items[0]) ||
          cfg.preset_dirs.items[0][0] == '~'); /* default, may not exist */

    str_list_free(&cfg.preset_dirs);
    str_list_free(&cfg.texture_dirs);
}

static void test_parse(void)
{
    write_config("config",
                 "# comment\n"
                 "; another comment\n"
                 "\n"
                 "scaling = fill   # inline comment\n"
                 "mesh_size=64\n"
                 "beat_sensitivity=2.5\n"
                 "preset_duration=7\n"
                 "auto_advance=on\n"
                 "sink=alsa_output\n"
                 "fullscreen=yes\n"
                 "autohide=off\n"
                 "resume_last=0\n"
                 "hard_cuts=true\n"
                 "hard_cut_duration=45\n"
                 "hard_cut_sensitivity=3.5\n"
                 "aspect_correction=off\n"
                 "preset_start_clean=yes\n"
                 "fps=60\n"
                 "texel_offset_x=0.5\n"
                 "texel_offset_y=0.25\n"
                 "easter_egg=2\n"
                 "mouse_events=off\n"
                 "unknown_key=whatever\n"
                 "bogus line without equals\n");

    char *path = config_path("config");
    milkdrop_config cfg;
    CHECK(config_load(&cfg, path));
    free(path);

    CHECK(cfg.scaling == SCALING_FILL);
    CHECK(cfg.mesh_size == 64);
    CHECK(cfg.beat_sensitivity == 2.5f);
    CHECK(cfg.preset_duration == 7.0);
    CHECK(cfg.auto_advance);
    CHECK_STR_EQ(cfg.sink_override, "alsa_output");
    CHECK(cfg.fullscreen);
    CHECK(!cfg.autohide);
    CHECK(!cfg.resume_last);
    CHECK(cfg.hard_cuts);
    CHECK(cfg.hard_cut_duration == 45.0);
    CHECK(cfg.hard_cut_sensitivity == 3.5f);
    CHECK(!cfg.aspect_correction);
    CHECK(cfg.preset_start_clean);
    CHECK(cfg.fps == 60);
    CHECK(cfg.texel_offset_x == 0.5f);
    CHECK(cfg.texel_offset_y == 0.25f);
    CHECK(cfg.easter_egg == 2.0f);
    CHECK(!cfg.mouse_events);

    str_list_free(&cfg.preset_dirs);
    str_list_free(&cfg.texture_dirs);
}

static void test_parse_clamps(void)
{
    write_config("config",
                 "scaling=nonsense\n"
                 "mesh_size=-5\n"
                 "preset_duration=-1\n"
                 "fps=-30\n"
                 "hard_cut_duration=-2\n"
                 "hard_cut_sensitivity=-1\n"
                 "easter_egg=0\n");

    char *path = config_path("config");
    milkdrop_config cfg;
    CHECK(config_load(&cfg, path));
    free(path);

    CHECK(cfg.scaling == SCALING_FIT); /* unknown keeps default */
    CHECK(cfg.mesh_size == 0);
    CHECK(cfg.preset_duration == 0.0);
    CHECK(cfg.fps == 0);
    CHECK(cfg.hard_cut_duration == 0.0);
    CHECK(cfg.hard_cut_sensitivity == 0.0f);
    CHECK(cfg.easter_egg == 1.0f); /* must stay > 0 */

    str_list_free(&cfg.preset_dirs);
    str_list_free(&cfg.texture_dirs);
}

static void test_set_value(void)
{
    /* Creates the file (and parent dirs) when missing. */
    char *nested = path_join(tmpdir, "a/b/config");
    CHECK(config_set_value(nested, "autohide", "false"));

    char *contents = read_file_all(nested, NULL);
    CHECK_STR_EQ(contents, "autohide=false\n");
    free(contents);

    /* Updates an existing key in place, preserving other lines. */
    write_config("config",
                 "# keep me\n"
                 "autohide=true\n"
                 "mesh_size=32\n");
    char *path = config_path("config");
    CHECK(config_set_value(path, "autohide", "false"));
    contents = read_file_all(path, NULL);
    CHECK_STR_EQ(contents, "# keep me\nautohide=false\nmesh_size=32\n");
    free(contents);

    /* Appends when the key is new. */
    CHECK(config_set_value(path, "resume_last", "false"));
    contents = read_file_all(path, NULL);
    CHECK_STR_EQ(contents,
                 "# keep me\nautohide=false\nmesh_size=32\nresume_last=false\n");
    free(contents);

    /* Repeated updates keep a single line for the key. */
    CHECK(config_set_value(path, "autohide", "true"));
    contents = read_file_all(path, NULL);
    CHECK_STR_EQ(contents,
                 "# keep me\nautohide=true\nmesh_size=32\nresume_last=false\n");
    free(contents);

    free(path);
    free(nested);
}

int main(void)
{
    make_tmpdir();
    RUN(test_defaults);
    RUN(test_parse);
    RUN(test_parse_clamps);
    RUN(test_set_value);
    cleanup_tmpdir();
    TEST_MAIN_RETURN
}