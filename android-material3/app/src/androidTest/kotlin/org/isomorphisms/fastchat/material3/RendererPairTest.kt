package org.isomorphisms.fastchat.material3

import android.graphics.Bitmap
import android.graphics.Canvas as BitmapCanvas
import android.graphics.Paint
import android.os.Debug
import android.os.SystemClock
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.*
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.*
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clipToBounds
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asAndroidBitmap
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.test.*
import androidx.compose.ui.test.junit4.createComposeRule
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.Density
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.test.platform.app.InstrumentationRegistry
import java.security.MessageDigest
import org.junit.Assert.*
import org.junit.Rule
import org.junit.Test

/** One activity, one empty viewport, no storage, transport, Markdown conversion or scrolling. */
class RendererPairTest {
    @get:Rule val compose = createComposeRule()

    private class Trial(val renderer: String) {
        var ready = 0L
        var cpuStart = 0L
        var cpu = 0L
        @Volatile var end = 0L
        var consumed = 0
        var overflow = false
    }

    private fun paint(scale: Float) = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = android.graphics.Color.BLACK
        textSize = 18 * scale
    }

    // Independent line oracle for the pinned 24-cell native layout. Check the actual
    // JNI drawing against Android Canvas, including both fences and the emoji.
    private fun verifyNative(bytes: ByteArray) {
        val native = Bitmap.createBitmap(600, 544, Bitmap.Config.ARGB_8888)
        val expected = Bitmap.createBitmap(600, 544, Bitmap.Config.ARGB_8888)
        val lines = listOf("A local response, stored", " before presentation.", "",
            "UTF-8: € 🙂. Markdown i", "s plain readable text:", "**disk authority**",
            "```text", "bounded windows", "```")
        val canvas = BitmapCanvas(expected)
        val ink = paint(2f)
        lines.forEachIndexed { i, line -> canvas.drawText(line, 32f, (i + 1) * 48f, ink) }
        assertEquals(bytes.size, NativeDraw.render(BitmapCanvas(native), ink, bytes, 2f, 600, 544))
        assertTrue("FC-D1 painted different lines", expected.sameAs(native))
        // A truncated viewport must not count as rendering the complete answer.
        assertTrue(NativeDraw.render(BitmapCanvas(native), ink, bytes, 2f, 600, 48) in 1 until bytes.size)
    }

    @Test fun samePlainTextSameViewport() {
        val instrument = InstrumentationRegistry.getInstrumentation()
        val folder = checkNotNull(instrument.targetContext.getExternalFilesDir(null))
        val bytes = instrument.context.assets.open("fc-d1-short.txt").use { it.readBytes() }
        val digest = MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { "%02x".format(it) }
        assertEquals("1b82ef0de7b686476cde09a507a46a40c0aaf4f425b09eab4149d35bc52de437", digest)
        val answer = bytes.decodeToString(throwOnInvalidSequence = true)
        verifyNative(bytes)
        val active = mutableStateOf<Trial?>(null)
        compose.setContent {
            val scale = LocalDensity.current.density
            val ink = remember(scale) { paint(scale) }
            CompositionLocalProvider(LocalDensity provides Density(scale, 1f)) {
                MaterialTheme {
                    Box(Modifier.size(300.dp, 272.dp).clipToBounds().background(Color.White).testTag("viewport")) {
                        active.value?.let { trial ->
                            val content = Modifier.fillMaxSize().drawWithContent {
                                drawContent()
                                if (trial.end == 0L) {
                                    trial.cpu = Debug.threadCpuTimeNanos() - trial.cpuStart
                                    trial.end = SystemClock.elapsedRealtimeNanos()
                                }
                            }
                            if (trial.renderer == "native") {
                                Canvas(content) {
                                    trial.consumed = NativeDraw.render(drawContext.canvas.nativeCanvas, ink,
                                        bytes, scale, size.width.toInt(), size.height.toInt())
                                }
                            } else {
                                Text(answer, modifier = content.padding(horizontal = 16.dp), color = Color.Black,
                                    style = TextStyle(fontFamily = FontFamily.SansSerif, fontSize = 18.sp,
                                        lineHeight = 24.sp, letterSpacing = 0.sp),
                                    onTextLayout = { layout ->
                                        trial.overflow = layout.hasVisualOverflow
                                        if (layout.layoutInput.text.text == answer) trial.consumed = bytes.size
                                    })
                            }
                        }
                    }
                }
            }
        }
        val node = compose.onNodeWithTag("viewport")
        node.assertWidthIsEqualTo(300.dp).assertHeightIsEqualTo(272.dp)
        val empty = node.captureToImage().asAndroidBitmap()
        val report = folder.resolve("paired-draw.tsv")
        report.writeText("pair\torder\trenderer\twidth_px\theight_px\tinput_sha256\tbytes\tready_to_draw_end_ns\tui_thread_cpu_ns\n")
        // Pair zero warms both renderers. Alternate the order of the following pairs.
        for (pair in 0..6) {
            val order = if (pair % 2 == 0) listOf("native", "compose") else listOf("compose", "native")
            for ((index, renderer) in order.withIndex()) {
                val trial = Trial(renderer)
                compose.runOnIdle {
                    trial.cpuStart = Debug.threadCpuTimeNanos()
                    trial.ready = SystemClock.elapsedRealtimeNanos()
                    active.value = trial
                }
                compose.waitUntil(10000) { trial.end > 0L }
                if (renderer == "compose") compose.onNodeWithText(answer).assertIsDisplayed()
                val bitmap = node.captureToImage().asAndroidBitmap()
                assertEquals(empty.width, bitmap.width)
                assertEquals(empty.height, bitmap.height)
                assertFalse("No text in $renderer viewport", empty.sameAs(bitmap))
                assertEquals(bytes.size, trial.consumed)
                assertFalse(trial.overflow)
                assertTrue(trial.end > trial.ready && trial.cpu >= 0L)
                if (pair == 0) folder.resolve("paired-$renderer.png").outputStream().use {
                    check(bitmap.compress(Bitmap.CompressFormat.PNG, 100, it))
                }
                report.appendText(listOf(pair, index, renderer, bitmap.width, bitmap.height,
                    digest, trial.consumed, trial.end - trial.ready, trial.cpu).joinToString("\t") + "\n")
                compose.runOnIdle { active.value = null }
                compose.waitForIdle()
            }
        }
        println(report.readText())
    }
}
