package org.isomorphisms.fastchat.core

import java.io.File
import java.io.IOException
import java.nio.file.Files
import java.util.Base64
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import org.junit.Assert.*
import org.junit.Test

class FrameTest {
    private fun fresh(checks: (File, File) -> Unit) {
        val dir = Files.createTempDirectory("m3-frame").toFile()
        try { checks(dir, File(dir, "conversation-1.fclog")) }
        finally { dir.deleteRecursively() }
    }

    // Original c5fc80ea3350 writer, Engine.submit("a") then Engine.submit("b").
    private val legacy = Base64.getDecoder().decode(
        "RkNNMQAAAFkAAAAAi6MoXAAAAAEAAAAAAAAAAQAAAAAAAAABAAAAAgAAAAAAAAABAAAAAA" +
        "AAAAAAAAABAAAAAAAAAAEAAAABYQAAAAAAAAACAAAAAQAAAAAAAAABAAAAAAAAAAEAAAAA" +
        "RkNNMQAAAFkAAAAAGTlQBQAAAAEAAAAAAAAAAQAAAAAAAAABAAAAAgAAAAAAAAADAAAAAA" +
        "AAAAAAAAACAAAAAAAAAAIAAAABYgAAAAAAAAAEAAAAAQAAAAAAAAACAAAAAAAAAAIAAAAA"
    )

    private fun assertPreserved(path: File, bytes: ByteArray) {
        path.writeBytes(bytes)
        assertThrows(IllegalStateException::class.java) { FileEventStore(path.parentFile).close() }
        assertArrayEquals(bytes, path.readBytes())
    }

    @Test fun originalFramesAppendWithoutRewritingAndRejectAmbiguousLegacyLengths() = fresh { dir, path ->
        assertEquals(210, legacy.size)
        path.writeBytes(legacy)
        FileEventStore(dir).use {
            val engine = Engine(it)
            assertEquals(listOf("a", "b"), engine.state.requests.map { req -> req.prompt })
            engine.submit("c")
        }
        val mixed = path.readBytes()
        assertArrayEquals(legacy, mixed.copyOf(210))
        assertEquals("FCM2", String(mixed, 210, 4, Charsets.US_ASCII))
        FileEventStore(dir).use {
            assertEquals(listOf("a", "b", "c"), Engine(it).state.requests.map { req -> req.prompt })
        }
        for (offset in listOf(7, 112)) {
            val changed = legacy.copyOf()
            changed[offset] = (changed[offset].toInt() xor 128).toByte()
            assertPreserved(path, changed)
        }
        assertPreserved(path, legacy.copyOf(209))
        assertPreserved(path, legacy + byteArrayOf(0, 1))
        path.writeBytes(mixed.copyOf(mixed.size - 1))
        FileEventStore(dir).use { assertEquals(4, it.events.size) }
        assertArrayEquals(legacy, path.readBytes())
    }

    @Test fun independentlyCheckBothHeadersBeforeConsideringTruncation() = fresh { dir, path ->
        FileEventStore(dir).use {
            val engine = Engine(it)
            engine.submit("a")
            engine.submit("b")
        }
        val journal = path.readBytes()
        assertEquals(210, journal.size)
        assertEquals("FCM2", String(journal, 0, 4, Charsets.US_ASCII))
        for (start in listOf(0, 105)) for (byte in 0..15) {
            val changed = journal.copyOf()
            val offset = start + byte
            changed[offset] = (changed[offset].toInt() xor 128).toByte()
            assertPreserved(path, changed)
        }
        for (size in 1 until 105) {
            path.writeBytes(journal.copyOf(size))
            FileEventStore(dir).use { assertTrue(it.events.isEmpty()) }
            assertEquals(0L, path.length())
        }
        for (offset in listOf(0, 4, 12, 14)) {
            val contradiction = journal.copyOf(offset + 1)
            contradiction[offset] = (contradiction[offset].toInt() xor 128).toByte()
            assertPreserved(path, contradiction)
        }
    }

    @Test fun validChecksumsCannotAuthorizeSplitOrMismatchedCommandPairs() = fresh { dir, path ->
        val user = Event(Kind.UserSubmitted, RequestId(1), AttemptId(1), "question")
        val first = user.copy(kind = Kind.AttemptSubmitted, text = "")
        val retry = first.copy(kind = Kind.RetryRequested)
        val next = first.copy(attempt = AttemptId(2))
        val original = listOf(user, first)
        val lost = listOf(first.copy(kind = Kind.Uncertain))
        val wrongOwner = next.copy(request = RequestId(2))
        fun reject(vararg frames: List<Event>) {
            path.writeBytes(byteArrayOf())
            FileEventStore(dir).use { store -> frames.forEach { store.append(it) } }
            val bytes = path.readBytes()
            assertThrows(IllegalArgumentException::class.java) { FileEventStore(dir).close() }
            assertArrayEquals(bytes, path.readBytes())
        }
        reject(listOf(user), listOf(first))
        reject(listOf(user, next))
        reject(listOf(user, first.copy(request = RequestId(2))))
        reject(original, lost, listOf(retry), listOf(next))
        reject(original, lost, listOf(next))
        reject(original, lost, listOf(retry, first))
        reject(original, lost, listOf(retry, wrongOwner))
        reject(original, lost, listOf(retry.copy(attempt = AttemptId(2)), next))
        reject(original, lost, listOf(retry, next.copy(attempt = AttemptId(3))))
        reject(original, listOf(retry, next))
        reject(original, lost, listOf(user.copy(request = RequestId(2)), first.copy(request = RequestId(2))))
    }

