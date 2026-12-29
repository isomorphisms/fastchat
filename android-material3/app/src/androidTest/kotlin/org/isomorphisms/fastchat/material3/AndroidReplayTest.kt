package org.isomorphisms.fastchat.material3

import android.os.Process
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
            compose.onNodeWithTag("composer").performTextReplacement("keep this draft")
            compose.onNodeWithTag("send").performClick()
            compose.waitUntil(15000) { controller.state.value.notice != null }
            compose.onNodeWithText("Send declined", substring = true).performClick()
            compose.onNodeWithTag("composer").assertTextContains("keep this draft")
            compose.onNodeWithTag("composer").performTextReplacement(":short")
            compose.onNodeWithTag("send").performClick()
            compose.waitUntil(15000) { controller.state.value.messages.lastOrNull()?.phase == Phase.Completed }
            assertEquals(listOf(":short"), controller.state.value.messages.filter { it.fromUser }.map { it.text })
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
}
