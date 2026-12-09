package com.outlast.recomp

import android.app.AlertDialog
import android.content.Intent
import android.graphics.Color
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
    private lateinit var touchOverlay: FrameLayout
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

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        request120HzDisplayMode()
        ensureStorageAccess()

        hapticsBridge = HapticsBridge(this)

        val root = FrameLayout(this)
        surfaceView = SurfaceView(this)
        surfaceView.holder.addCallback(this)
        root.addView(surfaceView)

        touchOverlay = buildTouchOverlay()
        root.addView(touchOverlay)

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

        val toggleBtn = Button(this).apply {
            text = "Touch"
            textSize = 11f
            alpha = 0.65f
            setOnClickListener {
                touchOverlay.visibility =
                    if (touchOverlay.visibility == View.VISIBLE) View.GONE else View.VISIBLE
            }
        }
        val toggleLp = FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.TOP or Gravity.END
        ).apply { setMargins(0, 24, 24, 0) }
        root.addView(toggleBtn, toggleLp)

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

    private fun buildTouchOverlay(): FrameLayout {
        val overlay = FrameLayout(this)

        val dpadRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
        }
        val actionRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
        }

        fun makePadBtn(label: String, mask: Int): Button = Button(this).apply {
            text = label
            alpha = 0.55f
            setBackgroundColor(Color.DKGRAY)
            setTextColor(Color.WHITE)
            setOnTouchListener { _, ev ->
                when (ev.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        touchButtonsMask = touchButtonsMask or mask
                        pushTouchGamepad()
                    }
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                        touchButtonsMask = touchButtonsMask and mask.inv()
                        pushTouchGamepad()
                    }
                }
                true
            }
        }

        dpadRow.addView(makePadBtn("L", 0x0004))
        dpadRow.addView(makePadBtn("FWD", 0x0001))
        dpadRow.addView(makePadBtn("R", 0x0008))
        overlay.addView(
            dpadRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.START
            ).apply { setMargins(32, 0, 0, 32) }
        )

        actionRow.addView(makePadBtn("NV", 0x4000))      // XINPUT_GAMEPAD_X (Night Vision)
        actionRow.addView(makePadBtn("USE", 0x1000))     // XINPUT_GAMEPAD_A (Interact)
        actionRow.addView(makePadBtn("RUN", 0x0040))     // XINPUT_GAMEPAD_LEFT_THUMB (Sprint)
        overlay.addView(
            actionRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.END
            ).apply { setMargins(0, 0, 32, 32) }
        )

        return overlay
    }

    private fun pushTouchGamepad() {
        if (!nativeLoaded) return
        nativeOnInputEvent(INPUT_GAMEPAD_STATE, 0, 0f, 0f, 0f, 0f, touchButtonsMask, 0, 0)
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
            nativeOnInputEvent(INPUT_GAMEPAD_STATE, 0, lx, ly, rx, ry, touchButtonsMask, lt, rt)
            return true
        }
        return super.onGenericMotionEvent(event)
    }

    override fun onDestroy() {
        stopRenderLoop()
        super.onDestroy()
    }
}
