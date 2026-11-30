#ifndef FASTCHAT_IMPORT_VIEW_H
#define FASTCHAT_IMPORT_VIEW_H
#include "import_navigation.h"
#include "import_pages.h"

typedef enum {
    IMPORT_VIEW_FIRST, IMPORT_VIEW_RESTORE, IMPORT_VIEW_PREVIOUS_PAGE, IMPORT_VIEW_NEXT_PAGE,
    IMPORT_VIEW_FIRST_PAGE, IMPORT_VIEW_PREVIOUS_MESSAGE, IMPORT_VIEW_NEXT_MESSAGE,
    IMPORT_VIEW_PREVIOUS_EXCHANGE, IMPORT_VIEW_NEXT_EXCHANGE
} ImportedViewAction;
typedef struct {
    ImportedReadingCursor cursor;
    ImportedMessage message;
    ImportedPage page;
} ImportedView;

/* The storage worker owns the admitted descriptor and digest and serializes
   these absolute requests. A successful view can be published to the current
   UI generation. END keeps the previous view, if any, in the caller. */
ImportReadingResult request_imported_view(int snapshot, const char *expected_digest,
                                           ImportedViewAction action, const ImportedReadingCursor *from,
                                           ImportedView *view);

/* The state directory is private and outside both the snapshot and the live
   journal. A missing cursor returns END, and a malformed cursor returns
   INVALID. One background owner writes accepted displayed positions. */
ImportReadingResult load_imported_view_cursor(const char *state_directory, ImportedReadingCursor *cursor);
ImportReadingResult save_imported_view_cursor(const char *state_directory, const ImportedReadingCursor *cursor);
#endif
