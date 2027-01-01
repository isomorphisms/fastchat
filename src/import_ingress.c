#define _GNU_SOURCE
#include "import_ingress.h"
#include "import_layout.h"
#include "import_navigation.h"
#include "import_publish.h"
#include "import_snapshot.h"
#include <inttypes.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>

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

enum { TAR_BLOCK ← 512, TAR_PATH ← sizeof("messages/") + 2 * COMPONENT_BYTES + 2 };

typedef struct {
    const ImportArchiveSource *source;
    uint64_t remaining;
    size_t message_directories;
    int complete;
} Archive;

static ImportIngressResult fill_archive(Archive *archive, void *buffer, size_t length, int *eof) {
    unsigned char *bytes ← buffer;
    if (eof) *eof ← 0;
    for (size_t offset ← 0; offset < length;) {
        ssize_t amount ← archive->source->read(archive->source->context, bytes + offset, length - offset);
        if (amount < 0 && errno == EINTR) continue;
        if (amount < 0 || (size_t)amount > length - offset) return IMPORT_INGRESS_IO;
        if (amount == 0) {
            if (offset || !eof) return IMPORT_INGRESS_REFUSED;
            *eof ← 1;
            return IMPORT_INGRESS_OK;
        }
        if ((uint64_t)amount > archive->remaining) return IMPORT_INGRESS_LIMIT;
        archive->remaining -= (uint64_t)amount;
        offset += (size_t)amount;
    }
    return IMPORT_INGRESS_OK;
}

static int all_zero(const unsigned char *bytes, size_t length) {
    for (size_t i ← 0; i < length; ++i) if (bytes[i]) return 0;
    return 1;
}

static int tar_octal(const unsigned char *field, size_t size, uint64_t *value) {
    size_t index ← 0;
    while (index < size && field[index] == ' ') ++index;
    size_t start ← index;
    *value ← 0;
    while (index < size && field[index] >= '0' && field[index] <= '7') {
        unsigned digit ← field[index++] - '0';
        if (*value > (UINT64_MAX - digit) ÷ 8) return 0;
        *value ← 8 × *value + digit;
    }
    if (index == start || index == size) return 0;
    for (; index < size; ++index) if (field[index] && field[index] != ' ') return 0;
    return 1;
}

static size_t field_length(const unsigned char *field, size_t size) {
    size_t end ← 0;
    while (end < size && field[end]) ++end;
    return all_zero(field + end, size - end) ? end : SIZE_MAX;
}

static int tar_header(const unsigned char header[TAR_BLOCK], char path[TAR_PATH],
                      uint64_t *length, int *directory) {
    uint64_t checksum;
    if (memcmp(header + 257, "ustar\0" "00", 8) || !all_zero(header + 157, 100) ||
        !tar_octal(header + 148, 8, &checksum) || !tar_octal(header + 124, 12, length)) return 0;
    unsigned actual ← 0;
    for (size_t i ← 0; i < TAR_BLOCK; ++i) actual += i >= 148 && i < 156 ? ' ' : header[i];
    if (checksum != actual) return 0;
    *directory ← header[156] == '5';
    if (*directory ? *length != 0 : header[156] != '0' && header[156] != 0) return 0;
    size_t name ← field_length(header, 100), prefix ← field_length(header + 345, 155);
    if (!name || name >= TAR_PATH || prefix >= TAR_PATH || name + prefix + !!prefix >= TAR_PATH) return 0;
    size_t offset ← 0;
    if (prefix) {
        memcpy(path, header + 345, prefix);
        path[prefix] ← '/';
        offset ← prefix + 1;
    }
    memcpy(path + offset, header, name);
    size_t end ← offset + name;
    if (path[end - 1] == '/') {
        if (!*directory) return 0;
        --end;
    }
    path[end] ← '\0';
    return end > 0;
}

