#define _GNU_SOURCE
#include "import_navigation.h"
#include "imported_files.h"
#include "file_window.h"

#define READ_CONTROL_BYTES 128
#define READ_METADATA_BYTES 1024

static ImportReadingResult opened_result(ImportedFileResult result) {
    if (result == IMPORTED_FILE_OK) return IMPORT_READING_OK;
    return result == IMPORTED_FILE_IO ? IMPORT_READING_IO : IMPORT_READING_INVALID;
}

static ImportReadingResult read_small_file(int file, char *buffer, size_t capacity) {
    struct stat status;
    ImportReadingResult result ← opened_result(check_imported_descriptor(file, IMPORTED_REGULAR, &status));
    if (result != IMPORT_READING_OK) return result;
    if (status.st_mode & 0222 || status.st_size < 1 || (uint64_t)status.st_size > capacity)
        return IMPORT_READING_INVALID;
    size_t length ← (size_t)status.st_size;
    FileReadResult read_result ← read_file_exact(file, buffer, length, 0);
    if (read_result != FILE_READ_OK)
        return read_result == FILE_READ_ERROR ? IMPORT_READING_IO : IMPORT_READING_INVALID;
    for (size_t index ← 0; index < length; index++)
        if (buffer[index] != '\n' && (buffer[index] < ' ' || buffer[index] > '~'))
            return IMPORT_READING_INVALID;
    buffer[length] ← 0;
    return IMPORT_READING_OK;
}

static ImportReadingResult read_and_close(int file, char *buffer, size_t capacity) {
    ImportReadingResult result ← read_small_file(file, buffer, capacity);
    if (close(file) < 0 && result == IMPORT_READING_OK) return IMPORT_READING_IO;
    return result;
}

static ImportReadingResult read_control(int snapshot, const char *name, char value[READ_CONTROL_BYTES + 1]) {
    int file;
    ImportReadingResult result ← opened_result(open_imported_child(snapshot, name, IMPORTED_REGULAR, &file));
    if (result != IMPORT_READING_OK) return result;
    result ← read_and_close(file, value, READ_CONTROL_BYTES);
    if (result != IMPORT_READING_OK) return result;
    char *newline ← strchr(value, '\n');
    if (!newline || newline[1]) return IMPORT_READING_INVALID;
    *newline ← 0;
    return IMPORT_READING_OK;
}

static int read_component_or_none(const char *value, char output[IMPORT_COMPONENT_CAPACITY]) {
    if (!strcmp(value, "-")) { output[0] ← 0; return 1; }
    if (!imported_message_component(value)) return 0;
    strcpy(output, value);
    return 1;
}

static int read_count(const char *value, uint64_t *output) {
    if (!*value || (value[0] == '0' && value[1])) return 0;
    uint64_t number ← 0;
    for (; *value; value++) {
        if (*value < '0' || *value > '9') return 0;
        unsigned digit ← (unsigned)(*value - '0');
        if (number > ((uint64_t)INT64_MAX - digit) / 10) return 0;
        number ← (number * 10) + digit;
    }
    *output ← number;
    return 1;
}

ImportReadingResult imported_reading_open(int snapshot, const char *expected_digest, ImportedReading *reading) {
    memset(reading, 0, sizeof(*reading));
    if (!imported_snapshot_digest(expected_digest)) return IMPORT_READING_INVALID;
    const char *names[] ← {"format", "complete", "snapshot", "first", "last", "count", "nodes"};
    char value[7][READ_CONTROL_BYTES + 1];
    for (size_t index ← 0; index < sizeof(names)/sizeof(names[0]); index++) {
        ImportReadingResult result ← read_control(snapshot, names[index], value[index]);
        if (result != IMPORT_READING_OK) return result;
    }
    if (strcmp(value[0], "conversation-files 1") || strcmp(value[1], "complete 1") || strcmp(value[2], expected_digest)
        || !read_component_or_none(value[3], reading->first) || !read_component_or_none(value[4], reading->last)
        || !read_count(value[5], &reading->count) || !read_count(value[6], &reading->nodes)
        || reading->count > reading->nodes || !!reading->count != !!reading->first[0]
        || !!reading->count != !!reading->last[0]) return IMPORT_READING_INVALID;
    return IMPORT_READING_OK;
}

static char *read_field(char **record, const char *prefix) {
    char *line ← *record;
    if (!line) return NULL;
    char *newline ← strchr(line, '\n');
    if (!newline) return NULL;
    *newline ← 0;
    *record ← newline + 1;
    size_t length ← strlen(prefix);
    return strncmp(line, prefix, length) == 0 ? line + length : NULL;
}

static int enum_field(const char *value, const char *const names[], size_t length) {
    for (size_t index ← 0; index < length; index++)
        if (!strcmp(value, names[index])) return (int)index;
    return -1;
}

