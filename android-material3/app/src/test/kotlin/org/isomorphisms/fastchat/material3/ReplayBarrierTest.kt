package org.isomorphisms.fastchat.material3

import java.io.File
import java.io.IOException
import java.nio.file.Files
import kotlinx.coroutines.*
import kotlinx.coroutines.flow.emptyFlow
import kotlinx.coroutines.test.*
import org.isomorphisms.fastchat.core.*
import org.junit.Assert.*
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class ReplayBarrierTest {
    // The child exits without closing the store. The kernel and its page cache survive.
    private fun interruptWriter(dir: File, mode: String): File {
        val cp = listOf(CompletionWriter::class.java, Engine::class.java, Unit::class.java)
            .map { File(checkNotNull(it.protectionDomain?.codeSource?.location).toURI()).path }
            .distinct().joinToString(File.pathSeparator)
        val child = ProcessBuilder(File(System.getProperty("java.home"), "bin/java").path,
            "-cp", cp, CompletionWriter::class.java.name, dir.path, mode).inheritIO().start()
        assertEquals(mapOf("short" to 41, "full" to 42, "synced" to 43).getValue(mode), child.waitFor())
        return File(dir, "conversation-1.fclog")
    }

    private fun TestScope.reopen(dir: File, refuseSync: Boolean = false, expectedSyncs: Int = 1): List<Message> {
        val scope = CoroutineScope(SupervisorJob() + StandardTestDispatcher(testScheduler))
        val dispatched = mutableListOf<ModelRequest>()
        val transport = object : Transport {
            override fun events(request: ModelRequest) = emptyFlow<Observation>().also { dispatched.add(request) }
            override suspend fun cancel(request: RequestId, attempt: AttemptId) = Unit
        }
        try {
            var calls = 0
            // StandardTestDispatcher starts the owner only when we advance it below.
            lateinit var chat: ChatController
            chat = ChatController(scope, { FileEventStore(dir, exposeValidPrefix = true,
                syncFile = { f ->
                    assertTrue("Published before sync returned", chat.state.value.messages.isEmpty())
                    calls++
                    if (refuseSync) throw IOException("recovery sync refused")
                    f.fd.sync()
                }) }, transport)
            advanceUntilIdle()
            val screen = chat.state.value
            assertFalse(screen.loading)
            assertTrue("Unexpected resubmission: $dispatched", dispatched.isEmpty())
            if (refuseSync) {
                assertTrue("History exposed after $calls sync calls", screen.messages.isEmpty())
                assertTrue(screen.error, screen.error?.contains("recovery sync refused") == true)
            } else {
                assertNull(screen.error)
            }
            assertEquals(expectedSyncs, calls)
            return screen.messages
        } finally { scope.cancel(); runCurrent() }
    }

    private fun exercise(mode: String, failSync: Boolean) = runTest {
        val dir = Files.createTempDirectory("replay-barrier").toFile()
        try {
            val file = interruptWriter(dir, mode)
            val before = file.readBytes()
            val rows = reopen(dir, refuseSync = failSync)
            assertArrayEquals(before, file.readBytes())
            if (!failSync) {
                assertEquals(listOf("test", "answer"), rows.map { it.text })
                assertEquals(Phase.Completed, rows.last().phase)
            }
        } finally { dir.deleteRecursively() }
    }

    @Test fun torn() = exercise("short", true)
    @Test fun clean() = exercise("synced", false)
    @Test fun recoverIntact() = exercise("full", false)
    @Test fun refuseIfNoBarrier() = exercise("full", true)

    private fun retryRecovery(mode: String) = runTest {
        val dir = Files.createTempDirectory("replay-retry").toFile()
        try {
            FileEventStore(dir).use { store ->
                val engine = Engine(store)
                Fixtures.events(engine.submit("earlier")).forEach { assertTrue(engine.observe(it)) }
            }
            val prior = File(dir, "conversation-1.fclog").readBytes()
            val file = interruptWriter(dir, mode)
            val interrupted = file.readBytes()
            repeat(2) {
                reopen(dir, refuseSync = true)
                assertArrayEquals(interrupted, file.readBytes())
            }

            // A torn final frame requires two extra syncs, for truncation and Uncertain.
            val torn = mode == "short"
            val first = reopen(dir, expectedSyncs = if (torn) 3 else 1)
            val recovered = file.readBytes()
            assertArrayEquals(prior, recovered.copyOf(prior.size))
            if (torn) {
                // Keep the complete chunk on disk even though it must remain hidden.
                FileEventStore(dir).use { store ->
                    val last = store.events.filter { it.event.request == RequestId(2) }
                    assertEquals(listOf(Kind.UserSubmitted, Kind.AttemptSubmitted, Kind.Started,
                        Kind.Chunk, Kind.Uncertain), last.map { it.event.kind })
                    assertEquals("answer", last.single { it.event.kind == Kind.Chunk }.event.text)
                }
            } else assertArrayEquals(interrupted, recovered)
            val second = reopen(dir)
            assertArrayEquals(recovered, file.readBytes())
            for (rows in listOf(first, second)) {
                assertEquals(listOf("earlier", Fixtures.response, "test", if (torn) "" else "answer"),
                    rows.map { it.text })
                assertEquals(listOf(Phase.Completed, if (torn) Phase.Uncertain else Phase.Completed),
                    rows.filterNot { it.fromUser }.map { it.phase })
            }
        } finally { dir.deleteRecursively() }
    }

    @Test fun intactCompletionSurvivesRepeatedSyncRefusal() = retryRecovery("full")
    @Test fun tornCompletionBecomesUncertainOnlyOnce() = retryRecovery("short")
}

object CompletionWriter {
    @JvmStatic fun main(args: Array<String>) {
        var frames = 0
        val store = FileEventStore(File(args[0]), writeFrame = { file, bytes ->
            frames++
            if (frames == 4 && args[1] == "short") {
                file.write(bytes, 0, bytes.size - 1)
                Runtime.getRuntime().halt(41)
            }
            file.write(bytes)
            if (frames == 4 && args[1] == "full") Runtime.getRuntime().halt(42)
        })
        val engine = Engine(store)
        val r = engine.submit("test")
        fun accept(k: Kind, text: String = "") {
            check(engine.observe(Observation(r.authority, r.request, r.attempt, k, text)))
        }
        accept(Kind.Started)
        accept(Kind.Chunk, "answer")
        accept(Kind.Completed)
        check(frames == 4)
        Runtime.getRuntime().halt(43)
    }
}
