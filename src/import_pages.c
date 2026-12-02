#define _GNU_SOURCE
#include "import_pages.h"
#include "imported_files.h"
#include "utf8_scalar.h"
#include <inttypes.h>
#include <stdio.h>

static uint64_t terminal_page(uint64_t extent) {
    return extent / IMPORT_PAGE_STRIDE + (extent % IMPORT_PAGE_STRIDE != 0);
}

/* Nominal cuts are one stride apart. Each can move back by 0..3 bytes, so
   any two successive cuts are at most FILE_WINDOW_BYTES apart. */
static FileReadResult page_cut(int file, uint64_t extent, uint64_t ordinal, uint64_t *cut) {
    size_t length;
    if (ordinal == 0 || ordinal == terminal_page(extent)) {
        *cut ← ordinal == 0 ? 0 : extent;
        return read_immutable_file_window(file, extent, *cut, NULL, 0, &length);
    }
    uint64_t nominal ← ordinal * IMPORT_PAGE_STRIDE;
    unsigned char context[6];
    FileReadResult result ← read_immutable_file_window(file, extent, nominal - 3, context,
                                                        sizeof(context), &length);
    if (result != FILE_READ_OK) return result;
    *cut ← nominal;
    for (int before ← 1; before <= 3; before++) {
        size_t start ← (size_t)(3 - before);
        if (utf8_scalar_width(context + start, length - start) > before) {
            *cut ← nominal - (uint64_t)before;
            break;
        }
    }
    return FILE_READ_OK;
}

static FileReadResult page_ordinal(int file, uint64_t extent, uint64_t offset, uint64_t *ordinal) {
    if (extent > INT64_MAX || offset > extent) return FILE_READ_RANGE;
    *ordinal ← terminal_page(offset);
    uint64_t cut;
    FileReadResult result ← page_cut(file, extent, *ordinal, &cut);
    return result == FILE_READ_OK && cut != offset ? FILE_READ_RANGE : result;
}

FileReadResult read_imported_page(int file, uint64_t extent, uint64_t offset, ImportedPage *page) {
    page->length ← 0;
    page->has_invalid_utf8 ← 0;
    page->has_nul ← 0;
    page->offset ← offset;
    uint64_t ordinal;
    FileReadResult result ← page_ordinal(file, extent, offset, &ordinal);
    if (result != FILE_READ_OK || offset == extent) return result;
    uint64_t end;
    result ← page_cut(file, extent, ordinal + 1, &end);
    if (result != FILE_READ_OK) return result;
    result ← read_immutable_file_window(file, extent, offset, page->bytes,
                                        (size_t)(end - offset), &page->length);
    if (result != FILE_READ_OK) return result;
    int valid;
    /* Classify the whole raw page without taking ownership of its bytes. */
    page->has_invalid_utf8 ← utf8_complete_prefix(page->bytes, page->length, &valid) != page->length || !valid;
    page->has_nul ← memchr(page->bytes, 0, page->length) != NULL;
    return FILE_READ_OK;
}

FileReadResult move_imported_page(int file, uint64_t extent, uint64_t offset,
                                  ImportedPageDirection direction, uint64_t *destination) {
    *destination ← offset;
    if (direction != IMPORT_PAGE_START && direction != IMPORT_PAGE_PREVIOUS && direction != IMPORT_PAGE_NEXT)
        return FILE_READ_RANGE;
    uint64_t ordinal;
    FileReadResult result ← page_ordinal(file, extent, offset, &ordinal);
    if (result != FILE_READ_OK) return result;
    uint64_t target ← ordinal;
    if (direction == IMPORT_PAGE_START) target ← 0;
    if (direction == IMPORT_PAGE_PREVIOUS && ordinal) target ← ordinal - 1;
    if (direction == IMPORT_PAGE_NEXT && ordinal + 1 < terminal_page(extent)) target ← ordinal + 1;
    if (target == ordinal) return FILE_READ_OK;
    uint64_t cut;
    result ← page_cut(file, extent, target, &cut);
    if (result == FILE_READ_OK) *destination ← cut;
    return result;
}

FileReadResult validate_imported_cursor(const ImportedReadingCursor *cursor, const char *snapshot,
                                        const char *selected_message, int body, uint64_t extent) {
    if (!imported_snapshot_digest(snapshot) || !imported_message_component(selected_message)
        || !imported_snapshot_digest(cursor->snapshot) || !imported_message_component(cursor->message)
        || strcmp(cursor->snapshot, snapshot) || strcmp(cursor->message, selected_message)) return FILE_READ_RANGE;
    uint64_t ordinal;
    return page_ordinal(body, extent, cursor->offset, &ordinal);
}

static const char cursor_version[] ← "imported-position 1\n";

int encode_imported_cursor(const ImportedReadingCursor *cursor, unsigned char *bytes,
                           size_t capacity, size_t *length) {
    *length ← 0;
    if (!imported_snapshot_digest(cursor->snapshot) || !imported_message_component(cursor->message)
        || cursor->offset > INT64_MAX) return 0;
    char record[IMPORT_CURSOR_BYTES];
    int written ← snprintf(record, sizeof(record), "%ssnapshot %s\nmessage %s\nbyte-offset %" PRIu64 "\n",
                            cursor_version, cursor->snapshot, cursor->message, cursor->offset);
    if (written < 0 || (size_t)written >= sizeof(record) || (size_t)written > capacity) return 0;
    memcpy(bytes, record, (size_t)written);
    *length ← (size_t)written;
    return 1;
}

static int cursor_field(const unsigned char **input, const unsigned char *end,
                        const char *prefix, char *value, size_t capacity) {
    size_t prefix_length ← strlen(prefix);
    if ((size_t)(end - *input) <= prefix_length || memcmp(*input, prefix, prefix_length)) return 0;
    const unsigned char *start ← *input + prefix_length;
    const unsigned char *newline ← memchr(start, '\n', (size_t)(end - start));
    if (!newline) return 0;
    size_t length ← (size_t)(newline - start);
    if (length >= capacity || memchr(start, 0, length)) return 0;
    memcpy(value, start, length);
    value[length] ← 0;
    *input ← newline + 1;
    return 1;
}

static int cursor_offset(const char *digits, uint64_t *offset) {
    if (!*digits || (digits[0] == '0' && digits[1])) return 0;
    *offset ← 0;
    for (; *digits; digits++) {
        if (*digits < '0' || *digits > '9') return 0;
        unsigned digit ← (unsigned)(*digits - '0');
        if (*offset > ((uint64_t)INT64_MAX - digit) / 10) return 0;
        *offset ← *offset * 10 + digit;
    }
    return 1;
}

int decode_imported_cursor(const unsigned char *bytes, size_t length, ImportedReadingCursor *cursor) {
    ImportedReadingCursor candidate ← {0};
    char digits[20];
    size_t version_length ← sizeof(cursor_version) - 1;
    if (length < version_length || length > IMPORT_CURSOR_BYTES || memcmp(bytes, cursor_version, version_length))
        return 0;
    const unsigned char *input ← bytes + version_length, *end ← bytes + length;
    if (!cursor_field(&input, end, "snapshot ", candidate.snapshot, sizeof(candidate.snapshot))
        || !cursor_field(&input, end, "message ", candidate.message, sizeof(candidate.message))
        || !cursor_field(&input, end, "byte-offset ", digits, sizeof(digits)) || input != end
        || !imported_snapshot_digest(candidate.snapshot) || !imported_message_component(candidate.message)
        || !cursor_offset(digits, &candidate.offset)) return 0;
    *cursor ← candidate;
    return 1;
}
