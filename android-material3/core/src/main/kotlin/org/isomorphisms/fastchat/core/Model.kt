package org.isomorphisms.fastchat.core

@JvmInline value class ConversationId(val value: Long)
@JvmInline value class ViewId(val value: Long)
@JvmInline value class RequestId(val value: Long)
@JvmInline value class AttemptId(val value: Long)
@JvmInline value class TransportAuthority(val value: Long)
@JvmInline value class Cursor(val sequence: Long)
data class View(val id: ViewId, val conversation: ConversationId, val cursor: Cursor)
data class AppendAddress(val stream: ConversationId, val offset: Long)
data class Extent(val committed: Long, val durable: Long, val written: Long, val capacity: Long) {
    init { require(0 <= committed && committed <= durable && durable <= written && written <= capacity) }
}

enum class Phase { Submitted, Streaming, CancellationPending, Completed, Cancelled, Failed, Uncertain }
enum class Kind { UserSubmitted, AttemptSubmitted, Started, Chunk, Tool, CancellationRequested, Completed,
    Cancelled, Failed, Uncertain, RetryRequested }
data class Event(val kind: Kind, val request: RequestId, val attempt: AttemptId, val text: String = "")
data class StoredEvent(val sequence: Long, val event: Event)
data class ModelRequest(val authority: TransportAuthority, val conversation: ConversationId,
    val request: RequestId, val attempt: AttemptId, val prompt: String, val retrying: Boolean = false)
data class Observation(val authority: TransportAuthority, val request: RequestId, val attempt: AttemptId,
    val kind: Kind, val text: String = "")
data class Request(val id: RequestId, val attempt: AttemptId, val prompt: String,
    val phase: Phase = Phase.Submitted, val chunks: List<String> = emptyList(), val detail: String = "",
    val started: Boolean = false) {
    val active: Boolean get() = phase == Phase.Submitted || phase == Phase.Streaming || phase == Phase.CancellationPending

    /** Pending cancellation and response start are independent facts. */
    fun admits(kind: Kind): Boolean = active && when (kind) {
        Kind.Started -> !started
        Kind.Chunk, Kind.Tool, Kind.Completed -> started
        Kind.Cancelled -> started || phase == Phase.CancellationPending
        Kind.CancellationRequested -> phase != Phase.CancellationPending
        Kind.Failed, Kind.Uncertain -> true
        else -> false
    }
}

data class State(val conversation: ConversationId, val authority: TransportAuthority,
    val requests: List<Request> = emptyList(), val cursor: Cursor = Cursor(0), val nextAttempt: Long = 1) {
    fun request(id: RequestId): Request? =
        requests.getOrNull((id.value - 1).toInt())?.takeIf { it.id == id }
}

/** A persistent reverse list of disk positions. Appending never reads or copies the prefix. */
private class ChunkPositions(
    private val previous: ChunkPositions?,
    private val sequence: Long,
    private val read: (Long) -> String
) : AbstractList<String>() {
    override val size: Int = (previous?.size ?: 0) + 1
    override fun get(index: Int): String {
        if (index !in indices) throw IndexOutOfBoundsException()
        var node = this
        repeat(size - 1 - index) { node = checkNotNull(node.previous) }
        return read(node.sequence)
    }
    override fun iterator(): Iterator<String> {
        val order = LongArray(size)
        var node: ChunkPositions? = this
        while (node != null) {
            order[node.size - 1] = node.sequence
            node = node.previous
        }
        return order.iterator().asSequence().map(read).iterator()
    }
}

/** Copy at most one page of request references plus the page directory for an event. */
private class Requests(private val pages: List<Array<Request?>>, override val size: Int) : AbstractList<Request>() {
    override fun get(index: Int): Request {
        if (index !in indices) throw IndexOutOfBoundsException()
        return checkNotNull(pages[index / 64][index % 64])
    }
    fun replace(request: Request): Requests {
        val index = (request.id.value - 1).toInt()
        check(index in 0..size)
        val group = index / 64
        val page = pages.getOrNull(group)?.copyOf() ?: arrayOfNulls<Request>(64)
        page[index % 64] = request
        val directory = pages.toMutableList()
        if (group == pages.size) directory.add(page) else directory[group] = page
        return Requests(directory, maxOf(size, index + 1))
    }
}

private fun State.save(request: Request, sequence: Long, next: Long = nextAttempt): State {
    var rows = requests as? Requests
    if (rows == null) rows = requests.fold(Requests(emptyList(), 0)) { entries, row -> entries.replace(row) }
    return copy(requests = rows.replace(request), cursor = Cursor(sequence), nextAttempt = next)
}

/** Validate commands as transactions. No single event can authorize its own retry. */
internal fun State.applyBatch(events: List<StoredEvent>, readChunk: ((Long) -> String)? = null): State {
    require(events.isNotEmpty())
    events.forEachIndexed { index, stored ->
        require(stored.sequence == cursor.sequence + index + 1) { "Non-contiguous event cursor" }
    }
    val first = events.first().event
    if (first.kind == Kind.UserSubmitted || first.kind == Kind.RetryRequested) {
        require(events.size == 2) { "Submission requires a complete command pair" }
        val submission = events.last().event
        require(submission.kind == Kind.AttemptSubmitted && submission.request == first.request &&
            submission.attempt.value == nextAttempt && submission.text.isEmpty()) { "Invalid attempt submission" }
        val prompt = if (first.kind == Kind.UserSubmitted) {
            require(first.request.value == requests.size + 1L && first.attempt == submission.attempt)
            require(first.text.isNotBlank())
            first.text
        } else {
            val prior = requireNotNull(request(first.request))
            require(prior.phase == Phase.Uncertain && prior.attempt == first.attempt && first.text.isEmpty())
            prior.prompt
        }
        return save(Request(first.request, submission.attempt, prompt), events.last().sequence, nextAttempt + 1)
    }
    require(events.size == 1 || events.all { it.event.kind == Kind.Uncertain }) {
        "Only interrupted-attempt recovery can batch terminal events"
    }
    return events.fold(this) { state, stored ->
        val event = stored.event
        val previous = requireNotNull(state.request(event.request)) { "Unknown request in journal" }
        require(previous.attempt == event.attempt) { "Stale journal attempt" }
        require(previous.admits(event.kind)) { "Invalid ${event.kind} after ${previous.phase}" }
        val updated = when (event.kind) {
            Kind.Started -> previous.copy(started = true,
                phase = if (previous.phase == Phase.Submitted) Phase.Streaming else previous.phase)
            Kind.Chunk -> previous.copy(chunks = if (readChunk == null) previous.chunks + event.text
                else ChunkPositions(previous.chunks as? ChunkPositions, stored.sequence, readChunk))
            Kind.Tool -> previous
            Kind.CancellationRequested -> previous.copy(phase = Phase.CancellationPending)
            Kind.Completed -> previous.copy(phase = Phase.Completed)
            Kind.Cancelled -> previous.copy(phase = Phase.Cancelled)
            Kind.Failed -> previous.copy(phase = Phase.Failed, detail = event.text)
            Kind.Uncertain -> previous.copy(phase = Phase.Uncertain, detail = event.text)
            else -> error("Invalid command boundary")
        }
        state.save(updated, stored.sequence)
    }
}
