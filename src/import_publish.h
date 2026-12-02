#ifndef FASTCHAT_IMPORT_PUBLISH_H
#define FASTCHAT_IMPORT_PUBLISH_H

typedef enum {
    IMPORT_PUBLISH_OK,
    IMPORT_PUBLISH_REFUSED,
    IMPORT_PUBLISH_EXISTS,
    IMPORT_PUBLISH_UNSUPPORTED,
    IMPORT_PUBLISH_IO
} ImportPublishResult;

/* Called on the storage worker after the staged tree's writers are closed.
   The store owner must reserve its .incoming- name and keep sole control of
   the staged directory, names, and bytes from verification through rename.
   Passing an independently trusted digest allows one verify-and-publish
   operation. An existing digest entry is never replaced or authorized.
   Success establishes atomic visibility only. No data/directory sync occurs. */
ImportPublishResult publish_imported_snapshot(int store, const char *staged_name,
                                              const char *expected_digest);

#endif
