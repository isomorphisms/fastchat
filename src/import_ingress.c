#define _GNU_SOURCE
#include "import_ingress.h"
#include "import_layout.h"
#include "import_publish.h"
#include <inttypes.h>
#include <stdio.h>

static ImportIngressResult from_file(ImportedFileResult result) {
    if (result == IMPORTED_FILE_OK) return IMPORT_INGRESS_OK;
    return result == IMPORTED_FILE_IO ? IMPORT_INGRESS_IO : IMPORT_INGRESS_REFUSED;
}

static ImportIngressResult stable_source(int descriptor, ImportedEntryKind kind, const struct stat *before) {
    struct stat after;
    ImportIngressResult result ← from_file(check_imported_descriptor(descriptor, kind, &after));
    if (result != IMPORT_INGRESS_OK) return result;
    return same_state(before, &after) ? IMPORT_INGRESS_OK : IMPORT_INGRESS_REFUSED;
}

static ImportIngressResult copy_bytes(int input, int output, uint64_t remaining) {
    unsigned char buffer[4096];
    while (remaining) {
        size_t want ← remaining > sizeof(buffer) ? sizeof(buffer) : (size_t)remaining;
        ssize_t read_now ← read(input, buffer, want);
        if (read_now < 0 && errno == EINTR) continue;
        if (read_now < 0) return IMPORT_INGRESS_IO;
        if (read_now == 0) return IMPORT_INGRESS_REFUSED;
        size_t length ← (size_t)read_now;
        for (size_t offset ← 0; offset < length;) {
            ssize_t written ← write(output, buffer + offset, length - offset);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) return IMPORT_INGRESS_IO;
            offset += (size_t)written;
        }
        remaining -= length;
    }
    return IMPORT_INGRESS_OK;
}

static ImportIngressResult copy_leaf(int input, int parent, EntryKind level,
                                     const char *name, uint64_t *budget) {
    struct stat original;
    ImportIngressResult result ← from_file(check_imported_descriptor(input, IMPORTED_REGULAR, &original));
    if (result != IMPORT_INGRESS_OK) return result;
    if (original.st_size < 0) return IMPORT_INGRESS_REFUSED;
    uint64_t length ← (uint64_t)original.st_size;
    if (length > *budget || !allowed_leaf_size(level, name, length)) return IMPORT_INGRESS_LIMIT;
    *budget -= length;
    int output;
    do { output ← openat(parent, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600); }
    while (output < 0 && errno == EINTR);
    if (output < 0) return IMPORT_INGRESS_IO;
    result ← copy_bytes(input, output, length);
    if (result == IMPORT_INGRESS_OK) result ← stable_source(input, IMPORTED_REGULAR, &original);
    if (result == IMPORT_INGRESS_OK && fchmod(output, 0400) < 0) result ← IMPORT_INGRESS_IO;
    if (close(output) < 0 && result == IMPORT_INGRESS_OK) result ← IMPORT_INGRESS_IO;
    return result;
}

static ImportIngressResult copy_directory(int source, int stage, EntryKind level, uint64_t *budget);

static ImportIngressResult copy_entry(int source, int stage, EntryKind level,
                                      EntryKind child, const char *name, uint64_t *budget) {
    int input;
    ImportIngressResult result ← from_file(open_imported_child(source, name,
        child == LEAF ? IMPORTED_REGULAR : IMPORTED_DIRECTORY, &input));
    if (result != IMPORT_INGRESS_OK) return result;
    if (child == LEAF) result ← copy_leaf(input, stage, level, name, budget);
    else if (mkdirat(stage, name, 0700) < 0) result ← IMPORT_INGRESS_IO;
    else {
        int directory;
        result ← from_file(open_imported_child(stage, name, IMPORTED_DIRECTORY, &directory));
        if (result == IMPORT_INGRESS_OK) {
            result ← copy_directory(input, directory, child, budget);
            if (close(directory) < 0 && result == IMPORT_INGRESS_OK) result ← IMPORT_INGRESS_IO;
        }
    }
    if (close(input) < 0 && result == IMPORT_INGRESS_OK) result ← IMPORT_INGRESS_IO;
    return result;
}

static ImportIngressResult copy_directory(int source, int stage, EntryKind level, uint64_t *budget) {
    struct stat original;
    ImportIngressResult result ← from_file(check_imported_descriptor(source, IMPORTED_DIRECTORY, &original));
    if (result != IMPORT_INGRESS_OK) return result;
    DIR *entries ← snapshot_entries(source);
    if (!entries) return IMPORT_INGRESS_IO;
    unsigned seen ← 0;
    size_t count ← 0;
    while (result == IMPORT_INGRESS_OK) {
        errno ← 0;
        struct dirent *entry ← readdir(entries);
        if (!entry) {
            if (errno) result ← IMPORT_INGRESS_IO;
            break;
        }
        const char *name ← entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        if (++count > directories[level].entry_limit) {
            result ← IMPORT_INGRESS_LIMIT;
            break;
        }
        EntryKind child;
        if (!classify(level, name, &child, &seen)) result ← IMPORT_INGRESS_REFUSED;
        else if (level != ROOT || strcmp(name, "complete"))
            result ← copy_entry(source, stage, level, child, name, budget);
    }
    if (closedir(entries) < 0 && result == IMPORT_INGRESS_OK) result ← IMPORT_INGRESS_IO;
    if (result != IMPORT_INGRESS_OK) return result;
    if (!required_entries(level, seen)) return IMPORT_INGRESS_REFUSED;
    if (level == ROOT) {
        result ← copy_entry(source, stage, ROOT, LEAF, "complete", budget);
        if (result != IMPORT_INGRESS_OK) return result;
    }
    return stable_source(source, IMPORTED_DIRECTORY, &original);
}

