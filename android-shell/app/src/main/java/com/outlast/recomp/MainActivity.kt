package com.outlast.recomp

import android.app.AlertDialog
import android.content.Intent
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.provider.Settings
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowManager
import android.widget.Button
import android.widget.CheckBox
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import java.io.File
import kotlin.concurrent.thread

class MainActivity : AppCompatActivity(), SurfaceHolder.Callback {

    companion object {
        private const val ASSET_ROOT = "/sdcard/Download/Outlast"
        private const val DRIVERS_SUBDIR = "drivers"
        private const val STOCK_DRIVER = "libvulkan.so"
        private const val TURNIP_DRIVER = "libvulkan_freedreno.so"

        private const val INPUT_KEY_DOWN = 1
        private const val INPUT_KEY_UP = 2
        private const val INPUT_MOUSE_MOVE = 3
        private const val INPUT_GAMEPAD_STATE = 5
    }

    private external fun nativeInit(
        surface: Surface,
        assetRoot: String,
        driverPath: String,
        width: Int,
        height: Int
    ): Int

    private external fun nativeOnSurfaceReady(surface: Surface, width: Int, height: Int)
    private external fun nativeGetTelemetry(): String
    private external fun nativeTickFrame(deltaSeconds: Double)
    private external fun nativeOnInputEvent(
        type: Int,
        code: Int,
        x: Float,
        y: Float,
        rx: Float,
        ry: Float,
        buttons: Int,
        lt: Int,
        rt: Int
    )

    private external fun nativeShutdown()

    private lateinit var surfaceView: SurfaceView
    private lateinit var touchControls: TouchControlsView
    private lateinit var editBar: LinearLayout
    private lateinit var editToggle: TextView
    private lateinit var statusText: TextView
    private lateinit var hapticsBridge: HapticsBridge

    @Volatile
    private var nativeLoaded = false
    @Volatile
    private var renderRunning = false
    private var renderThread: Thread? = null
    private var selectedDriverPath: String = STOCK_DRIVER
    private var driverChosen = false
    private var touchButtonsMask = 0
    private var touchTriggerL = 0
    private var touchTriggerR = 0

    private fun evt(msg: String) {
        try {
            val f = File("/sdcard/Outlast/app_events.log")
            f.appendText("${System.currentTimeMillis()} $msg\n")
        } catch (_: Throwable) {}
    }

