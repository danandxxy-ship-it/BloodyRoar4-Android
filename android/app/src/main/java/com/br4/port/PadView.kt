package com.br4.port

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RadialGradient
import android.graphics.RectF
import android.graphics.Shader
import android.graphics.Typeface
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import kotlin.math.abs
import kotlin.math.atan2
import kotlin.math.cos
import kotlin.math.hypot
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sin

/** PS2 button bits, as the game reads them (1 = held). */
object Pad {
    const val SELECT = 1 shl 0; const val L3 = 1 shl 1; const val R3 = 1 shl 2; const val START = 1 shl 3
    const val UP = 1 shl 4; const val RIGHT = 1 shl 5; const val DOWN = 1 shl 6; const val LEFT = 1 shl 7
    const val L2 = 1 shl 8; const val R2 = 1 shl 9; const val L1 = 1 shl 10; const val R1 = 1 shl 11
    const val TRIANGLE = 1 shl 12; const val CIRCLE = 1 shl 13; const val CROSS = 1 shl 14; const val SQUARE = 1 shl 15
}

/**
 * One control. The position is an offset from a screen edge (or the centre), in units of the safe area's short side,
 * so a layout looks and feels the same on any phone.
 */
class Ctl(
    val id: String, val kind: Kind, val mask: Int, val name: String,
    var ax: Int, var ay: Int, var ox: Float, var oy: Float, var r: Float,
    var visible: Boolean = true, var alpha: Float = 1f,
) {
    enum class Kind { DPAD, STICK, FACE, SHOULDER, PILL, COMBO }
    fun copy() = Ctl(id, kind, mask, name, ax, ay, ox, oy, r, visible, alpha)
}

/** The two control sets and their saved, per-style customization. */
class PadLayout(context: Context) {
    private val file = File(context.filesDir, "controls.json")
    enum class Style { GAME, PS2 }

    var style = Style.GAME
    var controls: List<Ctl> = emptyList()
    var alpha = 0.7f
    var haptics = true

    init { load() }

    // A plain file, not SharedPreferences: the launcher and the game are separate processes and both edit it.
    private fun read() = try { JSONObject(file.readText()) } catch (_: Exception) { JSONObject() }
    private fun write(o: JSONObject) { val t = File(file.path + ".tmp"); t.writeText(o.toString()); t.renameTo(file) }

    fun load() {
        val o = read()
        style = if (o.optString("style") == "ps2") Style.PS2 else Style.GAME
        alpha = o.optDouble("alpha", 0.7).toFloat().coerceIn(0.1f, 1f)
        haptics = o.optBoolean("haptics", true)
        controls = defaults(style)
        val a = o.optJSONArray(key(style)) ?: return
        try {
            for (i in 0 until a.length()) {
                val e = a.getJSONObject(i)
                val c = controls.find { it.id == e.getString("id") } ?: continue
                c.ax = e.getInt("ax"); c.ay = e.getInt("ay")
                c.ox = e.getDouble("ox").toFloat(); c.oy = e.getDouble("oy").toFloat()
                c.r = e.getDouble("r").toFloat().coerceIn(MIN_R, MAX_R)
                c.visible = e.getBoolean("v"); c.alpha = e.getDouble("a").toFloat().coerceIn(0.1f, 1f)
            }
        } catch (_: Exception) { controls = defaults(style) }
    }

    fun save() {
        val a = JSONArray()
        for (c in controls) a.put(JSONObject().put("id", c.id).put("ax", c.ax).put("ay", c.ay).put("ox", c.ox.toDouble())
            .put("oy", c.oy.toDouble()).put("r", c.r.toDouble()).put("v", c.visible).put("a", c.alpha.toDouble()))
        write(read().put("style", if (style == Style.PS2) "ps2" else "game").put("alpha", alpha.toDouble()).put("haptics", haptics).put(key(style), a))
    }

    fun switchStyle(s: Style) { save(); write(read().put("style", if (s == Style.PS2) "ps2" else "game")); load() }
    fun reset() { controls = defaults(style); alpha = 0.7f }

