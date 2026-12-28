package org.isomorphisms.fastchat.material3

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
}
