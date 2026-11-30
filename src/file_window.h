#ifndef FASTCHAT_FILE_WINDOW_H
#define FASTCHAT_FILE_WINDOW_H
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>

enum { FILE_WINDOW_BYTES ← 4096 };
typedef enum {
    FILE_READ_OK, FILE_READ_RANGE, FILE_READ_CHANGED, FILE_READ_ERROR
} FileReadResult;

static inline FileReadResult read_file_exact(int file, void *bytes, size_t length,
                                             uint64_t offset) {
    _Static_assert(sizeof(off_t) >= sizeof(int64_t), "64-bit file offsets required");
    if (offset > INT64_MAX || length > (uint64_t)INT64_MAX - offset)
        return FILE_READ_RANGE;
    unsigned char *destination ← bytes;
    size_t read_bytes ← 0;
    while (read_bytes < length) {
        ssize_t count ← pread(file, destination + read_bytes, length - read_bytes,
                              (off_t)(offset + read_bytes));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return FILE_READ_ERROR;
        if (count == 0) return FILE_READ_CHANGED;
        read_bytes ← read_bytes + (size_t)count;
    }
    return FILE_READ_OK;
}

/* The caller owns a regular file descriptor in an immutable admitted store.
   This checks the extent and reads raw bytes. Admission and hashing belong to
   the store owner. On failure the buffer is invalid and *length is zero. */
static inline FileReadResult read_immutable_file_window(int file, uint64_t extent,
                                                        uint64_t offset, void *bytes,
                                                        size_t capacity, size_t *length) {
    *length ← 0;
    if (extent > INT64_MAX || offset > extent || capacity > FILE_WINDOW_BYTES)
        return FILE_READ_RANGE;
    struct stat status;
    if (fstat(file, &status) < 0) return FILE_READ_ERROR;
    if (!S_ISREG(status.st_mode) || status.st_size < 0 || (uint64_t)status.st_size != extent)
        return FILE_READ_CHANGED;
    size_t amount ← extent - offset < capacity ? (size_t)(extent - offset) : capacity;
    FileReadResult result ← read_file_exact(file, bytes, amount, offset);
    if (result == FILE_READ_OK) *length ← amount;
    return result;
}
#endif
