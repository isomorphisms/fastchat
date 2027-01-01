#define _GNU_SOURCE
#include "import_pages.h"
#include "imported_files.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static uint64_t move(int body, uint64_t extent, uint64_t offset, ImportedPageDirection direction) {
    uint64_t destination;
    assert(move_imported_page(body, extent, offset, direction, &destination) == FILE_READ_OK);
    return destination;
}

static int fixture_body(int store, const char *digest, const char *message, uint64_t *extent) {
    int snapshot, body;
    assert(open_imported_snapshot(store, digest, &snapshot) == IMPORTED_FILE_OK);
    assert(open_imported_message_file(snapshot, message, "body", &body) == IMPORTED_FILE_OK);
    assert(close(snapshot) == 0);
    struct stat status;
    assert(fstat(body, &status) == 0 && status.st_size >= 0);
    *extent ← (uint64_t)status.st_size;
    return body;
}

static void compare_page(int file, uint64_t extent, uint64_t offset, ImportedPage *page) {
    unsigned char reference[FILE_WINDOW_BYTES];
    assert(read_imported_page(file, extent, offset, page) == FILE_READ_OK);
    assert(page->offset == offset && page->length <= sizeof(reference));
    assert(pread(file, reference, page->length, (off_t)offset) == (ssize_t)page->length);
    assert(!memcmp(reference, page->bytes, page->length));
}

static void cursor_codec(const ImportedReadingCursor *cursor) {
    unsigned char bytes[IMPORT_CURSOR_BYTES + 1];
    size_t length;
    ImportedReadingCursor restored;
    assert(encode_imported_cursor(cursor, bytes, IMPORT_CURSOR_BYTES, &length));
    assert(!memchr(bytes, 0, length));
    assert(decode_imported_cursor(bytes, length, &restored));
    assert(restored.offset == cursor->offset && !strcmp(restored.snapshot, cursor->snapshot)
        && !strcmp(restored.message, cursor->message));
    assert(!decode_imported_cursor(bytes, length - 1, &restored));
    bytes[length] ← '\n';
    assert(!decode_imported_cursor(bytes, length + 1, &restored));
    bytes[length] ← 0;
    char *offset_field ← strstr((char *)bytes, "byte-offset ");
    assert(offset_field);
    size_t prefix ← (size_t)(offset_field - (char *)bytes) + strlen("byte-offset ");
    static const char *bad_offsets[] ← {"-1\n", "01\n", "9223372036854775808\n", "\n", "1\r\n"};
    for (size_t index ← 0; index < sizeof(bad_offsets) / sizeof(bad_offsets[0]); index++) {
        size_t suffix ← strlen(bad_offsets[index]);
        memcpy(bytes + prefix, bad_offsets[index], suffix);
        assert(!decode_imported_cursor(bytes, prefix + suffix, &restored));
    }
    assert(encode_imported_cursor(cursor, bytes, IMPORT_CURSOR_BYTES, &length));
    bytes[sizeof("imported-position 1\nsnapshot ") - 1] ← 0;
    assert(!decode_imported_cursor(bytes, length, &restored));
    assert(!encode_imported_cursor(cursor, bytes, 1, &length) && !length);
    ImportedReadingCursor max ← *cursor;
    max.offset ← INT64_MAX;
    assert(encode_imported_cursor(&max, bytes, IMPORT_CURSOR_BYTES, &length));
    assert(decode_imported_cursor(bytes, length, &restored) && restored.offset == INT64_MAX);
}

