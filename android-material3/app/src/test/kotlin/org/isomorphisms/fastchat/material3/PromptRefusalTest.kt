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
class PromptRefusalTest {
    private fun exercise(prompt: String, expected: Boolean) = runTest {
        val dir = Files.createTempDirectory("prompt-refusal").toFile()
        val scope = CoroutineScope(SupervisorJob() + StandardTestDispatcher(testScheduler))
        try {
            fun chat(id: Long) = ChatController(scope, {
                FileEventStore(dir, ConversationId(id), TransportAuthority(id))
            })
            val a = chat(1)
            val b = chat(2)
            assertTrue(a.send("first"))
            assertTrue(b.send("first"))
            advanceTimeBy(160)
            runCurrent()
            assertEquals(Phase.Streaming, a.state.value.messages.last().phase)
            val file = File(dir, "conversation-1.fclog")
            val bytes = file.readBytes()
            assertEquals(expected, a.send(prompt))
            runCurrent()
            if (!expected) {
                assertArrayEquals(bytes, file.readBytes())
                assertTrue(a.state.value.notice.orEmpty().contains("Send declined"))
                assertNull(a.state.value.error)
                a.dismissNotice()
            }
            advanceUntilIdle()
            val follow = a.send("after")
            advanceUntilIdle()
            assertEquals(Phase.Completed, b.state.value.messages.last().phase)
            val error = a.state.value.error
            scope.cancel()
            runCurrent()
            FileEventStore(dir).use {
                val engine = Engine(it)
                engine.recoverInterruptedAttempts()
                val requests = engine.state.requests
                assertEquals(listOf(null, true, Phase.Completed),
                    listOf(error, follow, requests.first().phase))
                assertEquals(if (expected) 3 else 2, requests.size)
                assertEquals("after", requests.last().prompt)
                assertEquals(Phase.Completed, requests.last().phase)
            }
        } finally { scope.cancel(); runCurrent(); dir.deleteRecursively() }
    }
    @Test fun blank() = exercise("   ", false)
    @Test fun combiningAndSupplementaryAtLimit() = exercise("🙂".repeat(131071) + "e\u0301!", true)
    @Test fun supplementaryOverLimit() = exercise("🙂".repeat(131072) + "a", false)
    @Test fun exactLimit() = exercise("€".repeat(174762) + "ab", true)
    @Test fun oneOver() = exercise("€".repeat(174763), false)
    @Test fun malformed() = exercise("unpaired \uD800", false)
}
