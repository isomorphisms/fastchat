package org.isomorphisms.fastchat.material3

import androidx.compose.ui.test.*
import androidx.compose.ui.test.junit4.createAndroidComposeRule
import org.isomorphisms.fastchat.core.*
import org.junit.Assert.*
import org.junit.Rule
import org.junit.Test

/** Uses the actual debug launcher, application owner, local provider, disk store and screen. */
class ApplicationTest {
    @get:Rule val compose = createAndroidComposeRule<MainActivity>()

    @Test fun manualRetrySurvivesRecreationAndTwoViewsShareOnlyTheirConversation() {
        val app = compose.activity.application as ChatApplication
        val controller = app.controller
        compose.waitUntil(15000) { !controller.state.value.loading }
        val count = controller.state.value.messages.size
        compose.onNodeWithTag("composer").performTextInput(":lost")
        compose.onNodeWithTag("send").performClick()
        compose.waitUntil(15000) {
            val rows = controller.state.value.messages
            rows.size == count + 2 && rows.last().phase == Phase.Uncertain
        }
        val original = controller.state.value.messages.last()
        assertNull(original.body)
        compose.onNodeWithTag("composer").performTextReplacement("keep this")
        compose.activityRule.scenario.recreate()
        compose.onNodeWithTag("composer").assertTextContains("keep this")
        compose.onNodeWithText("Retry explicitly").performScrollTo().performClick()
        compose.waitUntil(15000) { controller.state.value.messages.last().phase == Phase.Completed }
        compose.waitUntil(15000) {
            compose.onAllNodesWithText("bounded windows", substring = true).fetchSemanticsNodes().isNotEmpty()
        }
        val retried = controller.state.value.messages.last()
        assertEquals(original.request, retried.request)
        assertNotEquals(original.attempt, retried.attempt)
        assertEquals(count + 2, controller.state.value.messages.size)
        compose.onNodeWithTag("composer").assertTextContains("keep this")
        compose.onNodeWithText("Mirror").performClick()
        compose.waitUntil(15000) {
            compose.onAllNodesWithText("bounded windows", substring = true).fetchSemanticsNodes().size == 2
        }
        compose.onNodeWithText("Two chats").performClick()
        compose.waitUntil(15000) { !app.second.state.value.loading }
        assertTrue(app.second.state.value.messages.isEmpty())
        compose.onNode(hasTestTag("composer") and hasAnyAncestor(hasTestTag("secondPane"))).performTextInput("second question")
        compose.onNode(hasTestTag("send") and hasAnyAncestor(hasTestTag("secondPane"))).performClick()
        compose.waitUntil(15000) { app.second.state.value.messages.lastOrNull()?.phase == Phase.Completed }
        assertEquals(count + 2, controller.state.value.messages.size)
        assertEquals("second question", app.second.state.value.messages.first().text)
        assertEquals(Fixtures.response, app.second.state.value.messages.last().text)
        val firstReply = hasText("bounded windows", substring = true) and hasAnyAncestor(hasTestTag("firstPane"))
        val secondReply = hasText("Deterministic response") and hasAnyAncestor(hasTestTag("secondPane"))
        compose.waitUntil(15000) {
            compose.onAllNodes(firstReply).fetchSemanticsNodes().size == 1 &&
                compose.onAllNodes(secondReply).fetchSemanticsNodes().size == 1
        }
        compose.onNode(hasText("bounded windows", substring = true) and hasAnyAncestor(hasTestTag("secondPane"))).assertDoesNotExist()
        compose.onNode(hasText("Deterministic response") and hasAnyAncestor(hasTestTag("firstPane"))).assertDoesNotExist()
        compose.onNodeWithText("One chat").performClick()
        compose.onNodeWithTag("composer").assertTextContains("keep this")
    }
}
