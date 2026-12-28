package com.outlast.recomp

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.DashPathEffect
import android.graphics.Paint
import android.view.MotionEvent
import android.view.View
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min

/**
 * One view draws and handles every on-screen control, so any number of fingers work at once.
 * Layout, opacity and size are saved in SharedPreferences ("touch_prefs").
 * Output uses XInput conventions: sticks in -1..1 (up is positive), plus a button bit mask.
 */
class TouchControlsView(context: Context) : View(context) {

    enum class Kind { STICK, BUTTON, TRIGGER }

    class Control(
        val id: String,
        val label: String,
        val caption: String,   // game action shown next to the label, e.g. USE
        val kind: Kind,
        val mask: Int,         // XInput button bit, 0 for sticks and triggers
        val trigger: Int,      // 0 = none, 1 = LT, 2 = RT
        val defX: Float,
        val defY: Float,
        val defDp: Float
    ) {
        var x = defX          // centre, fraction of view width
        var y = defY          // centre, fraction of view height
        var scale = 1f        // per-control size multiplier
        var pointerId = -1
        var pressed = false
        var stickX = 0f
        var stickY = 0f
    }

    /** Called with (buttons, lx, ly, rx, ry, lt, rt) whenever anything changes. */
    var onState: ((Int, Float, Float, Float, Float, Int, Int) -> Unit)? = null
    /** Called once per button press so the activity can play haptics. */
    var onPress: (() -> Unit)? = null

    private val prefs = context.getSharedPreferences("touch_prefs", Context.MODE_PRIVATE)
    private val metrics = context.resources.displayMetrics
    private val density = metrics.density
    private val screenW = metrics.widthPixels.coerceAtLeast(1)
    private val screenH = metrics.heightPixels.coerceAtLeast(1)

    // Default positions are measured in dp from the screen edges, then stored as
    // fractions so the saved-layout code and edit mode work as before.
    private fun fxFromLeft(dp: Float) = dp * density / screenW
    private fun fxFromRight(dp: Float) = 1f - dp * density / screenW
    private fun fyFromTop(dp: Float) = dp * density / screenH
    private fun fyFromBottom(dp: Float) = 1f - dp * density / screenH

    // Saved positions use a versioned key so old layouts do not override the new defaults.
    private val layoutPrefix = "v3"

    // Outlast mobile layout: left thumbstick, larger A/B/X/Y diamond bottom right,
    // shoulders/triggers top corners with L3/R3 beside them, compact Back/Start top middle.
    val controls: List<Control> = run {
        val face = 54f            // A/B/X/Y diameter, dp
        val halfStep = 60f        // diamond half spacing, dp
        val shoulder = 50f        // LB/RB/LT/RT diameter, dp
        val shoulderStep = 66f    // centre gap LB->LT, dp
        val edge = 20f            // margin from the screen edge to a circle, dp
        val aX = fxFromRight(edge + face / 2f + halfStep)
        val aY = fyFromBottom(edge + face / 2f)
        val dx = halfStep * density / screenW
        val dy = halfStep * density / screenH
        listOf(
            Control("move", "MOVE", "", Kind.STICK, 0, 0, 0.15f, 0.72f, 148f),

            Control("a", "A", "USE", Kind.BUTTON, 0x1000, 0, aX, aY, face),
            Control("b", "B", "CRCH", Kind.BUTTON, 0x2000, 0, aX + dx, aY - dy, face),
            Control("x", "X", "CAM", Kind.BUTTON, 0x4000, 0, aX - dx, aY - dy, face),
            Control("y", "Y", "RUN", Kind.BUTTON, 0x8000, 0, aX, aY - 2f * dy, face),

            Control("lb", "LB", "LEAN L", Kind.BUTTON, 0x0100, 0,
                fxFromLeft(edge + shoulder / 2f), fyFromTop(edge + shoulder / 2f), shoulder),
            Control("lt", "LT", "ZOOM-", Kind.TRIGGER, 0, 1,
                fxFromLeft(edge + shoulder / 2f),
                fyFromTop(edge + shoulder / 2f + shoulderStep), shoulder),
            Control("rb", "RB", "LEAN R", Kind.BUTTON, 0x0200, 0,
                fxFromRight(edge + shoulder / 2f), fyFromTop(edge + shoulder / 2f), shoulder),
            Control("rt", "RT", "ZOOM+", Kind.TRIGGER, 0, 2,
                fxFromRight(edge + shoulder / 2f),
                fyFromTop(edge + shoulder / 2f + shoulderStep), shoulder),

            // L3/R3 (XInput LS/RS thumbstick clicks) beside LT/RT (R3 toggles night vision).
            Control("l3", "L3", "RUN", Kind.BUTTON, 0x0040, 0,
                fxFromLeft(edge + shoulder / 2f + 62f),
                fyFromTop(edge + shoulder / 2f + shoulderStep), 44f),
            Control("r3", "R3", "NV", Kind.BUTTON, 0x0080, 0,
                fxFromRight(edge + shoulder / 2f + 62f),
                fyFromTop(edge + shoulder / 2f + shoulderStep), 44f),

            // Back/Start sit below the EDIT button, clear of top-left debug text.
            Control("back", "BACK", "", Kind.BUTTON, 0x0020, 0,
                0.5f - 36f * density / screenW, 0.16f, 34f),
            Control("start", "START", "", Kind.BUTTON, 0x0010, 0,
                0.5f + 36f * density / screenW, 0.16f, 34f)
        )
    }