static ImportIngressResult archive_leaf(Archive *archive, int parent, EntryKind kind,
                                         const char *name, uint64_t length) {
    if (!allowed_leaf_size(kind, name, length) || length > archive->remaining) return IMPORT_INGRESS_LIMIT;
    if (kind == ROOT && !strcmp(name, "complete")) {
        static const char marker[] ← "complete 1\n";
        char bytes[sizeof(marker) - 1];
        if (archive->complete || length != sizeof(bytes)) return IMPORT_INGRESS_REFUSED;
        ImportIngressResult result ← fill_archive(archive, bytes, sizeof(bytes), NULL);
        if (result != IMPORT_INGRESS_OK) return result;
        if (memcmp(bytes, marker, sizeof(bytes))) return IMPORT_INGRESS_REFUSED;
        archive->complete ← 1;
        return IMPORT_INGRESS_OK;
    }
    int output ← openat(parent, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (output < 0) return errno == EEXIST ? IMPORT_INGRESS_REFUSED : IMPORT_INGRESS_IO;
    unsigned char buffer[4096];
    ImportIngressResult result ← IMPORT_INGRESS_OK;
    while (result == IMPORT_INGRESS_OK && length) {
        size_t amount ← length > sizeof(buffer) ? sizeof(buffer) : (size_t)length;
        result ← fill_archive(archive, buffer, amount, NULL);
        for (size_t offset ← 0; result == IMPORT_INGRESS_OK && offset < amount;) {
            ssize_t written ← write(output, buffer + offset, amount - offset);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) result ← IMPORT_INGRESS_IO;
            else offset += (size_t)written;
        }
        length -= amount;
    }
    if (result == IMPORT_INGRESS_OK && fchmod(output, 0400) < 0) result ← IMPORT_INGRESS_IO;
    if (close(output) < 0 && result == IMPORT_INGRESS_OK) result ← IMPORT_INGRESS_IO;
    return result;
}

static ImportIngressResult archive_member(Archive *archive, int parent, EntryKind level,
                                           char *path, int directory, uint64_t length) {
    char *rest ← strchr(path, '/');
    unsigned seen ← 0;
    EntryKind kind;
    if (rest) *rest++ ← 0;
    if (!classify(level, path, &kind, &seen)) return IMPORT_INGRESS_REFUSED;
    if (rest) {
        if (kind == LEAF) return IMPORT_INGRESS_REFUSED;
        int child;
        ImportIngressResult result ← from_file(open_imported_child(parent, path, IMPORTED_DIRECTORY, &child));
        if (result != IMPORT_INGRESS_OK) return result;
        result ← archive_member(archive, child, kind, rest, directory, length);
        if (close(child) < 0 && result == IMPORT_INGRESS_OK) result ← IMPORT_INGRESS_IO;
        return result;
    }
    if (directory != (kind != LEAF)) return IMPORT_INGRESS_REFUSED;
    if (!directory) return archive_leaf(archive, parent, level, path, length);
    if (kind == MESSAGE && ++archive->message_directories > MESSAGE_LIMIT) return IMPORT_INGRESS_LIMIT;
    if (mkdirat(parent, path, 0700) < 0) return errno == EEXIST ? IMPORT_INGRESS_REFUSED : IMPORT_INGRESS_IO;
    return IMPORT_INGRESS_OK;
}

static ImportIngressResult extract_archive(Archive *archive, int stage) {
    unsigned char block[TAR_BLOCK];
    int zeros ← 0;
    for (;;) {
        int eof;
        ImportIngressResult result ← fill_archive(archive, block, sizeof(block), &eof);
        if (result != IMPORT_INGRESS_OK) return result;
        if (eof) break;
        if (all_zero(block, sizeof(block))) {
            if (zeros < 2) ++zeros;
            continue;
        }
        char path[TAR_PATH];
        uint64_t length;
        int directory;
        if (zeros || !tar_header(block, path, &length, &directory)) return IMPORT_INGRESS_REFUSED;
        result ← archive_member(archive, stage, ROOT, path, directory, length);
        if (result != IMPORT_INGRESS_OK) return result;
        size_t padding ← (TAR_BLOCK - (size_t)(length % TAR_BLOCK)) % TAR_BLOCK;
        result ← fill_archive(archive, block, padding, NULL);
        if (result != IMPORT_INGRESS_OK) return result;
        if (!all_zero(block, padding)) return IMPORT_INGRESS_REFUSED;
    }
    if (zeros != 2 || !archive->complete) return IMPORT_INGRESS_REFUSED;
    if (archive->source->finish && !archive->source->finish(archive->source->context)) return IMPORT_INGRESS_IO;
    int complete ← openat(stage, "complete", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0400);
    if (complete < 0) return IMPORT_INGRESS_IO;
    static const char marker[] ← "complete 1\n";
    ssize_t written;
    do { written ← write(complete, marker, sizeof(marker) - 1); } while (written < 0 && errno == EINTR);
    return close(complete) == 0 && written == (ssize_t)sizeof(marker) - 1 ? IMPORT_INGRESS_OK : IMPORT_INGRESS_IO;
}

