# Portable FastChat journal archive, v1 (candidate)

Pinned wire specification: [PR #30](https://github.com/isomorphisms/fastchat/pull/30), f91a9cc7a40b0585066bbf28454305a5553bd45e, src/conversation.c and src/admission.generated.h. Pre-FC03 comparison: 9e11d5a4f804685c3093e310c8dd865599669d2e. No native application or provider change.

## Local use only

Python 3.9+ standard library; no network, Drive OAuth, settings, account tokens, authorization headers, or CA files. Operate on a quiesced two-file snapshot, NOT a running app. The reader opens read-only, takes a nonblocking shared flock where supported, checks file metadata, and verifies source hashes again during backup. On platforms without flock an offline snapshot is mandatory. Do not use the application's conversation_open: that API can truncate torn records and append recovery events.

    python3 tools/fc_journal_archive.py inspect /private/staged
    python3 tools/fc_journal_archive.py backup /private/staged /private/new.zip
    python3 tools/fc_journal_archive.py verify /private/new.zip
    python3 tools/fc_journal_archive.py restore /private/new.zip /private/new-directory

Optional private output: inspect --events yields JSON lines (payload and prepared bytes base64, route, absolute arena bounds, event identity and CRC); response DIRECTORY ATTEMPT writes that attempt's exact referenced response bytes. Neither should be used in shared logs. Default output has counts, extents, version counts, phase and identifiers only. A partial attempt is not a completed answer. A historical unrecorded route remains null. There is no reconstruction of full provider HTTP bodies or headers from journal data; they were not stored.

## Canonical archive contract

A ZIP64-capable, uncompressed ZIP file, exactly history.events, responses.arena, manifest.json. Manifest format fastchat-journal-archive/1 and per-file byte count and SHA-256. No JSON transcoding of conversation data, no deduplication, no credential/config directory traversal. The original binary records, order, both checksums, original prompt and frozen text, routes, tool events, all attempts, torn journal suffix, and all arena bytes including reserved/unreferenced tail survive byte-for-byte. Unreferenced bytes are not attributed to any conversation or treated as committed text. Unknown magic, corrupt complete records, invalid extents/CRC/UTF-8/admission or mismatched prepared routes reject; do not silently salvage or discard bytes. A torn final record is separately reported and preserved. For corrupt sources keep a separate offline forensic copy; not certified by this format.

The decoder reads bounded records (max 10307 bytes) and 64 KiB response blocks. It validates sequence/request/attempt identity, phase admission, original/frozen byte prefix, route version and constraints, incremental response UTF-8 and raw reflected CRC state. It intentionally does not replay recovery transitions. ZIP reader requires exactly the three known names and does not extract arbitrary paths. Backup publishes only a verified new file using a local hard link; restore creates a new directory and refuses overwrite. Local filesystem hard-link support is a prerequisite; power-loss atomicity of directory publication and platform ACL semantics remain unqualified.

Privacy: plain ZIP is NOT encryption, and SHA-256 detects accidental corruption, not an attacker who changes data and manifest. Use private local storage and appropriate client-side encryption before manually moving to private Google Drive if needed; encryption/key management and Drive transfer are outside this patch. Keep any trusted external archive digest separately. Credentials are not copied from settings, but arbitrary conversation text or arena remnants could themselves contain sensitive material or pasted credentials. Losslessness is incompatible with guaranteed redaction of embedded secrets. Never commit actual archives, fixtures derived from actual chats, private text, hashes of private content, or output logs to GitHub.

## FC02 projection (not a supported downgrade)

For each validated FC03 SUBMIT, preserve the 64-byte header except magic, record length and record CRC; preserve the original prompt payload; set magic FC02, shrink length to 64+prompt length, zero/recompute the record CRC using raw reflected CRC (no final complement). All existing FC02 records are unchanged, including ATTEMPT_SUBMIT public route payload, sequence, request, attempt, conversation, response absolute extent, response CRC, tool payloads and terminal events. Keep arena byte-for-byte. Original offset changes after each shortened record. The pre-FC03 reader rejects FC03 magic and expects length exactly 64+payload length. It understands existing versioned attempt routes, but not the frozen outgoing text or original submission route. In particular a crash between SUBMIT and ATTEMPT_SUBMIT may have no separate attempt route at all. A legacy reader cannot enforce the FC03 retry binding or re-send exact prepared context. Do not use the projection to retry/send or install an older build.

A reversible sidecar must bind projected journal and unchanged arena digests, source journal digest, original FC03 record bytes (including original header and CRC) keyed by sequence and original offset, plus any original torn suffix. Reconstruct by replacing projected records at those sequences and appending original torn bytes; verify original SHA-256 and original semantic scan. The canonical archive already keeps all original records and needs no sidecar. This patch implements the offline per-record projection primitive and fictional reconstruction test; it intentionally exposes no runnable downgrade/export or sidecar-writing command. Native legacy-reader qualification, authenticated sidecar format and restoration failure controls are separate work.

## Verification

    python3 -m unittest discover -s tests -p test_fc_journal_archive.py -v

Tests independently construct binary records via explicit little-endian fields and bitwise CRC, not the reader's struct or zlib implementation. Includes mixed versions, unrecorded route, split UTF-8, partial failed and retried responses, tool event, exact archive/restore incl. torn tail, credential-file exclusion, refusal to overwrite, unknown archive entry, semantic mutations with repaired journal CRC, wrong response checksum, and projection with exact record replacement. The test's FC02 predicate is not a run of the actual older native binary. No actual journal or Drive access, APK, app downgrade or provider contact. Cross-check native-generated fictional stores with independent oracle before claiming compatibility. See Flexible Pipes #286/#287 for Android work; this candidate is separate.
