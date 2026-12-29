package org.isomorphisms.fastchat.material3

import android.graphics.Bitmap
import androidx.compose.ui.graphics.asAndroidBitmap
import androidx.test.platform.app.InstrumentationRegistry
import java.security.MessageDigest
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.mutableStateOf
import androidx.compose.ui.semantics.SemanticsProperties
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.platform.LocalClipboardManager
import androidx.compose.ui.platform.ClipboardManager
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import androidx.compose.ui.test.*
import androidx.compose.ui.test.junit4.StateRestorationTester
import androidx.compose.ui.test.junit4.createComposeRule
import org.isomorphisms.fastchat.core.*
import org.junit.Assert.*
import org.junit.Rule
import org.junit.Test

/** Instrumented checks are compiled on the host; their execution needs an Android runtime receipt. */
class ConversationScreenTest {
    @get:Rule val compose = createComposeRule()
    @Test fun unicodeInputSurvivesStateRestorationAndSendsExactText() {
        var sent = ""
        val restoration = StateRestorationTester(compose)
        restoration.setContent {
            MaterialTheme {
                ConversationContent(ScreenState(loading = false), { sent = it; true }, { _, _ -> }, { _, _ -> }, {})
            }
        }
        compose.onNodeWithTag("composer").performTextInput(Fixtures.unicode)
        restoration.emulateSavedInstanceStateRestore()
        compose.onNodeWithTag("composer").assertTextContains(Fixtures.unicode)
        compose.onNodeWithTag("send").performClick()
        compose.runOnIdle { assertEquals(Fixtures.unicode, sent) }
        compose.onNodeWithTag("composer").assert(SemanticsMatcher.expectValue(SemanticsProperties.EditableText, AnnotatedString("")))
    }
    @Test fun failedDurableSendKeepsDraft() {
        compose.setContent { MaterialTheme { ConversationContent(ScreenState(loading = false), { false }, { _, _ -> }, { _, _ -> }, {}) } }
        compose.onNodeWithTag("composer").performTextInput("keep this draft")
        compose.onNodeWithTag("send").performClick()
        compose.onNodeWithTag("composer").assertTextContains("keep this draft")
    }
    @Test fun completedOnlyStateUpdatesAndUncertainRetryRemainVisible() {
        val request = RequestId(1)
        val state = mutableStateOf(ScreenState(loading = false, messages = listOf(
            Message("1:assistant", request, false, "", Phase.Streaming))))
        var cancelled: RequestId? = null; var retried: RequestId? = null
        lateinit var clipboard: ClipboardManager
        compose.setContent {
            clipboard = LocalClipboardManager.current
            MaterialTheme {
                ConversationContent(state.value, { true }, { r, _ -> cancelled = r }, { r, _ -> retried = r }, {})
            }
        }
        compose.onNodeWithText("Generating…").assertIsDisplayed()
        compose.onNodeWithText("Stop").performClick()
        compose.runOnIdle {
            assertEquals(request, cancelled)
            state.value = ScreenState(loading = false, messages = listOf(
                Message("1:assistant", request, false, "", Phase.Uncertain, "unknown")))
        }
        compose.onNodeWithText("Retry explicitly").performClick()
        compose.runOnIdle {
            assertEquals(request, retried)
            state.value = ScreenState(loading = false, messages = listOf(
                Message("1:assistant", request, false, Fixtures.response, Phase.Completed)))
        }
        compose.onNodeWithText("Deterministic response").assertIsDisplayed()
        compose.onNodeWithText("Copy").performScrollTo().performClick()
        compose.runOnIdle { assertEquals(Fixtures.response, clipboard.getText()?.text) }
        compose.onNodeWithText("val message = \"Hello\"\nprintln(message)").assertExists()
    }
    @Test fun longThreadKeepsOlderReadingPositionDuringUpdates() {
        val messages = (1..500).map { Message("$it:user", RequestId(it.toLong()), true, "Message $it", Phase.Completed) }
        val state = mutableStateOf(ScreenState(loading = false, messages = messages))
        compose.setContent { MaterialTheme { ConversationContent(state.value, { true }, { _, _ -> }, { _, _ -> }, {}) } }
        compose.onNodeWithTag("messages").performTouchInput { swipeDown() }
        compose.onNodeWithText("Latest messages").assertExists()
        val anchor = compose.onAllNodes(hasText("Message ", substring = true))
            .fetchSemanticsNodes().first()
        val anchorText = anchor.config[SemanticsProperties.Text].first().text
        val before = anchor.boundsInRoot.top
        compose.runOnIdle { state.value = state.value.copy(messages = messages + Message("501:assistant", RequestId(501), false, "", Phase.Streaming)) }
        compose.onNodeWithText("Latest messages").assertExists()
        assertEquals(before, compose.onNodeWithText(anchorText).fetchSemanticsNode().boundsInRoot.top, 1f)
        compose.onNodeWithText("Latest messages").performClick()
        compose.onNodeWithText("Generating…").assertIsDisplayed()
    }

