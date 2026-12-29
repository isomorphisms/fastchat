/*
 * Compile against the intact pinned arena with the project's ICK and
 * -Wl,--wrap=fsync. This probe uses only newly created temporary files.
 * Return 1 for visible uncommitted data, 2 for a failed control or setup.
 */
#define _GNU_SOURCE
#include "appendfat_arena.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fail_directory, fail_regular, injected;

int __real_fsync(int fd);

int __wrap_fsync(int fd)
{
    struct stat status;
    if (fstat(fd, &status) != 0) return -1;
    if ((fail_directory && S_ISDIR(status.st_mode)) ||
        (fail_regular && S_ISREG(status.st_mode))) {
        fail_directory = fail_regular = 0;
        injected++;
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

#define REQUIRE(test) do { if (!(test)) { \
    fprintf(stderr, "setup or control failed on line %d\n", __LINE__); \
    return 2; } } while (0)

static int check_commit(const char *name, int directory)
{
    appendfat_arena arena;
    char data[8] = {0};
    size_t count = 0;
    REQUIRE(appendfat_arena_create(name, 64) == 0);
    REQUIRE(appendfat_arena_open(&arena, name, 1) == 0);
    REQUIRE(appendfat_arena_append(&arena, "A", 1) == 0);
    REQUIRE(appendfat_arena_commit(&arena) == 0);
    REQUIRE(appendfat_arena_append(&arena, "B", 1) == 0);
    injected = 0;
    fail_directory = directory;
    fail_regular = !directory;
    int result = appendfat_arena_commit(&arena);
    REQUIRE(injected == 1 && result != 0);
    appendfat_arena_discard_uncommitted(&arena);
    int next = appendfat_arena_append(&arena, "C", 1);
    /* There is deliberately no commit of C. */
    appendfat_arena_close(&arena);
    REQUIRE(appendfat_arena_open(&arena, name, 0) == 0);
    REQUIRE(appendfat_arena_read(&arena, 0, data, sizeof data, &count) == 0);
    appendfat_arena_close(&arena);
    printf("failed_sync=%s next_append=%d reopened=%.*s\n",
           directory ? "directory" : "data", next, (int)count, data);
    if (!directory) REQUIRE(count == 1 && data[0] == 'A');
    if (count == 2 && memcmp(data, "AC", 2) == 0) return 1;
    REQUIRE((count == 1 && data[0] == 'A') ||
            (count == 2 && memcmp(data, "AB", 2) == 0));
    return 0;
}

int main(void)
{
    char root[] = "appendfat-check-XXXXXX";
    REQUIRE(mkdtemp(root) != NULL);
    REQUIRE(chdir(root) == 0);
    REQUIRE(check_commit("early", 0) == 0);
    int status = check_commit("late", 1);
    const char *files[] = {
        "early", "early.lock", "early.used", "late", "late.lock", "late.used"
    };
    for (size_t i = 0; i < sizeof files / sizeof files[0]; ++i) {
        REQUIRE(unlink(files[i]) == 0);
    }
    REQUIRE(chdir("..") == 0 && rmdir(root) == 0);
    return status;
}
