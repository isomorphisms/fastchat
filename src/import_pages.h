#ifndef FASTCHAT_IMPORT_PAGES_H
#define FASTCHAT_IMPORT_PAGES_H
#include "file_window.h"

enum { IMPORT_PAGE_STRIDE ← FILE_WINDOW_BYTES - 3, IMPORT_CURSOR_BYTES ← 208 };
typedef enum {
    IMPORT_PAGE_PREVIOUS, IMPORT_PAGE_NEXT, IMPORT_PAGE_START
} ImportedPageDirection;
typedef struct {
    uint64_t offset;
    size_t length;
    unsigned char bytes[FILE_WINDOW_BYTES];
    int has_invalid_utf8, has_nul;
} ImportedPage;
typedef struct {
    char snapshot[65], message[65];
    uint64_t offset;
} ImportedReadingCursor;

/* A page offset is a deterministic cut, or the exact EOF offset. The fd is
   borrowed from a verified immutable store. Text flags never change bytes. */
FileReadResult read_imported_page(int file, uint64_t extent, uint64_t offset, ImportedPage *page);
/* At a navigation end the destination stays at the current cut. EOF can be
   restored explicitly and Previous then reaches the last nonempty page. */
FileReadResult move_imported_page(int file, uint64_t extent, uint64_t offset,
                                  ImportedPageDirection direction, uint64_t *destination);

/* The caller resolves selected_message from the same admitted view as body,
   or supplies NULL for an absent or unselected message. */
FileReadResult validate_imported_cursor(const ImportedReadingCursor *cursor, const char *snapshot,
                                        const char *selected_message, int body, uint64_t extent);
/* The wire record has exact ordered LF lines and no trailing data. Encoding
   writes length-delimited bytes, with no NUL in the resulting record. */
int encode_imported_cursor(const ImportedReadingCursor *cursor, unsigned char *bytes,
                           size_t capacity, size_t *length);
int decode_imported_cursor(const unsigned char *bytes, size_t length, ImportedReadingCursor *cursor);
#endif
