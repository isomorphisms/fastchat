package org.isomorphisms.fastchat.core

enum class ProjectionMode { CompletedResponses, StoredStreaming }

/** A handle to an immutable prefix. Only a visible card should resolve this, on an IO worker. */
class ResponseBody internal constructor(private val chunks: List<String>) {
    fun read(): String = chunks.joinToString("")
}

data class Message(val key: String, val request: RequestId, val fromUser: Boolean, val inlineText: String,
    val phase: Phase, val detail: String = "", val attempt: AttemptId = AttemptId(0),
    val body: ResponseBody? = null) {
    /** Blocking accessor for host consumers. Compose resolves body separately, outside composition. */
    val text: String get() = body?.read() ?: inlineText
}

private fun Request.addRows(result: MutableList<Message>, mode: ProjectionMode) {
    val visible = phase == Phase.Completed || mode == ProjectionMode.StoredStreaming
    result.add(Message("${id.value}:user", id, true, prompt, phase, attempt = attempt))
    result.add(Message("${id.value}:assistant", id, false, "", phase, detail, attempt,
        if (visible && chunks.isNotEmpty()) ResponseBody(chunks) else null))
}

/** StateFlow comparisons and lazy-list key lookups must never load response bytes. */
class CompletedProjection {
    private var previous = emptyList<Request>()
    private var rows = emptyList<Message>()
    fun messages(state: State): List<Message> {
        if (state.requests === previous) return rows
        val result = ArrayList<Message>(2 * state.requests.size)
        state.requests.forEachIndexed { index, request ->
            if (request === previous.getOrNull(index)) {
                result.add(rows[2 * index])
                result.add(rows[2 * index + 1])
            } else request.addRows(result, ProjectionMode.CompletedResponses)
        }
        previous = state.requests
        rows = result
        return result
    }
}

fun State.messages(mode: ProjectionMode = ProjectionMode.CompletedResponses): List<Message> =
    buildList(requests.size * 2) { requests.forEach { it.addRows(this, mode) } }