    private fun key(s: Style) = "pad_layout_" + s.name.lowercase()

    companion object {
        const val MIN_R = 0.03f
        const val MAX_R = 0.35f

        private fun combos() = listOf(
            Ctl("c_sx", Ctl.Kind.COMBO, Pad.SQUARE or Pad.CROSS, "□✕", 2, 2, 0.62f, 0.30f, 0.065f, false),
            Ctl("c_tc", Ctl.Kind.COMBO, Pad.TRIANGLE or Pad.CIRCLE, "△○", 2, 2, 0.62f, 0.46f, 0.065f, false),
            Ctl("c_so", Ctl.Kind.COMBO, Pad.SQUARE or Pad.CIRCLE, "□○", 2, 2, 0.62f, 0.62f, 0.065f, false),
            Ctl("c_xo", Ctl.Kind.COMBO, Pad.CROSS or Pad.CIRCLE, "✕○", 2, 2, 0.76f, 0.30f, 0.065f, false),
            Ctl("c_st", Ctl.Kind.COMBO, Pad.SQUARE or Pad.TRIANGLE, "□△", 2, 2, 0.76f, 0.46f, 0.065f, false),
        )

        fun defaults(style: Style): List<Ctl> = if (style == Style.GAME) listOf(
            Ctl("dpad", Ctl.Kind.DPAD, 0, "Direcional", 0, 2, 0.27f, 0.29f, 0.205f),
            Ctl("square", Ctl.Kind.FACE, Pad.SQUARE, "□", 2, 2, 0.46f, 0.30f, 0.098f),
            Ctl("cross", Ctl.Kind.FACE, Pad.CROSS, "✕", 2, 2, 0.265f, 0.145f, 0.098f),
            Ctl("triangle", Ctl.Kind.FACE, Pad.TRIANGLE, "△", 2, 2, 0.29f, 0.43f, 0.085f),
            Ctl("circle", Ctl.Kind.FACE, Pad.CIRCLE, "○", 2, 2, 0.125f, 0.30f, 0.115f),
            Ctl("l1", Ctl.Kind.SHOULDER, Pad.L1, "L1", 0, 0, 0.13f, 0.10f, 0.065f),
            Ctl("l2", Ctl.Kind.SHOULDER, Pad.L2, "L2", 0, 0, 0.33f, 0.10f, 0.065f),
            Ctl("r1", Ctl.Kind.SHOULDER, Pad.R1, "R1", 2, 0, 0.13f, 0.10f, 0.065f),
            Ctl("r2", Ctl.Kind.SHOULDER, Pad.R2, "R2", 2, 0, 0.33f, 0.10f, 0.065f),
            Ctl("select", Ctl.Kind.PILL, Pad.SELECT, "SELECT", 1, 0, -0.14f, 0.06f, 0.042f),
            Ctl("start", Ctl.Kind.PILL, Pad.START, "START", 1, 0, 0.14f, 0.06f, 0.042f),
        ) + combos()
        else listOf(
            Ctl("dpad", Ctl.Kind.DPAD, 0, "Direcional", 0, 2, 0.25f, 0.42f, 0.175f),
            Ctl("stick", Ctl.Kind.STICK, 0, "Analógico", 0, 2, 0.52f, 0.17f, 0.125f),
            Ctl("triangle", Ctl.Kind.FACE, Pad.TRIANGLE, "△", 2, 2, 0.25f, 0.46f, 0.08f),
            Ctl("cross", Ctl.Kind.FACE, Pad.CROSS, "✕", 2, 2, 0.25f, 0.18f, 0.08f),
            Ctl("square", Ctl.Kind.FACE, Pad.SQUARE, "□", 2, 2, 0.39f, 0.32f, 0.08f),
            Ctl("circle", Ctl.Kind.FACE, Pad.CIRCLE, "○", 2, 2, 0.11f, 0.32f, 0.08f),
            Ctl("l2", Ctl.Kind.SHOULDER, Pad.L2, "L2", 0, 0, 0.13f, 0.08f, 0.058f),
            Ctl("l1", Ctl.Kind.SHOULDER, Pad.L1, "L1", 0, 0, 0.13f, 0.21f, 0.058f),
            Ctl("r2", Ctl.Kind.SHOULDER, Pad.R2, "R2", 2, 0, 0.13f, 0.08f, 0.058f),
            Ctl("r1", Ctl.Kind.SHOULDER, Pad.R1, "R1", 2, 0, 0.13f, 0.21f, 0.058f),
            Ctl("select", Ctl.Kind.PILL, Pad.SELECT, "SELECT", 1, 2, -0.13f, 0.06f, 0.04f),
            Ctl("start", Ctl.Kind.PILL, Pad.START, "START", 1, 2, 0.13f, 0.06f, 0.04f),
        ) + combos()
    }
}

