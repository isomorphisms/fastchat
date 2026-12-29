package org.isomorphisms.fastchat.core

object Fixtures {
    const val unicode = "λ × μ − ν ÷ 2; Idriç; e\u0301; 中文; العربية; 👩🏽‍🔧"
    val response = "# Deterministic response\n\n$unicode\n\nThis response becomes visible after durable completion.\n\n```kotlin\nval message = \"Hello\"\nprintln(message)\n```\n"
    // Decoded provider events from the pinned FC-D1 short_frames, including byte boundaries.
    // Keep the wider Unicode workload separate. Neither workload uses a live provider.
    private val diskFirstChunks = listOf(
        "A local response, stored before presentation.\n\n",
        "UTF-8: € 🙂. Markdown is plain readable text:\n",
        "**disk authority**\n```text\nbounded windows\n```\n"
    )
    private fun diskFirst(prompt: String) = prompt == ":short" || prompt == ":lost" || prompt == ":fail"
    fun intervalMillis(request: ModelRequest) = if (diskFirst(request.prompt)) 120L else 80L
    fun events(request: ModelRequest): List<Observation> {
        fun event(kind: Kind, text: String = "") = Observation(request.authority, request.request, request.attempt, kind, text)
        val terminal = when {
            request.prompt == "/fail" || request.prompt == ":fail" -> event(Kind.Failed, "Deterministic provider failure")
            request.prompt == "/uncertain" || (request.prompt == ":lost" && !request.retrying) -> event(Kind.Uncertain, "Connection lost; delivery unknown")
            else -> event(Kind.Completed)
        }
        if (diskFirst(request.prompt)) return listOf(event(Kind.Started)) +
            diskFirstChunks.map { event(Kind.Chunk, it) } + terminal
        val chunks = mutableListOf<String>()
        var offset = 0
        while (offset < response.length) {
            var end = minOf(offset + 32, response.length)
            if (end < response.length && response[end - 1].isHighSurrogate()) end--
            chunks += response.substring(offset, end)
            offset = end
        }
        return listOf(event(Kind.Started)) + chunks.map { event(Kind.Chunk, it) } + terminal
    }
    fun longThread(engine: Engine, count: Int = 500) {
        repeat(count) { number ->
            val request = engine.submit("Fixture ${number + 1}: $unicode")
            engine.observe(Observation(request.authority, request.request, request.attempt, Kind.Started))
            engine.observe(Observation(request.authority, request.request, request.attempt, Kind.Chunk, response))
            engine.observe(Observation(request.authority, request.request, request.attempt, Kind.Completed))
        }
    }
}
