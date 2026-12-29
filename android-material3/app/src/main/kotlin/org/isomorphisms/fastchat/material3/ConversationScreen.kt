package org.isomorphisms.fastchat.material3

import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.interaction.DragInteraction
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalClipboardManager
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.input.TextFieldValue
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import kotlinx.coroutines.*
import org.isomorphisms.fastchat.core.*

class SendSlot(private val scope: CoroutineScope) {
    class Submission(val revision: Long, val readingRevision: Long, val result: Deferred<Boolean>)
    var pending by mutableStateOf<Submission?>(null)
        private set
    fun begin(revision: Long, readingRevision: Long, text: String, send: suspend (String) -> Boolean) {
        if (pending == null) pending = Submission(revision, readingRevision, scope.async { send(text) })
    }
    fun finish(submission: Submission) { if (pending === submission) pending = null }
}

@Composable
fun ConversationScreen(controller: ChatController, slot: SendSlot, title: String) {
    // The producer runs on IO. Publish snapshots on the UI thread even if the
    // test frame clock resumes a collector inline on the producer's thread.
    val state by controller.state.collectAsStateWithLifecycle(context = Dispatchers.Main.immediate)
    ConversationContent(state, controller::send, { r, a -> controller.cancel(r, a) },
        { r, a -> controller.retry(r, a) }, controller::loadLongThread, slot, title, controller::dismissNotice)
}