/**
 * Draws the on-screen controls and turns touches into PS2 buttons. In edit mode touches drag the controls instead.
 */
class PadView(context: Context, val layout: PadLayout, private val onButtons: (Int) -> Unit) : View(context) {
    var editing = false
        set(v) { field = v; selected = null; pointers.clear(); push(); invalidate() }
    var selected: Ctl? = null
    var onSelect: (Ctl?) -> Unit = {}
    /** The gear in the corner, shown in the game only. */
    var onGear: (() -> Unit)? = null

    private val safe = RectF()
    private var buttons = 0
    private class Ptr(var x: Float, var y: Float, val grab: Ctl?)
    private val pointers = HashMap<Int, Ptr>()
    private var dragDx = 0f
    private var dragDy = 0f
    private val p = Paint(Paint.ANTI_ALIAS_FLAG)
    private val path = Path()
    private val rect = RectF()
    private val bold = Typeface.create("sans-serif-condensed", Typeface.BOLD)

    fun setSafeArea(l: Int, t: Int, r: Int, b: Int) { insets = intArrayOf(l, t, r, b); updateSafe() }
    private var insets = intArrayOf(0, 0, 0, 0)
    private fun updateSafe() {
        safe.set(insets[0].toFloat(), insets[1].toFloat(), (width - insets[2]).toFloat(), (height - insets[3]).toFloat())
        invalidate()
    }
    override fun onSizeChanged(w: Int, h: Int, ow: Int, oh: Int) = updateSafe()

    private val u get() = min(safe.width(), safe.height())
    private fun cx(c: Ctl) = when (c.ax) { 0 -> safe.left + c.ox * u; 1 -> safe.centerX() + c.ox * u; else -> safe.right - c.ox * u }
    private fun cy(c: Ctl) = if (c.ay == 0) safe.top + c.oy * u else safe.bottom - c.oy * u

    private fun moveTo(c: Ctl, x: Float, y: Float) {
        val m = c.r * u
        val px = x.coerceIn(safe.left + m * 0.6f, safe.right - m * 0.6f)
        val py = y.coerceIn(safe.top + m * 0.6f, safe.bottom - m * 0.6f)
        val f = (px - safe.left) / safe.width()
        c.ax = if (f < 0.4f) 0 else if (f > 0.6f) 2 else 1
        c.ay = if (py < safe.centerY()) 0 else 2
        c.ox = when (c.ax) { 0 -> px - safe.left; 1 -> px - safe.centerX(); else -> safe.right - px } / u
        c.oy = (if (c.ay == 0) py - safe.top else safe.bottom - py) / u
    }

    // ---- touches ----------------------------------------------------------------------------------------------------
    private fun gearHit(x: Float, y: Float) = onGear != null && hypot(x - gearX(), y - gearY()) < u * 0.055f
    private fun gearX() = safe.centerX()
    private fun gearY() = safe.top + u * 0.06f

    private fun halfW(c: Ctl) = when (c.kind) { Ctl.Kind.SHOULDER -> c.r * u * 1.45f; Ctl.Kind.PILL -> c.r * u * 1.9f; else -> c.r * u }

