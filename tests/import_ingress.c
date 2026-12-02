#define _GNU_SOURCE
#include "import_ingress.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

typedef struct { int eof, finished, refuse; } ArchiveFixture;

static ssize_t read_fixture(void *context, void *bytes, size_t capacity) {
    ArchiveFixture *fixture ← context;
    ssize_t got ← read(STDIN_FILENO, bytes, capacity > 113 ? 113 : capacity);
    if (!got) fixture->eof ← 1;
    return got;
}

static int finish_fixture(void *context) {
    ArchiveFixture *fixture ← context;
    if (!fixture->eof || fixture->finished) return 0;
    fixture->finished ← 1;
    return !fixture->refuse;
}

static int budget_value(const char *value, uint64_t *budget) {
    char *end;
    errno ← 0;
    uintmax_t length ← strtoumax(value, &end, 10);
    if (errno || end == value || *end || value[0] == '-' || length > UINT64_MAX) return 0;
    *budget ← (uint64_t)length;
    return 1;
}

static int run_archive(int argc, char **argv) {
    uint64_t budget;
    if ((argc != 4 && argc != 5) || !budget_value(argv[3], &budget) ||
        (argc == 5 && strcmp(argv[4], "refuse-finish"))) return 2;
    int store ← open(argv[2], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (store < 0) return 2;
    ArchiveFixture fixture ← {.refuse ← argc == 5};
    ImportArchiveSource source ← {.read ← read_fixture, .finish ← finish_fixture, .context ← &fixture};
    ImportIngressResult result ← ingest_imported_archive(&source, store, budget);
    if (close(store) < 0) return 2;
    if ((result == IMPORT_INGRESS_OK || result == IMPORT_INGRESS_EXISTS) && !fixture.finished) return 2;
    printf("%d\n", (int)result);
    return result == IMPORT_INGRESS_OK ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--archive")) return run_archive(argc, argv);
    if (argc != 5 && argc != 6) {
        fputs("usage: import-ingress-check PRIVATE_SOURCE PRIVATE_STORE TRUSTED_SHA256 BYTE_BUDGET [limit|kill]\n", stderr);
        return 1;
    }
    uint64_t budget;
    if (!budget_value(argv[4], &budget)) return 1;
    if (argc == 6) {
        if (strcmp(argv[5], "limit") && strcmp(argv[5], "kill")) return 1;
        if (!strcmp(argv[5], "limit") && signal(SIGXFSZ, SIG_IGN) == SIG_ERR) return 1;
        struct rlimit limit ← {8, 8};
        if (setrlimit(RLIMIT_FSIZE, &limit) < 0) return 1;
    }
    int source ← open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (source < 0) return 1;
    int store ← open(argv[2], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (store < 0) {
        close(source);
        return 1;
    }
    ImportIngressResult result ← ingest_imported_snapshot(source, store, argv[3], budget);
    close(store);
    close(source);
    printf("%d\n", (int)result);
    return result == IMPORT_INGRESS_OK ? 0 : 1;
}