@Composable
fun ConversationContent(state: ScreenState, onSend: suspend (String) -> Boolean,
    onCancel: (RequestId, AttemptId) -> Unit, onRetry: (RequestId, AttemptId) -> Unit, onLongThread: () -> Unit,
    slot: SendSlot? = null, title: String = "FastChat", dismiss: () -> Unit = {}) {
    var draft by rememberSaveable(stateSaver = TextFieldValue.Saver) { mutableStateOf(TextFieldValue()) }
    var revision by rememberSaveable { mutableLongStateOf(0L) }
    val scope = rememberCoroutineScope()
    val sending = slot ?: remember(scope) { SendSlot(scope) }
    val listState = rememberLazyListState()
    var followLatest by rememberSaveable { mutableStateOf(true) }
    var readingRevision by rememberSaveable { mutableLongStateOf(0L) }
    val pending = sending.pending
    LaunchedEffect(pending) {
        if (pending != null) withContext(Dispatchers.Main.immediate) {
            val admitted = pending.result.await()
            if (admitted && sending.pending === pending && revision == pending.revision) {
                draft = TextFieldValue()
                if (readingRevision == pending.readingRevision) followLatest = true
            }
            sending.finish(pending)
        }
    }
    LaunchedEffect(listState) {
        listState.interactionSource.interactions.collect { interaction ->
            if (interaction is DragInteraction.Start) {
                readingRevision++
                followLatest = false
            }
        }
    }
    // Stable row identities and explicit following keep updates from pulling a reader out of older text.
    LaunchedEffect(state.messages, followLatest) {
        if (followLatest && state.messages.isNotEmpty() && !listState.isScrollInProgress)
            listState.scrollToItem(state.messages.lastIndex)
    }
    Column(Modifier.fillMaxSize()) {
        Text("$title · Local demo", style = MaterialTheme.typography.labelMedium,
            modifier = Modifier.padding(horizontal = 12.dp))
        state.notice?.let { message ->
            TextButton(onClick = dismiss) { Text("$message  Dismiss") }
        }
        when {
            state.loading -> Text("Opening history…", Modifier.padding(16.dp))
            state.error != null -> Text(state.error, Modifier.padding(16.dp), color = MaterialTheme.colorScheme.error)
            state.messages.isEmpty() -> Column(Modifier.padding(16.dp)) {
                Text(":short for a reply, :lost to try a retry, :fail for a failure.", style = MaterialTheme.typography.bodySmall)
                TextButton(onClick = onLongThread, enabled = !state.loadingFixture) {
                    Text(if (state.loadingFixture) "Loading sample…" else "Load long sample thread")
                }
            }
        }
        LazyColumn(state = listState, modifier = Modifier.weight(1f).fillMaxWidth().testTag("messages"),
            contentPadding = PaddingValues(12.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
            items(state.messages, key = { it.key }) { message -> MessageCard(message, onCancel, onRetry, state.error == null) }
        }
        if (!followLatest && state.messages.isNotEmpty()) TextButton(onClick = { followLatest = true }) { Text("Latest messages") }
        Row(Modifier.fillMaxWidth().padding(8.dp), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            OutlinedTextField(value = draft, onValueChange = { if (draft.text != it.text) revision++; draft = it }, label = { Text("Message") },
                minLines = 1, maxLines = 5, modifier = Modifier.weight(1f).testTag("composer"))
            Button(enabled = !state.loading && state.error == null && !state.loadingFixture && pending == null && draft.text.isNotBlank(),
                modifier = Modifier.testTag("send"), onClick = {
                    sending.begin(revision, readingRevision, draft.text, onSend)
                }) { Text("Send") }
        }
    }
}

@Composable
private fun MessageCard(message: Message, onCancel: (RequestId, AttemptId) -> Unit, onRetry: (RequestId, AttemptId) -> Unit, writable: Boolean) {
    val clipboard = LocalClipboardManager.current
    Card(colors = CardDefaults.cardColors(containerColor = if (message.fromUser)
        MaterialTheme.colorScheme.secondaryContainer else MaterialTheme.colorScheme.surfaceContainer)) {
        Column(Modifier.fillMaxWidth().padding(12.dp)) {
            Text(if (message.fromUser) "You" else "Assistant", style = MaterialTheme.typography.labelLarge)
            // Remember only composed rows. Scrolling off screen releases the resolved body.
            val body = message.body
            val resolved = if (body == null) Result.success(message.inlineText) else key(body) {
                produceState<Result<String>?>(null, body) {
                    value = withContext(Dispatchers.IO) { runCatching { body.read() } }
                }.value
            }
            when {
                resolved == null -> Text("Reading reply…")
                resolved.isFailure -> Text("Cannot read saved reply", color = MaterialTheme.colorScheme.error)
                else -> {
                    val text = resolved.getOrThrow()
                    if (text.isNotEmpty()) {
                        MarkdownText(text)
                        TextButton(onClick = { clipboard.setText(AnnotatedString(text)) }) { Text("Copy") }
                    }
                }
            }
            if (!message.fromUser) {
                val unfinished = message.phase == Phase.Submitted || message.phase == Phase.Streaming ||
                    message.phase == Phase.CancellationPending
                val label = if (!writable && unfinished) "No verified outcome" else when (message.phase) {
                    Phase.Submitted -> "Submitted"
                    Phase.Streaming -> "Generating…"
                    Phase.CancellationPending -> "Stopping…"
                    Phase.Completed -> "Complete"
                    Phase.Cancelled -> "Stopped"
                    Phase.Failed -> "Failed: ${message.detail}"
                    Phase.Uncertain -> "Delivery uncertain: ${message.detail}"
                }
                Text(label, style = MaterialTheme.typography.labelMedium,
                    color = if (message.phase in setOf(Phase.Failed, Phase.Uncertain)) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.onSurfaceVariant)
                if (writable && (message.phase == Phase.Submitted || message.phase == Phase.Streaming))
                    TextButton(onClick = { onCancel(message.request, message.attempt) }) { Text("Stop") }
                if (writable && message.phase == Phase.Uncertain) {
                    Text("Retry may duplicate work at the provider.", style = MaterialTheme.typography.bodySmall)
                    TextButton(onClick = { onRetry(message.request, message.attempt) }) { Text("Retry explicitly") }
                }
            }
        }
    }
}

/** Small useful subset: headings, paragraphs, fenced code; other Markdown remains readable verbatim. */
@Composable
private fun MarkdownText(text: String) {
    val blocks = remember(text) { markdownBlocks(text) }
    SelectionContainer {
        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
            blocks.forEach { block ->
                when (block) {
                    is TextBlock.Code -> Surface(color = MaterialTheme.colorScheme.surfaceVariant) {
                        Text(block.text, fontFamily = FontFamily.Monospace,
                            modifier = Modifier.horizontalScroll(rememberScrollState()).padding(8.dp))
                    }
                    is TextBlock.Heading -> Text(block.text, style = MaterialTheme.typography.titleMedium)
                    is TextBlock.Paragraph -> Text(block.text)
                }
            }
        }
    }
}
