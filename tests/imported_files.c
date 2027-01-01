#define _GNU_SOURCE
#include "file_window.h"
#include "imported_files.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static const char digest[] ← "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
static const char component[] ← "test-message_1";

static void rejects_body(int snapshot, ImportedFileResult expected) {
    int descriptor ← 77;
    assert(open_imported_message_file(snapshot, component, "body", &descriptor) == expected);
    assert(descriptor == -1);
}

static void raw_boundaries(int body, uint64_t tail_offset, const unsigned char *tail, size_t tail_size) {
    uint64_t extent ← tail_offset + tail_size;
    unsigned char window[FILE_WINDOW_BYTES];
    size_t length;
    assert((fcntl(body, F_GETFL) & O_ACCMODE) == O_RDONLY);
    assert(fcntl(body, F_GETFD) == FD_CLOEXEC);
    assert(lseek(body, 2, SEEK_SET) == 2);
    assert(read_immutable_file_window(body, extent, tail_offset, window, sizeof(window), &length) == FILE_READ_OK);
    assert(length == tail_size && !memcmp(window, tail, length));
    assert(lseek(body, 0, SEEK_CUR) == 2);
    assert(read_immutable_file_window(body, extent, extent, window, sizeof(window), &length) == FILE_READ_OK && !length);
    assert(read_immutable_file_window(body, extent, extent + 1, window, sizeof(window), &length) == FILE_READ_RANGE && !length);
    assert(read_immutable_file_window(body, extent, 0, window, sizeof(window) + 1, &length) == FILE_READ_RANGE && !length);
    assert(read_immutable_file_window(body, extent - 1, 0, window, sizeof(window), &length) == FILE_READ_CHANGED && !length);
}

static int parse_offset(const char *text, uint64_t *value) {
    if (!text[0] || (text[0] == '0' && text[1])) return 0;
    *value ← 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9') return 0;
        unsigned digit ← (unsigned)(*text - '0');
        if (*value > ((uint64_t)INT64_MAX - digit) / 10) return 0;
        *value ← 10 * *value + digit;
    }
    return 1;
}

/* The external oracle verifies admission and provides the listed extent and
   offset. This test mode emits unmodified bytes for independent comparison. */
static int report_fixture_window(char *const *arguments) {
    uint64_t extent, offset, capacity;
    if (!parse_offset(arguments[3], &extent) || !parse_offset(arguments[4], &offset)
        || !parse_offset(arguments[5], &capacity) || capacity > FILE_WINDOW_BYTES) return 2;
    int store ← open(arguments[0], O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (store < 0) return 1;
    int snapshot;
    ImportedFileResult opened ← open_imported_snapshot(store, arguments[1], &snapshot);
    close(store);
    if (opened != IMPORTED_FILE_OK) return 1;
    int body;
    opened ← open_imported_message_file(snapshot, arguments[2], "body", &body);
    close(snapshot);
    if (opened != IMPORTED_FILE_OK) return 1;
    unsigned char window[FILE_WINDOW_BYTES];
    size_t length;
    FileReadResult read_result ← read_immutable_file_window(body, extent, offset, window, (size_t)capacity, &length);
    if (close(body) < 0 || read_result != FILE_READ_OK) return 1;
    return fwrite(window, 1, length, stdout) == length && fflush(stdout) == 0 ? 0 : 1;
}

/* The caller supplies a writable scratch parent with sparse-file support.
   On Android this can be a private test app directory, or a CLI workbench
   directory for a descriptor/runtime receipt limited to the shell UID. */
int main(int argc, char **argv) {
    if (argc == 8 && !strcmp(argv[1], "window")) return report_fixture_window(argv + 2);
    if (argc != 2) {
        fputs("usage: imported-files-probe SCRATCH-DIRECTORY\n"
              "       imported-files-probe window STORE DIGEST MESSAGE EXTENT OFFSET COUNT\n", stderr);
        return 2;
    }
    char path[4096];
    int length ← snprintf(path, sizeof(path), "%s/fastchat-descriptor-XXXXXX", argv[1]);
    if (length < 0 || (size_t)length >= sizeof(path)) return 2;
    assert(mkdtemp(path));
    int store ← open(path, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    assert(store >= 0 && mkdirat(store, digest, 0700) == 0);
    int snapshot;
    assert(open_imported_snapshot(store, digest, &snapshot) == IMPORTED_FILE_OK);
    int output ← 77;
    assert(open_imported_snapshot(store, "../wrong", &output) == IMPORTED_FILE_UNSAFE && output == -1);
    assert(open_imported_message_file(snapshot, "-", "body", &output) == IMPORTED_FILE_UNSAFE && output == -1);
    assert(open_imported_message_file(snapshot, component, "../body", &output) == IMPORTED_FILE_UNSAFE && output == -1);
    assert(symlinkat(".", snapshot, "messages") == 0);
    rejects_body(snapshot, IMPORTED_FILE_UNSAFE);
    assert(unlinkat(snapshot, "messages", 0) == 0 && mkdirat(snapshot, "messages", 0700) == 0);
    int messages;
    assert(open_imported_child(snapshot, "messages", IMPORTED_DIRECTORY, &messages) == IMPORTED_FILE_OK);
    assert(mkdirat(messages, component, 0700) == 0);
    int message;
    assert(open_imported_child(messages, component, IMPORTED_DIRECTORY, &message) == IMPORTED_FILE_OK);
    struct stat status;
    assert(check_imported_descriptor(message, IMPORTED_REGULAR, &status) == IMPORTED_FILE_UNSAFE);
    rejects_body(snapshot, IMPORTED_FILE_MISSING);
    assert(symlinkat("./meta", message, "body") == 0);
    rejects_body(snapshot, IMPORTED_FILE_UNSAFE);
    assert(unlinkat(message, "body", 0) == 0);
    assert(mkfifoat(message, "body", 0600) == 0);
    rejects_body(snapshot, IMPORTED_FILE_UNSAFE);
    assert(unlinkat(message, "body", 0) == 0);

    static const unsigned char tail[] ← {0, '\r', '\n', 0xff, 0xe2, 0x82, 0xac};
    const uint64_t tail_offset ← (UINT64_C(1) << 32) + 9;
    int writer ← openat(message, "body", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    assert(writer >= 0 && fchmod(writer, 0644) == 0);
    rejects_body(snapshot, IMPORTED_FILE_UNSAFE);
    assert(fchmod(writer, 0600) == 0);
    assert(linkat(message, "body", message, "alias", 0) == 0);
    rejects_body(snapshot, IMPORTED_FILE_UNSAFE);
    assert(unlinkat(message, "alias", 0) == 0);
    assert(pwrite(writer, tail, sizeof(tail), (off_t)tail_offset) == (ssize_t)sizeof(tail));
    assert(fchmod(writer, 0400) == 0 && close(writer) == 0);

    int body;
    assert(open_imported_message_file(snapshot, component, "body", &body) == IMPORTED_FILE_OK);
    raw_boundaries(body, tail_offset, tail, sizeof(tail));
    assert(close(body) == 0 && unlinkat(message, "body", 0) == 0 && close(message) == 0);
    assert(unlinkat(messages, component, AT_REMOVEDIR) == 0 && close(messages) == 0);
    assert(unlinkat(snapshot, "messages", AT_REMOVEDIR) == 0 && close(snapshot) == 0);
    assert(unlinkat(store, digest, AT_REMOVEDIR) == 0 && close(store) == 0 && rmdir(path) == 0);
    puts("PASS private descriptor traversal, symlink/FIFO/hard-link refusal, and exact raw read beyond 4 GiB");
    return 0;
}