typedef struct {
    char component[IMPORT_COMPONENT_CAPACITY];
    size_t parent;
    unsigned visit;
} ArchiveNode;

static ImportIngressResult from_reading(ImportReadingResult result) {
    if (result == IMPORT_READING_OK) return IMPORT_INGRESS_OK;
    return result == IMPORT_READING_IO ? IMPORT_INGRESS_IO : IMPORT_INGRESS_REFUSED;
}

static int compare_nodes(const void *key, const void *node) {
    return strcmp(key, ((const ArchiveNode *)node)->component);
}

static ImportIngressResult collect_nodes(int snapshot, ArchiveNode *nodes, size_t length) {
    int messages;
    ImportIngressResult result ← from_file(open_imported_child(snapshot, "messages", IMPORTED_DIRECTORY, &messages));
    if (result != IMPORT_INGRESS_OK) return result;
    DIR *directory ← snapshot_entries(messages);
    if (close(messages) < 0 || !directory) result ← IMPORT_INGRESS_IO;
    size_t used ← 0;
    while (result == IMPORT_INGRESS_OK) {
        errno ← 0;
        struct dirent *entry ← readdir(directory);
        if (!entry) {
            if (errno) result ← IMPORT_INGRESS_IO;
            else if (used != length) result ← IMPORT_INGRESS_REFUSED;
            break;
        }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        if (used == length || !imported_message_component(entry->d_name)) result ← IMPORT_INGRESS_REFUSED;
        else strcpy(nodes[used++].component, entry->d_name);
    }
    if (directory && closedir(directory) < 0 && result == IMPORT_INGRESS_OK) result ← IMPORT_INGRESS_IO;
    if (result == IMPORT_INGRESS_OK) qsort(nodes, length, sizeof(*nodes), compare_nodes);
    return result;
}

static ImportIngressResult verify_archive_body(int snapshot, const ImportedMessage *message, EVP_MD_CTX *hash) {
    int file;
    ImportIngressResult result ← from_file(open_imported_message_file(snapshot, message->component, "body", &file));
    if (result != IMPORT_INGRESS_OK) return result;
    struct stat status;
    result ← from_file(check_imported_descriptor(file, IMPORTED_REGULAR, &status));
    if (result == IMPORT_INGRESS_OK && ((status.st_mode & 0222) || status.st_size < 0 ||
                                       (uint64_t)status.st_size != message->extent)) result ← IMPORT_INGRESS_REFUSED;
    if (result == IMPORT_INGRESS_OK && EVP_DigestInit_ex(hash, EVP_sha256(), NULL) != 1) result ← IMPORT_INGRESS_IO;
    uint64_t remaining ← message->extent;
    while (result == IMPORT_INGRESS_OK && remaining) {
        unsigned char bytes[4096];
        size_t amount ← remaining > sizeof(bytes) ? sizeof(bytes) : (size_t)remaining;
        ssize_t got ← read(file, bytes, amount);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) result ← IMPORT_INGRESS_IO;
        else if (!got) result ← IMPORT_INGRESS_REFUSED;
        else if (EVP_DigestUpdate(hash, bytes, (size_t)got) != 1) result ← IMPORT_INGRESS_IO;
        else remaining -= (size_t)got;
    }
    if (result == IMPORT_INGRESS_OK) result ← stable_source(file, IMPORTED_REGULAR, &status);
    if (close(file) < 0 && result == IMPORT_INGRESS_OK) result ← IMPORT_INGRESS_IO;
    if (result != IMPORT_INGRESS_OK) return result;
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned length;
    if (EVP_DigestFinal_ex(hash, digest, &length) != 1 || length != 32) return IMPORT_INGRESS_IO;
    static const char hex[] ← "0123456789abcdef";
    for (size_t index ← 0; index < length; ++index)
        if (message->body_digest[2 × index] != hex[digest[index] >> 4] ||
            message->body_digest[2 × index + 1] != hex[digest[index] & 15]) return IMPORT_INGRESS_REFUSED;
    return IMPORT_INGRESS_OK;
}

