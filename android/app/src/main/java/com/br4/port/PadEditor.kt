package com.br4.port

import android.app.Activity
import android.content.Context
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Build
import android.os.Bundle
import android.view.Gravity
import android.view.View
import android.view.WindowInsets
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.LinearLayout
import android.widget.SeekBar
import android.widget.TextView
import kotlin.math.roundToInt

/** Safe area (cut-out and rounded corners) as left, top, right, bottom. */
fun safeInsets(insets: WindowInsets): IntArray {
    var l = 0; var t = 0; var r = 0; var b = 0
    insets.displayCutout?.let { c -> l = c.safeInsetLeft; t = c.safeInsetTop; r = c.safeInsetRight; b = c.safeInsetBottom }
    if (Build.VERSION.SDK_INT >= 31) {
        // rounded corners: the radius, scaled down, as a corner only clips a bit
        val radius = (0..3).mapNotNull { insets.getRoundedCorner(it) }.maxOfOrNull { it.radius } ?: 0
        val pad = (radius * 0.3f).toInt()
        l = maxOf(l, pad); r = maxOf(r, pad); t = maxOf(t, pad / 2); b = maxOf(b, pad / 2)
    }
    return intArrayOf(l, t, r, b)
}

/** The customization panel: sits in the middle of the screen over a PadView in edit mode. */
class PadEditorPanel(context: Context, private val pad: PadView, private val onClose: () -> Unit) : LinearLayout(context) {
    private val d = resources.displayMetrics.density
    private fun dp(v: Float) = (v * d).roundToInt()
    private val layout get() = pad.layout
    private val info = label("", 13f)
    private val size = SeekBar(context)
    private val alphaBar = SeekBar(context)
    private val hidden = LinearLayout(context)
    private val styleGame = chip("Bloody Roar") { setStyle(PadLayout.Style.GAME) }
    private val stylePs2 = chip("PlayStation 2") { setStyle(PadLayout.Style.PS2) }
    private val hide = chip("Esconder") { pad.selected?.let { it.visible = false; pad.selected = null; changed() } }
    private val vibrate = chip("") { layout.haptics = !layout.haptics; changed() }
    private var filling = false

    init {
        orientation = VERTICAL
        setPadding(dp(12f), dp(8f), dp(12f), dp(8f))
        background = GradientDrawable().apply { cornerRadius = dp(14f).toFloat(); setColor(Color.argb(225, 20, 14, 15)); setStroke(dp(1f), Color.rgb(150, 30, 25)) }
        isClickable = true
        addView(row(styleGame, stylePs2, vibrate))
        addView(info)
        addView(slider("Tamanho", size) { v ->
            val c = pad.selected
            val r = PadLayout.MIN_R + v / 100f * (PadLayout.MAX_R - PadLayout.MIN_R)
            if (c != null) c.r = r
            else { // no control selected: all of them, keeping their proportions (slider middle = default size)
                val k = 0.5f + v / 100f
                val base = PadLayout.defaults(layout.style)
                layout.controls.forEach { o -> base.find { it.id == o.id }?.let { b -> o.r = (b.r * k).coerceIn(PadLayout.MIN_R, PadLayout.MAX_R) } }
            }
        })
        addView(slider("Opacidade", alphaBar) { v -> val a = 0.1f + v / 100f * 0.9f; val c = pad.selected; if (c != null) c.alpha = a else layout.alpha = a })
        hidden.orientation = HORIZONTAL
        addView(HorizontalScrollView(context).apply { isHorizontalScrollBarEnabled = false; addView(hidden) }, LayoutParams(dp(330f), LayoutParams.WRAP_CONTENT))
        addView(row(hide, chip("Restaurar") { layout.reset(); pad.selected = null; changed() }, chip("Salvar", true) { layout.save(); onClose() }))
        pad.onSelect = { refresh() }
        refresh()
    }

    private fun setStyle(s: PadLayout.Style) { if (layout.style != s) layout.switchStyle(s); pad.selected = null; changed() }
    private fun changed() { refresh(); pad.invalidate() }

    private fun refresh() {
        filling = true
        val c = pad.selected
        info.text = if (c == null) "Arraste para mover. As barras ajustam todos." else "Só o ${c.name} (dois dedos: tamanho)"
        if (c != null) {
            size.progress = ((c.r - PadLayout.MIN_R) / (PadLayout.MAX_R - PadLayout.MIN_R) * 100).roundToInt()
            alphaBar.progress = ((c.alpha - 0.1f) / 0.9f * 100).roundToInt()
        } else {
            val o = layout.controls.first(); val b = PadLayout.defaults(layout.style).first()
            size.progress = ((o.r / b.r - 0.5f) * 100).roundToInt()
            alphaBar.progress = ((layout.alpha - 0.1f) / 0.9f * 100).roundToInt()
        }
        paint(styleGame, layout.style == PadLayout.Style.GAME)
        paint(stylePs2, layout.style == PadLayout.Style.PS2)
        vibrate.text = if (layout.haptics) "Vibrar: sim" else "Vibrar: não"
        hide.alpha = if (c == null) 0.4f else 1f
        hidden.removeAllViews()
        hidden.addView(label("Adicionar:", 13f).apply { setPadding(0, dp(9f), dp(6f), 0) })
        for (o in layout.controls.filter { !it.visible })
            hidden.addView(chip(o.name) { o.visible = true; pad.selected = o; changed() })
        filling = false
    }