    @Test fun recreationWhileWaitingForAdmissionDoesNotResubmitOrClearANewerDraft() {
        val owner = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
        val ticket = CompletableDeferred<Boolean>()
        val slot = SendSlot(owner)
        var sends = 0
        try {
            val restoration = StateRestorationTester(compose)
            restoration.setContent {
                MaterialTheme {
                    ConversationContent(ScreenState(loading = false), { sends++; ticket.await() },
                        { _, _ -> }, { _, _ -> }, {}, slot)
                }
            }
            compose.onNodeWithTag("composer").performTextInput("first")
            compose.onNodeWithTag("send").performClick()
            restoration.emulateSavedInstanceStateRestore()
            compose.onNodeWithTag("send").assertIsNotEnabled()
            compose.onNodeWithTag("composer").performTextReplacement("next")
            compose.runOnIdle { ticket.complete(true) }
            compose.onNodeWithTag("send").assertIsEnabled()
            compose.onNodeWithTag("composer").assertTextContains("next")
            compose.runOnIdle { assertEquals(1, sends) }
        } finally { owner.cancel() }
    }

    @Test fun readingGestureAfterSendWinsOverLateAdmission() {
        val ticket = CompletableDeferred<Boolean>()
        val history = (1..80).map { Message("$it:user", RequestId(it.toLong()), true, "Earlier $it", Phase.Completed) }
        val state = mutableStateOf(ScreenState(loading = false, messages = history))
        compose.setContent { MaterialTheme { ConversationContent(state.value, { ticket.await() }, { _, _ -> }, { _, _ -> }, {}) } }
        compose.onNodeWithTag("composer").performTextReplacement("sending")
        compose.onNodeWithTag("send").performClick()
        compose.onNodeWithTag("messages").performTouchInput { swipeDown() }
        compose.onNodeWithText("Latest messages").assertExists()
        val anchor = compose.onAllNodes(hasText("Earlier ", substring = true)).fetchSemanticsNodes().first()
        val label = anchor.config[SemanticsProperties.Text].first().text
        val top = anchor.boundsInRoot.top
        compose.runOnIdle {
            state.value = state.value.copy(messages = history + Message("81:user", RequestId(81), true, "sending", Phase.Submitted))
            ticket.complete(true)
        }
        compose.onNodeWithTag("composer").assert(SemanticsMatcher.expectValue(SemanticsProperties.EditableText, AnnotatedString("")))
        compose.onNodeWithText("Latest messages").assertExists()
        assertEquals(top, compose.onNodeWithText(label).fetchSemanticsNode().boundsInRoot.top, 1f)
    }

    /** Feed frozen FC-D1 bytes directly to Compose, bypassing scheduling, transport and journal. */
    @Test fun presentFrozenShortReply() {
        val instrument = InstrumentationRegistry.getInstrumentation()
        val bytes = instrument.context.assets.open("fc-d1-short.txt").use { it.readBytes() }
        val digest = MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { "%02x".format(it) }
        assertEquals("1b82ef0de7b686476cde09a507a46a40c0aaf4f425b09eab4149d35bc52de437", digest)
        val request = RequestId(1)
        val answer = bytes.decodeToString(throwOnInvalidSequence = true)
        val state = mutableStateOf(ScreenState(loading = false, messages = listOf(
            Message("1:user", request, true, ":short", Phase.Streaming),
            Message("1:assistant", request, false, "", Phase.Streaming))))
        compose.setContent {
            MaterialTheme { ConversationContent(state.value, { false }, { _, _ -> }, { _, _ -> }, {}) }
        }
        compose.onNodeWithText("Generating…").assertIsDisplayed()
        compose.onNodeWithText("bounded windows").assertDoesNotExist()
        compose.runOnIdle {
            state.value = state.value.copy(messages = listOf(
                Message("1:user", request, true, ":short", Phase.Completed),
                Message("1:assistant", request, false, answer, Phase.Completed)))
        }
        compose.onNodeWithText("A local response, stored before presentation.").assertIsDisplayed()
        compose.onNodeWithText("UTF-8: € 🙂. Markdown is plain readable text:\n**disk authority**").assertIsDisplayed()
        compose.onNodeWithText("bounded windows").assertIsDisplayed()
        val pixels = compose.onNodeWithTag("messages").captureToImage().asAndroidBitmap()
        val folder = checkNotNull(instrument.targetContext.getExternalFilesDir(null))
        folder.resolve("fc-d1-short.png").outputStream().use {
            check(pixels.compress(Bitmap.CompressFormat.PNG, 100, it))
        }
    }
}
