#ifndef FASTCHAT_IMPORT_ROUTE_H
#define FASTCHAT_IMPORT_ROUTE_H
#include "import_view.h"

typedef enum { IMPORT_ROUTE_LIVE, IMPORT_ROUTE_IMPORTED, IMPORT_ROUTE_RECOVERY } ImportRouteMode;
typedef struct {
    ImportRouteMode mode;
    char digest[65];
    int has_cursor;
    ImportedReadingCursor cursor;
} ImportRoute;

/* Owned by the single storage worker. Absent state defaults to live. A
   present invalid record leaves the route in recovery. */
ImportReadingResult load_import_route(const char *directory, ImportRoute *route);
ImportReadingResult save_import_route(const char *directory, const ImportRoute *route);
int same_import_route(const ImportRoute *left, const ImportRoute *right);
#endif
