package org.isomorphisms.fastchat.material3

import android.os.Process
import androidx.compose.foundation.layout.*
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.testTag
import android.system.Os
import android.system.OsConstants
import androidx.compose.material3.MaterialTheme
import androidx.compose.ui.test.*
import androidx.compose.ui.test.junit4.createComposeRule
import androidx.test.platform.app.InstrumentationRegistry
import java.util.concurrent.CopyOnWriteArrayList
import kotlinx.coroutines.*
import kotlinx.coroutines.flow.flow
import org.isomorphisms.fastchat.core.*
import org.junit.Assert.*
import org.junit.Rule
import org.junit.Test

/** Run twice against one debug install. The first process ends with a durable unfinished reply. */
class AndroidReplayTest {
    @get:Rule val compose = createComposeRule()

    @Test fun refusedPromptRemainsEditableOnTheSameController() {
        val context = InstrumentationRegistry.getInstrumentation().targetContext
        val folder = java.nio.file.Files.createTempDirectory(context.cacheDir.toPath(), "refused").toFile()
        val owner = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        try {
            val controller = ChatController(owner, {
                // A tiny test policy exercises real refusal and recovery without laying out 512 KiB.
                val store = FileEventStore(folder, syncDirectory = { directory ->
                    val fd = Os.open(directory.absolutePath, OsConstants.O_RDONLY, 0)
                    try { Os.fsync(fd) } finally { Os.close(fd) }
                })
                object : EventStore by store {
                    override fun promptRefusal(prompt: String) =
                        if (prompt.length > 8) "Shorten the message." else store.promptRefusal(prompt)
                }
            })
            val slot = SendSlot(owner)
            compose.setContent { MaterialTheme { ConversationScreen(controller, slot, "Draft") } }
            compose.waitUntil(15000) { !controller.state.value.loading }
            // Alternate refusal and successful publication on the same IO owner.
            // Wait for the submission slot as well as the store, without sleeps.
            repeat(3) { round ->
                val draft = if (round == 0) "keep this draft" else "keep this draft $round"
                compose.onNodeWithTag("composer").performTextReplacement(draft)
                compose.waitUntil(15000) { slot.pending == null }
                compose.onNodeWithTag("send").assertIsEnabled().performClick()
                compose.waitUntil(15000) { controller.state.value.notice != null && slot.pending == null }
                compose.onNodeWithText("Send declined", substring = true).performClick()
                compose.onNodeWithTag("composer").assertTextContains(draft)
                compose.onNodeWithTag("composer").performTextReplacement(":short")
                compose.onNodeWithTag("send").assertIsEnabled().performClick()
                compose.waitUntil(15000) {
                    val messages = controller.state.value.messages
                    messages.count { !it.fromUser && it.phase == Phase.Completed } == round + 1 &&
                        messages.lastOrNull()?.phase == Phase.Completed && slot.pending == null
                }
                assertEquals(List(round + 1) { ":short" },
                    controller.state.value.messages.filter { it.fromUser }.map { it.text })
            }
        } finally {
            runBlocking { owner.coroutineContext.job.cancelAndJoin() }
            folder.deleteRecursively()
        }
    }

