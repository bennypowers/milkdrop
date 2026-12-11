#pragma once

#include <stdarg.h>
#include <stddef.h>
#include <stdbool.h>

/* Logging: everything goes to stderr, prefixed by subsystem. */
void log_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_info(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_debug(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Monotonic seconds, suitable for frame timing and idle detection. */
double monotonic_seconds(void);

/* Wall clock seconds. */
double wall_seconds(void);

void sleep_ms(int ms);

/* String list: a growable array of owned C strings. Used for the preset
 * playlist and texture search paths. */
typedef struct {
    char **items;
    size_t count;
    size_t capacity;
} str_list;

void str_list_init(str_list *list);
void str_list_free(str_list *list);
bool str_list_push(str_list *list, const char *s);
void str_list_shuffle(str_list *list, unsigned seed);

/* Expand a leading "~" to $HOME. Returns a malloc'd string, or NULL.
 * The caller owns the result. */
char *expand_tilde(const char *path);

/* Read an entire file into a NUL-terminated malloc'd buffer. NULL on error. */
char *read_file_all(const char *path, size_t *out_len);

/* Join two path components with a single '/'. Caller owns the result. */
char *path_join(const char *dir, const char *name);

/* True if path is a regular file. */
bool is_regular_file(const char *path);

/* True if path is a directory. */
bool is_directory(const char *path);