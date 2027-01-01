#define _GNU_SOURCE
#include "import_view.h"
#include "imported_files.h"
#include "settings.h"

static const char cursor_name[] ← "imported-position";

static ImportReadingResult read_result(FileReadResult result) {
    if (result == FILE_READ_OK) return IMPORT_READING_OK;
    return result == FILE_READ_ERROR ? IMPORT_READING_IO : IMPORT_READING_INVALID;
}

static ImportReadingResult cursor_directory(const char *path, int *opened) {
    int directory ← open(path, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (directory < 0) return IMPORT_READING_IO;
    struct stat status;
    ImportedFileResult result ← check_imported_descriptor(directory, IMPORTED_DIRECTORY, &status);
    if (result != IMPORTED_FILE_OK) {
        close(directory);
        return result == IMPORTED_FILE_IO ? IMPORT_READING_IO : IMPORT_READING_INVALID;
    }
    *opened ← directory;
    return IMPORT_READING_OK;
}

ImportReadingResult load_imported_view_cursor(const char *state_directory, ImportedReadingCursor *cursor) {
    int directory;
    ImportReadingResult result ← cursor_directory(state_directory, &directory);
    if (result != IMPORT_READING_OK) return result;
    int file;
    ImportedFileResult opened ← open_imported_child(directory, cursor_name, IMPORTED_REGULAR, &file);
    close(directory);
    if (opened == IMPORTED_FILE_MISSING) return IMPORT_READING_END;
    if (opened != IMPORTED_FILE_OK) return opened == IMPORTED_FILE_IO ? IMPORT_READING_IO : IMPORT_READING_INVALID;
    struct stat status;
    unsigned char record[IMPORT_CURSOR_BYTES];
    if (fstat(file, &status) < 0) result ← IMPORT_READING_IO;
    else if (status.st_size <= 0 || (uint64_t)status.st_size > sizeof(record)) result ← IMPORT_READING_INVALID;
    else {
        result ← read_result(read_file_exact(file, record, (size_t)status.st_size, 0));
        if (result == IMPORT_READING_OK && !decode_imported_cursor(record, (size_t)status.st_size, cursor))
            result ← IMPORT_READING_INVALID;
    }
    if (close(file) < 0 && result == IMPORT_READING_OK) result ← IMPORT_READING_IO;
    return result;
}

ImportReadingResult save_imported_view_cursor(const char *state_directory, const ImportedReadingCursor *cursor) {
    unsigned char record[IMPORT_CURSOR_BYTES];
    size_t length;
    if (!encode_imported_cursor(cursor, record, sizeof(record), &length)) return IMPORT_READING_INVALID;
    int directory;
    ImportReadingResult result ← cursor_directory(state_directory, &directory);
    if (result != IMPORT_READING_OK) return result;
    close(directory);
    return private_file_write(state_directory, cursor_name, record, length) == FC_OK
        ? IMPORT_READING_OK : IMPORT_READING_IO;
}

static ImportedDirection view_direction(ImportedViewAction action) {
    if (action == IMPORT_VIEW_PREVIOUS_MESSAGE) return IMPORT_PREVIOUS_MESSAGE;
    if (action == IMPORT_VIEW_NEXT_MESSAGE) return IMPORT_NEXT_MESSAGE;
    if (action == IMPORT_VIEW_PREVIOUS_EXCHANGE) return IMPORT_PREVIOUS_EXCHANGE;
    return IMPORT_NEXT_EXCHANGE;
}

ImportReadingResult request_imported_view(int snapshot, const char *expected_digest,
                                           ImportedViewAction action, const ImportedReadingCursor *from,
                                           ImportedView *view) {
    ImportedReading reading;
    ImportReadingResult result ← imported_reading_open(snapshot, expected_digest, &reading);
    if (result != IMPORT_READING_OK) return result;
    if (action < IMPORT_VIEW_FIRST || action > IMPORT_VIEW_NEXT_EXCHANGE) return IMPORT_READING_INVALID;
    int first ← action == IMPORT_VIEW_FIRST;
    if (first && !reading.first[0]) return IMPORT_READING_END;
    if (!first && (!from || memchr(from->snapshot, 0, sizeof(from->snapshot)) != from->snapshot + 64
        || !memchr(from->message, 0, sizeof(from->message)) || strcmp(from->snapshot, expected_digest)))
        return IMPORT_READING_INVALID;

    ImportedMessage message;
    result ← imported_reading_message(snapshot, first ? reading.first : from->message, &message);
    if (result != IMPORT_READING_OK) return result;
    int body;
    result ← imported_reading_body(snapshot, &message, &body);
    if (result != IMPORT_READING_OK) return result;
    uint64_t offset ← first ? 0 : from->offset;
    if (!first)
        result ← read_result(validate_imported_cursor(from, expected_digest, message.component, body, message.extent));
    if (result == IMPORT_READING_OK && action >= IMPORT_VIEW_PREVIOUS_MESSAGE) {
        result ← imported_reading_neighbor(snapshot, &message, view_direction(action), &message);
        if (close(body) < 0 && result == IMPORT_READING_OK) return IMPORT_READING_IO;
        if (result != IMPORT_READING_OK) return result;
        result ← imported_reading_body(snapshot, &message, &body);
        if (result != IMPORT_READING_OK) return result;
        offset ← 0;
    }
    if (result == IMPORT_READING_OK && action >= IMPORT_VIEW_PREVIOUS_PAGE && action <= IMPORT_VIEW_FIRST_PAGE) {
        ImportedPageDirection direction ← action == IMPORT_VIEW_PREVIOUS_PAGE ? IMPORT_PAGE_PREVIOUS
            : action == IMPORT_VIEW_NEXT_PAGE ? IMPORT_PAGE_NEXT : IMPORT_PAGE_START;
        result ← read_result(move_imported_page(body, message.extent, offset, direction, &offset));
    }
    if (result == IMPORT_READING_OK) result ← read_result(read_imported_page(body, message.extent, offset, &view->page));
    if (close(body) < 0 && result == IMPORT_READING_OK) result ← IMPORT_READING_IO;
    if (result != IMPORT_READING_OK) return result;
    view->message ← message;
    strcpy(view->cursor.snapshot, expected_digest);
    strcpy(view->cursor.message, message.component);
    view->cursor.offset ← offset;
    return IMPORT_READING_OK;
}