/* A stage contains only paths this worker created from the v1 grammar.
   Keep the same finite depth when tearing down a partial stage. */
static int remove_tree(int stage, EntryKind level) {
    DIR *entries ← snapshot_entries(stage);
    if (!entries) return 0;
    int clean ← 1;
    unsigned seen ← 0;
    for (;;) {
        errno ← 0;
        struct dirent *entry ← readdir(entries);
        if (!entry) {
            if (errno) clean ← 0;
            break;
        }
        const char *name ← entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        EntryKind child;
        if (!classify(level, name, &child, &seen)) clean ← 0;
        else if (child == LEAF) {
            if (unlinkat(stage, name, 0) < 0) clean ← 0;
        } else {
            int directory;
            if (open_imported_child(stage, name, IMPORTED_DIRECTORY, &directory) != IMPORTED_FILE_OK)
                clean ← 0;
            else {
                if (!remove_tree(directory, child)) clean ← 0;
                if (close(directory) < 0) clean ← 0;
                if (unlinkat(stage, name, AT_REMOVEDIR) < 0) clean ← 0;
            }
        }
    }
    if (closedir(entries) < 0) clean ← 0;
    return clean;
}

static ImportIngressResult from_publication(ImportPublishResult result) {
    switch (result) {
    case IMPORT_PUBLISH_OK: return IMPORT_INGRESS_OK;
    case IMPORT_PUBLISH_REFUSED: return IMPORT_INGRESS_REFUSED;
    case IMPORT_PUBLISH_EXISTS: return IMPORT_INGRESS_EXISTS;
    case IMPORT_PUBLISH_UNSUPPORTED: return IMPORT_INGRESS_UNSUPPORTED;
    case IMPORT_PUBLISH_IO: return IMPORT_INGRESS_IO;
    }
    return IMPORT_INGRESS_IO;
}

static int reserve_stage(int store, char *stage, size_t capacity) {
    for (unsigned slot ← 0; slot < 64; ++slot) {
        int n ← snprintf(stage, capacity, ".incoming-ingress-%jd-%u", (intmax_t)getpid(), slot);
        if (n < 0 || (size_t)n >= capacity) return 0;
        if (mkdirat(store, stage, 0700) == 0) return 1;
        if (errno != EEXIST) return 0;
    }
    return 0;
}

ImportIngressResult ingest_imported_snapshot(int source, int store, const char *expected_digest,
                                             uint64_t byte_budget) {
    _Static_assert(sizeof(off_t) >= 8, "snapshot copies require 64-bit off_t");
    if (!imported_snapshot_digest(expected_digest)) return IMPORT_INGRESS_REFUSED;
    struct stat source_state, store_state;
    ImportIngressResult result ← from_file(check_imported_descriptor(source, IMPORTED_DIRECTORY, &source_state));
    if (result != IMPORT_INGRESS_OK) return result;
    result ← from_file(check_imported_descriptor(store, IMPORTED_DIRECTORY, &store_state));
    if (result != IMPORT_INGRESS_OK) return result;
    if (source_state.st_dev == store_state.st_dev && source_state.st_ino == store_state.st_ino)
        return IMPORT_INGRESS_REFUSED;

    char staged_name[64];
    if (!reserve_stage(store, staged_name, sizeof(staged_name))) return IMPORT_INGRESS_IO;
    int stage;
    result ← from_file(open_imported_child(store, staged_name, IMPORTED_DIRECTORY, &stage));
    if (result == IMPORT_INGRESS_OK) {
        result ← copy_directory(source, stage, ROOT, &byte_budget);
        if (result == IMPORT_INGRESS_OK)
            result ← from_publication(publish_imported_snapshot(store, staged_name, expected_digest));
        int clean ← result == IMPORT_INGRESS_OK || remove_tree(stage, ROOT);
        if (close(stage) < 0 && result != IMPORT_INGRESS_OK) clean ← 0;
        if (!clean) return IMPORT_INGRESS_CLEANUP;
    }
    if (result != IMPORT_INGRESS_OK && unlinkat(store, staged_name, AT_REMOVEDIR) < 0)
        return IMPORT_INGRESS_CLEANUP;
    return result;
}