static ImportIngressResult verify_archive_nodes(int snapshot, const ImportedReading *reading,
                                                ArchiveNode *nodes, EVP_MD_CTX *hash) {
    size_t length ← (size_t)reading->nodes, selected ← 0;
    for (size_t index ← 0; index < length; ++index) {
        ImportedMessage message;
        ImportReadingResult result ← imported_reading_message(snapshot, nodes[index].component, &message);
        if (result == IMPORT_READING_OK) ++selected;
        else if (result != IMPORT_READING_UNSELECTED) return from_reading(result);
        nodes[index].parent ← SIZE_MAX;
        if (strcmp(message.parent, "unknown") && strcmp(message.parent, "none")) {
            const ArchiveNode *ancestor ← bsearch(message.parent, nodes, length, sizeof(*nodes), compare_nodes);
            if (!ancestor) return IMPORT_INGRESS_REFUSED;
            nodes[index].parent ← (size_t)(ancestor - nodes);
        }
        ImportIngressResult body ← verify_archive_body(snapshot, &message, hash);
        if (body != IMPORT_INGRESS_OK) return body;
    }
    if (selected != reading->count) return IMPORT_INGRESS_REFUSED;
    for (size_t index ← 0; index < length; ++index) {
        size_t cursor ← index;
        while (cursor != SIZE_MAX && !nodes[cursor].visit) {
            nodes[cursor].visit ← 1;
            cursor ← nodes[cursor].parent;
        }
        if (cursor != SIZE_MAX && nodes[cursor].visit == 1) return IMPORT_INGRESS_REFUSED;
        for (cursor ← index; cursor != SIZE_MAX && nodes[cursor].visit == 1; cursor ← nodes[cursor].parent)
            nodes[cursor].visit ← 2;
    }
    return IMPORT_INGRESS_OK;
}

static ImportIngressResult verify_archive_order(int snapshot, const ImportedReading *reading) {
    char current[IMPORT_COMPONENT_CAPACITY], previous[IMPORT_COMPONENT_CAPACITY] ← {0};
    strcpy(current, reading->first);
    ImportedMessage exchange ← {0};
    for (uint64_t index ← 0; index < reading->count; ++index) {
        ImportedMessage message;
        ImportReadingResult result ← imported_reading_message(snapshot, current, &message);
        if (result != IMPORT_READING_OK) return from_reading(result);
        if (strcmp(message.previous, previous)) return IMPORT_INGRESS_REFUSED;
        if (!index || message.role == IMPORT_PERSON) {
            if (strcmp(message.exchange, current) || strcmp(message.previous_exchange, exchange.component) ||
                (index && strcmp(current, exchange.next_exchange))) return IMPORT_INGRESS_REFUSED;
            exchange ← message;
        } else if (strcmp(message.exchange, exchange.component)) return IMPORT_INGRESS_REFUSED;
        strcpy(previous, current);
        strcpy(current, message.next);
    }
    return !current[0] && !exchange.next_exchange[0] && !strcmp(previous, reading->last)
        ? IMPORT_INGRESS_OK : IMPORT_INGRESS_REFUSED;
}

static ImportIngressResult verify_archive_semantics(int snapshot, const char *digest) {
    ImportedReading reading;
    ImportIngressResult result ← from_reading(imported_reading_open(snapshot, digest, &reading));
    if (result != IMPORT_INGRESS_OK) return result;
    if (reading.nodes > MESSAGE_LIMIT) return IMPORT_INGRESS_LIMIT;
    ArchiveNode *nodes ← calloc(reading.nodes ? (size_t)reading.nodes : 1, sizeof(*nodes));
    EVP_MD_CTX *hash ← EVP_MD_CTX_new();
    if (!nodes || !hash) result ← IMPORT_INGRESS_LIMIT;
    if (result == IMPORT_INGRESS_OK) result ← collect_nodes(snapshot, nodes, (size_t)reading.nodes);
    if (result == IMPORT_INGRESS_OK) result ← verify_archive_nodes(snapshot, &reading, nodes, hash);
    if (result == IMPORT_INGRESS_OK) result ← verify_archive_order(snapshot, &reading);
    EVP_MD_CTX_free(hash);
    free(nodes);
    return result;
}