    var opacity = 0.5f
        set(v) { field = v.coerceIn(0.1f, 1f); invalidate() }
    var globalScale = 1f
        set(v) { field = v.coerceIn(0.5f, 1.6f); invalidate() }
    var lookSensitivity = 1f
        set(v) { field = v.coerceIn(0.3f, 3f) }

    var editMode = false
        set(v) {
            field = v
            if (v) releaseAll()
            selected = if (v) controls.firstOrNull() else null
            invalidate()
        }

    private var selected: Control? = null
    private var dragDx = 0f
    private var dragDy = 0f

    private var lookPointer = -1
    private var lookLastX = 0f
    private var lookLastY = 0f
    private var lookX = 0f
    private var lookY = 0f
    private val lookDecay = Runnable { lookX = 0f; lookY = 0f; emit() }

    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val stroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2f * density
    }
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        textAlign = Paint.Align.CENTER
        textSize = 13f * density
        isFakeBoldText = true
    }

    init {
        loadPrefs()
    }

    // ---- saved settings ----

    fun loadPrefs() {
        opacity = prefs.getFloat("opacity", 0.5f)
        globalScale = prefs.getFloat("global_scale", 1f)
        lookSensitivity = prefs.getFloat("look_sens", 1f)
        for (c in controls) {
            c.x = prefs.getFloat("$layoutPrefix.${c.id}.x", c.defX)
            c.y = prefs.getFloat("$layoutPrefix.${c.id}.y", c.defY)
            c.scale = prefs.getFloat("$layoutPrefix.${c.id}.s", 1f)
        }
    }

    fun savePrefs() {
        val e = prefs.edit()
        e.putFloat("opacity", opacity)
        e.putFloat("global_scale", globalScale)
        e.putFloat("look_sens", lookSensitivity)
        for (c in controls) {
            e.putFloat("$layoutPrefix.${c.id}.x", c.x)
            e.putFloat("$layoutPrefix.${c.id}.y", c.y)
            e.putFloat("$layoutPrefix.${c.id}.s", c.scale)
        }
        e.apply()
    }

    fun resetLayout() {
        for (c in controls) {
            c.x = c.defX
            c.y = c.defY
            c.scale = 1f
        }
        savePrefs()
        invalidate()
    }

    fun resizeSelected(delta: Float) {
        val c = selected ?: return
        c.scale = (c.scale + delta).coerceIn(0.5f, 2.2f)
        savePrefs()
        invalidate()
    }

    // ---- geometry ----

    private fun radiusPx(c: Control): Float = c.defDp * density * c.scale * globalScale / 2f
    private fun cx(c: Control): Float = c.x * width
    private fun cy(c: Control): Float = c.y * height

    private fun hit(c: Control, px: Float, py: Float): Boolean {
        val grow = if (c.kind == Kind.STICK) 1.4f else 1.15f
        return hypot(px - cx(c), py - cy(c)) <= radiusPx(c) * grow
    }

    // ---- drawing ----

    override fun onDraw(canvas: Canvas) {
        val a = opacity
        for (c in controls) {
            val r = radiusPx(c) * if (c.pressed && c.kind != Kind.STICK) 0.94f else 1f
            val x = cx(c)
            val y = cy(c)
            val isSel = editMode && c === selected

            // Subtle dark backing for legibility in both dark hallways and bright night vision.
            fill.color = Color.argb(((if (c.pressed) 0.58f else 0.34f) * a * 255).toInt(), 12, 16, 20)
            canvas.drawCircle(x, y, r, fill)

            if (c.pressed && c.kind != Kind.STICK) {
                fill.color = Color.argb((0.30f * a * 255).toInt(), 130, 235, 190)
                canvas.drawCircle(x, y, r, fill)
            }

            stroke.pathEffect = if (editMode) DashPathEffect(floatArrayOf(14f, 10f), 0f) else null
            stroke.color = when {
                isSel -> Color.argb(255, 255, 214, 0)
                c.pressed -> Color.argb(min(255, (a * 320).toInt()), 160, 255, 210)
                else -> Color.argb((a * 230).toInt(), 235, 240, 245)
            }
            canvas.drawCircle(x, y, r, stroke)

            if (c.kind == Kind.STICK) {
                // Inner guide ring for stick center / deadzone reference.
                stroke.pathEffect = null
                stroke.color = Color.argb((a * 95).toInt(), 255, 255, 255)
                canvas.drawCircle(x, y, r * 0.45f, stroke)

                val kr = r * 0.40f
                val kx = x + c.stickX * (r - kr)
                val ky = y - c.stickY * (r - kr)
                fill.color = Color.argb(((if (c.pressed) 0.82f else 0.48f) * a * 255).toInt(), 240, 248, 245)
                canvas.drawCircle(kx, ky, kr, fill)
                stroke.color = Color.argb((a * 200).toInt(), 255, 255, 255)
                canvas.drawCircle(kx, ky, kr, stroke)
            } else {
                text.textAlign = Paint.Align.CENTER
                text.color = Color.argb(max(90, (a * 255).toInt()), 255, 255, 255)
                text.textSize = min(17f * density, r * 0.74f)
                canvas.drawText(c.label, x, y + text.textSize * 0.35f, text)

                // Captions only show in edit mode, so gameplay stays clean.
                if (editMode && c.caption.isNotEmpty()) {
                    text.textSize = min(11f * density, r * 0.45f)
                    val baseline = y + text.textSize * 0.35f
                    if (x > width * 0.75f) {
                        // Keep the caption on screen: put it left of the button.
                        text.textAlign = Paint.Align.RIGHT
                        canvas.drawText(c.caption, x - r - 6f * density, baseline, text)
                    } else if (x < width * 0.25f) {
                        text.textAlign = Paint.Align.LEFT
                        canvas.drawText(c.caption, x + r + 6f * density, baseline, text)
                    } else {
                        canvas.drawText(c.caption, x, y + r + 14f * density, text)
                    }
                    text.textAlign = Paint.Align.CENTER
                }
            }
        }
        if (editMode) {
            text.color = Color.argb(255, 255, 214, 0)
            text.textSize = 13f * density
            canvas.drawText("Edit mode: drag a control to move it, tap to select, then use the size buttons", width / 2f, height * 0.34f, text)
        }
    }

    // ---- touch ----

    override fun onTouchEvent(ev: MotionEvent): Boolean {
        if (editMode) return editTouch(ev)
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val i = ev.actionIndex
                down(ev.getPointerId(i), ev.getX(i), ev.getY(i))
            }
            MotionEvent.ACTION_MOVE -> {
                for (i in 0 until ev.pointerCount) {
                    move(ev.getPointerId(i), ev.getX(i), ev.getY(i))
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> up(ev.getPointerId(ev.actionIndex))
            MotionEvent.ACTION_CANCEL -> releaseAll()
        }
        emit()
        invalidate()
        return true
    }

    private fun down(id: Int, px: Float, py: Float) {
        for (c in controls) {
            if (c.pointerId == -1 && hit(c, px, py)) {
                c.pointerId = id
                c.pressed = true
                if (c.kind == Kind.STICK) updateStick(c, px, py) else onPress?.invoke()
                return
            }
        }
        // Anything not on a control drags the camera (right stick).
        if (lookPointer == -1 && px > width * 0.35f) {
            lookPointer = id
            lookLastX = px
            lookLastY = py
        }
    }

    private fun move(id: Int, px: Float, py: Float) {
        for (c in controls) {
            if (c.pointerId == id && c.kind == Kind.STICK) {
                updateStick(c, px, py)
                return
            }
        }
        if (id == lookPointer) {
            val range = 14f * density
            lookX = ((px - lookLastX) / range * lookSensitivity).coerceIn(-1f, 1f)
            lookY = (-(py - lookLastY) / range * lookSensitivity).coerceIn(-1f, 1f)
            lookLastX = px
            lookLastY = py
            removeCallbacks(lookDecay)
            postDelayed(lookDecay, 75)
        }
    }

    private fun up(id: Int) {
        for (c in controls) {
            if (c.pointerId == id) {
                c.pointerId = -1
                c.pressed = false
                c.stickX = 0f
                c.stickY = 0f
            }
        }
        if (id == lookPointer) {
            lookPointer = -1
            lookX = 0f
            lookY = 0f
        }
    }

    private fun releaseAll() {
        for (c in controls) {
            c.pointerId = -1
            c.pressed = false
            c.stickX = 0f
            c.stickY = 0f
        }
        lookPointer = -1
        lookX = 0f
        lookY = 0f
        emit()
        invalidate()
    }

    private fun updateStick(c: Control, px: Float, py: Float) {
        val r = radiusPx(c)
        var dx = (px - cx(c)) / r
        var dy = -(py - cy(c)) / r
        val len = hypot(dx, dy)
        if (len > 1f) {
            dx /= len
            dy /= len
        }
        c.stickX = dx
        c.stickY = dy
    }

    private fun emit() {
        var buttons = 0
        var lx = 0f
        var ly = 0f
        var lt = 0
        var rt = 0
        for (c in controls) {
            if (!c.pressed) continue
            when (c.kind) {
                Kind.BUTTON -> buttons = buttons or c.mask
                Kind.TRIGGER -> if (c.trigger == 1) lt = 255 else if (c.trigger == 2) rt = 255
                Kind.STICK -> Unit
            }
        }
        for (c in controls) {
            if (c.kind == Kind.STICK) {
                lx = c.stickX
                ly = c.stickY
            }
        }
        onState?.invoke(buttons, lx, ly, lookX, lookY, lt, rt)
    }

    private fun editTouch(ev: MotionEvent): Boolean {
        val px = ev.x
        val py = ev.y
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                val c = controls.lastOrNull { hit(it, px, py) }
                if (c != null) {
                    selected = c
                    dragDx = cx(c) - px
                    dragDy = cy(c) - py
                }
            }
            MotionEvent.ACTION_MOVE -> {
                val c = selected
                if (c != null && width > 0 && height > 0) {
                    c.x = ((px + dragDx) / width).coerceIn(0.03f, 0.97f)
                    c.y = ((py + dragDy) / height).coerceIn(0.05f, 0.95f)
                }
            }
            MotionEvent.ACTION_UP -> savePrefs()
        }
        invalidate()
        return true
    }

    override fun onDetachedFromWindow() {
        removeCallbacks(lookDecay)
        super.onDetachedFromWindow()
    }
}