    @Test fun delayedReadsVerifyBytesAndKeepTheWriterPositionAndSnapshotBoundary() = fresh { dir, path ->
        val paused = CountDownLatch(1)
        val resume = CountDownLatch(1)
        val worker = Executors.newSingleThreadExecutor()
        var pause = false
        lateinit var snapshot: List<StoredEvent>
        lateinit var body: Message
        var chunkEnd = 0
        try {
            FileEventStore(dir, writeFrame = { file, bytes ->
                if (pause) {
                    file.write(bytes, 0, 8)
                    val position = file.filePointer
                    paused.countDown()
                    check(resume.await(10, TimeUnit.SECONDS))
                    check(position == file.filePointer)
                    file.write(bytes, 8, bytes.size - 8)
                } else file.write(bytes)
            }).use { store ->
                val engine = Engine(store)
                val req = engine.submit("question")
                fun accept(kind: Kind, text: String = "") {
                    assertTrue(engine.observe(Observation(req.authority, req.request, req.attempt, kind, text)))
                }
                accept(Kind.Started)
                accept(Kind.Chunk, "answer")
                chunkEnd = path.length().toInt()
                accept(Kind.Completed)
                snapshot = store.events
                body = engine.state.messages().last()
                pause = true
                val future = worker.submit { engine.submit("next") }
                try {
                    assertTrue(paused.await(10, TimeUnit.SECONDS))
                    assertEquals("answer", body.text)
                    assertEquals("answer", snapshot[3].event.text)
                    assertEquals(5, store.events.size)
                } finally { resume.countDown() }
                future.get(10, TimeUnit.SECONDS)
                assertEquals(5, snapshot.size)
                assertEquals(7, store.events.size)
                assertEquals(2, Engine(store).state.requests.size)
            }
        } finally {
            resume.countDown()
            worker.shutdownNow()
        }
        assertEquals("answer", body.text)
        FileEventStore(dir).use { assertEquals("answer", snapshot[3].event.text) }
        val changed = path.readBytes()
        changed[chunkEnd - 1] = (changed[chunkEnd - 1].toInt() xor 1).toByte()
        path.writeBytes(changed)
        assertThrows(IllegalStateException::class.java) { body.text }
        assertThrows(IllegalStateException::class.java) { snapshot[3] }
        assertArrayEquals(changed, path.readBytes())
    }

    @Test fun failedCreateMustRetryDirectorySyncEvenIfThePathExists() = fresh { dir, path ->
        repeat(2) {
            assertThrows(IOException::class.java) {
                FileEventStore(dir, syncDirectory = { throw IOException("sync") }).close()
            }
            assertTrue(path.isFile)
            assertEquals(0L, path.length())
        }
        FileEventStore(dir).use { Engine(it).submit("now durable") }
    }

    @Test fun oneFileSyncPerOpenRegardlessOfFrameCount() = fresh { dir, path ->
        val operations = mutableListOf<String>()
        fun open() = FileEventStore(dir,
            syncFile = { operations.add("file ${it.length()}"); it.fd.sync() },
            syncDirectory = { operations.add("directory") })
        open().use {
            assertEquals(listOf("file 0", "directory"), operations)
            val engine = Engine(it)
            repeat(8) { n -> engine.submit("request $n") }
        }
        operations.clear()
        open().use {
            assertEquals(path.length(), it.extent.durable)
            assertEquals(8, it.replayState().requests.size)
            assertEquals(16L, Engine(it).state.cursor.sequence)
            assertEquals(listOf("file ${path.length()}"), operations)
        }
    }

    @Test fun readOnlyAnswerRequiresASuccessfulRecoverySync() = fresh { dir, path ->
        FileEventStore(dir).use {
            val engine = Engine(it)
            Fixtures.events(engine.submit("first")).forEach { event -> assertTrue(engine.observe(event)) }
            engine.submit("corrupt this command")
        }
        val damaged = path.readBytes()
        damaged[damaged.lastIndex] = (damaged.last().toInt() xor 1).toByte()
        path.writeBytes(damaged)
        val refused = IOException("cannot sync recovered commands")
        assertSame(refused, assertThrows(IOException::class.java) {
            FileEventStore(dir, exposeValidPrefix = true, syncFile = { throw refused }).close()
        })
        assertArrayEquals(damaged, path.readBytes())
        var syncs = 0
        val history = assertThrows(RefusedTail::class.java) {
            FileEventStore(dir, exposeValidPrefix = true, syncFile = { it.fd.sync(); syncs++ }).close()
        }
        assertEquals(1, syncs)
        assertEquals(Phase.Completed, history.prefix.requests.single().phase)
        assertEquals(Fixtures.response, history.prefix.messages().last().text)
        assertArrayEquals(damaged, path.readBytes())
    }

    @Test fun failedTruncationSyncCannotPublishAPrefix() = fresh { dir, path ->
        FileEventStore(dir).use { Engine(it).submit("keep") }
        val intact = path.readBytes()
        path.appendBytes("FCM2".toByteArray())
        val torn = path.readBytes()
        val refused = IOException("cannot sync repaired journal")
        val lengths = mutableListOf<Long>()
        assertSame(refused, assertThrows(IOException::class.java) {
            FileEventStore(dir, exposeValidPrefix = true, syncFile = {
                lengths.add(it.length())
                if (it.length() == intact.size.toLong()) throw refused
                it.fd.sync()
            }).close()
        })
        assertEquals(listOf(torn.size.toLong(), intact.size.toLong()), lengths)
        assertArrayEquals(intact, path.readBytes())
        FileEventStore(dir).use { assertEquals("keep", it.replayState().requests.single().prompt) }
    }
}
