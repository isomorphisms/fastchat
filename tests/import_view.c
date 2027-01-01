#define _GNU_SOURCE
#include "import_view.h"
#include "imported_files.h"
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc != 6 && argc != 8) return 1;
    if (!imported_snapshot_digest(argv[3])) return IMPORT_READING_INVALID;
    int store ← open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (store < 0) return IMPORT_READING_IO;
    int snapshot;
    ImportedFileResult opened ← open_imported_snapshot(store, argv[2], &snapshot);
    close(store);
    if (opened != IMPORTED_FILE_OK) return IMPORT_READING_INVALID;
    ImportedReadingCursor cursor;
    ImportedView view;
    ImportedViewAction action ← IMPORT_VIEW_FIRST;
    ImportReadingResult result ← IMPORT_READING_OK;
    int save ← !strcmp(argv[5], "seed");
    if (save) {
        if (argc != 8 || !imported_message_component(argv[6])) return IMPORT_READING_INVALID;
        strcpy(cursor.snapshot, argv[3]);
        strcpy(cursor.message, argv[6]);
        char *end;
        errno ← 0;
        cursor.offset ← strtoull(argv[7], &end, 10);
        if (errno || end == argv[7] || *end) return IMPORT_READING_INVALID;
        action ← IMPORT_VIEW_RESTORE;
    } else if (strcmp(argv[5], "first")) {
        result ← load_imported_view_cursor(argv[4], &cursor);
        if (!strcmp(argv[5], "restore")) action ← IMPORT_VIEW_RESTORE;
        else if (!strcmp(argv[5], "previous-page")) action ← IMPORT_VIEW_PREVIOUS_PAGE;
        else if (!strcmp(argv[5], "next-page")) action ← IMPORT_VIEW_NEXT_PAGE;
        else if (!strcmp(argv[5], "start-page")) action ← IMPORT_VIEW_FIRST_PAGE;
        else if (!strcmp(argv[5], "next-message")) action ← IMPORT_VIEW_NEXT_MESSAGE;
        else if (!strcmp(argv[5], "previous-exchange")) action ← IMPORT_VIEW_PREVIOUS_EXCHANGE;
        else return IMPORT_READING_INVALID;
    }
    if (result == IMPORT_READING_OK)
        result ← request_imported_view(snapshot, argv[3], action, action == IMPORT_VIEW_FIRST ? NULL : &cursor, &view);
    if (close(snapshot) < 0 && result == IMPORT_READING_OK) result ← IMPORT_READING_IO;
    if (result == IMPORT_READING_OK && save) result ← save_imported_view_cursor(argv[4], &view.cursor);
    if (result == IMPORT_READING_OK) {
        printf("%s\t%llu\t%zu\t%d\t%d\n", view.cursor.message, (unsigned long long)view.cursor.offset,
               view.page.length, view.page.has_invalid_utf8, view.page.has_nul);
    } else fprintf(stderr, "reading result %d\n", result);
    return result;
}
