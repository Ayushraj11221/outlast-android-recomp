package com.outlast.recomp

import android.content.Context
import android.media.AudioAttributes
import android.os.Build
import android.os.VibrationAttributes
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager

class HapticsBridge(context: Context) {

    private val prefs = context.getSharedPreferences("touch_prefs", Context.MODE_PRIVATE)

    /** Short tick when an on-screen button is pressed. */
    var buttonHaptics: Boolean
        get() = prefs.getBoolean("haptic_buttons", true)
        set(v) { prefs.edit().putBoolean("haptic_buttons", v).apply() }

    /** Rumble the game itself asks for (damage, impacts). */
    var gameHaptics: Boolean
        get() = prefs.getBoolean("haptic_game", true)
        set(v) { prefs.edit().putBoolean("haptic_game", v).apply() }

    /** 0..1, applies to both. */
    var strength: Float
        get() = prefs.getFloat("haptic_strength", 0.8f)
        set(v) { prefs.edit().putFloat("haptic_strength", v.coerceIn(0f, 1f)).apply() }


    private val vibrator: Vibrator? = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
        val vm = context.getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as? VibratorManager
        vm?.defaultVibrator
    } else {
        @Suppress("DEPRECATION")
        context.getSystemService(Context.VIBRATOR_SERVICE) as? Vibrator
    }

    private external fun nativeRegisterBridge()

    fun register() {
        nativeRegisterBridge()
    }

    /** Light tick for UI button presses; also used by the "Test haptics" button. */
    fun uiTick(force: Boolean = false) {
        if (!force && !buttonHaptics) return
        val vib = vibrator ?: return
        if (!vib.hasVibrator()) return
        val level = strength.coerceIn(0.05f, 1f)
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R &&
                vib.areAllPrimitivesSupported(VibrationEffect.Composition.PRIMITIVE_TICK)
            ) {
                vib.vibrate(
                    VibrationEffect.startComposition()
                        .addPrimitive(VibrationEffect.Composition.PRIMITIVE_TICK, level)
                        .compose()
                )
            } else {
                vib.vibrate(VibrationEffect.createOneShot(10L, (level * 255f).toInt().coerceIn(1, 255)))
            }
        } catch (_: Exception) {
            // Some devices reject effects at odd moments; a missed tick is harmless.
        }
    }

    @Suppress("unused")
    fun onLraPrimitive(primitiveId: Int, scale: Float, usage: Int) {
        if (!gameHaptics) return
        val vib = vibrator ?: return
        if (!vib.hasVibrator()) return
        val clamped = (scale * strength).coerceIn(0.05f, 1.0f)

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val mappedPrimitive = when (primitiveId) {
                1 -> VibrationEffect.Composition.PRIMITIVE_CLICK
                2 -> VibrationEffect.Composition.PRIMITIVE_TICK
                7 -> VibrationEffect.Composition.PRIMITIVE_LOW_TICK
                8 -> VibrationEffect.Composition.PRIMITIVE_THUD
                else -> VibrationEffect.Composition.PRIMITIVE_TICK
            }
            if (vib.areAllPrimitivesSupported(mappedPrimitive)) {
                val effect = VibrationEffect.startComposition()
                    .addPrimitive(mappedPrimitive, clamped)
                    .compose()
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    val attrs = VibrationAttributes.Builder()
                        .setUsage(
                            if (usage > 0) usage else AudioAttributes.USAGE_GAME
                        )
                        .build()
                    vib.vibrate(effect, attrs)
                } else {
                    vib.vibrate(effect)
                }
                return
            }
        }

        val amp = (clamped * 255f).toInt().coerceIn(1, 255)
        vib.vibrate(VibrationEffect.createOneShot(18L, amp))
    }
}