static void long_fixture(int store, const char *digest, const char *replacement) {
    uint64_t extent;
    int body ← fixture_body(store, digest, "reply-long", &extent);
    assert(extent == UINT64_C(64) * 1024 * 1024);
    uint64_t nominal ← UINT64_C(16000) * IMPORT_PAGE_STRIDE;
    uint64_t prior ← nominal - IMPORT_PAGE_STRIDE, cut ← nominal - 1;
    assert(move(body, extent, prior, IMPORT_PAGE_NEXT) == cut);
    assert(move(body, extent, cut, IMPORT_PAGE_PREVIOUS) == prior);
    assert(move(body, extent, cut, IMPORT_PAGE_START) == 0);
    assert(move(body, extent, 0, IMPORT_PAGE_PREVIOUS) == 0);
    assert(lseek(body, 23, SEEK_SET) == 23);
    ImportedPage page;
    compare_page(body, extent, prior, &page);
    assert(page.length == IMPORT_PAGE_STRIDE - 1 && !page.has_invalid_utf8 && !page.has_nul);
    compare_page(body, extent, cut, &page);
    assert(page.length == IMPORT_PAGE_STRIDE + 1 && !page.has_invalid_utf8 && !page.has_nul);
    assert(!memcmp(page.bytes, "\xf0\x9f\x8c\x8d", 4));
    assert(read_imported_page(body, extent, nominal, &page) == FILE_READ_RANGE && !page.length);
    assert(lseek(body, 0, SEEK_CUR) == 23);

    ImportedReadingCursor cursor ← {0};
    strcpy(cursor.snapshot, digest);
    strcpy(cursor.message, "reply-long");
    cursor.offset ← cut;
    cursor_codec(&cursor);
    unsigned char record[IMPORT_CURSOR_BYTES];
    size_t length;
    assert(encode_imported_cursor(&cursor, record, sizeof(record), &length));
    assert(close(body) == 0);
    memset(&cursor, 0, sizeof(cursor));
    assert(decode_imported_cursor(record, length, &cursor));
    body ← fixture_body(store, digest, "reply-long", &extent);
    assert(validate_imported_cursor(&cursor, digest, "reply-long", body, extent) == FILE_READ_OK);
    assert(validate_imported_cursor(&cursor, replacement, "reply-long", body, extent) == FILE_READ_RANGE);
    assert(validate_imported_cursor(&cursor, digest, "reply-opaque", body, extent) == FILE_READ_RANGE);
    assert(validate_imported_cursor(&cursor, digest, NULL, body, extent) == FILE_READ_RANGE);
    cursor.offset ← nominal;
    assert(validate_imported_cursor(&cursor, digest, "reply-long", body, extent) == FILE_READ_RANGE);
    cursor.offset ← extent + 1;
    assert(validate_imported_cursor(&cursor, digest, "reply-long", body, extent) == FILE_READ_RANGE);
    cursor.offset ← extent;
    assert(validate_imported_cursor(&cursor, digest, "reply-long", body, extent) == FILE_READ_OK);
    compare_page(body, extent, extent, &page);
    assert(!page.length && !page.has_invalid_utf8 && !page.has_nul);
    uint64_t last ← move(body, extent, extent, IMPORT_PAGE_PREVIOUS);
    assert(last < extent && move(body, extent, last, IMPORT_PAGE_NEXT) == last);
    compare_page(body, extent, last, &page);
    assert(last + page.length == extent);

    uint64_t offset ← cut;
    for (int step ← 0; step < 130; step++) {
        uint64_t previous ← move(body, extent, offset, IMPORT_PAGE_PREVIOUS);
        assert(previous < offset && move(body, extent, previous, IMPORT_PAGE_NEXT) == offset);
        offset ← previous;
    }
    assert(offset < cut && close(body) == 0);
    puts("PASS shared 64 MiB snapshot exact deterministic cuts, reverse past 64 pages, EOF and validated restored cursor");
}

