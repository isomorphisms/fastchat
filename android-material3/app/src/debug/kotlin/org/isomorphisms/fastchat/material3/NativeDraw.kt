package org.isomorphisms.fastchat.material3

import android.graphics.Canvas
import android.graphics.Paint

/** Only the debug comparison package loads the pinned FC-D1 drawing routine. */
object NativeDraw {
    init { System.loadLibrary("fcdraw") }
    external fun render(canvas: Canvas, paint: Paint, input: ByteArray, density: Float, width: Int, height: Int): Int
}
