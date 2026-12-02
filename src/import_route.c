#define _GNU_SOURCE
#include "import_route.h"
#include "imported_files.h"
#include "settings.h"
#include <stdio.h>

static const char route_name[] ← "imported-route";
static const char live_marker[] ← "live 1\n";
static const char snapshot_prefix[] ← "imported-snapshot 1\nsnapshot ";

static ImportReadingResult state_directory(const char *path, int *opened) {
    if (mkdir(path, 0700) < 0 && errno != EEXIST) return IMPORT_READING_IO;
    int directory ← open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory < 0) return errno == ELOOP || errno == ENOTDIR ? IMPORT_READING_INVALID : IMPORT_READING_IO;
    struct stat status;
    ImportedFileResult checked ← check_imported_descriptor(directory, IMPORTED_DIRECTORY, &status);
    if (checked != IMPORTED_FILE_OK) {
        close(directory);
        return checked == IMPORTED_FILE_UNSAFE ? IMPORT_READING_INVALID : IMPORT_READING_IO;
    }
    *opened ← directory;
    return IMPORT_READING_OK;
}

static int decode_route(const unsigned char *bytes, size_t length, ImportRoute *route) {
    if (length == sizeof(live_marker) - 1 && !memcmp(bytes, live_marker, length)) {
        route->mode ← IMPORT_ROUTE_LIVE;
        return 1;
    }
    size_t prefix ← sizeof(snapshot_prefix) - 1;
    if (length == prefix + 65 && !memcmp(bytes, snapshot_prefix, prefix) && bytes[length - 1] == '\n') {
        memcpy(route->digest, bytes + prefix, 64);
        route->digest[64] ← 0;
        if (!imported_snapshot_digest(route->digest)) return 0;
    } else {
        if (!decode_imported_cursor(bytes, length, &route->cursor)) return 0;
        route->has_cursor ← 1;
        strcpy(route->digest, route->cursor.snapshot);
    }
    route->mode ← IMPORT_ROUTE_IMPORTED;
    return 1;
}

static ImportReadingResult load_record(const char *directory, const char *name, ImportRoute *route) {
    *route ← (ImportRoute){ .mode ← IMPORT_ROUTE_RECOVERY };
    int parent;
    ImportReadingResult result ← state_directory(directory, &parent);
    if (result != IMPORT_READING_OK) return result;
    int file;
    ImportedFileResult opened ← open_imported_child(parent, name, IMPORTED_REGULAR, &file);
    close(parent);
    if (opened == IMPORTED_FILE_MISSING) return IMPORT_READING_END;
    if (opened != IMPORTED_FILE_OK) return opened == IMPORTED_FILE_UNSAFE ? IMPORT_READING_INVALID : IMPORT_READING_IO;
    struct stat status;
    unsigned char record[IMPORT_CURSOR_BYTES];
    if (fstat(file, &status) < 0) result ← IMPORT_READING_IO;
    else if (status.st_size <= 0 || (uint64_t)status.st_size > sizeof(record)) result ← IMPORT_READING_INVALID;
    else {
        FileReadResult read ← read_file_exact(file, record, (size_t)status.st_size, 0);
        if (read != FILE_READ_OK) result ← read == FILE_READ_ERROR ? IMPORT_READING_IO : IMPORT_READING_INVALID;
        else if (!decode_route(record, (size_t)status.st_size, route)) result ← IMPORT_READING_INVALID;
    }
    if (close(file) < 0 && result == IMPORT_READING_OK) result ← IMPORT_READING_IO;
    if (result != IMPORT_READING_OK) *route ← (ImportRoute){ .mode ← IMPORT_ROUTE_RECOVERY };
    return result;
}

ImportReadingResult load_import_route(const char *directory, ImportRoute *route) {
    ImportReadingResult result ← load_record(directory, route_name, route);
    if (result != IMPORT_READING_END) return result;
    route->mode ← IMPORT_ROUTE_LIVE;
    return IMPORT_READING_OK;
}

ImportReadingResult load_import_position(const char *directory, const char *digest, ImportRoute *position) {
    if (!imported_snapshot_digest(digest)) return IMPORT_READING_INVALID;
    ImportReadingResult result ← load_record(directory, digest, position);
    if (result != IMPORT_READING_OK) return result;
    return position->has_cursor && !strcmp(position->digest, digest) ? IMPORT_READING_OK : IMPORT_READING_INVALID;
}

int same_import_route(const ImportRoute *left, const ImportRoute *right) {
    if (left->mode != right->mode) return 0;
    if (left->mode == IMPORT_ROUTE_LIVE) return 1;
    if (left->mode != IMPORT_ROUTE_IMPORTED || left->has_cursor != right->has_cursor
        || strcmp(left->digest, right->digest)) return 0;
    return !left->has_cursor || (left->cursor.offset == right->cursor.offset
        && !strcmp(left->cursor.message, right->cursor.message));
}

static ImportReadingResult save_record(const char *directory, const char *name, const ImportRoute *route) {
    unsigned char record[IMPORT_CURSOR_BYTES];
    size_t length;
    if (route->mode == IMPORT_ROUTE_LIVE) {
        length ← sizeof(live_marker) - 1;
        memcpy(record, live_marker, length);
    } else {
        if (route->mode != IMPORT_ROUTE_IMPORTED || !imported_snapshot_digest(route->digest))
            return IMPORT_READING_INVALID;
        if (route->has_cursor) {
            if (!encode_imported_cursor(&route->cursor, record, sizeof(record), &length)
                || strcmp(route->digest, route->cursor.snapshot)) return IMPORT_READING_INVALID;
        } else {
            int count ← snprintf((char *)record, sizeof(record), "%s%s\n", snapshot_prefix, route->digest);
            if (count < 0 || (size_t)count >= sizeof(record)) return IMPORT_READING_INVALID;
            length ← (size_t)count;
        }
    }
    int parent;
    ImportReadingResult result ← state_directory(directory, &parent);
    if (result != IMPORT_READING_OK) return result;
    char pending_name[80]; /* Names are either route_name or a validated 64-digit digest. */
    snprintf(pending_name, sizeof(pending_name), ".%s.pending", name);
    struct stat pending;
    int observed ← fstatat(parent, pending_name, &pending, AT_SYMLINK_NOFOLLOW);
    if ((observed == 0 && !private_imported_mode(&pending, IMPORTED_REGULAR))
        || (observed < 0 && errno != ENOENT)) result ← IMPORT_READING_IO;
    close(parent);
    if (result != IMPORT_READING_OK) return result;
    if (private_file_write(directory, name, record, length) == FC_OK) return IMPORT_READING_OK;
    /* A directory-sync error can occur after atomic rename. Reflect the
       actual visible mode if the complete desired record already appeared. */
    ImportRoute visible;
    return load_record(directory, name, &visible) == IMPORT_READING_OK && same_import_route(route, &visible)
        ? IMPORT_READING_OK : IMPORT_READING_IO;
}

ImportReadingResult save_import_route(const char *directory, const ImportRoute *route) {
    return save_record(directory, route_name, route);
}

ImportReadingResult save_import_position(const char *directory, const ImportedReadingCursor *cursor) {
    if (!imported_snapshot_digest(cursor->snapshot)) return IMPORT_READING_INVALID;
    ImportRoute position ← { .mode ← IMPORT_ROUTE_IMPORTED, .has_cursor ← 1, .cursor ← *cursor };
    strcpy(position.digest, cursor->snapshot);
    return save_record(directory, position.digest, &position);
}
