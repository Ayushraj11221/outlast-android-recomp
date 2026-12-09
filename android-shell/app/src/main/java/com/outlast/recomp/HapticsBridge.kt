package com.outlast.recomp

import android.content.Context
import android.media.AudioAttributes
import android.os.Build
import android.os.VibrationAttributes
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager

class HapticsBridge(context: Context) {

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

    @Suppress("unused")
    fun onLraPrimitive(primitiveId: Int, scale: Float, usage: Int) {
        val vib = vibrator ?: return
        if (!vib.hasVibrator()) return
        val clamped = scale.coerceIn(0.05f, 1.0f)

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