static ImportIngressResult archive_digest(int stage, char digest[IMPORT_COMPONENT_CAPACITY]) {
    int file;
    ImportIngressResult result ← from_file(open_imported_child(stage, "snapshot", IMPORTED_REGULAR, &file));
    if (result != IMPORT_INGRESS_OK) return result;
    char bytes[IMPORT_COMPONENT_CAPACITY + 1];
    ssize_t got;
    do { got ← read(file, bytes, sizeof(bytes)); } while (got < 0 && errno == EINTR);
    if (close(file) < 0 || got < 0) return IMPORT_INGRESS_IO;
    if (got != IMPORT_COMPONENT_CAPACITY || bytes[IMPORT_COMPONENT_CAPACITY - 1] != '\n') return IMPORT_INGRESS_REFUSED;
    memcpy(digest, bytes, IMPORT_COMPONENT_CAPACITY - 1);
    digest[IMPORT_COMPONENT_CAPACITY - 1] ← 0;
    return imported_snapshot_digest(digest) ? IMPORT_INGRESS_OK : IMPORT_INGRESS_REFUSED;
}

static ImportIngressResult verify_existing_archive(int store, const char *digest) {
    int existing;
    ImportIngressResult result ← from_file(open_imported_snapshot(store, digest, &existing));
    if (result != IMPORT_INGRESS_OK) return result;
    ImportSnapshotResult identity ← verify_imported_snapshot(existing, digest);
    if (identity != IMPORT_SNAPSHOT_OK) result ← identity == IMPORT_SNAPSHOT_IO ? IMPORT_INGRESS_IO : IMPORT_INGRESS_REFUSED;
    else result ← verify_archive_semantics(existing, digest);
    if (close(existing) < 0 && result == IMPORT_INGRESS_OK) return IMPORT_INGRESS_IO;
    return result == IMPORT_INGRESS_OK ? IMPORT_INGRESS_EXISTS : result;
}

ImportIngressResult ingest_imported_archive(const ImportArchiveSource *source, int store, uint64_t byte_budget) {
    if (!source || !source->read) return IMPORT_INGRESS_REFUSED;
    struct stat status;
    ImportIngressResult result ← from_file(check_imported_descriptor(store, IMPORTED_DIRECTORY, &status));
    if (result != IMPORT_INGRESS_OK) return result;
    char name[64];
    if (!reserve_stage(store, name, sizeof(name))) return IMPORT_INGRESS_IO;
    int stage;
    result ← from_file(open_imported_child(store, name, IMPORTED_DIRECTORY, &stage));
    if (result == IMPORT_INGRESS_OK) {
        Archive archive ← {.source ← source, .remaining ← byte_budget};
        char digest[IMPORT_COMPONENT_CAPACITY];
        result ← extract_archive(&archive, stage);
        if (result == IMPORT_INGRESS_OK) result ← archive_digest(stage, digest);
        if (result == IMPORT_INGRESS_OK) result ← verify_archive_semantics(stage, digest);
        if (result == IMPORT_INGRESS_OK) result ← from_publication(publish_imported_snapshot(store, name, digest));
        if (result == IMPORT_INGRESS_EXISTS) result ← verify_existing_archive(store, digest);
        int clean ← result == IMPORT_INGRESS_OK || remove_tree(stage, ROOT);
        if (close(stage) < 0 && result != IMPORT_INGRESS_OK) clean ← 0;
        if (!clean) return IMPORT_INGRESS_CLEANUP;
    }
    if (result != IMPORT_INGRESS_OK && unlinkat(store, name, AT_REMOVEDIR) < 0) return IMPORT_INGRESS_CLEANUP;
    return result;
}
