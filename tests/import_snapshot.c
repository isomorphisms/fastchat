#define _GNU_SOURCE
#include "import_snapshot.h"
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc != 3) {
        fputs("usage: import-snapshot-check PRIVATE_STAGED_TREE TRUSTED_SHA256\n", stderr);
        return 1;
    }
    int root ← open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (root < 0) {
        perror("open test root");
        return 1;
    }
    ImportSnapshotResult result ← verify_imported_snapshot(root, argv[2]);
    if (close(root) < 0) return 1;
    printf("%d\n", (int)result);
    return result == IMPORT_SNAPSHOT_OK ? 0 : 1;
}
