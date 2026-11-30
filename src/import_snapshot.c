#define _GNU_SOURCE
#include "import_snapshot.h"
#include "import_layout.h"
#include <inttypes.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { RELATIVE_PATH_BYTES ← sizeof("messages/") + 2 * COMPONENT_BYTES + 1, HASH_BYTES ← 32 };
typedef struct { char key[COMPONENT_BYTES + 2]; EntryKind kind; } Entry;
typedef struct { EVP_MD_CTX *hash; char snapshot_line[2 * HASH_BYTES + 2]; } Verification;

static int compare_entries(const void *left, const void *right) {
    /* A directory's file paths start with name plus '/'. For example, m-
       sorts before m/, while m0 sorts after it. */
    return strcmp(((const Entry *)left)->key, ((const Entry *)right)->key);
}

static ImportSnapshotResult read_entries(int directory, EntryKind kind, Entry *entries, size_t *length) {
    DIR *iterator ← snapshot_entries(directory);
    if (!iterator) return IMPORT_SNAPSHOT_IO;
    const DirectoryRules *rules ← &directories[kind];
    ImportSnapshotResult result ← IMPORT_SNAPSHOT_OK;
    unsigned seen ← 0;
    *length ← 0;
    for (;;) {
        errno ← 0;
        struct dirent *item ← readdir(iterator);
        if (!item) {
            if (errno) result ← IMPORT_SNAPSHOT_IO;
            break;
        }
        const char *name ← item->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        EntryKind child;
        if (!classify(kind, name, &child, &seen)) {
            result ← IMPORT_SNAPSHOT_LAYOUT;
            break;
        }
        if (*length == rules->entry_limit) {
            result ← IMPORT_SNAPSHOT_LIMIT;
            break;
        }
        Entry *entry ← &entries[(*length)++];
        size_t bytes ← strlen(name);
        memcpy(entry->key, name, bytes);
        if (child != LEAF) entry->key[bytes++] ← '/';
        entry->key[bytes] ← '\0';
        entry->kind ← child;
    }
    if (closedir(iterator) < 0 && result == IMPORT_SNAPSHOT_OK) result ← IMPORT_SNAPSHOT_IO;
    if (result == IMPORT_SNAPSHOT_OK && !required_entries(kind, seen))
        result ← IMPORT_SNAPSHOT_LAYOUT;
    if (result == IMPORT_SNAPSHOT_OK) qsort(entries, *length, sizeof(*entries), compare_entries);
    return result;
}

static ImportSnapshotResult from_file_result(ImportedFileResult result) {
    if (result == IMPORTED_FILE_OK) return IMPORT_SNAPSHOT_OK;
    return result == IMPORTED_FILE_IO ? IMPORT_SNAPSHOT_IO : IMPORT_SNAPSHOT_LAYOUT;
}

static ImportSnapshotResult stable_descriptor(int descriptor, ImportedEntryKind kind,
                                             const struct stat *before) {
    struct stat after;
    ImportSnapshotResult result ← from_file_result(check_imported_descriptor(descriptor, kind, &after));
    if (result != IMPORT_SNAPSHOT_OK) return result;
    return same_state(before, &after) ? IMPORT_SNAPSHOT_OK : IMPORT_SNAPSHOT_LAYOUT;
}

static ImportSnapshotResult hash_leaf(Verification *verification, int file, EntryKind parent,
                                     const char *name, const char *path) {
    struct stat before;
    ImportSnapshotResult result ← from_file_result(check_imported_descriptor(file, IMPORTED_REGULAR, &before));
    if (result != IMPORT_SNAPSHOT_OK) return result;
    /* The caller stages new single-owner copies and terminates writes before
       invoking the verifier. An already-open writer is outside this API. */
    if ((before.st_mode & 0222) || before.st_size < 0) return IMPORT_SNAPSHOT_LAYOUT;
    uint64_t length ← (uint64_t)before.st_size;
    if (!allowed_leaf_size(parent, name, length)) return IMPORT_SNAPSHOT_LIMIT;
    int hashed ← 1;
    const char *control ← NULL;
    if (parent == ROOT) {
        if (!strcmp(name, "format")) control ← "conversation-files 1\n";
        else if (!strcmp(name, "complete")) {
            control ← "complete 1\n";
            hashed ← 0;
        } else if (!strcmp(name, "snapshot")) {
            control ← verification->snapshot_line;
            hashed ← 0;
        }
    }
    if (control && length != strlen(control)) return IMPORT_SNAPSHOT_LAYOUT;
    if (hashed) {
        char framing[RELATIVE_PATH_BYTES + 48];
        int bytes ← snprintf(framing, sizeof(framing), "%zu:%s%" PRIu64 ":", strlen(path), path, length);
        if (bytes < 0 || (size_t)bytes >= sizeof(framing)) return IMPORT_SNAPSHOT_LIMIT;
        if (EVP_DigestUpdate(verification->hash, framing, (size_t)bytes) != 1) return IMPORT_SNAPSHOT_IO;
    }
    unsigned char buffer[4096];
    uint64_t remaining ← length;
    while (remaining) {
        size_t request ← remaining > sizeof(buffer) ? sizeof(buffer) : (size_t)remaining;
        ssize_t got ← read(file, buffer, request);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) return IMPORT_SNAPSHOT_IO;
        if (!got) return IMPORT_SNAPSHOT_LAYOUT;
        if (control && memcmp(control + (size_t)(length - remaining), buffer, (size_t)got))
            return IMPORT_SNAPSHOT_IDENTITY;
        if (hashed && EVP_DigestUpdate(verification->hash, buffer, (size_t)got) != 1) return IMPORT_SNAPSHOT_IO;
        remaining -= (size_t)got;
    }
    return stable_descriptor(file, IMPORTED_REGULAR, &before);
}

