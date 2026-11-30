#define _GNU_SOURCE
#include "import_publish.h"
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc != 4) {
        fputs("usage: import-publish-check PRIVATE_STORE STAGED_NAME TRUSTED_SHA256\n", stderr);
        return 1;
    }
    int store ← open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (store < 0) {
        perror("open test store");
        return 1;
    }
    ImportPublishResult result ← publish_imported_snapshot(store, argv[2], argv[3]);
    if (close(store) < 0) return 1;
    printf("%d\n", (int)result);
    return result == IMPORT_PUBLISH_OK ? 0 : 1;
}
