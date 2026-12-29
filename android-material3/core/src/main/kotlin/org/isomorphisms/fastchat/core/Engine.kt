package org.isomorphisms.fastchat.core

interface EventStore : AutoCloseable {
    val conversation: ConversationId
    val authority: TransportAuthority
    val events: List<StoredEvent>
    val extent: Extent
    fun chunk(sequence: Long): String = events[(sequence - 1).toInt()].event.text
    fun replayState(): State {
        val history = events
        var state = State(conversation, authority)
        var index = 0
        while (index < history.size) {
            val kind = history[index].event.kind
            val end = index + if (kind == Kind.UserSubmitted || kind == Kind.RetryRequested) 2 else 1
            require(end <= history.size)
            state = state.applyBatch(history.subList(index, end), this::chunk)
            index = end
        }
        return state
    }
    /** Side-effect-free checks on the owner's worker, before any attempt or journal write. */
    fun promptRefusal(prompt: String): String? = if (prompt.isBlank()) "Enter a message." else null
    fun append(events: List<Event>): List<StoredEvent>
}

/** Store and transport lifetime are independent of any renderer or View. Single serialized owner. */
class Engine(private val store: EventStore) {
    var state: State = store.replayState()
        private set

    private fun commit(events: List<Event>) {
        // Validate the entire command before writing. Publish only after append's durable acknowledgement.
        val expected = events.mapIndexed { index, event -> StoredEvent(state.cursor.sequence + index + 1, event) }
        val candidate = state.applyBatch(expected, store::chunk)
        check(store.append(events) == expected)
        state = candidate
    }
    fun recoverInterruptedAttempts() {
        val interrupted = state.requests.filter { it.active }.map {
            Event(Kind.Uncertain, it.id, it.attempt, "Process ended before a durable terminal event; delivery unknown")
        }
        if (interrupted.isNotEmpty()) commit(interrupted)
    }
    fun submit(prompt: String): ModelRequest {
        require(prompt.isNotBlank())
        val request = RequestId(state.requests.size + 1L)
        val attempt = AttemptId(state.nextAttempt)
        commit(listOf(Event(Kind.UserSubmitted, request, attempt, prompt), Event(Kind.AttemptSubmitted, request, attempt)))
        return ModelRequest(state.authority, state.conversation, request, attempt, prompt)
    }
    fun retry(request: RequestId): ModelRequest? {
        val previous = state.request(request) ?: return null
        if (previous.phase != Phase.Uncertain) return null
        val attempt = AttemptId(state.nextAttempt)
        commit(listOf(Event(Kind.RetryRequested, request, previous.attempt), Event(Kind.AttemptSubmitted, request, attempt)))
        return ModelRequest(state.authority, state.conversation, request, attempt, previous.prompt, retrying = true)
    }
    fun cancel(request: RequestId): Pair<RequestId, AttemptId>? {
        val previous = state.request(request) ?: return null
        if (!previous.admits(Kind.CancellationRequested)) return null
        commit(listOf(Event(Kind.CancellationRequested, request, previous.attempt)))
        return request to previous.attempt
    }
    fun observe(observation: Observation): Boolean {
        // Idriç model_event excludes local commands, even if that command is legal now.
        when (observation.kind) {
            Kind.UserSubmitted, Kind.AttemptSubmitted, Kind.CancellationRequested, Kind.RetryRequested -> return false
            Kind.Started, Kind.Chunk, Kind.Tool, Kind.Completed, Kind.Cancelled, Kind.Failed, Kind.Uncertain -> Unit
        }
        if (observation.authority != state.authority) return false
        val previous = state.request(observation.request) ?: return false
        if (previous.attempt != observation.attempt) return false
        if (!previous.admits(observation.kind)) return false
        commit(listOf(Event(observation.kind, observation.request, observation.attempt, observation.text)))
        return true
    }
    fun read(view: View): Pair<View, List<StoredEvent>> {
        if (view.conversation != state.conversation) return view to emptyList()
        val history = store.events
        val start = view.cursor.sequence.coerceIn(0, history.size.toLong()).toInt()
        val visible = history.subList(start, history.size)
        return view.copy(cursor = visible.lastOrNull()?.let { Cursor(it.sequence) } ?: view.cursor) to visible
    }
}
