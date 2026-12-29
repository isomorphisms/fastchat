package org.isomorphisms.fastchat.material3

import java.io.File
import java.io.IOException
import java.nio.file.Files
import kotlinx.coroutines.*
import kotlinx.coroutines.flow.flow
import kotlinx.coroutines.test.*
import org.isomorphisms.fastchat.core.*
import org.junit.Assert.*
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class ReplayBarrierTest {
    private fun exercise(mode: String, failSync: Boolean) = runTest {
        val dir = Files.createTempDirectory("replay-barrier").toFile()
        val scope = CoroutineScope(SupervisorJob() + StandardTestDispatcher(testScheduler))
        try {
            val cp = listOf(CompletionWriter::class.java, Engine::class.java, Unit::class.java)
                .map { File(checkNotNull(it.protectionDomain?.codeSource?.location).toURI()).path }
                .distinct().joinToString(File.pathSeparator)
            val child = ProcessBuilder(File(System.getProperty("java.home"),"bin/java").path,
                "-cp", cp, CompletionWriter::class.java.name, dir.path, mode).inheritIO().start()
            assertEquals(mapOf("short" to 41, "full" to 42, "synced" to 43)[mode], child.waitFor())
            val file = File(dir, "conversation-1.fclog")
            val before = file.readBytes()
            var calls = 0
            val chat = ChatController(scope, { FileEventStore(dir, exposeValidPrefix = true,
                syncFile = { f ->
                    calls++
                    if (failSync) throw IOException("recovery sync refused")
                    f.fd.sync()
                }) })
            advanceUntilIdle()
            val last = chat.state.value.messages.lastOrNull()
            if (mode != "short") assertArrayEquals(before, file.readBytes())
            if (failSync || mode == "short") {
                assertNotEquals("recovery sync calls=$calls", Phase.Completed, last?.phase)
                assertTrue(last?.text.isNullOrEmpty())
            } else {
                assertEquals(Phase.Completed, last?.phase)
                assertEquals("answer", last?.text)
            }
        } finally { scope.cancel(); runCurrent(); dir.deleteRecursively() }
    }
    @Test fun torn() = exercise("short", true)
    @Test fun clean() = exercise("synced", false)
    @Test fun recoverIntact() = exercise("full", false)
    @Test fun refuseIfNoBarrier() = exercise("full", true)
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