    @Test fun stopAndRestart() {
        val context = InstrumentationRegistry.getInstrumentation().targetContext
        val reopening = InstrumentationRegistry.getArguments().getString("restart") == "after"
        val marker = context.filesDir.resolve("replay-test-pid")
        val pid = Process.myPid()
        if (!reopening) marker.writeText(pid.toString())
        val previous = marker.readText().toInt()
        if (reopening) assertNotEquals(previous, pid)
        val folder = context.filesDir.resolve("replay-test-$previous")
        if (!reopening) assertTrue(folder.mkdir())
        val store = FileEventStore(folder, syncDirectory = { directory ->
            val fd = Os.open(directory.absolutePath, OsConstants.O_RDONLY, 0)
            try { Os.fsync(fd) } finally { Os.close(fd) }
        })
        if (reopening) {
            val requests = store.replayState().requests
            assertEquals(listOf(Phase.Cancelled, Phase.Streaming), requests.map { it.phase })
            assertEquals(listOf("unfinished body"), requests.last().chunks.toList())
        }
        val outbound = CopyOnWriteArrayList<ModelRequest>()
        val provider = DeterministicTransport()
        val transport = object : Transport by provider {
            override fun events(request: ModelRequest) = flow {
                outbound.add(request)
                if (reopening) {
                    provider.events(request).collect { emit(it) }
                } else {
                    emit(Observation(request.authority, request.request, request.attempt, Kind.Started))
                    emit(Observation(request.authority, request.request, request.attempt, Kind.Chunk, "unfinished body"))
                    awaitCancellation()
                }
            }
        }
        val owner = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        val controller = ChatController(owner, { store }, transport)
        val slot = SendSlot(owner)
        compose.setContent { MaterialTheme { ConversationScreen(controller, slot, "Replay") } }
        compose.waitUntil(15000) { !controller.state.value.loading }
        assertNull(controller.state.value.error)
        if (!reopening) {
            fun begin(text: String, id: Long) {
                compose.onNodeWithTag("composer").performTextReplacement(text)
                compose.onNodeWithTag("send").performClick()
                compose.waitUntil(15000) {
                    val last = store.events.lastOrNull()?.event
                    last != null && last.request == RequestId(id) && last.kind == Kind.Chunk
                }
                compose.onNodeWithText("unfinished body").assertDoesNotExist()
            }
            begin("cancel me", 1)
            compose.onNodeWithText("Stop").performScrollTo().performClick()
            compose.waitUntil(15000) { controller.state.value.messages.last().phase == Phase.Cancelled }
            compose.onNodeWithText("Stopped").assertExists()
            begin(":short", 2)
            assertEquals(listOf("cancel me", ":short"), outbound.map { it.prompt })
            // Leave the real owner and file open. The next instrumentation run must recover them.
        } else {
            val rows = controller.state.value.messages
            assertEquals(4, rows.size)
            assertEquals(Phase.Cancelled, rows[1].phase)
            assertEquals(Phase.Uncertain, rows.last().phase)
            assertEquals(":short", rows[2].text)
            assertNull(rows.last().body)
            assertTrue(outbound.isEmpty())
            compose.onNodeWithText("unfinished body").assertDoesNotExist()
            compose.onNodeWithText("Retry explicitly").performScrollTo().performClick()
            compose.waitUntil(15000) { controller.state.value.messages.last().phase == Phase.Completed }
            assertEquals(listOf(ModelRequest(TransportAuthority(1), ConversationId(1), RequestId(2),
                AttemptId(3), ":short", retrying = true)), outbound.toList())
            assertEquals(1, store.events.count { it.event.kind == Kind.Uncertain })
            assertEquals(4, controller.state.value.messages.size)
            compose.waitUntil(15000) {
                compose.onAllNodesWithText("bounded windows", substring = true).fetchSemanticsNodes().isNotEmpty()
            }
            compose.onNodeWithText("unfinished body").assertDoesNotExist()
            owner.cancel()
        }
    }