    private fun hits(c: Ctl, x: Float, y: Float, slack: Float): Boolean {
        val dx = abs(x - cx(c)); val dy = abs(y - cy(c)); val r = c.r * u
        return if (c.kind == Ctl.Kind.SHOULDER || c.kind == Ctl.Kind.PILL) dx <= halfW(c) * slack && dy <= r * slack * 1.1f
        else hypot(dx, dy) <= r * slack
    }

    private fun directional(c: Ctl) = c.kind == Ctl.Kind.DPAD || c.kind == Ctl.Kind.STICK

    override fun onTouchEvent(e: MotionEvent): Boolean {
        if (editing) return editTouch(e)
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val i = e.actionIndex; val x = e.getX(i); val y = e.getY(i)
                if (gearHit(x, y)) { onGear?.invoke(); return true }
                // a finger that lands on (or near) a directional control keeps steering it wherever it slides
                val grab = layout.controls.filter { it.visible && directional(it) && hits(it, x, y, 1.35f) }
                    .minByOrNull { hypot(x - cx(it), y - cy(it)) / it.r }
                pointers[e.getPointerId(i)] = Ptr(x, y, grab)
            }
            MotionEvent.ACTION_MOVE -> for (i in 0 until e.pointerCount) pointers[e.getPointerId(i)]?.let { it.x = e.getX(i); it.y = e.getY(i) }
            MotionEvent.ACTION_POINTER_UP -> pointers.remove(e.getPointerId(e.actionIndex))
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> pointers.clear()
        }
        push()
        return true
    }

    private fun push() {
        var b = 0
        if (!editing) for (q in pointers.values) {
            val g = q.grab
            if (g != null) { b = b or direction(q.x - cx(g), q.y - cy(g), g.r * u * 0.22f); continue }
            for (c in layout.controls) if (c.visible && !directional(c) && hits(c, q.x, q.y, 1.22f)) b = b or c.mask
        }
        if (b == buttons) { if (pointers.values.any { it.grab?.kind == Ctl.Kind.STICK }) invalidate(); return }
        if (layout.haptics && (b and buttons.inv()) != 0) performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
        buttons = b
        onButtons(b)
        invalidate()
    }

    private fun direction(dx: Float, dy: Float, dead: Float): Int {
        if (hypot(dx, dy) < dead) return 0
        val sector = (atan2(dy, dx) / (Math.PI.toFloat() / 4f)).roundToInt() and 7
        return intArrayOf(Pad.RIGHT, Pad.RIGHT or Pad.DOWN, Pad.DOWN, Pad.DOWN or Pad.LEFT, Pad.LEFT, Pad.LEFT or Pad.UP, Pad.UP, Pad.UP or Pad.RIGHT)[sector]
    }

    private var pinch = 0f
    private fun editTouch(e: MotionEvent): Boolean {
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                val c = layout.controls.filter { it.visible && hits(it, e.x, e.y, 1.15f) }.minByOrNull { hypot(e.x - cx(it), e.y - cy(it)) / it.r }
                selected = c
                if (c != null) { dragDx = cx(c) - e.x; dragDy = cy(c) - e.y }
                onSelect(c); invalidate()
            }
            MotionEvent.ACTION_POINTER_DOWN -> if (e.pointerCount == 2) pinch = hypot(e.getX(0) - e.getX(1), e.getY(0) - e.getY(1))
            MotionEvent.ACTION_MOVE -> selected?.let { c ->
                if (e.pointerCount >= 2) {
                    val d = hypot(e.getX(0) - e.getX(1), e.getY(0) - e.getY(1))
                    if (pinch > 0f) c.r = (c.r * d / pinch).coerceIn(PadLayout.MIN_R, PadLayout.MAX_R)
                    pinch = d; onSelect(c)
                } else if (pinch == 0f) moveTo(c, e.x + dragDx, e.y + dragDy)
                invalidate()
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> pinch = 0f
        }
        return true
    }

    // ---- drawing ----------------------------------------------------------------------------------------------------
    override fun onDraw(g: Canvas) {
        for (c in layout.controls) {
            if (!c.visible) continue
            val a = (layout.alpha * c.alpha).coerceIn(0f, 1f)
            val x = cx(c); val y = cy(c); val r = c.r * u
            val on = c.mask != 0 && (buttons and c.mask) == c.mask
            val ext = maxOf(halfW(c), r) * 1.15f
            val save = g.saveLayerAlpha(x - ext, y - r * 1.2f, x + ext, y + r * 1.2f, ((if (on) minOf(1f, a + 0.25f) else a) * 255).toInt())
            if (layout.style == PadLayout.Style.GAME) drawGame(g, c, x, y, r, on) else drawPs2(g, c, x, y, r, on)
            g.restoreToCount(save)
            if (editing) {
                p.reset(); p.isAntiAlias = true; p.style = Paint.Style.STROKE
                p.strokeWidth = u * if (c === selected) 0.008f else 0.003f
                p.color = if (c === selected) Color.rgb(255, 200, 60) else Color.argb(130, 255, 255, 255)
                g.drawRoundRect(x - halfW(c) - 4, y - r - 4, x + halfW(c) + 4, y + r + 4, u * 0.02f, u * 0.02f, p)
            }
        }
        if (onGear != null && !editing) {
            val r = u * 0.026f
            fill(Color.argb(120, 0, 0, 0)); g.drawCircle(gearX(), gearY(), r * 1.5f, p)
            stroke(Color.argb(170, 255, 255, 255), r * 0.42f); g.drawCircle(gearX(), gearY(), r * 0.62f, p)
            for (i in 0 until 8) {
                val t = i * Math.PI.toFloat() / 4f
                g.drawLine(gearX() + cos(t) * r * 0.75f, gearY() + sin(t) * r * 0.75f, gearX() + cos(t) * r * 1.1f, gearY() + sin(t) * r * 1.1f, p)
            }
        }
    }

    private fun fill(c: Int) { p.reset(); p.isAntiAlias = true; p.style = Paint.Style.FILL; p.color = c }
    private fun stroke(c: Int, w: Float) { p.reset(); p.isAntiAlias = true; p.style = Paint.Style.STROKE; p.strokeWidth = w; p.strokeCap = Paint.Cap.ROUND; p.strokeJoin = Paint.Join.ROUND; p.color = c }
    private fun text(g: Canvas, s: String, x: Float, y: Float, size: Float, color: Int) {
        fill(color); p.textSize = size; p.typeface = bold; p.textAlign = Paint.Align.CENTER
        g.drawText(s, x, y - (p.ascent() + p.descent()) / 2f, p)
    }

    private fun symbolColor(mask: Int) = when (mask) {
        Pad.TRIANGLE -> Color.rgb(70, 220, 175); Pad.CIRCLE -> Color.rgb(255, 90, 95)
        Pad.CROSS -> Color.rgb(125, 175, 255); Pad.SQUARE -> Color.rgb(250, 145, 215); else -> Color.WHITE
    }

    private fun symbol(g: Canvas, mask: Int, x: Float, y: Float, s: Float, color: Int, w: Float) {
        stroke(color, w)
        when (mask) {
            Pad.TRIANGLE -> { path.reset(); path.moveTo(x, y - s * 1.08f); path.lineTo(x + s * 1.05f, y + s * 0.74f); path.lineTo(x - s * 1.05f, y + s * 0.74f); path.close(); g.drawPath(path, p) }
            Pad.CIRCLE -> g.drawCircle(x, y, s, p)
            Pad.CROSS -> { val k = s * 0.86f; g.drawLine(x - k, y - k, x + k, y + k, p); g.drawLine(x - k, y + k, x + k, y - k, p) }
            Pad.SQUARE -> { val k = s * 0.86f; g.drawRect(x - k, y - k, x + k, y + k, p) }
        }
    }

    private fun arrow(x: Float, y: Float, dir: Int, size: Float): Path {
        val dx = floatArrayOf(1f, 0f, -1f, 0f)[dir]; val dy = floatArrayOf(0f, 1f, 0f, -1f)[dir]
        path.reset()
        path.moveTo(x + dx * size, y + dy * size)
        path.lineTo(x - dx * size * 0.6f - dy * size * 0.95f, y - dy * size * 0.6f + dx * size * 0.95f)
        path.lineTo(x - dx * size * 0.6f + dy * size * 0.95f, y - dy * size * 0.6f - dx * size * 0.95f)
        path.close()
        return path
    }
    private val dirMask = intArrayOf(Pad.RIGHT, Pad.DOWN, Pad.LEFT, Pad.UP)

    // ---- the PS2 controller --------------------------------------------------------------------------------------------
    private fun plastic(y: Float, r: Float, on: Boolean) {
        fill(Color.BLACK)
        p.shader = LinearGradient(0f, y - r, 0f, y + r,
            if (on) intArrayOf(Color.rgb(30, 31, 38), Color.rgb(64, 68, 84)) else intArrayOf(Color.rgb(92, 95, 108), Color.rgb(44, 46, 54), Color.rgb(20, 21, 26)),
            null, Shader.TileMode.CLAMP)
    }

    private fun drawPs2(g: Canvas, c: Ctl, x: Float, y: Float, r: Float, on: Boolean) {
        when (c.kind) {
            Ctl.Kind.FACE -> {
                fill(Color.argb(150, 0, 0, 0)); g.drawCircle(x, y + r * 0.06f, r * 1.03f, p)
                plastic(y, r, on); g.drawCircle(x, y, r * 0.96f, p)
                stroke(Color.argb(90, 255, 255, 255), r * 0.035f); g.drawCircle(x, y, r * 0.93f, p)
                symbol(g, c.mask, x, y, r * 0.42f, symbolColor(c.mask), r * if (on) 0.15f else 0.105f)
            }
            Ctl.Kind.DPAD -> {
                fill(Color.argb(95, 10, 10, 14)); g.drawCircle(x, y, r, p)
                stroke(Color.argb(70, 255, 255, 255), r * 0.015f); g.drawCircle(x, y, r * 0.99f, p)
                for (d in 0..3) {
                    val held = buttons and dirMask[d] != 0
                    g.save(); g.rotate(d * 90f, x, y)
                    // the DualShock's four separate keys, each pointing to the centre
                    path.reset()
                    val a = r * 0.16f; val b = r * 0.44f; val e = r * 0.9f; val h = r * 0.25f
                    path.moveTo(x + a, y); path.lineTo(x + b, y - h); path.lineTo(x + e - h * 0.4f, y - h); path.quadTo(x + e, y - h, x + e, y - h * 0.6f)
                    path.lineTo(x + e, y + h * 0.6f); path.quadTo(x + e, y + h, x + e - h * 0.4f, y + h); path.lineTo(x + b, y + h); path.close()
                    fill(Color.BLACK)
                    p.shader = LinearGradient(x + a, y, x + e, y, if (held) Color.rgb(70, 76, 98) else Color.rgb(34, 35, 42), if (held) Color.rgb(120, 130, 165) else Color.rgb(82, 85, 98), Shader.TileMode.CLAMP)
                    g.drawPath(path, p)
                    stroke(Color.argb(110, 255, 255, 255), r * 0.018f); g.drawPath(path, p)
                    fill(if (held) Color.WHITE else Color.argb(170, 220, 224, 235)); g.drawPath(arrow(x + r * 0.68f, y, 0, r * 0.085f), p)
                    g.restore()
                }
            }
            Ctl.Kind.STICK -> {
                fill(Color.argb(140, 8, 8, 11)); g.drawCircle(x, y, r, p)
                stroke(Color.argb(90, 255, 255, 255), r * 0.03f); g.drawCircle(x, y, r * 0.97f, p)
                val (nx, ny) = nub(c, x, y, r * 0.42f)
                plastic(ny, r * 0.62f, false); g.drawCircle(nx, ny, r * 0.62f, p)
                stroke(Color.argb(120, 160, 165, 185), r * 0.05f); g.drawCircle(nx, ny, r * 0.46f, p)
                fill(Color.argb(120, 12, 12, 16)); g.drawCircle(nx, ny, r * 0.40f, p)
            }
            Ctl.Kind.SHOULDER, Ctl.Kind.PILL -> {
                val w = halfW(c); val k = if (c.kind == Ctl.Kind.PILL) r else r * 0.45f
                fill(Color.argb(140, 0, 0, 0)); g.drawRoundRect(x - w, y - r * 0.94f, x + w, y + r, k, k, p)
                plastic(y, r, on); g.drawRoundRect(x - w * 0.97f, y - r * 0.94f, x + w * 0.97f, y + r * 0.88f, k, k, p)
                stroke(Color.argb(90, 255, 255, 255), r * 0.04f); g.drawRoundRect(x - w * 0.95f, y - r * 0.91f, x + w * 0.95f, y + r * 0.85f, k, k, p)
                text(g, c.name, x, y, r * if (c.kind == Ctl.Kind.PILL) 0.8f else 0.95f, if (on) Color.WHITE else Color.rgb(215, 218, 228))
            }
            Ctl.Kind.COMBO -> combo(g, c, x, y, r, on, Color.rgb(70, 74, 92), Color.rgb(22, 23, 29))
        }
    }

    private fun nub(c: Ctl, x: Float, y: Float, reach: Float): Pair<Float, Float> {
        val q = pointers.values.find { it.grab === c } ?: return Pair(x, y)
        val d = hypot(q.x - x, q.y - y); if (d < 1f) return Pair(x, y)
        val k = min(d, reach) / d
        return Pair(x + (q.x - x) * k, y + (q.y - y) * k)
    }

    private fun combo(g: Canvas, c: Ctl, x: Float, y: Float, r: Float, on: Boolean, hi: Int, lo: Int) {
        fill(Color.BLACK); p.shader = LinearGradient(x, y - r, x, y + r, if (on) lo else hi, if (on) hi else lo, Shader.TileMode.CLAMP)
        g.drawCircle(x, y, r * 0.96f, p)
        stroke(Color.argb(150, 255, 255, 255), r * 0.05f); g.drawCircle(x, y, r * 0.93f, p)
        val parts = intArrayOf(Pad.SQUARE, Pad.TRIANGLE, Pad.CROSS, Pad.CIRCLE).filter { c.mask and it != 0 }
        symbol(g, parts[0], x - r * 0.40f, y, r * 0.23f, symbolColor(parts[0]), r * 0.085f)
        symbol(g, parts[1], x + r * 0.40f, y, r * 0.23f, symbolColor(parts[1]), r * 0.085f)
    }

    // ---- Bloody Roar's own ---------------------------------------------------------------------------------------------
    private val blood = Color.rgb(205, 22, 18)
    private val ember = Color.rgb(255, 120, 40)

    private fun claws(g: Canvas, x: Float, y: Float, r: Float, color: Int) {
        fill(color)
        for (i in -1..1) {
            val ox = i * r * 0.36f; val len = r * if (i == 0) 0.72f else 0.56f
            path.reset()
            path.moveTo(x + ox + len * 0.42f, y - len)
            path.quadTo(x + ox + r * 0.17f, y, x + ox - len * 0.42f, y + len)
            path.quadTo(x + ox - r * 0.03f, y - r * 0.05f, x + ox + len * 0.42f, y - len)
            path.close(); g.drawPath(path, p)
        }
    }

    private fun drawGame(g: Canvas, c: Ctl, x: Float, y: Float, r: Float, on: Boolean) {
        when (c.kind) {
            Ctl.Kind.FACE -> {
                val beast = c.mask == Pad.CIRCLE
                fill(Color.BLACK)
                p.shader = RadialGradient(x, y - r * 0.35f, r * 1.5f,
                    if (on) intArrayOf(ember, blood, Color.rgb(60, 4, 4))
                    else if (beast) intArrayOf(Color.rgb(215, 40, 28), Color.rgb(120, 10, 10), Color.rgb(35, 3, 4))
                    else intArrayOf(Color.rgb(84, 66, 62), Color.rgb(38, 26, 26), Color.rgb(12, 8, 9)), null, Shader.TileMode.CLAMP)
                g.drawCircle(x, y, r * 0.95f, p)
                claws(g, x, y, r * 0.95f, if (on) Color.argb(120, 255, 235, 200) else Color.argb(if (beast) 95 else 60, if (beast) 20 else 205, 12, 10))
                stroke(if (on) Color.rgb(255, 225, 170) else if (beast) ember else blood, r * 0.07f); g.drawCircle(x, y, r * 0.92f, p)
                stroke(Color.argb(90, 255, 255, 255), r * 0.02f); g.drawCircle(x, y, r * 0.84f, p)
                symbol(g, c.mask, x, y, r * 0.40f, Color.WHITE, r * 0.105f)
            }
            Ctl.Kind.DPAD, Ctl.Kind.STICK -> {
                fill(Color.BLACK)
                p.shader = RadialGradient(x, y, r, intArrayOf(Color.argb(215, 52, 32, 30), Color.argb(190, 20, 11, 12)), null, Shader.TileMode.CLAMP)
                g.drawCircle(x, y, r, p)
                stroke(blood, r * 0.045f); g.drawCircle(x, y, r * 0.965f, p)
                stroke(Color.argb(70, 255, 255, 255), r * 0.012f); g.drawCircle(x, y, r * 0.91f, p)
                for (d in 0..3) {
                    val held = buttons and dirMask[d] != 0
                    val t = d * Math.PI.toFloat() / 2f
                    fill(if (held) ember else Color.argb(215, 240, 225, 215))
                    g.drawPath(arrow(x + cos(t) * r * 0.72f, y + sin(t) * r * 0.72f, d, r * if (held) 0.155f else 0.12f), p)
                }
                val (nx, ny) = nub(c, x, y, r * 0.36f)
                fill(Color.BLACK); p.shader = RadialGradient(nx, ny - r * 0.12f, r * 0.5f, intArrayOf(Color.rgb(190, 34, 26), Color.rgb(74, 8, 8)), null, Shader.TileMode.CLAMP)
                g.drawCircle(nx, ny, r * 0.36f, p)
                claws(g, nx, ny, r * 0.34f, Color.argb(150, 18, 4, 4))
                stroke(Color.argb(200, 255, 150, 90), r * 0.02f); g.drawCircle(nx, ny, r * 0.355f, p)
            }
            Ctl.Kind.SHOULDER, Ctl.Kind.PILL -> {
                val w = halfW(c); val k = r * 0.42f // slanted blade
                path.reset(); path.moveTo(x - w + k, y - r * 0.9f); path.lineTo(x + w, y - r * 0.9f); path.lineTo(x + w - k, y + r * 0.9f); path.lineTo(x - w, y + r * 0.9f); path.close()
                fill(Color.BLACK); p.shader = LinearGradient(x, y - r, x, y + r, if (on) ember else Color.rgb(78, 58, 55), if (on) blood else Color.rgb(16, 10, 11), Shader.TileMode.CLAMP)
                g.drawPath(path, p)
                stroke(if (on) Color.rgb(255, 225, 170) else blood, r * 0.08f); g.drawPath(path, p)
                text(g, c.name, x, y, r * if (c.kind == Ctl.Kind.PILL) 0.85f else 1.0f, Color.WHITE)
            }
            Ctl.Kind.COMBO -> combo(g, c, x, y, r, on, Color.rgb(150, 24, 18), Color.rgb(34, 6, 6))
        }
    }
}