    private fun label(s: String, sp: Float) = TextView(context).apply { text = s; textSize = sp; setTextColor(Color.rgb(230, 220, 215)); setPadding(dp(4f), dp(2f), dp(4f), dp(2f)) }
    private fun paint(t: TextView, on: Boolean) { (t.background as GradientDrawable).setColor(if (on) Color.rgb(165, 28, 22) else Color.rgb(62, 46, 45)) }
    private fun chip(s: String, primary: Boolean = false, click: () -> Unit) = TextView(context).apply {
        text = s; textSize = 14f; setTextColor(Color.WHITE); typeface = Typeface.DEFAULT_BOLD; gravity = Gravity.CENTER
        setPadding(dp(12f), dp(8f), dp(12f), dp(8f))
        background = GradientDrawable().apply { cornerRadius = dp(9f).toFloat() }
        paint(this, primary)
        setOnClickListener { click() }
        layoutParams = LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT).apply { setMargins(dp(3f), dp(3f), dp(3f), dp(3f)) }
    }
    private fun row(vararg v: View) = LinearLayout(context).apply { orientation = HORIZONTAL; gravity = Gravity.CENTER; v.forEach { addView(it) } }
    private fun slider(name: String, bar: SeekBar, set: (Int) -> Unit) = LinearLayout(context).apply {
        orientation = HORIZONTAL; gravity = Gravity.CENTER_VERTICAL
        addView(label(name, 13f), LayoutParams(dp(78f), LayoutParams.WRAP_CONTENT))
        bar.max = 100
        bar.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(s: SeekBar, v: Int, user: Boolean) { if (user && !filling) { set(v); pad.invalidate() } }
            override fun onStartTrackingTouch(s: SeekBar) {}
            override fun onStopTrackingTouch(s: SeekBar) {}
        })
        addView(bar, LayoutParams(dp(250f), dp(34f)))
    }
}

/** PadView plus, while customizing, the panel. Used over the game and by the launcher's "Personalizar controles". */
class PadOverlay(context: Context, layout: PadLayout, inGame: Boolean, onButtons: (Int) -> Unit, private val onEditEnd: () -> Unit = {}) : FrameLayout(context) {
    val pad = PadView(context, layout, onButtons)
    private var panel: PadEditorPanel? = null
    private var menu: View? = null

    /** "120 FPS": top left corner, above the controls. */
    val fps = TextView(context).apply {
        textSize = 12f
        setTextColor(Color.rgb(120, 255, 130))
        typeface = android.graphics.Typeface.DEFAULT_BOLD
        setShadowLayer(4f, 0f, 1f, Color.BLACK)
        visibility = View.GONE
    }

