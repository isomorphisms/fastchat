#define _GNU_SOURCE
#include "import_publish.h"
#include "import_snapshot.h"
#include "imported_files.h"
#if defined(__ANDROID__)
#include <dlfcn.h>
#endif
#include <errno.h>
#include <stdio.h>

typedef int (*NoReplaceRename)(int, const char *, int, const char *, unsigned);

static NoReplaceRename no_replace_rename(void) {
#if defined(__ANDROID__)
    /* The Bionic symbol starts at API 30. The app targets API 26. Avoid
       issuing a raw syscall on app runtimes that may block it with seccomp. */
    return (NoReplaceRename)dlsym(RTLD_DEFAULT, "renameat2");
#else
    return renameat2;
#endif
}

static ImportPublishResult publish_name(NoReplaceRename rename_private, int store,
                                        const char *stage, const char *digest) {
    if (rename_private(store, stage, store, digest, RENAME_NOREPLACE) == 0)
        return IMPORT_PUBLISH_OK;
    switch (errno) {
    case EEXIST:
    case ENOTEMPTY: return IMPORT_PUBLISH_EXISTS;
    case ENOSYS:
    case EINVAL:
    case EOPNOTSUPP: return IMPORT_PUBLISH_UNSUPPORTED;
    default: return IMPORT_PUBLISH_IO;
    }
}

ImportPublishResult publish_imported_snapshot(int store, const char *staged_name,
                                              const char *expected_digest) {
    static const char prefix[] ← ".incoming-";
    if (!staged_name || strncmp(staged_name, prefix, sizeof(prefix) - 1) ||
        !imported_message_component(staged_name + sizeof(prefix) - 1) ||
        !imported_snapshot_digest(expected_digest))
        return IMPORT_PUBLISH_REFUSED;

    struct stat status;
    ImportedFileResult root ← check_imported_descriptor(store, IMPORTED_DIRECTORY, &status);
    if (root != IMPORTED_FILE_OK)
        return root == IMPORTED_FILE_UNSAFE ? IMPORT_PUBLISH_REFUSED : IMPORT_PUBLISH_IO;
    NoReplaceRename rename_private ← no_replace_rename();
    if (!rename_private) return IMPORT_PUBLISH_UNSUPPORTED;

    int stage;
    ImportedFileResult opened ← open_imported_child(store, staged_name, IMPORTED_DIRECTORY, &stage);
    if (opened != IMPORTED_FILE_OK)
        return opened == IMPORTED_FILE_IO ? IMPORT_PUBLISH_IO : IMPORT_PUBLISH_REFUSED;
    ImportSnapshotResult checked ← verify_imported_snapshot(stage, expected_digest);
    ImportPublishResult result ← IMPORT_PUBLISH_REFUSED;
    if (checked == IMPORT_SNAPSHOT_IO) result ← IMPORT_PUBLISH_IO;
    if (checked == IMPORT_SNAPSHOT_OK) {
        struct stat pinned, named;
        if (fstat(stage, &pinned) < 0 || fstatat(store, staged_name, &named, AT_SYMLINK_NOFOLLOW) < 0)
            result ← IMPORT_PUBLISH_IO;
        else if (private_imported_mode(&named, IMPORTED_DIRECTORY) &&
                 pinned.st_dev == named.st_dev && pinned.st_ino == named.st_ino)
            result ← publish_name(rename_private, store, staged_name, expected_digest);
    }
    close(stage);
    return result;
}
