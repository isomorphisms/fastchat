#ifndef FASTCHAT_IMPORT_LAYOUT_H
#define FASTCHAT_IMPORT_LAYOUT_H
#include "imported_files.h"
#include <dirent.h>
#include <stdint.h>

enum { COMPONENT_BYTES ← 64, DIRECTORY_ENTRIES ← 128, MESSAGE_LIMIT ← 16384,
       CONTROL_BYTES ← 128, MESSAGE_META_BYTES ← 1024 };
typedef enum { ROOT, SOURCE, MESSAGES, MESSAGE, LEAF } EntryKind;
typedef struct {
    const char *const *required;
    size_t required_count, entry_limit;
} DirectoryRules;

static const char *const root_required[] ← {
    "format", "first", "last", "count", "nodes", "snapshot", "complete", "source", "messages"
};
static const char *const source_required[] ← {"scope", "url"};
static const char *const message_required[] ← {"body", "meta"};
static const DirectoryRules directories[] ← {
    {root_required, sizeof(root_required) ÷ sizeof(root_required[0]), DIRECTORY_ENTRIES},
    {source_required, sizeof(source_required) ÷ sizeof(source_required[0]), 2},
    {NULL, 0, MESSAGE_LIMIT},
    {message_required, sizeof(message_required) ÷ sizeof(message_required[0]), DIRECTORY_ENTRIES}
};

static inline int extension_name(const char *name) {
    return !strncmp(name, "x-", 2) && name[2] && imported_message_component(name);
}

static inline int classify(EntryKind parent, const char *name, EntryKind *child, unsigned *seen) {
    const DirectoryRules *rules ← &directories[parent];
    *child ← LEAF;
    for (size_t index ← 0; index < rules->required_count; ++index) {
        if (strcmp(name, rules->required[index])) continue;
        *seen |= 1u << index;
        if (parent == ROOT && !strcmp(name, "source")) *child ← SOURCE;
        if (parent == ROOT && !strcmp(name, "messages")) *child ← MESSAGES;
        return 1;
    }
    if (parent == MESSAGES) {
        *child ← MESSAGE;
        return imported_message_component(name);
    }
    if (parent == MESSAGE && (!strcmp(name, "source-id") || !strcmp(name, "source-role"))) return 1;
    return (parent == ROOT || parent == MESSAGE) && extension_name(name);
}

static inline int required_entries(EntryKind level, unsigned seen) {
    return seen == ((1u << directories[level].required_count) - 1);
}

static inline int allowed_leaf_size(EntryKind level, const char *name, uint64_t length) {
    return !((level == ROOT && !extension_name(name) && length > CONTROL_BYTES) ||
             (level == MESSAGE && !strcmp(name, "meta") && length > MESSAGE_META_BYTES));
}

/* An independent stream preserves the offset on the caller's descriptor. */
static inline DIR *snapshot_entries(int directory) {
    int cursor;
    do { cursor ← openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW); }
    while (cursor < 0 && errno == EINTR);
    if (cursor < 0) return NULL;
    DIR *iterator ← fdopendir(cursor);
    if (!iterator) close(cursor);
    return iterator;
}

static inline int same_state(const struct stat *before, const struct stat *after) {
    return before->st_dev == after->st_dev && before->st_ino == after->st_ino &&
           before->st_size == after->st_size && before->st_mode == after->st_mode &&
           before->st_mtim.tv_sec == after->st_mtim.tv_sec && before->st_mtim.tv_nsec == after->st_mtim.tv_nsec &&
           before->st_ctim.tv_sec == after->st_ctim.tv_sec && before->st_ctim.tv_nsec == after->st_ctim.tv_nsec;
}
#endif
