package org.isomorphisms.fastchat.material3

import kotlinx.coroutines.*
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.sync.Semaphore
import org.isomorphisms.fastchat.core.*
import java.util.concurrent.ConcurrentHashMap

data class ScreenState(val loading: Boolean = true, val messages: List<Message> = emptyList(),
    val error: String? = null, val loadingFixture: Boolean = false, val notice: String? = null)

/** Application-scoped owner. Destroying a screen does not cancel acquisition or release the store. */
class ChatController(private val scope: CoroutineScope, private val storeFactory: () -> EventStore,
    private val transport: Transport = DeterministicTransport()) {
    private enum class Action { Stop, Retry }
    private sealed interface Command {
        data class Send(val text: String, val result: CompletableDeferred<Boolean>) : Command
        data class Decision(val action: Action, val request: RequestId, val attempt: AttemptId) : Command {
            val label get() = "$action for request ${request.value}, attempt ${attempt.value}"
        }
        data class Receive(val observation: Observation) : Command
        data object LongThread : Command
    }

    private companion object {
        const val OBSERVATIONS = 64
        const val SUBMISSIONS = 8
        const val ACTIVE_ATTEMPTS = 8
    }

    // One FIFO preserves admission order, including a completion already ahead of Stop.
    // Only producers suspend. A burst cannot take any of the reserved control slots.
    private val observations = Semaphore(OBSERVATIONS)
    private val submissions = Semaphore(SUBMISSIONS)
    private val stops = Semaphore(ACTIVE_ATTEMPTS)
    private val retries = Semaphore(ACTIVE_ATTEMPTS)
    private val pending = ConcurrentHashMap.newKeySet<Command.Decision>()
    private val commands = Channel<Command>(OBSERVATIONS + SUBMISSIONS + 2 * ACTIVE_ATTEMPTS, onUndeliveredElement = {
        if (it is Command.Send) it.result.complete(false)
    })
    private val mutableState = MutableStateFlow(ScreenState())
    val state = mutableState.asStateFlow()
    private val attempts = mutableMapOf<AttemptId, Job>()
    private val cancellations = mutableMapOf<AttemptId, Job>()

    private fun refused(action: String, reason: String): Boolean {
        mutableState.update { it.copy(notice = "$action declined. $reason") }
        return false
    }

    private fun slots(command: Command) = when (command) {
        is Command.Receive -> observations
        is Command.Decision -> if (command.action == Action.Stop) stops else retries
        else -> submissions
    }

    private fun offer(command: Command, action: String): Boolean {
        if (!scope.isActive) return refused(action, "Chat is closed.")
        val capacity = slots(command)
        if (!capacity.tryAcquire()) return refused(action, "Chat is busy. Try again.")
        if (command is Command.Decision && !pending.add(command)) {
            capacity.release()
            return refused(action, "This action is already queued.")
        }
        if (commands.trySend(command).isSuccess) return true
        if (command is Command.Decision) pending.remove(command)
        capacity.release()
        return refused(action, "Chat is closed.")
    }

    private suspend fun receive(observation: Observation) {
        observations.acquire()
        if (!commands.trySend(Command.Receive(observation)).isSuccess) {
            observations.release()
            throw CancellationException("Chat is closed")
        }
    }

    private fun start(request: ModelRequest) {
        attempts[request.attempt] = scope.launch {
            val reason = try {
                transport.events(request).collect { event ->
                    // An adapter for one stream cannot speak for another live attempt.
                    if (event.authority == request.authority && event.request == request.request &&
                        event.attempt == request.attempt) receive(event)
                }
                "Transport ended without a completion acknowledgement"
            } catch (failure: Exception) {
                // A nested transport timeout can throw CancellationException while this
                // collector is still active. A cancelled owner or finished attempt must exit.
                currentCoroutineContext().ensureActive()
                failure.message ?: "Transport failed, delivery unknown"
            }
            receive(Observation(request.authority, request.request, request.attempt, Kind.Uncertain, reason))
        }
    }

    private fun stop(authority: TransportAuthority, request: RequestId, attempt: AttemptId) {
        // Keep listening until the first durable terminal, which may be completion.
        cancellations[attempt] = scope.launch {
            val acknowledgement = try {
                transport.cancel(request, attempt)
                Observation(authority, request, attempt, Kind.Cancelled)
            } catch (failure: Exception) {
                currentCoroutineContext().ensureActive()
                Observation(authority, request, attempt, Kind.Uncertain, "Cancellation delivery unknown")
            }
            receive(acknowledgement)
        }
    }

    init {
        scope.launch {
            var store: EventStore? = null
            try {
                store = storeFactory()
                val engine = Engine(store)
                engine.recoverInterruptedAttempts()
                val projection = CompletedProjection()
                fun publish() {
                    val rows = projection.messages(engine.state)
                    mutableState.update { it.copy(loading = false, loadingFixture = false, messages = rows) }
                }
                fun hasRoom(label: String) = attempts.size < ACTIVE_ATTEMPTS ||
                    refused(label, "Wait for an active request to finish.")
                publish()
                for (command in commands) {
                    slots(command).release()
                    try {
                        currentCoroutineContext().ensureActive()
                        when (command) {
                            is Command.Send -> {
                                if (!hasRoom("Send")) {
                                    command.result.complete(false)
                                    continue
                                }
                                val refusal = store.promptRefusal(command.text)
                                if (refusal != null) {
                                    command.result.complete(refused("Send", refusal))
                                    continue
                                }
                                val outbound = engine.submit(command.text)
                                publish()
                                command.result.complete(true)
                                start(outbound)
                            }
                            is Command.Decision -> {
                                val request = command.request
                                if (engine.state.request(request)?.attempt != command.attempt) {
                                    refused(command.label, "This attempt has changed.")
                                    continue
                                }
                                when (command.action) {
                                    Action.Stop -> {
                                        if (engine.cancel(request) == null) {
                                            refused(command.label, "This attempt cannot be stopped.")
                                            continue
                                        }
                                        publish()
                                        stop(engine.state.authority, request, command.attempt)
                                    }
                                    Action.Retry -> {
                                        if (!hasRoom(command.label)) continue
                                        val next = engine.retry(request)
                                        if (next == null) {
                                            refused(command.label, "This attempt cannot be retried.")
                                            continue
                                        }
                                        publish()
                                        start(next)
                                    }
                                }
                            }
                            is Command.Receive -> {
                                val event = command.observation
                                if (!engine.observe(event)) continue
                                if (event.kind == Kind.Chunk || event.kind == Kind.Tool) continue
                                if (engine.state.request(event.request)?.active == false) {
                                    attempts.remove(event.attempt)?.cancel()
                                    cancellations.remove(event.attempt)?.cancel()
                                }
                                publish()
                            }
                            Command.LongThread -> if (engine.state.requests.isEmpty()) {
                                mutableState.update { it.copy(loadingFixture = true) }
                                Fixtures.longThread(engine)
                                publish()
                            } else refused("Load sample", "History is no longer empty.")
                        }
                    } catch (failure: Exception) {
                        if (command is Command.Send) command.result.complete(false)
                        throw failure // Fail closed: transport cannot continue after failed persistence.
                    } finally {
                        if (command is Command.Decision) pending.remove(command)
                    }
                }
            } catch (cancelled: CancellationException) { throw cancelled }
            catch (failure: RefusedTail) {
                val rows = CompletedProjection().messages(failure.prefix)
                mutableState.value = ScreenState(loading = false, messages = rows,
                    error = "Read-only history through event ${failure.prefix.cursor.sequence}. " +
                        "Later records could not be verified. ${failure.message}")
            }
            catch (failure: Exception) {
                mutableState.update { it.copy(loading = false, loadingFixture = false,
                    error = "Local history unavailable: ${failure.message ?: failure.javaClass.simpleName}") }
            } finally {
                attempts.values.forEach { it.cancel() }
                cancellations.values.forEach { it.cancel() }
                commands.cancel()
                store?.close()
            }
        }
    }

    suspend fun send(text: String): Boolean {
        val result = CompletableDeferred<Boolean>()
        if (!offer(Command.Send(text, result), "Send")) return false
        return result.await()
    }

    private fun assistant(request: RequestId) = state.value.messages.lastOrNull { !it.fromUser && it.request == request }

    /** True indicates FIFO admission only. The owner also checks the attempt at dispatch. */
    private fun decide(action: Action, request: RequestId, attempt: AttemptId): Boolean {
        val command = Command.Decision(action, request, attempt)
        val row = assistant(request)
        val eligible = when (action) {
            Action.Stop -> row?.phase == Phase.Submitted || row?.phase == Phase.Streaming
            Action.Retry -> row?.phase == Phase.Uncertain
        }
        if (!eligible || row?.attempt != attempt) return refused(command.label, "This action is no longer available.")
        return offer(command, command.label)
    }
    fun cancel(request: RequestId, attempt: AttemptId) = decide(Action.Stop, request, attempt)
    fun retry(request: RequestId, attempt: AttemptId) = decide(Action.Retry, request, attempt)
    internal fun cancel(request: RequestId) = cancel(request, assistant(request)?.attempt ?: AttemptId(0))
    fun loadLongThread() { offer(Command.LongThread, "Load sample") }
    fun dismissNotice() { mutableState.update { it.copy(notice = null) } }
}
