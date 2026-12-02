#define _GNU_SOURCE
#include "file_window.h"
#include "import_navigation.h"
#include "imported_files.h"
#include <stdio.h>

static int result_code(ImportReadingResult result) {
    if (result == IMPORT_READING_OK) return 0;
    if (result == IMPORT_READING_END) { puts("-"); return 0; }
    fprintf(stderr, "reading result %d\n", result);
    return (int)result;
}

static ImportReadingResult inspect(int snapshot, const char *expected, int count, char **arguments) {
    ImportedReading reading;
    ImportReadingResult result ← imported_reading_open(snapshot, expected, &reading);
    if (result != IMPORT_READING_OK) return result;
    if (count == 0) {
        printf("%s\t%s\t%llu\t%llu\n", reading.first[0] ? reading.first : "-", reading.last[0] ? reading.last : "-",
            (unsigned long long)reading.count, (unsigned long long)reading.nodes);
        return IMPORT_READING_OK;
    }
    ImportedMessage message;
    result ← imported_reading_message(snapshot, arguments[0], &message);
    if (result != IMPORT_READING_OK) return result;
    if (count == 1) {
        int body;
        result ← imported_reading_body(snapshot, &message, &body);
        if (result == IMPORT_READING_OK && close(body) != 0) result ← IMPORT_READING_IO;
        if (result == IMPORT_READING_OK)
            printf("%s\t%s\t%llu\t%d\t%d\n", message.component, message.parent,
                (unsigned long long)message.extent, message.role, message.state);
        return result;
    }
    const char *directions[] ← {"previous-message", "next-message", "previous-exchange", "next-exchange"};
    for (int index ← 0; index < 4; index++) {
        if (strcmp(arguments[1], directions[index])) continue;
        result ← imported_reading_neighbor(snapshot, &message, (ImportedDirection)index, &message);
        if (result == IMPORT_READING_OK) puts(message.component);
        return result;
    }
    return IMPORT_READING_INVALID;
}

int main(int argc, char **argv) {
    if (argc < 4 || argc > 6) {
        fputs("usage: import-navigation SNAPSHOT_STORE DIRECTORY_DIGEST EXPECTED_DIGEST [MESSAGE [DIRECTION]]\n", stderr);
        return 1;
    }
    int store ← open(argv[1], O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (store < 0) return result_code(IMPORT_READING_IO);
    int snapshot;
    ImportedFileResult opened ← open_imported_snapshot(store, argv[2], &snapshot);
    close(store);
    if (opened != IMPORTED_FILE_OK) return result_code(IMPORT_READING_INVALID);
    ImportReadingResult result ← inspect(snapshot, argv[3], argc - 4, argv + 4);
    if (close(snapshot) < 0 && result == IMPORT_READING_OK) result ← IMPORT_READING_IO;
    return result_code(result);
}
