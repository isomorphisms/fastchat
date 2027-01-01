#ifndef FASTCHAT_IMPORT_NAVIGATION_H
#define FASTCHAT_IMPORT_NAVIGATION_H
#include <stdint.h>

#define IMPORT_COMPONENT_CAPACITY 65

typedef enum {
    IMPORT_READING_OK, IMPORT_READING_END, IMPORT_READING_UNSELECTED,
    IMPORT_READING_INVALID, IMPORT_READING_IO
} ImportReadingResult;
typedef enum { IMPORT_PERSON, IMPORT_MACHINE, IMPORT_OTHER } ImportedRole;
typedef enum { IMPORT_COMPLETE, IMPORT_INTERRUPTED, IMPORT_UNKNOWN } ImportedBodyState;
typedef enum {
    IMPORT_PREVIOUS_MESSAGE, IMPORT_NEXT_MESSAGE, IMPORT_PREVIOUS_EXCHANGE, IMPORT_NEXT_EXCHANGE
} ImportedDirection;
typedef struct {
    char first[IMPORT_COMPONENT_CAPACITY], last[IMPORT_COMPONENT_CAPACITY];
    uint64_t count, nodes;
} ImportedReading;
typedef struct {
    char component[IMPORT_COMPONENT_CAPACITY], previous[IMPORT_COMPONENT_CAPACITY], next[IMPORT_COMPONENT_CAPACITY];
    char parent[IMPORT_COMPONENT_CAPACITY], exchange[IMPORT_COMPONENT_CAPACITY];
    char previous_exchange[IMPORT_COMPONENT_CAPACITY], next_exchange[IMPORT_COMPONENT_CAPACITY];
    char body_digest[IMPORT_COMPONENT_CAPACITY];
    ImportedRole role;
    ImportedBodyState state;
    uint64_t extent;
} ImportedMessage;

/* The caller borrows a descriptor from the exact private admitted store.
   These functions verify bounded reading controls and links for that store. */
ImportReadingResult imported_reading_open(int snapshot, const char *expected_digest, ImportedReading *reading);
ImportReadingResult imported_reading_message(int snapshot, const char *component, ImportedMessage *message);
ImportReadingResult imported_reading_neighbor(int snapshot, const ImportedMessage *current,
                                              ImportedDirection direction, ImportedMessage *neighbor);
ImportReadingResult imported_reading_body(int snapshot, const ImportedMessage *message, int *opened);
#endif
