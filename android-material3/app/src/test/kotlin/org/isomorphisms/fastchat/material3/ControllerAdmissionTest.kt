package org.isomorphisms.fastchat.material3

import java.nio.file.Files
import kotlinx.coroutines.*
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.flow
import kotlinx.coroutines.test.*
import org.isomorphisms.fastchat.core.*
import org.junit.Assert.*
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class ControllerAdmissionTest {
    private fun ModelRequest.event(kind: Kind, text: String = "") =
        Observation(authority, request, attempt, kind, text)

    private fun exercise(
        transport: Transport,
        afterClose: (EventStore) -> Unit,
        run: suspend TestScope.(ChatController) -> Unit
    ) = runTest {
        val directory = Files.createTempDirectory("m3-admission").toFile()
        val owner = CoroutineScope(SupervisorJob() + StandardTestDispatcher(testScheduler))
        try {
            try {
                run(ChatController(owner, { FileEventStore(directory) }, transport))
            } finally {
                owner.cancel()
                runCurrent()
            }
            FileEventStore(directory).use(afterClose)
        } finally { directory.deleteRecursively() }
    }

    @Test fun stopAndExplicitRetryBothEnterWhileProviderIsBackpressured() {
        val press = CompletableDeferred<Unit>()
        val calls = mutableListOf<AttemptId>()
        val stopped = mutableListOf<AttemptId>()
        var sentChunks = 0
        val transport = object : Transport {
            override fun events(request: ModelRequest) = flow {
                calls.add(request.attempt)
                emit(request.event(Kind.Started))
                when (request.attempt.value) {
                    1L -> emit(request.event(Kind.Uncertain))
                    2L -> {
                        yield() // Publish Started first, then fill the data queue in one turn.
                        press.complete(Unit)
                        repeat(65) {
                            emit(request.event(Kind.Chunk, "x"))
                            sentChunks++
                        }
                        awaitCancellation()
                    }
                    else -> {
                        emit(request.event(Kind.Chunk, "retry succeeded"))
                        emit(request.event(Kind.Completed))
                    }
                }
            }
            override suspend fun cancel(request: RequestId, attempt: AttemptId) { stopped.add(attempt) }
        }
        exercise(transport, { store ->
            val requests = Engine(store).state.requests
            assertEquals(listOf(Phase.Completed, Phase.Cancelled), requests.map { it.phase })
            assertEquals(1, store.events.count { it.event.kind == Kind.RetryRequested })
            assertEquals(1, store.events.count { it.event.kind == Kind.CancellationRequested })
        }) { controller ->
            assertTrue(controller.send("lost"))
            runCurrent()
            val lost = controller.state.value.messages.last()
            assertEquals(Phase.Uncertain, lost.phase)
            val buttons = launch {
                press.await()
                assertEquals(64, sentChunks)
                val active = controller.state.value.messages.last()
                assertTrue(controller.retry(lost.request, lost.attempt))
                assertTrue(controller.cancel(active.request, active.attempt))
            }
            assertTrue(controller.send("burst"))
            advanceUntilIdle()
            buttons.join()
            assertEquals(listOf(AttemptId(1), AttemptId(2), AttemptId(3)), calls)
            assertEquals(listOf(AttemptId(2)), stopped)
            val rows = controller.state.value.messages.filter { !it.fromUser }
            assertEquals("retry succeeded", rows.first().text)
            assertEquals("", rows.last().text)
            assertNull(controller.state.value.notice)
        }
    }

    @Test fun saturatedSubmissionsDoNotConsumeStopSlotsAndRefusalSurvivesStartup() {
        val stopped = mutableListOf<AttemptId>()
        val transport = object : Transport {
            override fun events(request: ModelRequest) = flow {
                emit(request.event(Kind.Started))
                awaitCancellation()
            }
            override suspend fun cancel(request: RequestId, attempt: AttemptId) { stopped.add(attempt) }
        }
        exercise(transport, { store ->
            val requests = Engine(store).state.requests
            assertEquals(8, requests.size)
            assertTrue(requests.all { it.phase == Phase.Cancelled })
        }) { controller ->
            fun fill() = List(8) { async(start = CoroutineStart.UNDISPATCHED) { controller.send("queued $it") } }
            val first = fill()
            assertFalse(controller.send("full queue"))
            val refusal = controller.state.value.notice
            assertTrue(refusal.orEmpty().contains("Send"))
            runCurrent()
            assertTrue(first.awaitAll().all { it })
            assertEquals(refusal, controller.state.value.notice)
            assertFalse(controller.send("all attempts busy"))
            assertTrue(controller.state.value.notice.orEmpty().contains("active request"))
            val waiting = fill()
            val active = controller.state.value.messages.filter { !it.fromUser }
            assertEquals(8, active.size)
            for (row in active) assertTrue(controller.cancel(row.request, row.attempt))
            advanceUntilIdle()
            assertTrue(waiting.awaitAll().none { it })
            assertEquals(active.map { it.attempt }, stopped)
        }
    }

    @Test fun repeatedLostAttemptsNeedDistinctRetryConsentAndCurrentStopIdentity() {
        val stopped = mutableListOf<AttemptId>()
        val transport = object : Transport {
            override fun events(request: ModelRequest) = flow {
                emit(request.event(Kind.Started))
                if (request.attempt.value < 3) emit(request.event(Kind.Uncertain)) else awaitCancellation()
            }
            override suspend fun cancel(request: RequestId, attempt: AttemptId) {
                stopped.add(attempt)
                withTimeout(10) { delay(50) }
            }
        }
        exercise(transport, { store ->
            assertEquals(Phase.Uncertain, Engine(store).state.requests.single().phase)
            assertEquals(listOf(AttemptId(1), AttemptId(2)), store.events
                .filter { it.event.kind == Kind.RetryRequested }.map { it.event.attempt })
            assertEquals(listOf(AttemptId(3)), stopped)
        }) { controller ->
            assertTrue(controller.send("retry"))
            runCurrent()
            val first = controller.state.value.messages.last()
            assertTrue(controller.retry(first.request, first.attempt))
            assertFalse(controller.retry(first.request, first.attempt))
            runCurrent()
            val second = controller.state.value.messages.last()
            assertEquals(Phase.Uncertain, second.phase)
            assertNotEquals(first.attempt, second.attempt)
            assertFalse(controller.retry(first.request, first.attempt))
            assertTrue(controller.state.value.notice.orEmpty().contains("request 1, attempt 1"))
            controller.dismissNotice()
            assertTrue(controller.retry(second.request, second.attempt))
            runCurrent()
            val third = controller.state.value.messages.last()
            assertEquals(Phase.Streaming, third.phase)
            assertFalse(controller.cancel(first.request, first.attempt))
            assertTrue(controller.cancel(third.request, third.attempt))
            advanceUntilIdle()
            assertEquals(Phase.Uncertain, controller.state.value.messages.last().phase)
        }
    }

    @Test fun completionCanWinWhileCancellationIsAwaitingAcknowledgement() {
        val cancelling = CompletableDeferred<Unit>()
        val transport = object : Transport {
            override fun events(request: ModelRequest) = flow {
                emit(request.event(Kind.Started))
                emit(request.event(Kind.Chunk, "complete answer"))
                cancelling.await()
                emit(request.event(Kind.Completed))
            }
            override suspend fun cancel(request: RequestId, attempt: AttemptId) {
                cancelling.complete(Unit)
                delay(100)
            }
        }
        exercise(transport, { store ->
            assertEquals(Phase.Completed, Engine(store).state.requests.single().phase)
            assertEquals(listOf(Kind.CancellationRequested, Kind.Completed), store.events.takeLast(2).map { it.event.kind })
        }) { controller ->
            assertTrue(controller.send("race"))
            runCurrent()
            val row = controller.state.value.messages.last()
            assertEquals("", row.text)
            assertTrue(controller.cancel(row.request, row.attempt))
            advanceUntilIdle()
            assertEquals("complete answer", controller.state.value.messages.last().text)
        }
    }

    @Test fun stopBehindQueuedCompletionReportsRefusalWithoutCancelling() {
        val press = CompletableDeferred<Unit>()
        val transport = object : Transport {
            override fun events(request: ModelRequest) = flow {
                emit(request.event(Kind.Started))
                yield()
                // The press runs before the owner's next turn, with completion already queued.
                press.complete(Unit)
                emit(request.event(Kind.Completed))
            }
            override suspend fun cancel(request: RequestId, attempt: AttemptId) = fail("Already completed")
        }
        exercise(transport, { store ->
            assertEquals(Kind.Completed, store.events.last().event.kind)
            assertFalse(store.events.any { it.event.kind == Kind.CancellationRequested })
        }) { controller ->
            val button = launch {
                press.await()
                val row = controller.state.value.messages.last()
                assertEquals(Phase.Streaming, row.phase)
                assertTrue(controller.cancel(row.request, row.attempt))
            }
            assertTrue(controller.send("finish"))
            advanceUntilIdle()
            button.join()
            assertEquals(Phase.Completed, controller.state.value.messages.last().phase)
            assertTrue(controller.state.value.notice.orEmpty().contains("Stop for request 1, attempt 1"))
        }
    }

    @Test fun ownerShutdownDoesNotInventTransportFailure() {
        val transport = object : Transport {
            override fun events(request: ModelRequest): Flow<Observation> = flow {
                emit(request.event(Kind.Started))
                awaitCancellation()
            }
            override suspend fun cancel(request: RequestId, attempt: AttemptId) = Unit
        }
        exercise(transport, { store ->
            val engine = Engine(store)
            assertEquals(Kind.Started, store.events.last().event.kind)
            engine.recoverInterruptedAttempts()
            engine.recoverInterruptedAttempts()
            assertEquals(1, store.events.count { it.event.kind == Kind.Uncertain })
        }) { controller ->
            assertTrue(controller.send("open"))
            runCurrent()
            assertEquals(Phase.Streaming, controller.state.value.messages.last().phase)
        }
    }
}
