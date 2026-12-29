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
class StopSourceTest {
    private fun exercise(extra: Kind?) = runTest {
        val dir = Files.createTempDirectory("stop-source").toFile()
        val scope = CoroutineScope(SupervisorJob() + StandardTestDispatcher(testScheduler))
        val store = FileEventStore(dir)
        var calls = 0
        val transport = object : Transport {
            override fun events(request: ModelRequest) = flow {
                fun event(k: Kind) = Observation(request.authority, request.request, request.attempt, k)
                emit(event(Kind.Started))
                if (extra != null) emit(event(extra))
                awaitCancellation()
            }
            override suspend fun cancel(request: RequestId, attempt: AttemptId) { calls++ }
        }
        try {
            val chat = ChatController(scope, { store }, transport)
            assertTrue(chat.send("hold"))
            runCurrent()
            val before = chat.state.value.messages.last()
            val records = store.events.count { it.event.kind == Kind.CancellationRequested }
            val accepted = chat.cancel(before.request, before.attempt)
            advanceUntilIdle()
            val after = chat.state.value.messages.last().phase
            scope.cancel()
            runCurrent()
            val replay = FileEventStore(dir).use { Engine(it).state.requests.single().phase }
            assertEquals(listOf(Phase.Streaming, 0, true, 1, Phase.Cancelled, Phase.Cancelled),
                listOf(before.phase, records, accepted, calls, after, replay))
        } finally { scope.cancel(); runCurrent(); dir.deleteRecursively() }
    }
    @Test fun siblingFlowCannotFinishAnotherActiveReply() = runTest {
        val dir = Files.createTempDirectory("stream-owner").toFile()
        val scope = CoroutineScope(SupervisorJob() + StandardTestDispatcher(testScheduler))
        lateinit var first: ModelRequest
        val provider = object : Transport {
            override fun events(request: ModelRequest) = flow {
                fun observation(r: ModelRequest, k: Kind, text: String = "") =
                    Observation(r.authority, r.request, r.attempt, k, text)
                emit(observation(request, Kind.Started))
                if (request.prompt == "first") {
                    first = request
                    awaitCancellation()
                }
                emit(observation(first, Kind.Chunk, "wrong answer"))
                emit(observation(first, Kind.Completed))
                emit(observation(request, Kind.Chunk, "second answer"))
                emit(observation(request, Kind.Completed))
            }
            override suspend fun cancel(request: RequestId, attempt: AttemptId) = Unit
        }
        try {
            val chat = ChatController(scope, { FileEventStore(dir) }, provider)
            assertTrue(chat.send("first"))
            runCurrent()
            assertTrue(chat.send("second"))
            advanceUntilIdle()
            assertEquals(Phase.Streaming, chat.state.value.messages[1].phase)
            assertEquals("second answer", chat.state.value.messages.last().text)
            assertTrue(chat.cancel(first.request, first.attempt))
            advanceUntilIdle()
            scope.cancel()
            runCurrent()
            FileEventStore(dir).use {
                assertFalse(it.events.any { event -> event.event.text == "wrong answer" })
                assertEquals(listOf(Phase.Cancelled, Phase.Completed), Engine(it).state.requests.map { row -> row.phase })
            }
        } finally { scope.cancel(); runCurrent(); dir.deleteRecursively() }
    }

    @Test fun ordinaryStop() = exercise(null)
    @Test fun ignoreAdapterRetry() = exercise(Kind.RetryRequested)
    @Test fun ignoreAdapterStopIntent() = exercise(Kind.CancellationRequested)
}
