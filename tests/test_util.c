#define _GNU_SOURCE
#include "test.h"
#include "util.h"

#include <stdlib.h>
#include <unistd.h>

static void test_expand_tilde(void)
{
    CHECK(expand_tilde(NULL) == NULL);

    char *plain = expand_tilde("/abs/path");
    CHECK_STR_EQ(plain, "/abs/path");
    free(plain);

    char *rel = expand_tilde("relative/path");
    CHECK_STR_EQ(rel, "relative/path");
    free(rel);

    /* ~ expansion follows $HOME. */
    CHECK(setenv("HOME", "/fake/home", 1) == 0);
    char *home = expand_tilde("~");
    CHECK_STR_EQ(home, "/fake/home");
    free(home);

    char *sub = expand_tilde("~/x/y");
    CHECK_STR_EQ(sub, "/fake/home/x/y");
    free(sub);

    /* ~user is not expanded, it is passed through. */
    char *user = expand_tilde("~someone");
    CHECK_STR_EQ(user, "~someone");
    free(user);
}

static void test_path_join(void)
{
    char *a = path_join("/tmp", "x");
    CHECK_STR_EQ(a, "/tmp/x");
    free(a);

    char *b = path_join("/tmp/", "x");
    CHECK_STR_EQ(b, "/tmp/x");
    free(b);

    char *c = path_join("", "x");
    CHECK_STR_EQ(c, "x");
    free(c);
}

static void test_str_list(void)
{
    str_list list;
    str_list_init(&list);
    CHECK(list.count == 0);

    /* Push past the initial capacity to exercise growth. */
    for (int i = 0; i < 100; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "item-%d", i);
        CHECK(str_list_push(&list, buf));
    }
    CHECK(list.count == 100);
    CHECK_STR_EQ(list.items[0], "item-0");
    CHECK_STR_EQ(list.items[99], "item-99");

    str_list_free(&list);
    CHECK(list.items == NULL);
    CHECK(list.count == 0);
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(const char **)a, *(const char **)b);
}

static void test_shuffle(void)
{
    enum { N = 200 };
    str_list list;
    str_list_init(&list);
    for (int i = 0; i < N; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%03d", i);
        str_list_push(&list, buf);
    }

    str_list_shuffle(&list, 12345);
    CHECK(list.count == N);

    /* Shuffle must preserve the multiset: compare a sorted copy of the
     * shuffled list against a sorted copy of the original order. */
    char **sorted = malloc(N * sizeof(*sorted));
    for (int i = 0; i < N; i++)
        sorted[i] = list.items[i];
    qsort(sorted, N, sizeof(*sorted), cmp_str);

    str_list original;
    str_list_init(&original);
    for (int i = 0; i < N; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%03d", i);
        str_list_push(&original, buf);
    }
    qsort(original.items, original.count, sizeof(*original.items), cmp_str);
    for (int i = 0; i < N; i++)
        CHECK_STR_EQ(sorted[i], original.items[i]);

    /* Zero seed still shuffles deterministically. */
    str_list shuffled2;
    str_list_init(&shuffled2);
    for (int i = 0; i < N; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%03d", i);
        str_list_push(&shuffled2, buf);
    }
    str_list_shuffle(&shuffled2, 0);
    int moved = 0;
    for (int i = 0; i < N; i++)
        if (strcmp(shuffled2.items[i], original.items[i]) != 0)
            moved++;
    CHECK(moved > 0);

    str_list_free(&list);
    str_list_free(&original);
    str_list_free(&shuffled2);
    free(sorted);
}

static void test_read_file_all(void)
{
    CHECK(read_file_all("/nonexistent/nope", NULL) == NULL);

    const char *path = "/tmp/milkdrop-test-readfile";
    FILE *f = fopen(path, "w");
    fputs("hello\nworld\n", f);
    fclose(f);

    size_t len = 0;
    char *contents = read_file_all(path, &len);
    CHECK(contents != NULL);
    CHECK_STR_EQ(contents, "hello\nworld\n");
    CHECK(len == 12);
    unlink(path);
    free(contents);
}

static void test_logging_smoke(void)
{
    /* Just make sure the formatters do not explode. */
    log_info("info %d %s", 1, "x");
    log_debug("debug (likely suppressed)");
    CHECK(1);
}

int main(void)
{
    RUN(test_expand_tilde);
    RUN(test_path_join);
    RUN(test_str_list);
    RUN(test_shuffle);
    RUN(test_read_file_all);
    RUN(test_logging_smoke);
    TEST_MAIN_RETURN
}