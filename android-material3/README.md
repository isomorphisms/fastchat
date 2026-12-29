# Compose Material 3 comparison baseline

This independent renderer lane implements Sun M3 for **MIRO A1 only**.
It uses actual `androidx.compose.material3` composables. The platform Activity
theme only supplies a launch window; it is not the Material 3 implementation.

Base: `isomorphisms/fastchat@b49f0f7083d2d034ba76b910a43592d6d07bd18b`.
Semantic reference: PR #4, “Implement executable Idriç conversation core”,
`c66021957fb5dc195a995b2c0cd212863ff68915`.

## Implemented boundary

`UserCommand → core → durable journal → Transport → canonical events → durable journal → view projection → Compose`

The Kotlin `core` module has no Android, Compose, network, or coroutine dependency.
It adapts the current Idriç semantic model into the renderer lane's host language;
it does not execute the Idriç compiler/backend on Android. The five PR #4 fixture
behaviors are ported, including interleaved requests and independent view cursors.
The UI never owns request admission, retry identity, event ordering, or persistence.

`ChatController` serializes commands on an application-scoped worker. It survives
Activity recreation and having no visible renderer. Android may still kill the
process; replay then durably records uncertainty for any active attempt. No
foreground service or claim of guaranteed background execution is introduced.

Choose **One chat**, **Mirror** (a second view on the same journal) or
**Two chats** (different journals and delivery authorities in one process).
Each view keeps its own draft and reading position. The second conversation
opens on first use. Switching back hides it and leaves its acquisition alive.
Use a fresh process for a cold single-chat measurement.

The default projection hides all response chunks until a completion event is
durable. Stop, failure, and uncertain delivery do not reveal incomplete text.
The same core/journal can project stored streaming chunks by selecting
`ProjectionMode.StoredStreaming`; the screen accepts ordinary message updates
without needing another transport or storage design. That mode is not enabled
in this first comparison APK.

The deterministic provider needs no credentials and no network permission:
ordinary prompts complete, `/fail` fails, and `/uncertain` loses delivery state.
For the [FC-D1 workload](fixtures.md#short-workload), use `:short`, `:fail` and
`:lost`. The last loses its first attempt and completes after explicit retry.
Retry is an explicit user action with a fresh attempt ID; `/uncertain` remains a
deliberate loss fixture on retry. `Transport` is the adapter boundary for future
real providers. No live HTTP adapter was available at this base, and none is
duplicated in the UI.

A controller allows eight simultaneous attempts per chat. One bounded FIFO
preserves order with 64 slots for observations and eight each for Stop, Retry
and submissions. Producers suspend under load. Only observations for that exact stream enter the controller.
Stop and Retry are local decisions. Before submission the journal checks for
blank text, malformed Unicode and the 512 KiB UTF-8 limit. A refusal leaves
the draft editable and other replies running. The screen reports refused or
stale actions. A pending Stop does not erase the start of the response. An
adapter timeout with a live owner leaves delivery uncertain.

## Journal semantics

Ordinary app-private files, no appendFAT. One exclusive file-lock owner, versioned
length/CRC frames, strict UTF-8, request/attempt/conversation/authority identities,
and monotone sequence numbers. A command's entire event batch occupies one frame.
Its bytes and file metadata are synced before state publication or transport
submission. Creation also syncs the parent directory through Android's `Os` API.

The logical address is `AppendAddress(conversation stream, byte offset)`.
`committed ≤ durable ≤ written ≤ capacity` is represented explicitly. Capacity
is the ordinary-file address bound, not reserved free disk space; write failures
remain possible. On a failed write/sync the owner fails closed, attempts rollback,
and requires reopening. A crash can leave a whole valid but unacknowledged frame.
After obtaining the exclusive lock, every open syncs the file before replay
can expose a completed answer or read-only prefix. Failed recovery sync stops
the open. Active requests become uncertain without automatic resubmission.

FCM2 checksums the length-bearing header before acting on its payload length.
Intact older FCM1 commands remain readable and new frames append after them.
An ambiguous old length fails closed, preserving the original bytes.
A recognized short FCM2 header or an incomplete final FCM2 payload whose
header checks out can be truncated. Invalid magic/length, CRC mismatch,
identity mismatch, invalid UTF-8, or invalid canonical sequence/phase is an error;
the store preserves the original file. If a damaged tail follows verified
commands, the app opens that prefix read-only. It shows earlier completed
answers, disables submission and retries, and leaves unresolved attempts without
a verified outcome.

## Text and lifecycle

Platform Compose text layout/input supplies shaping, bidirectional text, fonts,
IME, cursor, and selection. `TextFieldValue` preserves editing selection and
composition; updates are not trimmed or asynchronously filtered. The saveable
draft is cleared only after durable send acknowledgement. Manual selection and a
whole-message copy action are available. Headings, paragraphs, and fenced code
are rendered; other Markdown stays readable verbatim. This is not a full CommonMark
implementation, syntax highlighter, or custom text shaper.

A frame index and immutable chunk positions replace the resident event bodies.
The controller skips publication for hidden chunks and reuses unchanged rows.
Only composed cards load completed answers, on an IO worker. Each such card
still resolves its complete answer. Prompts, row metadata and the frame index
remain resident. This is not a fixed memory bound for a single giant answer.

Lazy rows have stable request/role keys. Dragging the list stops automatic following;
An acknowledgement arriving after a drag clears only the submitted draft and
leaves the new reading position alone. “Latest messages” resumes following. Saving/recreating the screen retains draft and list
position. Canonical conversation state comes from the journal, not saved UI bundles.

## Build cost and scope exception

This task explicitly requests the conventional Compose comparison, including
recording Gradle/AGP/Kotlin cost. It therefore authorizes this lane's Kotlin → JVM
→ DEX/ART path as an isolated comparison exception to the usual ICK/NDK producer
policy. It is not an ICK build, not an NDK-built native renderer, and not a change
to Cat Food's general toolchain policy. The existing direct NativeActivity
packager cannot package this Compose implementation without replacing its purpose.

Pinned host tools: JDK 17, Gradle 8.9, AGP 8.5.2, Kotlin/Compose compiler 2.0.20,
Compose BOM 2024.09.02, Android SDK 34/build-tools 34.0.0. The release stays
independent of the [debug-only FC-D1 control](fixtures.md#paired-plain-text-drawing).
Only that control uses ICK and the NDK. The package check excludes its library
from the release. Dependency resolution
and checksum verification are recorded with the build. Builds happen off-device.

Use the standard Gradle wrapper from a verified build host, specifying this directory
with `-p` if the working directory differs. For paired debugging, prepare both native libraries as described in the
[comparison workflow](../.github/workflows/android-material3.yml) first.
The build targets are `:core:test`,
`:app:testDebugUnitTest`, `:app:assembleDebugAndroidTest`, and `:app:verifyM3Apk`.
`verifyM3Apk` checks the finished package/version/SDK/ABI/signer and writes a digest
receipt. The public stable development signer is documented in [signing/](signing/).
The debug APK and its instrumentation APK are a separate pair, with isolated
package IDs. The API 34 emulator executes that pair through
`:app:runM3EmulatorTests`. Keep its results separate from release measurements.

## Evidence and comparison

See [qualification.md](qualification.md), [references.tsv](references.tsv),
[comparison.tsv](comparison.tsv), and [fixtures.md](fixtures.md).
Host tests and packaged APK bytes never count as physical MIRO A1 acceptance.
No C67 build or acceptance is part of this job. This branch remains a draft
alternative and must not merge merely because its host CI succeeds.
