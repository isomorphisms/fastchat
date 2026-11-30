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

int main(int argc, char **argv) {
    if (argc != 5 && argc != 6) {
        fputs("usage: import-ingress-check PRIVATE_SOURCE PRIVATE_STORE TRUSTED_SHA256 BYTE_BUDGET [limit|kill]\n", stderr);
        return 1;
    }
    char *end;
    errno ← 0;
    uintmax_t budget ← strtoumax(argv[4], &end, 10);
    if (errno || end == argv[4] || *end || argv[4][0] == '-' || budget > UINT64_MAX) return 1;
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
    ImportIngressResult result ← ingest_imported_snapshot(source, store, argv[3], (uint64_t)budget);
    close(store);
    close(source);
    printf("%d\n", (int)result);
    return result == IMPORT_INGRESS_OK ? 0 : 1;
}