static void opaque_fixture(int store, const char *digest) {
    uint64_t extent;
    int body ← fixture_body(store, digest, "reply-opaque", &extent);
    ImportedPage page;
    compare_page(body, extent, 0, &page);
    assert(page.length == extent && page.has_invalid_utf8 && page.has_nul);
    assert(close(body) == 0);
    body ← fixture_body(store, digest, "reply-empty", &extent);
    compare_page(body, extent, 0, &page);
    assert(extent == 0 && !page.has_invalid_utf8 && !page.has_nul);
    assert(move(body, extent, 0, IMPORT_PAGE_NEXT) == 0);
    assert(move(body, extent, 0, IMPORT_PAGE_PREVIOUS) == 0);
    ImportedReadingCursor cursor ← {0};
    strcpy(cursor.snapshot, digest);
    strcpy(cursor.message, "reply-empty");
    assert(validate_imported_cursor(&cursor, digest, "reply-empty", body, extent) == FILE_READ_OK);
    assert(close(body) == 0);
    puts("PASS malformed UTF-8, opaque NUL and empty bodies retain exact raw bytes and statuses");
}

static void adverse_cuts(const char *scratch) {
    char path[4096];
    int named ← snprintf(path, sizeof(path), "%s/fastchat-import-pages-XXXXXX", scratch);
    assert(named > 0 && (size_t)named < sizeof(path));
    int writer ← mkstemp(path);
    assert(writer >= 0);
    enum { page_count ← 6 };
    unsigned char buffer[IMPORT_PAGE_STRIDE];
    memset(buffer, 'a', sizeof(buffer));
    for (unsigned ordinal ← 0; ordinal < page_count; ordinal++)
        assert(write(writer, buffer, sizeof(buffer)) == sizeof(buffer));
    uint64_t extent ← (uint64_t)page_count * IMPORT_PAGE_STRIDE;
    static const struct { unsigned before; const char *bytes; size_t length; } cases[] ← {
        { 3, "\xf0\x9f\x99\x82", 4 }, { 0, "\xe2\x82\xac", 3 },
        { 2, "\xe0\x80\x80", 3 }, { 1, "\xed\xa0\x80", 3 }, { 1, "\xf4\x90\x80\x80", 4 },
    };
    for (size_t index ← 0; index < sizeof(cases) / sizeof(cases[0]); index++) {
        off_t start ← (off_t)((index + 1) * IMPORT_PAGE_STRIDE - cases[index].before);
        assert(pwrite(writer, cases[index].bytes, cases[index].length, start) == (ssize_t)cases[index].length);
    }
    assert(close(writer) == 0);
    int reader ← open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    assert(reader >= 0 && unlink(path) == 0);
    uint64_t cut ← move(reader, extent, 0, IMPORT_PAGE_NEXT);
    assert(cut == IMPORT_PAGE_STRIDE - 3);
    ImportedPage page;
    compare_page(reader, extent, cut, &page);
    assert(page.length == FILE_WINDOW_BYTES && !page.has_invalid_utf8);
    for (unsigned ordinal ← 2; ordinal < page_count; ordinal++) {
        cut ← move(reader, extent, cut, IMPORT_PAGE_NEXT);
        assert(cut == (uint64_t)ordinal * IMPORT_PAGE_STRIDE);
        compare_page(reader, extent, cut, &page);
        assert(page.has_invalid_utf8);
    }
    assert(read_imported_page(reader, extent - 1, 0, &page) == FILE_READ_CHANGED && !page.length);
    assert(read_imported_page(reader, (uint64_t)INT64_MAX + 1, 0, &page) == FILE_READ_RANGE);
    assert(close(reader) == 0);
    puts("PASS 4096-byte page bound, three-byte backward cut, no cut movement for malformed sequences");
}

int main(int argc, char **argv) {
    if (argc != 5) {
        fputs("usage: import-pages-test PRIVATE-STORE SNAPSHOT REPLACEMENT SCRATCH-DIRECTORY\n", stderr);
        return 2;
    }
    int store ← open(argv[1], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    assert(store >= 0);
    long_fixture(store, argv[2], argv[3]);
    opaque_fixture(store, argv[2]);
    adverse_cuts(argv[4]);
    assert(close(store) == 0);
    return 0;
}
