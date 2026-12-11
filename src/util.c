#define _GNU_SOURCE
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static void log_v(FILE *out, const char *level, const char *fmt, va_list ap)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);

    unsigned long long ms = (unsigned long long)(ts.tv_sec % 100000) * 1000ULL
                            + (unsigned long long)(ts.tv_nsec / 1000000ULL);

    fprintf(out, "[%10llu.%03llu] %s ", ms / 1000, ms % 1000, level);
    vfprintf(out, fmt, ap);
    fputc('\n', out);
    fflush(out);
}

void log_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_v(stderr, "error:", fmt, ap);
    va_end(ap);
}

void log_warn(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_v(stderr, "warn: ", fmt, ap);
    va_end(ap);
}

void log_info(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_v(stderr, "info: ", fmt, ap);
    va_end(ap);
}

void log_debug(const char *fmt, ...)
{
    if (!getenv("MILKDROP_DEBUG"))
        return;
    va_list ap;
    va_start(ap, fmt);
    log_v(stderr, "debug: ", fmt, ap);
    va_end(ap);
}

double monotonic_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

double wall_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

void sleep_ms(int ms)
{
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&req, &req) == -1 && errno == EINTR)
        ;
}

void str_list_init(str_list *list)
{
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
}

void str_list_free(str_list *list)
{
    for (size_t i = 0; i < list->count; i++)
        free(list->items[i]);
    free(list->items);
    str_list_init(list);
}

bool str_list_push(str_list *list, const char *s)
{
    if (list->count == list->capacity) {
        size_t new_cap = list->capacity ? list->capacity * 2 : 32;
        char **new_items = realloc(list->items, new_cap * sizeof(*new_items));
        if (!new_items)
            return false;
        list->items = new_items;
        list->capacity = new_cap;
    }
    list->items[list->count] = strdup(s);
    if (!list->items[list->count])
        return false;
    list->count++;
    return true;
}

void str_list_shuffle(str_list *list, unsigned seed)
{
    /* Fisher-Yates with a xorshift32 so we do not perturb global rand(). */
    unsigned state = seed ? seed : 0x9e3779b9u;
    for (size_t i = list->count; i > 1; i--) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        size_t j = (size_t)(state % (unsigned)i);
        char *tmp = list->items[i - 1];
        list->items[i - 1] = list->items[j];
        list->items[j] = tmp;
    }
}

char *expand_tilde(const char *path)
{
    if (!path)
        return NULL;

    if (path[0] != '~')
        return strdup(path);

    if (path[1] != '\0' && path[1] != '/')
        return strdup(path);

    const char *home = getenv("HOME");
    if (!home || !*home)
        return strdup(path);

    size_t len = strlen(home) + strlen(path) + 1;
    char *result = malloc(len);
    if (!result)
        return NULL;

    const char *rest = (path[1] == '\0') ? "" : path + 1;
    snprintf(result, len, "%s%s", home, rest);
    return result;
}

char *read_file_all(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long size = ftell(f);
    if (size < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);

    char *buf = malloc((size_t)size + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }

    size_t read = fread(buf, 1, (size_t)size, f);
    fclose(f);

    buf[read] = '\0';
    if (out_len)
        *out_len = read;
    return buf;
}

char *path_join(const char *dir, const char *name)
{
    size_t dir_len = strlen(dir);
    size_t name_len = strlen(name);
    bool need_sep = dir_len > 0 && dir[dir_len - 1] != '/';

    char *result = malloc(dir_len + name_len + 2);
    if (!result)
        return NULL;

    memcpy(result, dir, dir_len);
    size_t pos = dir_len;
    if (need_sep)
        result[pos++] = '/';
    memcpy(result + pos, name, name_len);
    result[pos + name_len] = '\0';
    return result;
}

bool is_regular_file(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

bool is_directory(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Keep the ctype use honest: this file needs <ctype.h> for tolower in
 * preset scanning, which lives in presets.c. Unused here, so drop the
 * dependency to keep warnings quiet under -Wextra. */
__attribute__((unused)) static int util_ctype_marker(void) { return 0; }