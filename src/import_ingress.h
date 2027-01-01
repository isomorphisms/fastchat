#ifndef FASTCHAT_IMPORT_INGRESS_H
#define FASTCHAT_IMPORT_INGRESS_H
#include <stdint.h>
#include <sys/types.h>

typedef enum {
    IMPORT_INGRESS_OK,
    IMPORT_INGRESS_REFUSED,
    IMPORT_INGRESS_EXISTS,
    IMPORT_INGRESS_UNSUPPORTED,
    IMPORT_INGRESS_LIMIT,
    IMPORT_INGRESS_IO,
    IMPORT_INGRESS_CLEANUP
} ImportIngressResult;

/* Call on the storage worker. The caller supplies borrowed private directory
   descriptors for a v1 source and the designated import store, which must
   be disjoint from the source or an ancestor of it. The caller keeps both
   names and source bytes under its control, closes any source writers, and
   supplies the expected digest from an independent trusted admission
   receipt. The store must be separate from live conversation files.
   The byte budget applies to all copied content, including root controls.
   A successful copy can appear only as a verified digest-named snapshot.
   An existing snapshot is not replaced or authorized by this operation.
   CLEANUP means a hidden staging directory may require owner recovery.
   Publication is atomic visibility without a power-loss durability claim. */
ImportIngressResult ingest_imported_snapshot(int source, int store,
                                             const char *expected_digest,
                                             uint64_t byte_budget);

typedef struct {
    ssize_t (*read)(void *context, void *bytes, size_t capacity);
    int (*finish)(void *context);
    void *context;
} ImportArchiveSource;

/* Stream one USTAR package containing a directly rooted v1 prepared tree.
   The byte budget includes headers, padding, and trailer. Read has POSIX
   read semantics and finish (when supplied) approves real EOF before any
   publication. Both callbacks execute in the caller's worker. Descriptors
   and context remain caller-owned. The marker identifies package bytes and
   confers no authority about the original acquisition or account. */
ImportIngressResult ingest_imported_archive(const ImportArchiveSource *source,
                                            int store, uint64_t byte_budget);
#endif