    init {
        addView(pad, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))
        addView(fps, LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.TOP or Gravity.START))
        if (inGame) pad.onGear = { edit() }
        setOnApplyWindowInsetsListener { _, insets -> val s = safeInsets(insets); setSafeArea(s[0], s[1], s[2], s[3]); insets }
    }

    fun setSafeArea(l: Int, t: Int, r: Int, b: Int) {
        pad.setSafeArea(l, t, r, b)
        val m = (resources.displayMetrics.density * 6).roundToInt()
        fps.layoutParams = (fps.layoutParams as LayoutParams).apply { leftMargin = l + m * 3; topMargin = t + m / 3 }
    }

    /** A swipe from the left or right edge towards the middle. The system's own Back gesture does not always reach a full screen game. */
    var onEdgeSwipe: (() -> Unit)? = null
    private var edge = 0 // 1 left, -1 right
    private var edgeX = 0f
    private var edgeY = 0f
    override fun onLayout(changed: Boolean, l: Int, t: Int, r: Int, b: Int) {
        super.onLayout(changed, l, t, r, b)
        // the edges belong to the game: some phones answer the first swipe with "swipe again to go back"
        if (Build.VERSION.SDK_INT >= 29 && onEdgeSwipe != null) {
            val w = (40 * resources.displayMetrics.density).roundToInt()
            systemGestureExclusionRects = listOf(android.graphics.Rect(0, 0, w, height), android.graphics.Rect(width - w, 0, width, height))
        }
    }
    override fun dispatchTouchEvent(e: android.view.MotionEvent): Boolean {
        val d = resources.displayMetrics.density
        when (e.actionMasked) {
            android.view.MotionEvent.ACTION_DOWN -> {
                edgeX = e.x; edgeY = e.y
                edge = if (onEdgeSwipe == null || panel != null) 0 else if (e.x < 36 * d) 1 else if (e.x > width - 36 * d) -1 else 0
            }
            android.view.MotionEvent.ACTION_MOVE, android.view.MotionEvent.ACTION_UP, android.view.MotionEvent.ACTION_CANCEL ->
                if (edge != 0 && e.pointerCount == 1) {
                    val dx = (e.x - edgeX) * edge
                    val need = 45 * d // (cancelled: the system took the swipe)
                    val dy = Math.abs(e.y - edgeY)
                    if (if (e.actionMasked == android.view.MotionEvent.ACTION_CANCEL) dx >= 0 && dy < 60 * d else dx > need && dx > 1.5f * dy) {
                        edge = 0
                        val c = android.view.MotionEvent.obtain(e); c.action = android.view.MotionEvent.ACTION_CANCEL
                        super.dispatchTouchEvent(c); c.recycle()
                        onEdgeSwipe?.invoke()
                        return true
                    }
                }
        }
        val used = super.dispatchTouchEvent(e)
        return used || edge != 0
    }

    /** The menu of the Back gesture: [items] are label to action; any of them, or touching outside, closes it. */
    fun openMenu(items: List<Pair<String, () -> Unit>>) {
        if (menu != null || panel != null) return // a second swipe must not close it
        val d = resources.displayMetrics.density
        val box = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setPadding((14 * d).roundToInt(), (12 * d).roundToInt(), (14 * d).roundToInt(), (12 * d).roundToInt())
            background = GradientDrawable().apply { cornerRadius = 14 * d; setColor(Color.argb(240, 26, 20, 20)); setStroke((1.5f * d).roundToInt(), Color.rgb(150, 25, 20)) }
            isClickable = true
        }
        items.forEachIndexed { i, (label, action) ->
            box.addView(android.widget.Button(context).apply {
                text = label
                isAllCaps = false
                textSize = 16f
                setTextColor(Color.WHITE)
                background = GradientDrawable().apply { cornerRadius = 10 * d; setColor(if (i == 0) Color.rgb(150, 25, 20) else Color.rgb(55, 40, 38)) }
                setOnClickListener { closeMenu(); action() }
            }, LinearLayout.LayoutParams((300 * d).roundToInt(), (48 * d).roundToInt()).apply { setMargins(0, (4 * d).roundToInt(), 0, (4 * d).roundToInt()) })
        }
        menu = FrameLayout(context).apply {
            setBackgroundColor(Color.argb(140, 0, 0, 0))
            // only a still tap outside closes it: a swipe that ends here is not a tap
            var x = 0f; var y = 0f
            val born = android.os.SystemClock.elapsedRealtime()
            setOnTouchListener { _, e ->
                if (e.actionMasked == android.view.MotionEvent.ACTION_DOWN) { x = e.x; y = e.y }
                else if (e.actionMasked == android.view.MotionEvent.ACTION_UP && Math.hypot((e.x - x).toDouble(), (e.y - y).toDouble()) < 12 * d &&
                    android.os.SystemClock.elapsedRealtime() - born > 500) closeMenu()
                true
            }
            addView(box, LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.CENTER))
        }
        addView(menu, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))
    }

    private fun closeMenu() { menu?.let { removeView(it) }; menu = null }

    fun edit() {
        if (panel != null) return
        pad.editing = true
        panel = PadEditorPanel(context, pad) { removeView(panel); panel = null; pad.editing = false; onEditEnd() }
        addView(panel, LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.CENTER_HORIZONTAL or Gravity.TOP).apply {
            topMargin = (resources.displayMetrics.density * 56).roundToInt()
        })
    }
}

/** "Personalizar controles" in the launcher. */
class PadEditorActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.attributes = window.attributes.apply {
            layoutInDisplayCutoutMode = if (Build.VERSION.SDK_INT >= 30) WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
            else WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
        }
        val o = PadOverlay(this, PadLayout(this), false, {}, { finish() })
        o.background = GradientDrawable(GradientDrawable.Orientation.TL_BR, intArrayOf(Color.rgb(70, 22, 20), Color.rgb(24, 22, 34), Color.rgb(12, 10, 12)))
        setContentView(o)
        hideBars(window)
        o.edit()
    }
}

@Suppress("DEPRECATION")
fun hideBars(window: android.view.Window) {
    if (Build.VERSION.SDK_INT >= 30) {
        window.setDecorFitsSystemWindows(false)
        window.insetsController?.let {
            // With swipe navigation the bar is only a thin line; while it is hidden some phones (ColorOS) swallow the first
            // Back swipe and ask for another, and the app is told nothing. So only the status bar goes away there.
            val swipes = android.provider.Settings.Secure.getInt(window.context.contentResolver, "navigation_mode", 0) == 2
            if (swipes) { it.hide(WindowInsets.Type.statusBars()); it.show(WindowInsets.Type.navigationBars()); window.navigationBarColor = 0; window.isNavigationBarContrastEnforced = false }
            else it.hide(WindowInsets.Type.systemBars())
            it.systemBarsBehavior = android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }
    } else {
        window.decorView.systemUiVisibility = (View.SYSTEM_UI_FLAG_FULLSCREEN or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
            View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
            View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION or View.SYSTEM_UI_FLAG_LAYOUT_STABLE)
    }
}
