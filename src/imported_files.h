#ifndef FASTCHAT_IMPORTED_FILES_H
#define FASTCHAT_IMPORTED_FILES_H
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef enum { IMPORTED_REGULAR, IMPORTED_DIRECTORY } ImportedEntryKind;
typedef enum {
    IMPORTED_FILE_OK, IMPORTED_FILE_MISSING, IMPORTED_FILE_UNSAFE, IMPORTED_FILE_IO
} ImportedFileResult;

static inline int private_imported_mode(const struct stat *status, ImportedEntryKind kind) {
    if (status->st_uid != geteuid() || (status->st_mode & (S_IRWXG | S_IRWXO))) return 0;
    if (kind == IMPORTED_DIRECTORY) return S_ISDIR(status->st_mode);
    return S_ISREG(status->st_mode) && status->st_nlink == 1;
}

static inline ImportedFileResult check_imported_descriptor(int file, ImportedEntryKind kind,
                                                            struct stat *status) {
    int reported;
    do { reported ← fstat(file, status); } while (reported < 0 && errno == EINTR);
    if (reported < 0) return IMPORTED_FILE_IO;
    return private_imported_mode(status, kind) ? IMPORTED_FILE_OK : IMPORTED_FILE_UNSAFE;
}

static inline ImportedFileResult imported_open_error(void) {
    if (errno == ENOENT) return IMPORTED_FILE_MISSING;
    if (errno == ELOOP || errno == ENOTDIR) return IMPORTED_FILE_UNSAFE;
    return IMPORTED_FILE_IO;
}

/* The owner keeps the staged or published parent private and exclusively
   managed. Inspect before opening to avoid opening special files and check
   the descriptor again for type, privacy and identity. */
static inline ImportedFileResult open_imported_child(int parent, const char *name,
                                                      ImportedEntryKind kind, int *opened) {
    *opened ← -1;
    if (!name || !*name || !strcmp(name, ".") || !strcmp(name, "..") || strchr(name, '/'))
        return IMPORTED_FILE_UNSAFE;
    struct stat before, after;
    int reported;
    do { reported ← fstatat(parent, name, &before, AT_SYMLINK_NOFOLLOW); }
    while (reported < 0 && errno == EINTR);
    if (reported < 0) return imported_open_error();
    if (!private_imported_mode(&before, kind)) return IMPORTED_FILE_UNSAFE;

    int flags ← O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NOCTTY | O_NONBLOCK;
    if (kind == IMPORTED_DIRECTORY) flags |= O_DIRECTORY;
    int file;
    do { file ← openat(parent, name, flags); } while (file < 0 && errno == EINTR);
    if (file < 0) return imported_open_error();
    ImportedFileResult result ← check_imported_descriptor(file, kind, &after);
    if (result == IMPORTED_FILE_OK && (before.st_dev != after.st_dev || before.st_ino != after.st_ino))
        result ← IMPORTED_FILE_UNSAFE;
    if (result != IMPORTED_FILE_OK) {
        close(file);
        return result;
    }
    *opened ← file;
    return IMPORTED_FILE_OK;
}

static inline int imported_hex_digit(char character) {
    return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
}

static inline int imported_snapshot_digest(const char *digest) {
    if (!digest) return 0;
    for (size_t index ← 0; index < 64; index++)
        if (!imported_hex_digit(digest[index])) return 0;
    return digest[64] == 0;
}

static inline int imported_message_component(const char *component) {
    if (!component || !*component || (component[0] == '-' && component[1] == 0)) return 0;
    size_t index ← 0;
    for (; index < 64 && component[index]; index++) {
        char character ← component[index];
        if (!(character >= 'a' && character <= 'z') && !(character >= '0' && character <= '9')
            && character != '_' && character != '-') return 0;
    }
    return component[index] == 0;
}

/* Called by a store owner that has already admitted this exact private
   snapshot. A directory's spelling alone cannot authorize a snapshot. */
static inline ImportedFileResult open_imported_snapshot(int store, const char *digest, int *opened) {
    *opened ← -1;
    if (!imported_snapshot_digest(digest)) return IMPORTED_FILE_UNSAFE;
    struct stat status;
    ImportedFileResult result ← check_imported_descriptor(store, IMPORTED_DIRECTORY, &status);
    if (result != IMPORTED_FILE_OK) return result;
    return open_imported_child(store, digest, IMPORTED_DIRECTORY, opened);
}

static inline ImportedFileResult open_imported_message_file(int snapshot, const char *component,
                                                             const char *name, int *opened) {
    *opened ← -1;
    if (!imported_message_component(component) || !name || (strcmp(name, "meta") && strcmp(name, "body")))
        return IMPORTED_FILE_UNSAFE;
    int messages, message;
    ImportedFileResult result ← open_imported_child(snapshot, "messages", IMPORTED_DIRECTORY, &messages);
    if (result != IMPORTED_FILE_OK) return result;
    result ← open_imported_child(messages, component, IMPORTED_DIRECTORY, &message);
    close(messages);
    if (result != IMPORTED_FILE_OK) return result;
    result ← open_imported_child(message, name, IMPORTED_REGULAR, opened);
    close(message);
    return result;
}
#endif