    // A held terminal makes the overlap deterministic even on a slow emulator.
    @Test fun twoIndependentRepliesSurviveRestart() {
        val context = InstrumentationRegistry.getInstrumentation().targetContext
        val reopening = InstrumentationRegistry.getArguments().getString("restart") == "after"
        val marker = context.filesDir.resolve("two-pane-test-pid")
        if (!reopening) marker.writeText(Process.myPid().toString())
        val previous = marker.readText().toInt()
        if (reopening) assertNotEquals(previous, Process.myPid())
        val folder = context.filesDir.resolve("two-pane-test-$previous")
        if (!reopening) assertTrue(folder.mkdir())
        val owner = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        val allowFirst = CompletableDeferred<Unit>()
        val allowPeer = CompletableDeferred<Unit>()
        val outbound = CopyOnWriteArrayList<ModelRequest>()
        fun chat(id: Long): ChatController {
            val transport = object : Transport {
                override fun events(request: ModelRequest) = flow {
                    outbound.add(request)
                    fun packet(kind: Kind, text: String = "") =
                        Observation(request.authority, request.request, request.attempt, kind, text)
                    emit(packet(Kind.Started))
                    val turn = request.request.value
                    emit(packet(Kind.Chunk, "Answer $id.$turn"))
                    if (turn == 1L) allowFirst.await() else allowPeer.await()
                    emit(packet(Kind.Completed))
                }
                override suspend fun cancel(request: RequestId, attempt: AttemptId) = Unit
            }
            return ChatController(owner, {
                FileEventStore(folder, ConversationId(id), TransportAuthority(id), syncDirectory = { directory ->
                    val fd = Os.open(directory.absolutePath, OsConstants.O_RDONLY, 0)
                    try { Os.fsync(fd) } finally { Os.close(fd) }
                })
            }, transport)
        }
        val chats = listOf(chat(1), chat(2))
        val slots = List(2) { SendSlot(owner) }
        compose.setContent {
            MaterialTheme {
                Column(Modifier.fillMaxSize()) {
                    chats.forEachIndexed { i, controller ->
                        Box(Modifier.weight(1f).fillMaxWidth().testTag("pane$i")) {
                            ConversationScreen(controller, slots[i], "Local $i")
                        }
                    }
                }
            }
        }
        fun inside(i: Int, matcher: SemanticsMatcher) = matcher and hasAnyAncestor(hasTestTag("pane$i"))
        fun sendBoth(turn: Int) {
            for (i in 0..1) {
                compose.onNode(inside(i, hasTestTag("composer"))).performTextReplacement("Question $i.$turn")
                compose.onNode(inside(i, hasTestTag("send"))).performClick()
            }
            compose.waitUntil(15000) { chats.all { controller ->
                val rows = controller.state.value.messages
                rows.size == 2 * turn && rows.last().phase == Phase.Streaming
            } }
            for (i in 0..1) {
                val row = chats[i].state.value.messages.last()
                assertEquals(RequestId(turn.toLong()), row.request)
                assertEquals(AttemptId(turn.toLong()), row.attempt)
                assertNull(row.body)
            }
        }
        fun inspect(i: Int, row: Int, answer: String, foreign: String) {
            compose.onNode(inside(i, hasTestTag("messages"))).performScrollToIndex(row)
            compose.waitUntil(15000) { compose.onAllNodes(inside(i, hasText(answer))).fetchSemanticsNodes().size == 1 }
            compose.onNode(inside(i, hasText(answer))).performScrollTo().assertIsDisplayed()
            compose.onNode(inside(i, hasText(foreign))).assertDoesNotExist()
        }
        compose.waitUntil(15000) { chats.none { it.state.value.loading } }
        chats.forEach { assertNull(it.state.value.error) }
        if (!reopening) {
            sendBoth(1)
            allowFirst.complete(Unit)
            compose.waitUntil(15000) { chats.all { it.state.value.messages.last().phase == Phase.Completed } }
            inspect(0, 1, "Answer 1.1", "Answer 2.1")
            inspect(1, 1, "Answer 2.1", "Answer 1.1")
            sendBoth(2)
            compose.onNode(inside(0, hasText("Stop"))).performScrollTo().performClick()
            compose.waitUntil(15000) { chats[0].state.value.messages.last().phase == Phase.Cancelled }
            assertEquals(Phase.Streaming, chats[1].state.value.messages.last().phase)
            allowPeer.complete(Unit)
            compose.waitUntil(15000) { chats[1].state.value.messages.last().phase == Phase.Completed }
            for (i in 0..1) assertEquals(listOf("Question $i.1", "Question $i.2"),
                outbound.filter { it.conversation == ConversationId(i + 1L) }.map { it.prompt })
        }
        val a = chats[0].state.value.messages
        val b = chats[1].state.value.messages
        assertEquals(4, a.size)
        assertEquals(4, b.size)
        assertEquals("Answer 1.1", a[1].text)
        assertEquals("Answer 2.1", b[1].text)
        assertEquals(Phase.Cancelled, a.last().phase)
        assertNull(a.last().body)
        assertEquals("Answer 2.2", b.last().text)
        inspect(0, 3, "Stopped", "Answer 1.2")
        inspect(1, 3, "Answer 2.2", "Answer 1.2")
        inspect(0, 1, "Answer 1.1", "Answer 2.1")
        compose.onNode(inside(1, hasText("Answer 2.2"))).assertIsDisplayed()
        inspect(1, 1, "Answer 2.1", "Answer 1.1")
        if (reopening) assertTrue(outbound.isEmpty())
        runBlocking { owner.coroutineContext.job.cancelAndJoin() }
    }
}
