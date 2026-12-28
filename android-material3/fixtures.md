# Shared comparison corpus

These fixtures port PR #4's semantic cases and extend them with real ordinary-file
storage failures. A later fetch found FC-D1 at `66d4c1d202a3f2b3764e35123b51e1e2a7cbaca1`
and FC-S1 at `600cf446fc3cc6a1311e7493e422df0de11252af`. Their six-row
`qualification/comparison-corpus.tsv` is captured byte-for-byte as
`core/src/test/resources/comparison-corpus.tsv`. Its upstream `NOT_RUN` labels
remain historical native-lane statuses; `SharedCorpusTest` independently executes
all six cases in this lane. Those original labels only describe the October capture.

`Utf8Chunks` is an adapter helper with at most three pending bytes. It preserves
code points split across transport chunks, reports invalid/truncated encoding,
and introduces no HTTP/SSE implementation. Canonical `Observation` remains the
decoded-text semantic boundary from PR #4. Final response UTF-8 bytes must match
the shared corpus exactly across durable completion and reopening.

| Case | Input/observation | Required outcome |
| --- | --- | --- |
| Interleaving | Submit first/second; start both; chunk both; complete second/first | distinct IDs, both complete, 10 canonical events |
| Views | two cursors at 0; reread one after advancing | 5 / 0 / 5 visible events; wrong conversation reads none |
| Completion wins | submit, start, cancel intent, complete, late cancel | completed, 5 canonical events |
| Cancellation wins | submit, start, cancel intent, cancel ack, late complete/chunk | cancelled; late events absent |
| Uncertainty | start, partial chunk, connection loss | uncertain; no completed response; no automatic resend |
| Retry | explicit retry after uncertainty, old-attempt chunk/complete | fresh attempt; stale observations absent; response contains only new attempt |
| Admission | wrong authority/request, chunk before start | ignored, no canonical append |
| Restart | abrupt child-process exit after durable partial response | active attempt becomes uncertain exactly once; explicit retry uses next attempt |
| Partial frame | every byte prefix of a second transaction | only first complete command replays |
| Write/sync failure | injected partial write and sync error | no published submission; no transport effect; owner fails closed |
| Corruption/ownership | corrupt CRC; second writer | error preserving bytes; exclusive owner |
| Text | `Fixtures.unicode`, `Fixtures.response` | exact durable UTF-8 round trip; fenced code and heading blocks |
| Long history | `Fixtures.longThread`, 500 requests | 1000 stable message rows, 2500 canonical events |

`core` tests execute these host fixtures; `app` unit tests also exercise the real
controller/Transport boundary without any view. Instrumented screen tests cover
save/restore, Unicode send, failed-send draft retention, incremental phase changes,
copy/code controls, and reading-position behavior. Compiling those tests does not
prove execution or physical IME/cursor correctness.

## Short workload

[FC-D1 short frames](https://github.com/isomorphisms/fastchat/blob/5b6ad7069d0b9c5de2c477e25892ed098bf87e96/policy/composition.lua#L5-L37)
and the [native timer](https://github.com/isomorphisms/fastchat/blob/5b6ad7069d0b9c5de2c477e25892ed098bf87e96/android/native_activity.c#L495-L501)
supply the reference. Both use a nominal 120 ms interval. Compose delays
relative to each emission. The native timer is free-running, so initial phase
and actual dispatch times can differ. Do not subtract one whole-app time from
the other to estimate renderer cost.

| Prompt | First attempt | Explicit retry |
| --- | --- | --- |
| `:short` | Completed | unavailable |
| `:lost` | Uncertain | Completed with the same prompt and a fresh attempt |
| `:fail` | Failed | unavailable |

Each sequence starts with Start, delivers three chunks of 47, 50 and 47 UTF-8
bytes and ends with the stated terminal event. The 144-byte body has SHA-256
`1b82ef0de7b686476cde09a507a46a40c0aaf4f425b09eab4149d35bc52de437`.
[WorkloadTest](app/src/test/kotlin/org/isomorphisms/fastchat/material3/WorkloadTest.kt)
checks actual durable events at each virtual tick, their request and attempt
IDs, hidden prefixes, the final digest and replay. It also exercises the original
212-byte Unicode workload with six chunks at 80 ms across 0, 50 and 500
earlier turns. The demo's `/uncertain` intentionally remains uncertain even
on retry. Check the outbound request as well as the resulting body. A retry of
`:lost` and a new `:short` yield identical text and timing.

## Android restart check

The emulator runs the complete instrumentation suite, then starts a second
instrumentation process on the same installation. AndroidReplayTest uses the
production screen, controller and journal with a test provider held after one
chunk. Stop must cancel the first request. The second stays active until the
process ends. The next process checks the saved partial body before recovery,
then checks uncertainty, no automatic resend, and one explicit fresh attempt.
The fixture uses a separate private journal. The normal launcher test exercises
the actual default app journals and deterministic provider.

## Comparison boundary

[Frozen answer](app/src/androidTest/assets/fc-d1-short.txt) is the 144-byte
UTF-8 input, including its final newline. `presentFrozenShortReply` verifies
its digest, presents one `:short` exchange directly to Compose, checks all three
visible blocks and records the list viewport in `fc-d1-short.png`. It skips
provider, storage and acquisition. An Android emulator image is a visual check,
not a measurement of A1 performance.

At the renderer boundary start with the same completed text, identical
viewport dimensions and scroll position, same history, font settings,
keyboard state and visible markup. Check the message and actual pixels before
comparing time to first frame. A single answer on a paged native screen and a
scrollable 500-turn history are different workloads. Exclude unmatched samples.
Capture both release traces on the same physical A1. Report ordinary use,
including each implementation's store, parser and scheduler, separately.
