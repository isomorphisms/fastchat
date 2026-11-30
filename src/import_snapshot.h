#ifndef FASTCHAT_IMPORT_SNAPSHOT_H
#define FASTCHAT_IMPORT_SNAPSHOT_H

typedef enum {
    IMPORT_SNAPSHOT_OK,
    IMPORT_SNAPSHOT_LAYOUT,
    IMPORT_SNAPSHOT_IDENTITY,
    IMPORT_SNAPSHOT_LIMIT,
    IMPORT_SNAPSHOT_IO
} ImportSnapshotResult;

/* Verify a sealed conversation-files v1 tree on the storage worker. The
   caller borrows a private directory descriptor for this call, holds exclusive
   control of the staged tree through publication, and supplies the expected
   digest from an independent, already verified host admission receipt. Never
   use an offered snapshot control as that receipt. The verifier does not copy,
   publish, or synchronize the tree. */
ImportSnapshotResult verify_imported_snapshot(int staged_root, const char *expected_digest);

#endif
