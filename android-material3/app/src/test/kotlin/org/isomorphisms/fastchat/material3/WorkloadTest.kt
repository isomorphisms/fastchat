package org.isomorphisms.fastchat.material3

import java.nio.file.Files
import java.security.MessageDigest
import kotlinx.coroutines.*
import kotlinx.coroutines.test.*
import org.isomorphisms.fastchat.core.*
import org.junit.Assert.*
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class WorkloadTest {
    private val expectedDigest = "1b82ef0de7b686476cde09a507a46a40c0aaf4f425b09eab4149d35bc52de437"
    private fun digest(text: String) = MessageDigest.getInstance("SHA-256")
        .digest(text.toByteArray()).joinToString("") { "%02x".format(it) }

    /** Independent expectations decoded from FC-D1 policy/composition.lua at 5b6ad7069d0b. */
    @Test fun shortTraceHasSamePayloadScheduleAndRecoveryAsDiskFirst() = runTest {
        val directory = Files.createTempDirectory("disk-first-trace").toFile()
        val owner = CoroutineScope(SupervisorJob() + StandardTestDispatcher(testScheduler))
        val store = FileEventStore(directory)
        try {
            val outbound = mutableListOf<ModelRequest>()
            val provider = DeterministicTransport()
            val recorder = object : Transport by provider {
                override fun events(request: ModelRequest) = provider.events(request).also { outbound += request }
            }
            val chat = ChatController(owner, { store }, recorder)
            runCurrent()
            suspend fun checkAttempt(end: Kind, phase: Phase) {
                val start = store.events.size
                val clock = currentTime
                val row = chat.state.value.messages.last()
                assertEquals(Phase.Submitted, row.phase)
                val trace = listOf(Kind.Started, Kind.Chunk, Kind.Chunk, Kind.Chunk, end)
                for ((i, kind) in trace.withIndex()) {
                    advanceTimeBy(120)
                    assertEquals(start + i, store.events.size)
                    runCurrent()
                    assertEquals(start + i + 1, store.events.size)
                    val event = store.events.last().event
                    assertEquals(row.attempt, event.attempt)
                    assertEquals(row.request, event.request)
                    assertEquals(kind, event.kind)
                    if (i < 4) assertNull(chat.state.value.messages.last().body)
                }
                val chunks = store.events.drop(start).filter { it.event.kind == Kind.Chunk }.map { it.event.text }
                assertEquals(listOf(47, 50, 47), chunks.map { it.toByteArray().size })
                assertEquals(expectedDigest, digest(chunks.joinToString("")))
                val final = chat.state.value.messages.last()
                assertEquals(phase, final.phase)
                if (end == Kind.Completed) assertEquals(expectedDigest, digest(final.text))
                else assertEquals("", final.text)
                advanceUntilIdle()
                assertEquals(600L, currentTime - clock)
                assertEquals(start + 5, store.events.size)
                println("request=${row.request.value} attempt=${row.attempt.value} terminal=$end virtual_ms=600 body_sha256=$expectedDigest")
            }
            suspend fun send(prompt: String) {
                val admitted = async { chat.send(prompt) }
                runCurrent()
                assertTrue(admitted.await())
            }
            send(":short")
            checkAttempt(Kind.Completed, Phase.Completed)
            send(":lost")
            checkAttempt(Kind.Uncertain, Phase.Uncertain)
            val old = chat.state.value.messages.last()
            assertTrue(chat.retry(old.request, old.attempt))
            runCurrent()
            val next = chat.state.value.messages.last()
            assertEquals(old.request, next.request)
            assertNotEquals(old.attempt, next.attempt)
            checkAttempt(Kind.Completed, Phase.Completed)
            send(":fail")
            checkAttempt(Kind.Failed, Phase.Failed)
            assertEquals(listOf(":short" to false, ":lost" to false, ":lost" to true, ":fail" to false),
                outbound.map { it.prompt to it.retrying })
            assertEquals(outbound[1].copy(attempt = next.attempt, retrying = true), outbound[2])
            assertEquals(listOf(1L, 2L, 2L, 3L), outbound.map { it.request.value })
            assertEquals(listOf(1L, 2L, 3L, 4L), outbound.map { it.attempt.value })
            owner.cancel()
            runCurrent()
            FileEventStore(directory).use {
                val rows = Engine(it).state.messages()
                assertEquals(6, rows.size)
                assertEquals(expectedDigest, digest(rows[3].text))
                assertEquals("", rows[5].text)
            }
        } finally { owner.cancel(); runCurrent(); directory.deleteRecursively() }
    }

    @Test fun oneReplyDoesNotReadOrRebuildOlderAnswers() = runTest {
        for (turns in listOf(0, 50, 500)) {
            val directory = Files.createTempDirectory("projection").toFile()
            val owner = CoroutineScope(SupervisorJob() + StandardTestDispatcher(testScheduler))
            val store = FileEventStore(directory)
            var reads = 0
            val counted = object : EventStore by store {
                override fun chunk(sequence: Long): String {
                    reads++
                    return store.chunk(sequence)
                }
            }
            try {
                val chat = ChatController(owner, { counted })
                runCurrent()
                for (i in 1..turns) {
                    val submitted = async { chat.send("Fixture $i") }
                    advanceUntilIdle()
                    assertTrue(submitted.await())
                }
                val old = chat.state.value.messages
                assertEquals(2 * turns, old.size)
                val sent = async { chat.send("one more") }
                runCurrent()
                assertTrue(sent.await())
                advanceTimeBy(80)
                runCurrent()
                val streaming = chat.state.value
                repeat(6) {
                    advanceTimeBy(80)
                    runCurrent()
                    assertSame(streaming, chat.state.value)
                    assertNull(chat.state.value.messages.last().body)
                }
                advanceUntilIdle()
                val after = chat.state.value.messages
                for (i in old.indices) assertSame(old[i], after[i])
                assertEquals(0, reads)
                assertEquals(Fixtures.response, after.last().text)
                assertEquals(6, reads)
                if (turns > 0) {
                    assertEquals(Fixtures.response, after[1].text)
                    assertEquals(12, reads)
                }
                println("previous_turns=$turns existing_rows_reused=${old.size} projection_reads=0 new_body_reads=6")
            } finally { owner.cancel(); runCurrent(); directory.deleteRecursively() }
        }
    }

    @Test fun refusedTailStillAllowsReadingTheVerifiedAnswer() = runTest {
        val directory = Files.createTempDirectory("read-only").toFile()
        val owner = CoroutineScope(SupervisorJob() + StandardTestDispatcher(testScheduler))
        try {
            FileEventStore(directory).use { store ->
                val engine = Engine(store)
                Fixtures.events(engine.submit("first")).forEach { assertTrue(engine.observe(it)) }
                engine.submit("next")
            }
            val path = directory.resolve("conversation-1.fclog")
            val damaged = path.readBytes()
            damaged[damaged.lastIndex] = (damaged.last().toInt() xor 1).toByte()
            path.writeBytes(damaged)
            val chat = ChatController(owner, { FileEventStore(directory, exposeValidPrefix = true) })
            advanceUntilIdle()
            assertTrue(chat.state.value.error!!.startsWith("Read-only history"))
            assertEquals(2, chat.state.value.messages.size)
            assertEquals(Fixtures.response, chat.state.value.messages.last().text)
            assertFalse(chat.send("do not append"))
            assertArrayEquals(damaged, path.readBytes())
        } finally { owner.cancel(); runCurrent(); directory.deleteRecursively() }
    }
}
