package com.mw2.recomp

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Typeface
import android.text.Layout
import android.text.StaticLayout
import android.text.TextDirectionHeuristics
import android.text.TextPaint
import android.util.AttributeSet
import android.view.MotionEvent
import android.view.View
import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.math.ceil
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

/**
 * Non-touchable Android Canvas overlay for Persian RTL localization text.
 *
 * Layered in GameActivity directly between SurfaceView and TouchOverlayView so
 * game visuals stay underneath and touch controls remain unobstructed on top.
 * Uses bundled Vazirmatn fonts and Android's StaticLayout with RTL direction
 * for full Arabic/Persian contextual shaping, ZWNJ, and BiDi handling.
 *
 * When the native snapshot is empty or disabled, onDraw returns immediately
 * with zero allocations and zero impact on gameplay.
 */
class PersianOverlayView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
) : View(context, attrs) {

    data class TextItem(
        val text: String,
        val x: Float,
        val y: Float,
        val xScale: Float,
        val yScale: Float,
        val rotation: Float,
        val fontHeight: Float,
        val rgba: Int,
        val style: Int,
    )

    private val regularTypeface: Typeface = loadTypeface(context, "fonts/Vazirmatn-Regular.ttf", Typeface.DEFAULT)
    private val boldTypeface: Typeface = loadTypeface(context, "fonts/Vazirmatn-Bold.ttf", Typeface.DEFAULT_BOLD)

    private val fillPaint = TextPaint(Paint.ANTI_ALIAS_FLAG).apply {
        typeface = regularTypeface
        color = Color.WHITE
    }
    private val strokePaint = TextPaint(Paint.ANTI_ALIAS_FLAG).apply {
        typeface = regularTypeface
        style = Paint.Style.STROKE
        strokeJoin = Paint.Join.ROUND
        color = Color.argb(220, 0, 0, 0)
    }
    private val pillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
        color = Color.argb(200, 13, 15, 20)
    }
    private val pillRect = RectF()

    private var frameW = 1280
    private var frameH = 720
    private var lbFromX = 0
    private var lbFromY = 0
    private var lbToX = 0
    private var lbToY = 0
    private var swapW = 0
    private var swapH = 0
    private var items: List<TextItem> = emptyList()

    var enabledOverlay: Boolean = true
        set(value) {
            if (field == value) return
            field = value
            if (!value && items.isNotEmpty()) {
                items = emptyList()
            }
            invalidate()
        }

    init {
        isClickable = false
        isFocusable = false
        isFocusableInTouchMode = false
        importantForAccessibility = IMPORTANT_FOR_ACCESSIBILITY_NO
        setWillNotDraw(false)
    }

    override fun dispatchTouchEvent(event: MotionEvent?): Boolean = false

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(event: MotionEvent?): Boolean = false

    fun clear() {
        if (items.isNotEmpty()) {
            items = emptyList()
            invalidate()
        }
    }

    /**
     * Decodes a binary snapshot from NativeBridge.nativePersianSnapshot().
     * Malformed or empty buffers safely clear the overlay without throwing.
     */
    fun updateSnapshot(bytes: ByteArray?) {
        if (bytes == null || bytes.size < HEADER_BYTES) {
            clear()
            return
        }
        val buf = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN)
        val magic = buf.int
        val version = buf.int
        if (magic != SNAPSHOT_MAGIC || version != SNAPSHOT_VERSION) {
            clear()
            return
        }

        val fw = buf.int.coerceAtLeast(1)
        val fh = buf.int.coerceAtLeast(1)
        val fromX = buf.int
        val fromY = buf.int
        val toX = buf.int
        val toY = buf.int
        val sw = buf.int
        val sh = buf.int
        val count = buf.int.coerceIn(0, MAX_ITEMS)

        val parsed: List<TextItem> = if (count == 0) {
            emptyList()
        } else {
            val list = ArrayList<TextItem>(count)
            for (i in 0 until count) {
                if (buf.remaining() < ITEM_HEADER_BYTES) break
                val x = buf.float
                val y = buf.float
                val xScale = buf.float
                val yScale = buf.float
                val rotation = buf.float
                val fontHeight = buf.float
                val rgba = buf.int
                val style = buf.int
                val utf8Len = buf.int
                if (utf8Len < 0 || utf8Len > buf.remaining()) break
                val textBytes = ByteArray(utf8Len)
                if (utf8Len > 0) buf.get(textBytes)
                val text = String(textBytes, Charsets.UTF_8)
                if (text.isNotEmpty()) {
                    list.add(
                        TextItem(
                            text = text,
                            x = x,
                            y = y,
                            xScale = xScale,
                            yScale = yScale,
                            rotation = rotation,
                            fontHeight = fontHeight,
                            rgba = rgba,
                            style = style,
                        ),
                    )
                }
            }
            list
        }

        frameW = fw
        frameH = fh
        lbFromX = fromX
        lbFromY = fromY
        lbToX = toX
        lbToY = toY
        swapW = sw
        swapH = sh
        items = parsed
        invalidate()
    }

    override fun onDraw(canvas: Canvas) {
        if (!enabledOverlay || items.isEmpty() || width <= 0 || height <= 0) return

        val picLeft: Float
        val picTop: Float
        val picW: Float
        val picH: Float
        if (swapW > 0 && swapH > 0 && lbToX > lbFromX && lbToY > lbFromY) {
            val sx = width.toFloat() / swapW.toFloat()
            val sy = height.toFloat() / swapH.toFloat()
            picLeft = lbFromX * sx
            picTop = lbFromY * sy
            picW = (lbToX - lbFromX) * sx
            picH = (lbToY - lbFromY) * sy
        } else {
            picLeft = 0f
            picTop = 0f
            picW = width.toFloat()
            picH = height.toFloat()
        }
        if (picW <= 1f || picH <= 1f) return

        val scaleX = picW / frameW.toFloat()
        val scaleY = picH / frameH.toFloat()

        for (item in items) {
            val isSubtitle = (item.y / frameH.toFloat()) >= SUBTITLE_BAND_RATIO
            val basePx = (item.fontHeight * max(0.25f, item.yScale)) * scaleY
            val textSize = basePx.coerceIn(picH * 0.022f, picH * 0.09f)

            val tf = if (isSubtitle || item.style != 0) boldTypeface else regularTypeface
            fillPaint.typeface = tf
            fillPaint.textSize = textSize
            fillPaint.color = unpackRgbaToArgb(item.rgba)

            strokePaint.typeface = tf
            strokePaint.textSize = textSize
            strokePaint.strokeWidth = max(2f, textSize * 0.085f)
            val alpha = Color.alpha(fillPaint.color)
            strokePaint.color = Color.argb(((alpha * 220) / 255).coerceIn(0, 255), 0, 0, 0)

            val rtlText = "\u200F${item.text}"
            val maxBoxW = max(1, (picW * if (isSubtitle) 0.84f else 0.90f).roundToInt())
            val desiredW = min(maxBoxW, max(1, ceil(Layout.getDesiredWidth(rtlText, fillPaint)).toInt()))
            val alignment = if (isSubtitle) Layout.Alignment.ALIGN_CENTER else Layout.Alignment.ALIGN_NORMAL

            val fillLayout = StaticLayout.Builder.obtain(rtlText, 0, rtlText.length, fillPaint, desiredW)
                .setAlignment(alignment)
                .setTextDirection(TextDirectionHeuristics.RTL)
                .setIncludePad(false)
                .build()
            val strokeLayout = StaticLayout.Builder.obtain(rtlText, 0, rtlText.length, strokePaint, desiredW)
                .setAlignment(alignment)
                .setTextDirection(TextDirectionHeuristics.RTL)
                .setIncludePad(false)
                .build()

            val drawX: Float
            val drawY: Float
            if (isSubtitle) {
                drawX = picLeft + (picW - fillLayout.width) * 0.5f
                val mappedY = picTop + item.y * scaleY - fillLayout.height
                val maxSubY = max(picTop, picTop + picH - fillLayout.height - picH * 0.03f)
                val minSubY = min(picTop + picH * 0.65f, maxSubY)
                drawY = mappedY.coerceIn(minSubY, maxSubY)

                val padH = textSize * 0.55f
                val padV = textSize * 0.28f
                pillRect.set(
                    drawX - padH,
                    drawY - padV,
                    drawX + fillLayout.width + padH,
                    drawY + fillLayout.height + padV,
                )
                val radius = textSize * 0.35f
                canvas.drawRoundRect(pillRect, radius, radius, pillPaint)
            } else {
                val mappedX = picLeft + item.x * scaleX
                val mappedY = picTop + item.y * scaleY - fillLayout.getLineBaseline(0)
                drawX = mappedX.coerceIn(picLeft, max(picLeft, picLeft + picW - fillLayout.width))
                drawY = mappedY.coerceIn(picTop, max(picTop, picTop + picH - fillLayout.height))
            }

            canvas.save()
            if (item.rotation != 0f) {
                canvas.rotate(item.rotation, drawX, drawY)
            }
            canvas.translate(drawX, drawY)
            strokeLayout.draw(canvas)
            fillLayout.draw(canvas)
            canvas.restore()
        }
    }

    private fun unpackRgbaToArgb(rgba: Int): Int {
        val r = (rgba ushr 24) and 0xFF
        val g = (rgba ushr 16) and 0xFF
        val b = (rgba ushr 8) and 0xFF
        val a = rgba and 0xFF
        return Color.argb(if (a == 0) 255 else a, r, g, b)
    }

    companion object {
        private const val SNAPSHOT_MAGIC = 0x41465031 // "1PFA"
        private const val SNAPSHOT_VERSION = 1
        private const val HEADER_BYTES = 44
        private const val ITEM_HEADER_BYTES = 36
        private const val MAX_ITEMS = 256
        private const val SUBTITLE_BAND_RATIO = 0.72f

        private fun loadTypeface(context: Context, assetPath: String, fallback: Typeface): Typeface =
            try {
                Typeface.createFromAsset(context.assets, assetPath)
            } catch (_: Throwable) {
                fallback
            }
    }
}
