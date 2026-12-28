package org.isomorphisms.fastchat.material3

import android.app.Application
import android.os.Bundle
import android.system.Os
import android.system.OsConstants
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.viewModels
import androidx.compose.foundation.layout.*
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.saveable.rememberSaveableStateHolder
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.unit.dp
import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import kotlinx.coroutines.*
import org.isomorphisms.fastchat.core.*

class ChatApplication : Application() {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private fun openChat(id: Long) = ChatController(scope, {
        FileEventStore(filesDir, ConversationId(id), TransportAuthority(id), exposeValidPrefix = true, syncDirectory = { directory ->
            val descriptor = Os.open(directory.absolutePath, OsConstants.O_RDONLY, 0)
            try { Os.fsync(descriptor) } finally { Os.close(descriptor) }
        })
    })
    val controller by lazy { openChat(1) }
    val second by lazy { openChat(2) }
}

/** Rotation must not turn a send awaiting durable admission back into a second Send. */
class PendingSends : ViewModel() {
    val first = SendSlot(viewModelScope)
    val mirror = SendSlot(viewModelScope)
    val second = SendSlot(viewModelScope)
}

class MainActivity : ComponentActivity() {
    private val sends by viewModels<PendingSends>()
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val chats = application as ChatApplication
        setContent {
            MaterialTheme {
                var mode by rememberSaveable { mutableIntStateOf(0) }
                val views = rememberSaveableStateHolder()
                Surface(Modifier.fillMaxSize()) {
                    Column(Modifier.fillMaxSize().imePadding()) {
                        Row(Modifier.fillMaxWidth().padding(horizontal = 8.dp),
                            horizontalArrangement = Arrangement.SpaceEvenly) {
                            listOf("One chat", "Mirror", "Two chats").forEachIndexed { index, title ->
                                TextButton(onClick = { mode = index }, enabled = mode != index) { Text(title) }
                            }
                        }
                        Box(Modifier.fillMaxWidth().weight(1f).testTag("firstPane")) {
                            ConversationScreen(chats.controller, sends.first, "Chat A")
                        }
                        if (mode != 0) {
                            HorizontalDivider()
                            Box(Modifier.fillMaxWidth().weight(1f).testTag("secondPane")) {
                                views.SaveableStateProvider(mode) {
                                    if (mode == 1) ConversationScreen(chats.controller, sends.mirror, "Chat A · mirror")
                                    else ConversationScreen(chats.second, sends.second, "Chat B")
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