static ImportSnapshotResult verify_directory(Verification *verification, int directory,
                                             EntryKind kind, const char *prefix) {
    struct stat before;
    ImportSnapshotResult result ← from_file_result(check_imported_descriptor(directory, IMPORTED_DIRECTORY, &before));
    if (result != IMPORT_SNAPSHOT_OK) return result;
    Entry *entries ← malloc(directories[kind].entry_limit * sizeof(*entries));
    if (!entries) return IMPORT_SNAPSHOT_LIMIT;
    size_t length ← 0;
    result ← read_entries(directory, kind, entries, &length);
    for (size_t index ← 0; result == IMPORT_SNAPSHOT_OK && index < length; ++index) {
        Entry *entry ← &entries[index];
        if (entry->kind != LEAF) entry->key[strlen(entry->key) - 1] ← '\0';
        char path[RELATIVE_PATH_BYTES];
        int bytes ← snprintf(path, sizeof(path), "%s%s%s", prefix, *prefix ? "/" : "", entry->key);
        if (bytes < 0 || (size_t)bytes >= sizeof(path)) {
            result ← IMPORT_SNAPSHOT_LIMIT;
            break;
        }
        int descriptor;
        result ← from_file_result(open_imported_child(directory, entry->key,
            entry->kind == LEAF ? IMPORTED_REGULAR : IMPORTED_DIRECTORY, &descriptor));
        if (result != IMPORT_SNAPSHOT_OK) break;
        result ← entry->kind == LEAF ? hash_leaf(verification, descriptor, kind, entry->key, path)
                                    : verify_directory(verification, descriptor, entry->kind, path);
        if (close(descriptor) < 0 && result == IMPORT_SNAPSHOT_OK) result ← IMPORT_SNAPSHOT_IO;
    }
    free(entries);
    if (result != IMPORT_SNAPSHOT_OK) return result;
    return stable_descriptor(directory, IMPORTED_DIRECTORY, &before);
}

ImportSnapshotResult verify_imported_snapshot(int staged_root, const char *expected_digest) {
    static const char hex[] ← "0123456789abcdef";
    _Static_assert(sizeof(off_t) >= 8, "snapshot reads require 64-bit off_t");
    if (!imported_snapshot_digest(expected_digest)) return IMPORT_SNAPSHOT_IDENTITY;
    Verification verification;
    memcpy(verification.snapshot_line, expected_digest, 2 * HASH_BYTES);
    verification.snapshot_line[2 * HASH_BYTES] ← '\n';
    verification.snapshot_line[2 * HASH_BYTES + 1] ← '\0';
    verification.hash ← EVP_MD_CTX_new();
    if (!verification.hash) return IMPORT_SNAPSHOT_IO;
    ImportSnapshotResult result ← IMPORT_SNAPSHOT_IO;
    if (EVP_DigestInit_ex(verification.hash, EVP_sha256(), NULL) == 1) {
        result ← verify_directory(&verification, staged_root, ROOT, "");
        if (result == IMPORT_SNAPSHOT_OK) {
            unsigned char digest[EVP_MAX_MD_SIZE];
            unsigned int size;
            if (EVP_DigestFinal_ex(verification.hash, digest, &size) != 1 || size != HASH_BYTES)
                result ← IMPORT_SNAPSHOT_IO;
            else for (size_t index ← 0; index < HASH_BYTES; ++index) {
                if (hex[digest[index] >> 4] != expected_digest[2 * index] ||
                    hex[digest[index] & 15] != expected_digest[2 * index + 1]) {
                    result ← IMPORT_SNAPSHOT_IDENTITY;
                    break;
                }
            }
        }
    }
    EVP_MD_CTX_free(verification.hash);
    return result;
}