static ImportReadingResult parse_message(char *record, const char *component, ImportedMessage *message) {
    const char *prefixes[] ← {"message ", "role ", "previous ", "next ", "parent ", "exchange ",
        "previous-exchange ", "next-exchange ", "state ", "bytes ", "sha256 "};
    char *values[sizeof(prefixes)/sizeof(prefixes[0])];
    for (size_t index ← 0; index < sizeof(prefixes)/sizeof(prefixes[0]); index++) {
        values[index] ← read_field(&record, prefixes[index]);
        if (!values[index]) return IMPORT_READING_INVALID;
    }
    if (*record || strcmp(values[0], "1") || !imported_snapshot_digest(values[10])) return IMPORT_READING_INVALID;
    const char *roles[] ← {"person", "machine", "other"};
    const char *states[] ← {"complete", "interrupted", "unknown"};
    int role ← enum_field(values[1], roles, sizeof(roles)/sizeof(roles[0]));
    int state ← enum_field(values[8], states, sizeof(states)/sizeof(states[0]));
    if (role < 0 || state < 0 || !imported_message_component(values[4])
        || !read_count(values[9], &message->extent)
        || !read_component_or_none(values[2], message->previous) || !read_component_or_none(values[3], message->next)
        || !read_component_or_none(values[5], message->exchange) || !read_component_or_none(values[6], message->previous_exchange)
        || !read_component_or_none(values[7], message->next_exchange)) return IMPORT_READING_INVALID;
    if (strcmp(component, message->exchange) && (message->previous_exchange[0] || message->next_exchange[0]))
        return IMPORT_READING_INVALID;
    strcpy(message->parent, values[4]);
    strcpy(message->component, component);
    strcpy(message->body_digest, values[10]);
    message->role ← (ImportedRole)role;
    message->state ← (ImportedBodyState)state;
    if (!message->exchange[0])
        return message->previous[0] || message->next[0] ? IMPORT_READING_INVALID : IMPORT_READING_UNSELECTED;
    return IMPORT_READING_OK;
}

ImportReadingResult imported_reading_message(int snapshot, const char *component, ImportedMessage *message) {
    if (!imported_message_component(component)) return IMPORT_READING_INVALID;
    char identity[IMPORT_COMPONENT_CAPACITY];
    strcpy(identity, component);
    memset(message, 0, sizeof(*message));
    int file;
    ImportReadingResult result ← opened_result(open_imported_message_file(snapshot, identity, "meta", &file));
    if (result != IMPORT_READING_OK) return result;
    char text[READ_METADATA_BYTES + 1];
    result ← read_and_close(file, text, READ_METADATA_BYTES);
    if (result != IMPORT_READING_OK) return result;
    return parse_message(text, identity, message);
}

ImportReadingResult imported_reading_neighbor(int snapshot, const ImportedMessage *current,
                                              ImportedDirection direction, ImportedMessage *neighbor) {
    int exchange ← direction == IMPORT_PREVIOUS_EXCHANGE || direction == IMPORT_NEXT_EXCHANGE;
    int previous ← direction == IMPORT_PREVIOUS_MESSAGE || direction == IMPORT_PREVIOUS_EXCHANGE;
    if (!exchange && direction != IMPORT_PREVIOUS_MESSAGE && direction != IMPORT_NEXT_MESSAGE)
        return IMPORT_READING_INVALID;
    ImportedMessage start;
    const ImportedMessage *source ← current;
    if (!current->exchange[0]) return IMPORT_READING_UNSELECTED;
    if (exchange && strcmp(current->component, current->exchange)) {
        ImportReadingResult result ← imported_reading_message(snapshot, current->exchange, &start);
        if (result != IMPORT_READING_OK) return result;
        if (strcmp(start.component, start.exchange)) return IMPORT_READING_INVALID;
        source ← &start;
    }
    const char *target ← exchange ? (previous ? source->previous_exchange : source->next_exchange)
                                   : (previous ? source->previous : source->next);
    if (!*target) return IMPORT_READING_END;
    if (!strcmp(target, source->component)) return IMPORT_READING_INVALID;
    ImportedMessage destination;
    ImportReadingResult result ← imported_reading_message(snapshot, target, &destination);
    if (result != IMPORT_READING_OK) return result;
    if (exchange && strcmp(destination.component, destination.exchange)) return IMPORT_READING_INVALID;
    const char *reciprocal ← exchange ? (previous ? destination.next_exchange : destination.previous_exchange)
                                       : (previous ? destination.next : destination.previous);
    if (strcmp(reciprocal, source->component)) return IMPORT_READING_INVALID;
    *neighbor ← destination;
    return IMPORT_READING_OK;
}

ImportReadingResult imported_reading_body(int snapshot, const ImportedMessage *message, int *opened) {
    *opened ← -1;
    if (!message->exchange[0]) return IMPORT_READING_UNSELECTED;
    int file;
    ImportReadingResult result ← opened_result(open_imported_message_file(snapshot, message->component, "body", &file));
    if (result != IMPORT_READING_OK) return result;
    struct stat status;
    result ← opened_result(check_imported_descriptor(file, IMPORTED_REGULAR, &status));
    if (result == IMPORT_READING_OK && ((status.st_mode & 0222) || status.st_size < 0
        || (uint64_t)status.st_size != message->extent)) result ← IMPORT_READING_INVALID;
    if (result != IMPORT_READING_OK) close(file);
    else *opened ← file;
    return result;
}
