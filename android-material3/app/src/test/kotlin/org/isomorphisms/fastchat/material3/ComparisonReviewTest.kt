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
class ComparisonReviewTest {
    private fun fresh(test: (File) -> Unit) {
        val dir = Files.createTempDirectory("comparison-review-").toFile()
        try { test(dir) } finally { dir.deleteRecursively() }
    }

    @Test fun preserveAmbiguousLength() = fresh { dir ->
        FileEventStore(dir).use {
            val engine = Engine(it)
            engine.submit("a")
            engine.submit("b")
        }
        val file = File(dir, "conversation-1.fclog")
        val damaged = file.readBytes()
        assertEquals(210, damaged.size)
        assertEquals(89, damaged[7].toInt())
        damaged[7] = (damaged[7].toInt() xor 128).toByte()
        file.writeBytes(damaged)
        val opened = runCatching { FileEventStore(dir).use { it.events.size } }
        assertArrayEquals(damaged, file.readBytes())
        assertTrue("Expected refusal of corrupt history", opened.isFailure)
    }

    private fun race(startFirst: Boolean, startsAfter: Int) = fresh { dir ->
        FileEventStore(dir).use {
            val engine = Engine(it)
            val req = engine.submit("test")
            fun observe(kind: Kind) = engine.observe(
                Observation(req.authority, req.request, req.attempt, kind))
            if (startFirst) assertTrue(observe(Kind.Started))
            assertNotNull(engine.cancel(req.request))
            repeat(startsAfter) { index ->
                assertEquals(!startFirst && index == 0, observe(Kind.Started))
            }
            val started = startFirst || startsAfter > 0
            assertEquals(started, observe(Kind.Completed))
            assertEquals(!started, observe(Kind.Cancelled))
        }
        FileEventStore(dir).use {
            val expected = if (startFirst || startsAfter > 0) Phase.Completed else Phase.Cancelled
            assertEquals(expected, Engine(it).state.requests.single().phase)
        }
    }

    @Test fun cancelBeforeStart() = race(false, 0)
    @Test fun completionWins() = race(false, 1)
    @Test fun noDuplicateStart() = race(true, 1)

    private fun retry(writeValid: Boolean) = fresh { dir ->
        FileEventStore(dir).use {
            val engine = Engine(it)
            val r = engine.submit("test")
            assertTrue(engine.observe(Observation(r.authority, r.request, r.attempt, Kind.Uncertain)))
            if (writeValid) assertNotNull(engine.retry(r.request))
            else it.append(listOf(Event(Kind.AttemptSubmitted, r.request, AttemptId(2))))
        }
        val opened = runCatching { FileEventStore(dir).use { it.events.map { e -> e.event } } }
        if (writeValid) assertEquals(listOf(
            Event(Kind.RetryRequested, RequestId(1), AttemptId(1)),
            Event(Kind.AttemptSubmitted, RequestId(1), AttemptId(2))
        ), opened.getOrThrow().takeLast(2))
        else assertTrue("Missing retry decision accepted", opened.isFailure)
    }

    @Test fun exactRetryPair() = retry(true)
    @Test fun refuseMissingDecision() = retry(false)

    private fun adapter(burst: Int? = null, timeout: Boolean = false) = fresh { dir ->
        runTest {
            val owner = CoroutineScope(SupervisorJob() + StandardTestDispatcher(testScheduler))
            val press = CompletableDeferred<Unit>()
            var cancels = 0
            val transport = object : Transport {
                override fun events(request: ModelRequest) = flow {
                    fun event(k: Kind, text: String = "") =
                        Observation(request.authority, request.request, request.attempt, k, text)
                    emit(event(Kind.Started))
                    yield()
                    if (burst != null) {
                        press.complete(Unit)
                        repeat(burst) { emit(event(Kind.Chunk, "x")) }
                        awaitCancellation()
                    } else if (timeout) withTimeout(20) { delay(100) }
                    else throw IOException("timeout")
                }
                override suspend fun cancel(request: RequestId, attempt: AttemptId) { cancels++ }
            }
            val expected = if (burst == null) Phase.Uncertain else Phase.Cancelled
            try {
                val c = ChatController(owner, { FileEventStore(dir) }, transport)
                runCurrent()
                if (burst != null) launch {
                    press.await()
                    val row = c.state.value.messages.last()
                    assertEquals(Phase.Streaming, row.phase)
                    c.cancel(row.request)
                }
                val sent = async { c.send("test") }
                advanceUntilIdle()
                assertTrue(sent.await())
                assertEquals(expected, c.state.value.messages.last().phase)
                assertEquals(if (burst == null) 0 else 1, cancels)
            } finally { owner.cancel(); runCurrent() }
            FileEventStore(dir).use {
                assertEquals(expected, Engine(it).state.requests.single().phase)
                assertEquals(if (burst == null) 0 else 1,
                    it.events.count { row -> row.event.kind == Kind.CancellationRequested })
            }
        }
    }

    @Test fun ordinaryLoss() = adapter()
    @Test fun scopedTimeout() = adapter(timeout = true)
    @Test fun stopWithRoom() = adapter(burst = 64)
    @Test fun stopAtCapacity() = adapter(burst = 65)
}
