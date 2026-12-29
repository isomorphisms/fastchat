# Replaying the FastChat arena review

The two original Linux executables, their matching benchmark stores and fresh copies for each control were used on x86-64. `observed.txt` records this run. No mobile device, SD card, kernel or live provider was involved.

| Input | Exact artifact |
| --- | --- |
| [isomorphisms/fastchat PR #10, “Stack reusable response arena under disk-streaming FastChat”](https://github.com/isomorphisms/fastchat/pull/10) | [11604257027](https://github.com/isomorphisms/fastchat/actions/runs/37894699124/artifacts/11604257027) at `1b8d9836b695c2bc5404581f588e3ac1ce8fce7e` |
| [isomorphisms/fastchat PR #11, “FC-U1: converge the native arena, typed lifecycle and HTTP/2 candidate”](https://github.com/isomorphisms/fastchat/pull/11) | [11605892935](https://github.com/isomorphisms/fastchat/actions/runs/37906411866/artifacts/11605892935) at `47fe8a6f9401d4b2c82996c5627d104602c0c038` |

On a Linux x86-64 host with glibc, Python 3 and an executable temporary directory, supply either or both original ZIPs. The script checks the archive and executable digests before running the known builds. GitHub can expire artifacts. This package omits binaries, account data and response stores.

`python3 /absolute/path/arena_replay.py /absolute/path/first.zip /absolute/path/second.zip`

Exit 1 reproduces a finding. Exit 2 indicates an input or control failure. Exit 0 would mean all checks passed. Child exit −6 comes from the benchmark's assertion that the reopened conversation is complete. The decisive evidence is the post-replay journal, since several distinct cases trigger that assertion.

## What the controls show

- Both unaltered 8 MiB responses replayed. Changing a checksum alone stopped replay without changing the journal. Removing one byte from the final 64-byte completion caused recovery to write event 8 (transport loss), as expected for an interrupted record.
- Changing only the final record length from 64 to 65, with all 64 header bytes available and zero payload length, caused the same rewrite. The header already contradicts itself. Both builds check the total length against remaining bytes before validating the payload length and event type. Compare [the draft](https://github.com/isomorphisms/fastchat/blob/1b8d9836b695c2bc5404581f588e3ac1ce8fce7e/src/conversation.c#L247-L282) with [the merged code](https://github.com/isomorphisms/fastchat/blob/442e8135c018ee003021f1c3f681686c80be9fd0/src/conversation.c#L309-L345). Preserve an inconsistent full header for diagnosis. Reserve truncation for a structurally plausible torn tail.
- A separate synthetic history copies the first 16 KiB prefix extent and its response checksum into START, leaving the following records unchanged. Both reject the stale record checksum. Both accept the impossible earlier extent once the record checksum is updated. The live writer requires START before storing bytes. [Replay](https://github.com/isomorphisms/fastchat/blob/442e8135c018ee003021f1c3f681686c80be9fd0/src/conversation.c#L264-L307) should enforce which event can advance an extent as well as validating the bytes. No ordinary writer was observed producing this synthetic history.
- For each fresh benchmark, Linux `/proc/self/io` was sampled immediately before and after waiting for the child. The script subtracts captured stdout bytes from `wchar`, and shows both raw `syscw` and the estimate after subtracting one buffered report write. The draft omitted 8,388,608 bytes and an estimated 128 calls. The [merged allocator](https://github.com/isomorphisms/fastchat/blob/442e8135c018ee003021f1c3f681686c80be9fd0/src/conversation.c#L439-L468) separately reported 128 allocations and zero fallback writes. Its write counts agreed on this host. These counters measure process I/O, with no physical flash inference.

## Separate owner fault test, prepared but not run

[isomorphisms/sd-card-append-fat PR #26, “Extract reusable userspace arena and compile its division with ICK”](https://github.com/isomorphisms/sd-card-append-fat/pull/26) has an independent sidecar protocol. FastChat uses its own journal for publication. The C regression targets the owner's head `05a0cb7246c5a9f46abfbe92925812e7b607f454`. No qualified ICK executable or built owner test library was available here. The case below is a source diagnosis.

The [pointer rename](https://github.com/isomorphisms/sd-card-append-fat/blob/05a0cb7246c5a9f46abfbe92925812e7b607f454/lib/appendfat_arena.c#L283-L290) can publish two bytes before parent-directory sync fails. The [open handle](https://github.com/isomorphisms/sd-card-append-fat/blob/05a0cb7246c5a9f46abfbe92925812e7b607f454/lib/appendfat_arena.c#L518-L539) still believes it has committed one. After a successful A, an ambiguous B, discard, then append C without committing, reopening can expose AC. Block further appends after ambiguous publication until the handle is reconciled. The control fails the data barrier before publication.

Build `owner_commit.c` only with the owner's [qualified ICK toolchain](https://github.com/isomorphisms/sd-card-append-fat/blob/05a0cb7246c5a9f46abfbe92925812e7b607f454/docs/division-migration.md). In an empty writable host scratch directory, using the exact source checkout as SOURCE and absolute probe location as PROBE, the build invocation is

`"$ICK" -fno-link-libatomic -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -I"$SOURCE/lib" "$SOURCE/lib/appendfat_arena.c" "$PROBE/owner_commit.c" -Wl,--wrap=fsync -o owner_commit`

Run the new executable in that scratch directory. Exit 1 means an uncommitted C became visible. Exit 2 indicates a failed control or setup. The early and late cases each create their own data, pointer, and lock files.
