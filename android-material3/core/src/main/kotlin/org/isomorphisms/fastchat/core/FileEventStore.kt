package org.isomorphisms.fastchat.core

import java.io.*
import java.nio.ByteBuffer
import java.nio.channels.FileChannel
import java.nio.channels.OverlappingFileLockException
import java.nio.charset.CodingErrorAction
import java.nio.file.StandardOpenOption
import java.util.zip.CRC32

/** An application may display only fully validated commands preceding a refused tail. */
class RefusedTail(val prefix: State, cause: Exception) : IllegalStateException(cause.message, cause)

/** FCM2 protects the length independently, before recovery may trim a short final payload. */
class FileEventStore(
    directory: File,
    override val conversation: ConversationId = ConversationId(1),
    override val authority: TransportAuthority = TransportAuthority(1),
    private val syncDirectory: (File) -> Unit = { FileChannel.open(it.toPath(), StandardOpenOption.READ).use { channel -> channel.force(true) } },
    private val writeFrame: (RandomAccessFile, ByteArray) -> Unit = { file, bytes -> file.write(bytes) },
    private val syncFile: (RandomAccessFile) -> Unit = { it.fd.sync() },
    private val exposeValidPrefix: Boolean = false,
) : EventStore {
    private val path = File(directory, "conversation-${conversation.value}.fclog").canonicalFile
    private val file: RandomAccessFile
    private val lock: java.nio.channels.FileLock
    // Each event points at its committed frame. Retain no response bodies or decoded event log.
    private data class Frame(val offset: Long, val firstIndex: Int, val magic: Int, val length: Int, val crc: Long)
    private val index = ArrayList<Frame>()
    private var recovered: State? = null
    private var poisoned = false
    private fun count() = synchronized(index) { index.size }
    private fun entry(i: Int) = synchronized(index) { index[i] }
    private fun publish(frame: Frame, size: Int) = synchronized(index) {
        check(frame.firstIndex == index.size)
        repeat(size) { index.add(frame) }
        recovered = null
    }
    private fun eventAt(i: Int): StoredEvent {
        val frame = entry(i)
        return readBatch(frame)[i - frame.firstIndex]
    }
    override val events: List<StoredEvent> get() = object : AbstractList<StoredEvent>() {
        override val size = this@FileEventStore.count()
        override fun get(index: Int): StoredEvent {
            if (index !in indices) throw IndexOutOfBoundsException()
            return eventAt(index)
        }
        override fun iterator(): Iterator<StoredEvent> = iterator {
            var i = 0
            while (i < size) {
                val batch = readBatch(entry(i))
                yieldAll(batch)
                i += batch.size
            }
        }
    }
    override fun chunk(sequence: Long): String {
        require(sequence in 1..Int.MAX_VALUE.toLong())
        val stored = eventAt((sequence - 1).toInt())
        check(stored.sequence == sequence && stored.event.kind == Kind.Chunk)
        return stored.event.text
    }
    override fun replayState(): State {
        val size = synchronized(index) { recovered?.let { return it }; index.size }
        var state = State(conversation, authority)
        while (state.cursor.sequence < size) {
            val batch = readBatch(entry(state.cursor.sequence.toInt()))
            state = state.applyBatch(batch, this::chunk)
        }
        return state
    }
    override var extent = Extent(0, 0, 0, Long.MAX_VALUE)
        private set
    init {
        require(directory.isDirectory) { "Store directory must already exist" }
        synchronized(owners) {
            if (owners.containsKey(path)) throw OverlappingFileLockException()
            file = RandomAccessFile(path, "rw")
            try {
                lock = file.channel.tryLock() ?: error("Conversation store already has an owner")
                owners[path] = file.channel
            } catch (failure: Throwable) { file.close(); throw failure }
        }
        try {
            // A whole frame may still be in the page cache if the previous owner died
            // between write and sync. Establish durability before admitting any prefix.
            syncFile(file)
            // An earlier failed create/sync may have left an empty file at this path.
            if (file.length() == 0L) syncDirectory(directory)
            replay()
        } catch (failure: Throwable) {
            try { close() } catch (closing: Throwable) { failure.addSuppressed(closing) }
            throw failure
        }
    }
    private fun frameHeader(header: ByteBuffer, offset: Long, firstIndex: Int): Frame {
        val magic = header.int
        val length = header.int
        val checksum = when (magic) {
            LEGACY_MAGIC -> header.long
            MAGIC -> {
                val payloadCrc = header.int.toLong() and 0xffffffffL
                check(header.int == headerCrc(header.array())) { "Corrupt journal header at $offset" }
                payloadCrc
            }
            else -> error("Corrupt journal magic at $offset")
        }
        check(length in 1..MAX_FRAME_BYTES) { "Invalid journal length at $offset" }
        return Frame(offset, firstIndex, magic, length, checksum)
    }
    private fun validHeaderPrefix(header: ByteBuffer, available: Int): Boolean {
        // Ignore unfilled bytes in the reusable buffer. Even a short write must match
        // every magic, length and header-checksum byte it has already supplied.
        val missingMagic = 8 * maxOf(4 - available, 0)
        if (header.getInt(0) ushr missingMagic != MAGIC ushr missingMagic) return false
        if (available > 4) {
            val missingLength = 8 * maxOf(8 - available, 0)
            val lengthPrefix = header.getInt(4) ushr missingLength
            if (lengthPrefix > MAX_FRAME_BYTES ushr missingLength) return false
            if (missingLength == 0 && lengthPrefix <= 0) return false
        }
        if (available <= 12) return true
        val missingCrc = 8 * (HEADER_BYTES - available)
        return header.getInt(12) ushr missingCrc == headerCrc(header.array()) ushr missingCrc
    }
    private fun readBatch(frame: Frame): List<StoredEvent> {
        val buffer = ByteBuffer.allocate(HEADER_BYTES + frame.length)
        fun read(channel: FileChannel) {
            while (buffer.hasRemaining()) {
                check(channel.read(buffer, frame.offset + buffer.position()) > 0) { "Short committed frame" }
            }
        }
        // Positional reads do not move the writer's cursor. A detached snapshot may be read
        // after close, but must still match the original frame, including its stored checksum.
        synchronized(owners) {
            val active = owners[path]
            if (active != null) read(active)
            else FileChannel.open(path.toPath(), StandardOpenOption.READ).use(::read)
        }
        buffer.flip()
        check(frameHeader(buffer, frame.offset, frame.firstIndex) == frame) { "Journal frame changed" }
        return decode(frame, buffer.array(), HEADER_BYTES)
    }
    // Only validation of bytes already read can produce a read-only prefix. Failures
    // reading, truncating or syncing the file must reach the owner as I/O errors.
    private inline fun <T> verifyRecord(prefix: State, verify: () -> T): T {
        try { return verify() }
        catch (failure: Exception) {
            if (exposeValidPrefix && prefix.cursor.sequence > 0L) throw RefusedTail(prefix, failure)
            throw failure
        }
    }
    private fun replay() {
        var boundary = 0L
        var state = State(conversation, authority)
        val end = file.length()
        val header = ByteBuffer.allocate(HEADER_BYTES)
        var currentFormat = false
        while (boundary < end) {
            file.seek(boundary)
            val available = minOf(end - boundary, HEADER_BYTES.toLong()).toInt()
            header.clear()
            file.readFully(header.array(), 0, available)
            val frame = verifyRecord(state) {
                if (available < HEADER_BYTES) {
                    // Refuse arbitrary trailing bytes. A real short write is a prefix of FCM2.
                    check(validHeaderPrefix(header, available)) {
                        "Unrecognized partial journal header at $boundary"
                    }
                    return@verifyRecord null
                }
                val candidate = frameHeader(header, boundary, index.size)
                if (candidate.magic == MAGIC) currentFormat = true
                else check(!currentFormat) { "Legacy frame after FCM2 at $boundary" }
                if (end - boundary - HEADER_BYTES < candidate.length) {
                    // FCM1 checked only the payload. A flipped length could otherwise erase intact frames.
                    check(candidate.magic == MAGIC) { "Ambiguous legacy journal length at $boundary" }
                    return@verifyRecord null
                }
                candidate
            } ?: break
            val bytes = ByteArray(frame.length).also(file::readFully)
            val batch = verifyRecord(state) { decode(frame, bytes, 0) }
            state = verifyRecord(state) { state.applyBatch(batch, this::chunk) }
            publish(frame, batch.size)
            boundary = file.filePointer
        }
        if (boundary != end) { file.setLength(boundary); syncFile(file) }
        extent = Extent(boundary, boundary, boundary, Long.MAX_VALUE)
        recovered = state
    }
    override fun promptRefusal(prompt: String): String? {
        // Count without allocating a second copy. Stop at the limit, even on a very large paste.
        var bytes = 0
        var index = 0
        while (index < prompt.length) {
            val c = prompt[index++]
            bytes += when {
                c.code < 0x80 -> 1
                c.code < 0x800 -> 2
                c.isHighSurrogate() && index < prompt.length && prompt[index].isLowSurrogate() -> {
                    index++
                    4
                }
                c.isSurrogate() -> return "The message contains an incomplete Unicode character."
                else -> 3
            }
            if (bytes > MAX_TEXT_BYTES) return "Shorten the message to ${MAX_TEXT_BYTES / 1024} KiB of UTF-8 or less."
        }
        return super.promptRefusal(prompt)
    }

    override fun append(events: List<Event>): List<StoredEvent> {
        check(!poisoned) { "Store unavailable after failed write; reopen required" }
        require(events.size in 1..MAX_EVENTS)
        val firstIndex = count()
        val batch = events.mapIndexed { i, event -> StoredEvent(firstIndex.toLong() + i + 1, event) }
        val payload = encode(batch)
        require(payload.size <= MAX_FRAME_BYTES)
        val checksum = CRC32().apply { update(payload) }.value
        val frame = ByteBuffer.allocate(HEADER_BYTES + payload.size).apply {
            putInt(MAGIC)
            putInt(payload.size)
            putInt(checksum.toInt())
            putInt(headerCrc(array()))
            put(payload)
        }.array()
        val start = extent.committed
        try {
            file.seek(start)
            writeFrame(file, frame)
            check(file.filePointer == start + frame.size) { "Short journal write" }
            extent = Extent(start, start, file.filePointer, Long.MAX_VALUE)
            syncFile(file)
            extent = Extent(start, file.filePointer, file.filePointer, Long.MAX_VALUE)
            val end = file.filePointer
            publish(Frame(start, firstIndex, MAGIC, payload.size, checksum), batch.size)
            extent = Extent(end, end, end, Long.MAX_VALUE)
            return batch
        } catch (failure: Throwable) {
            poisoned = true
            try {
                file.setLength(start); syncFile(file)
                extent = Extent(start, start, start, Long.MAX_VALUE)
            } catch (rollback: Throwable) { failure.addSuppressed(rollback) }
            throw failure
        }
    }
    fun address() = AppendAddress(conversation, extent.committed)
    override fun close() = synchronized(owners) {
        if (owners[path] === file.channel) {
            owners.remove(path)
            try { lock.release() } finally { file.close() }
        }
    }
    private fun encode(events: List<StoredEvent>): ByteArray = ByteArrayOutputStream().also { stream ->
        DataOutputStream(stream).use { out ->
            out.writeInt(1); out.writeLong(conversation.value); out.writeLong(authority.value); out.writeInt(events.size)
            events.forEach {
                out.writeLong(it.sequence); out.writeInt(it.event.kind.ordinal)
                out.writeLong(it.event.request.value); out.writeLong(it.event.attempt.value)
                val encoded = Charsets.UTF_8.newEncoder().onMalformedInput(CodingErrorAction.REPORT)
                    .onUnmappableCharacter(CodingErrorAction.REPORT).encode(java.nio.CharBuffer.wrap(it.event.text))
                val text = ByteArray(encoded.remaining()).also(encoded::get)
                require(text.size <= MAX_TEXT_BYTES)
                require(out.size() + 4 + text.size <= MAX_FRAME_BYTES)
                out.writeInt(text.size); out.write(text)
            }
        }
    }.toByteArray()
    private fun decode(frame: Frame, bytes: ByteArray, start: Int): List<StoredEvent> {
        check(CRC32().apply { update(bytes, start, frame.length) }.value == frame.crc) {
            "Corrupt journal checksum at ${frame.offset}"
        }
        val input = DataInputStream(ByteArrayInputStream(bytes, start, frame.length))
        check(input.readInt() == 1) { "Unsupported journal version" }
        check(input.readLong() == conversation.value && input.readLong() == authority.value) { "Journal identity mismatch" }
        val count = input.readInt()
        check(count in 1..MAX_EVENTS)
        val result = List(count) {
            val sequence = input.readLong()
            val kind = Kind.entries.getOrNull(input.readInt()) ?: error("Invalid journal event kind")
            val request = RequestId(input.readLong()); val attempt = AttemptId(input.readLong())
            val length = input.readInt(); check(length in 0..MAX_TEXT_BYTES && length <= input.available())
            val textBytes = ByteArray(length).also(input::readFully)
            val text = Charsets.UTF_8.newDecoder().onMalformedInput(CodingErrorAction.REPORT)
                .onUnmappableCharacter(CodingErrorAction.REPORT).decode(java.nio.ByteBuffer.wrap(textBytes)).toString()
            StoredEvent(sequence, Event(kind, request, attempt, text))
        }
        check(input.available() == 0) { "Trailing journal data" }
        return result
    }
    companion object {
        // Closing a second descriptor can release this process's file lock on POSIX.
        private val owners = mutableMapOf<File, FileChannel>()
        private const val LEGACY_MAGIC = 0x46434D31
        private const val MAGIC = 0x46434D32
        private const val HEADER_BYTES = 16
        private const val MAX_EVENTS = 10000
        private fun headerCrc(bytes: ByteArray) = CRC32().apply { update(bytes, 0, 12) }.value.toInt()
        private const val MAX_FRAME_BYTES = 4 * 1024 * 1024
        private const val MAX_TEXT_BYTES = 512 * 1024
    }
}
