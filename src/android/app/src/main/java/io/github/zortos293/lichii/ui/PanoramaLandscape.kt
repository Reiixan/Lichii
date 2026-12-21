// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.ui

import android.graphics.Canvas
import android.graphics.Color
import android.graphics.ColorFilter
import android.graphics.LinearGradient
import android.graphics.Outline
import android.graphics.Paint
import android.graphics.Path
import android.graphics.PixelFormat
import android.graphics.RadialGradient
import android.graphics.Rect
import android.graphics.Shader
import android.graphics.drawable.Drawable
import androidx.core.graphics.withSave
import kotlin.math.abs
import kotlin.math.sin
import kotlin.random.Random

internal class PanoramaLandscape(title: String) : Drawable() {
    private val seed = title.hashCode()
    private val palette = palettes[seed.mod(palettes.size)]
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val ridges = List(5) { Path() }
    private val stars = FloatArray(120)
    private val birds = Path()
    private var radius = 0f
    private var x = 0f
    private var y = 0f
    private var opacity = 255
    private lateinit var sky: Shader
    private lateinit var halo: Shader
    private lateinit var sun: Shader

    override fun onBoundsChange(bounds: Rect) {
        if (bounds.isEmpty) return
        val w = bounds.width().toFloat()
        val h = bounds.height().toFloat()
        val random = Random(seed)
        x = w * if (w > h) 0.7f else 0.61f
        y = h * 0.36f
        radius = minOf(w, h) * 0.185f
        sky = LinearGradient(0f, 0f, 0f, h * 0.84f, palette, null, Shader.TileMode.CLAMP)
        halo = RadialGradient(x, y, radius * 2.2f, palette[2], Color.TRANSPARENT, Shader.TileMode.CLAMP)
        sun = LinearGradient(x, y, x, y + radius, Color.WHITE, palette[2], Shader.TileMode.CLAMP)
        for (i in stars.indices step 2) {
            stars[i] = random.nextFloat() * w
            stars[i + 1] = random.nextFloat() * y
        }
        birds.rewind()
        if (seed and 1 != 0) {
            repeat(5) { i ->
                val bx = x - radius * (2.1f - 0.23f * i)
                val by = y - radius * (0.25f + random.nextFloat() * 0.64f)
                val size = radius * (0.06f + random.nextFloat() * 0.032f)
                birds.moveTo(bx - size, by - size * 0.6f)
                birds.quadTo(bx, by - size * 0.54f, bx, by + size * 0.4f)
                birds.quadTo(bx, by - size * 0.54f, bx + size, by - size * 0.7f)
            }
        }
        ridges.forEachIndexed { layer, ridge ->
            val phase = random.nextFloat() * 6f
            ridge.rewind()
            ridge.moveTo(0f, h)
            for (i in 0..144) {
                val t = i / 144f
                val peak = abs(sin(phase + t * 7)) * 0.12f + sin(phase * 3 + t * 17) * 0.049f
                val detail = sin(phase + t * 48) * 0.011f + random.nextFloat() * 0.009f
                ridge.lineTo(t * w, h * (0.54f + layer * 0.095f - peak + detail))
            }
            ridge.lineTo(w, h)
            ridge.close()
        }
    }

    override fun draw(canvas: Canvas) {
        if (bounds.isEmpty) return
        canvas.withSave {
            translate(bounds.left.toFloat(), bounds.top.toFloat())
            paint.alpha = opacity
            paint.shader = sky
            drawRect(0f, 0f, bounds.width().toFloat(), bounds.height().toFloat(), paint)
            paint.shader = halo
            drawCircle(x, y, radius * 2.2f, paint)
            paint.shader = null
            paint.color = 0xA6FFFFFF.toInt()
            paint.alpha = opacity * 65 / 100
            paint.strokeWidth = radius / 75f
            drawPoints(stars, paint)
            if (seed and 2 != 0) {
                withSave {
                    rotate(-21f, x, y)
                    paint.style = Paint.Style.STROKE
                    for (i in 0..2) {
                        val width = radius * (1.52f + 0.14f * i)
                        paint.strokeWidth = radius * if (i == 0) 0.045f else 0.012f
                        drawOval(x - width, y - width / 6, x + width, y + width / 6, paint)
                    }
                    paint.style = Paint.Style.FILL
                }
            }
            paint.color = Color.WHITE
            paint.alpha = opacity
            paint.shader = sun
            drawCircle(x, y, radius, paint)
            paint.shader = null
            paint.color = 0xFF211933.toInt()
            paint.alpha = opacity * 4 / 5
            paint.strokeWidth = radius * 0.026f
            paint.style = Paint.Style.STROKE
            drawPath(birds, paint)
            paint.style = Paint.Style.FILL
            ridges.forEachIndexed { layer, path ->
                paint.color = if (layer < 2) palette[3] else 0xFF0C0C13.toInt()
                paint.alpha = opacityByLayer[layer] * opacity / 255
                drawPath(path, paint)
            }
            paint.alpha = 255
        }
    }

    override fun getOutline(outline: Outline) {
        outline.setRoundRect(bounds, bounds.width() * 0.125f)
    }

    override fun setAlpha(alpha: Int) {
        opacity = alpha
        invalidateSelf()
    }

    override fun setColorFilter(filter: ColorFilter?) {
        paint.colorFilter = filter
        invalidateSelf()
    }

    @Deprecated("Deprecated in Android")
    override fun getOpacity() = PixelFormat.TRANSLUCENT

    private companion object {
        val opacityByLayer = intArrayOf(109, 182, 120, 179, 237)
        val palettes = listOf(
            listOf(0x3B1424, 0xEB4726, 0xFFB149, 0x721028),
            listOf(0x0A1452, 0x494BEA, 0x78C8FF, 0x1B1956),
            listOf(0x1A2859, 0x49A6C7, 0xFFCF9E, 0x173461),
            listOf(0x552268, 0xF56EA4, 0xFFD9E9, 0x932661),
            listOf(0x382254, 0xEC5D89, 0xFFBE79, 0x732357),
            listOf(0x1B305E, 0x777DFC, 0xFFBBDF, 0x402681),
            listOf(0x342477, 0xEF507F, 0xFFBA60, 0x702166),
            listOf(0x051E4B, 0x008FAB, 0x77F7DA, 0x124675)
        ).map { palette -> palette.map { it or Color.BLACK }.toIntArray() }
    }
}