    override fun onPause() { evt("onPause"); super.onPause() }
    override fun onStop() { evt("onStop"); super.onStop() }
    override fun onTrimMemory(level: Int) { evt("onTrimMemory level=$level"); super.onTrimMemory(level) }
    override fun onLowMemory() { evt("onLowMemory"); super.onLowMemory() }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        try { File("/sdcard/Outlast/app_events.log").writeText("") } catch (_: Throwable) {}
        evt("onCreate")
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            try {
                val am = getSystemService(android.app.ActivityManager::class.java)
                val infos = am.getHistoricalProcessExitReasons(packageName, 0, 5)
                val sb = StringBuilder()
                for (i in infos) {
                    sb.append("time=${i.timestamp} reason=${i.reason} status=${i.status} importance=${i.importance} ")
                    sb.append("rssKB=${i.rss} pssKB=${i.pss} desc=${i.description}\n")
                }
                File("/sdcard/Outlast/exit_reason.txt").writeText(
                    "(reasons: 1=EXIT_SELF 2=SIGNALED 3=LOW_MEMORY 4=CRASH 5=CRASH_NATIVE 6=ANR 7=INIT_FAILURE 8=PERMISSION 9=EXCESSIVE_RESOURCE 10=USER_REQUESTED 11=USER_STOPPED 12=DEPENDENCY 13=OTHER 14=FREEZER 15=PACKAGE_STATE_CHANGE 16=PACKAGE_UPDATED)\n$sb")
            } catch (_: Throwable) {}
        }
        val prevHandler = Thread.getDefaultUncaughtExceptionHandler()
        Thread.setDefaultUncaughtExceptionHandler { t, e ->
            evt("UNCAUGHT in ${t.name}: ${e}\n${e.stackTrace.take(12).joinToString("\n")}")
            prevHandler?.uncaughtException(t, e)
        }
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        request120HzDisplayMode()
        ensureStorageAccess()

        hapticsBridge = HapticsBridge(this)

        val root = FrameLayout(this)
        surfaceView = SurfaceView(this)
        surfaceView.holder.addCallback(this)
        root.addView(surfaceView)

        touchControls = TouchControlsView(this)
        touchControls.onPress = { hapticsBridge.uiTick() }
        touchControls.onState = { buttons, lx, ly, rx, ry, lt, rt ->
            touchButtonsMask = buttons
            touchTriggerL = lt
            touchTriggerR = rt
            pushTouchGamepad(lx, ly, rx, ry)
        }
        getSharedPreferences("touch_prefs", MODE_PRIVATE).let {
            touchControls.visibility = if (it.getBoolean("visible", true)) View.VISIBLE else View.GONE
        }
        root.addView(
            touchControls,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT
            )
        )

        statusText = TextView(this).apply {
            text = "Outlast Recomp • 120Hz"
            textSize = 11f
            setTextColor(Color.LTGRAY)
            alpha = 0.85f
        }
        root.addView(
            statusText,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP or Gravity.START
            ).apply { setMargins(24, 24, 0, 0) }
        )

        // Small EDIT pill at the top middle. It replaces the old CONTROLS button, which
        // covered RB. Its alpha follows the touch-control opacity, but never below 0.25
        // so the user can always find it.
        val dpPx = resources.displayMetrics.density
        editToggle = TextView(this).apply {
            text = "EDIT"
            textSize = 9f
            gravity = Gravity.CENTER
            setTextColor(Color.WHITE)
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                cornerRadius = 13f * dpPx
                setColor(Color.argb(60, 255, 255, 255))
                setStroke((1f * dpPx).toInt().coerceAtLeast(1), Color.argb(170, 255, 255, 255))
            }
            alpha = maxOf(0.25f, touchControls.opacity)
            setOnClickListener { showControlsDialog() }
        }
        root.addView(
            editToggle,
            FrameLayout.LayoutParams(
                (56f * dpPx).toInt(),
                (26f * dpPx).toInt(),
                Gravity.TOP or Gravity.CENTER_HORIZONTAL
            ).apply { setMargins(0, (4f * dpPx).toInt(), 0, 0) }
        )

        editBar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
            visibility = View.GONE
        }
        fun editButton(label: String, action: () -> Unit) {
            editBar.addView(Button(this).apply {
                text = label
                setOnClickListener { action() }
            })
        }
        editButton("Smaller") { touchControls.resizeSelected(-0.1f) }
        editButton("Bigger") { touchControls.resizeSelected(0.1f) }
        editButton("Reset") { touchControls.resetLayout() }
        editButton("Done") {
            touchControls.editMode = false
            touchControls.savePrefs()
            editBar.visibility = View.GONE
        }
        root.addView(
            editBar,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL
            ).apply { setMargins(0, 0, 0, 24) }
        )

        setContentView(root)
        showVulkanDriverSelector()
    }

    private fun request120HzDisplayMode() {
        val display = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) display else null
        val modes = display?.supportedModes ?: return
        val best = modes.maxByOrNull { it.refreshRate } ?: return
        val lp = window.attributes
        lp.preferredDisplayModeId = best.modeId
        window.attributes = lp
    }

    private fun ensureStorageAccess() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && !Environment.isExternalStorageManager()) {
            try {
                val intent = Intent(
                    Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                    Uri.parse("package:$packageName")
                )
                startActivity(intent)
            } catch (_: Exception) {
                Toast.makeText(
                    this,
                    "Grant All Files Access for $ASSET_ROOT",
                    Toast.LENGTH_LONG
                ).show()
            }
        }
    }

    private fun showVulkanDriverSelector() {
        val searchDirs = listOf(
            File("/sdcard/Outlast", DRIVERS_SUBDIR),
            File(ASSET_ROOT, DRIVERS_SUBDIR)
        )
        val availableSo = searchDirs.flatMap { dir ->
            dir.listFiles { f -> f.isFile && f.name.endsWith(".so") }?.toList() ?: emptyList()
        }.distinctBy { it.name }.sortedBy { it.name }

        val labels = mutableListOf("Stock Adreno 810 (libvulkan.so)")
        val paths = mutableListOf(STOCK_DRIVER)

        for (so in availableSo) {
            val tag = if (so.name == TURNIP_DRIVER) "Turnip Freedreno" else "Custom"
            labels.add("$tag (${so.name})")
            paths.add(so.absolutePath)
        }

        AlertDialog.Builder(this)
            .setTitle("Select Vulkan Driver (Adreno 810)")
            .setCancelable(false)
            .setItems(labels.toTypedArray()) { _, idx ->
                val chosen = paths[idx]
                selectedDriverPath = if (chosen == STOCK_DRIVER) {
                    STOCK_DRIVER
                } else {
                    copyDriverToFilesDir(File(chosen)) ?: STOCK_DRIVER
                }
                driverChosen = true
                if (ensureNativeLoaded()) {
                    maybeStartRenderLoop()
                }
            }
            .show()
    }

    private fun ensureNativeLoaded(): Boolean {
        if (nativeLoaded) return true
        return try {
            System.loadLibrary("outlast")
            nativeLoaded = true
            statusText.text = "Outlast Recomp • 120Hz ($selectedDriverPath)"
            true
        } catch (t: Throwable) {
            val msg = "Native load failed: ${t.javaClass.simpleName}: ${t.message}"
            statusText.setTextColor(Color.RED)
            statusText.text = msg
            Toast.makeText(this, msg, Toast.LENGTH_LONG).show()
            false
        }
    }

    // Android blocks dlopen() from /sdcard/ (noexec); copy custom driver into app filesDir first.
    private fun copyDriverToFilesDir(src: File): String? {
        return try {
            val destDir = File(filesDir, DRIVERS_SUBDIR).apply { mkdirs() }
            val dest = File(destDir, src.name)
            src.inputStream().use { input ->
                dest.outputStream().use { output -> input.copyTo(output) }
            }
            dest.setReadable(true, false)
            dest.setExecutable(true, false)
            dest.absolutePath
        } catch (e: Exception) {
            Toast.makeText(this, "Driver copy failed: ${e.message}", Toast.LENGTH_SHORT).show()
            null
        }
    }

    private fun showControlsDialog() {
        val pad = (16 * resources.displayMetrics.density).toInt()
        val box = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, pad)
        }

        fun addSlider(title: String, lo: Int, hi: Int, value: Int, onChange: (Int) -> Unit) {
            val label = TextView(this@MainActivity)
            label.text = "$title: $value%"
            val bar = SeekBar(this@MainActivity)
            bar.max = hi - lo
            bar.progress = (value - lo).coerceIn(0, hi - lo)
            bar.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(s: SeekBar?, p: Int, fromUser: Boolean) {
                    val v = p + lo
                    label.text = "$title: $v%"
                    if (fromUser) onChange(v)
                }
                override fun onStartTrackingTouch(s: SeekBar?) {}
                override fun onStopTrackingTouch(s: SeekBar?) { touchControls.savePrefs() }
            })
            box.addView(label)
            box.addView(bar)
        }

        val show = CheckBox(this)
        show.text = "Show touch controls"
        show.isChecked = touchControls.visibility == View.VISIBLE
        show.setOnCheckedChangeListener { _, checked ->
            touchControls.visibility = if (checked) View.VISIBLE else View.GONE
            getSharedPreferences("touch_prefs", MODE_PRIVATE).edit().putBoolean("visible", checked).apply()
        }
        box.addView(show)

        addSlider("Opacity", 10, 100, (touchControls.opacity * 100).toInt()) {
            touchControls.opacity = it / 100f
            editToggle.alpha = maxOf(0.25f, touchControls.opacity)
        }
        addSlider("Control size", 50, 160, (touchControls.globalScale * 100).toInt()) {
            touchControls.globalScale = it / 100f
        }
        addSlider("Look speed", 30, 300, (touchControls.lookSensitivity * 100).toInt()) {
            touchControls.lookSensitivity = it / 100f
        }

        val btnHaptics = CheckBox(this)
        btnHaptics.text = "Haptics on button press"
        btnHaptics.isChecked = hapticsBridge.buttonHaptics
        btnHaptics.setOnCheckedChangeListener { _, c -> hapticsBridge.buttonHaptics = c }
        box.addView(btnHaptics)

        val gameHaptics = CheckBox(this)
        gameHaptics.text = "Haptics from the game"
        gameHaptics.isChecked = hapticsBridge.gameHaptics
        gameHaptics.setOnCheckedChangeListener { _, c -> hapticsBridge.gameHaptics = c }
        box.addView(gameHaptics)

        addSlider("Haptic strength", 0, 100, (hapticsBridge.strength * 100).toInt()) {
            hapticsBridge.strength = it / 100f
        }

        val test = Button(this)
        test.text = "Test haptics"
        test.setOnClickListener { hapticsBridge.uiTick(force = true) }
        box.addView(test)

        val dialog = AlertDialog.Builder(this)
            .setTitle("Touch controls")
            .setView(ScrollView(this).apply { addView(box) })
            .setPositiveButton("Close", null)
            .setNeutralButton("Edit layout", null)
            .create()
        dialog.setOnShowListener {
            dialog.getButton(AlertDialog.BUTTON_NEUTRAL).setOnClickListener {
                dialog.dismiss()
                touchControls.visibility = View.VISIBLE
                touchControls.editMode = true
                editBar.visibility = View.VISIBLE
            }
        }
        dialog.show()
    }

    private fun pushTouchGamepad(lx: Float, ly: Float, rx: Float, ry: Float) {
        if (!nativeLoaded) return
        nativeOnInputEvent(
            INPUT_GAMEPAD_STATE, 0, lx, ly, rx, ry,
            touchButtonsMask, touchTriggerL, touchTriggerR
        )
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            holder.surface.setFrameRate(
                120f,
                Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                Surface.CHANGE_FRAME_RATE_ALWAYS
            )
        }
        if (nativeLoaded && driverChosen) {
            val w = surfaceView.width.coerceAtLeast(1280)
            val h = surfaceView.height.coerceAtLeast(720)
            nativeOnSurfaceReady(holder.surface, w, h)
            maybeStartRenderLoop()
        }
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        if (nativeLoaded && driverChosen && holder.surface.isValid && width > 0 && height > 0) {
            nativeOnSurfaceReady(holder.surface, width, height)
        }
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        evt("surfaceDestroyed")
        stopRenderLoop()
    }

    private fun maybeStartRenderLoop() {
        val surface = surfaceView.holder.surface
        if (!driverChosen || !nativeLoaded || !surface.isValid || renderRunning) return

        val width = surfaceView.width.coerceAtLeast(1280)
        val height = surfaceView.height.coerceAtLeast(720)
        renderRunning = true

        renderThread = thread(name = "OutlastRenderThread") {
            hapticsBridge.register()
            val primaryRoot = if (File("/sdcard/Outlast").exists()) "/sdcard/Outlast" else ASSET_ROOT
            nativeInit(surface, primaryRoot, selectedDriverPath, width, height)
            nativeOnSurfaceReady(surface, width, height)
            var lastNs = System.nanoTime()
            var lastHudNs = lastNs
            while (renderRunning) {
                val nowNs = System.nanoTime()
                val dt = (nowNs - lastNs) / 1_000_000_000.0
                lastNs = nowNs
                nativeTickFrame(dt)
                try { Thread.sleep(8) } catch (_: InterruptedException) {}  // idle tick loop: don't burn a CPU core
                if (nowNs - lastHudNs >= 500_000_000L) {
                    lastHudNs = nowNs
                    val telemetry = nativeGetTelemetry()
                    runOnUiThread {
                        if (renderRunning) {
                            statusText.text = telemetry
                        }
                    }
                }
            }
            nativeShutdown()
        }
    }

    private fun stopRenderLoop() {
        renderRunning = false
        renderThread?.join(1500)
        renderThread = null
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (!nativeLoaded) return super.dispatchKeyEvent(event)
        val type = when (event.action) {
            KeyEvent.ACTION_DOWN -> INPUT_KEY_DOWN
            KeyEvent.ACTION_UP -> INPUT_KEY_UP
            else -> return super.dispatchKeyEvent(event)
        }
        nativeOnInputEvent(type, event.keyCode, 0f, 0f, 0f, 0f, 0, 0, 0)
        return true
    }

    override fun onGenericMotionEvent(event: MotionEvent): Boolean {
        if (!nativeLoaded) return super.onGenericMotionEvent(event)
        if ((event.source and InputDevice.SOURCE_MOUSE) != 0) {
            nativeOnInputEvent(INPUT_MOUSE_MOVE, 0, event.x, event.y, 0f, 0f, 0, 0, 0)
            return true
        }
        if ((event.source and InputDevice.SOURCE_JOYSTICK) != 0) {
            val lx = event.getAxisValue(MotionEvent.AXIS_X)
            val ly = -event.getAxisValue(MotionEvent.AXIS_Y)
            val rx = event.getAxisValue(MotionEvent.AXIS_Z)
            val ry = -event.getAxisValue(MotionEvent.AXIS_RZ)
            val lt = (event.getAxisValue(MotionEvent.AXIS_LTRIGGER) * 255f).toInt()
            val rt = (event.getAxisValue(MotionEvent.AXIS_RTRIGGER) * 255f).toInt()
            nativeOnInputEvent(
                INPUT_GAMEPAD_STATE, 0, lx, ly, rx, ry, touchButtonsMask,
                maxOf(lt, touchTriggerL), maxOf(rt, touchTriggerR)
            )
            return true
        }
        return super.onGenericMotionEvent(event)
    }

    override fun onDestroy() {
        evt("onDestroy isFinishing=$isFinishing")
        stopRenderLoop()
        super.onDestroy()
    }
}
