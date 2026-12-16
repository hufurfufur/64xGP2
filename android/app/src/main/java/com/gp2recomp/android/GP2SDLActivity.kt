package com.gp2recomp.android

import android.graphics.Color
import android.os.Bundle
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.widget.Button
import android.widget.FrameLayout
import android.widget.LinearLayout
import org.libsdl.app.SDLActivity

class GP2SDLActivity : SDLActivity() {

    companion object {
        const val EXTRA_BYOA_PATH = "byoa_path"
    }

    private var steerLeft = false
    private var steerRight = false
    private var throttle = false
    private var brake = false
    private var gearUp = false
    private var gearDown = false

    external fun nativeSetByoaPath(path: String)
    external fun nativeSetTouchControls(
        steer: Float,
        throttle: Boolean,
        brake: Boolean,
        gearUp: Boolean,
        gearDown: Boolean
    )
    external fun nativeSendKey(ascii: Int, scancode: Int)

    override fun getLibraries(): Array<String> {
        return arrayOf("main")
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val byoaPath = intent?.getStringExtra(EXTRA_BYOA_PATH) ?: ""
        if (byoaPath.isNotEmpty()) {
            nativeSetByoaPath(byoaPath)
        }
        addTouchRacingOverlay()
    }

    private fun syncControls() {
        val steer = when {
            steerLeft && !steerRight -> -1.0f
            steerRight && !steerLeft -> 1.0f
            else -> 0.0f
        }
        nativeSetTouchControls(steer, throttle, brake, gearUp, gearDown)
    }

    private fun makeOverlayBtn(label: String, onHold: (Boolean) -> Unit): Button {
        return Button(this).apply {
            text = label
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.argb(110, 30, 40, 55))
            setOnTouchListener { v, event ->
                when (event.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        v.setBackgroundColor(Color.argb(180, 30, 136, 229))
                        onHold(true)
                        true
                    }
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                        v.setBackgroundColor(Color.argb(110, 30, 40, 55))
                        onHold(false)
                        true
                    }
                    else -> false
                }
            }
        }
    }

    private fun addTouchRacingOverlay() {
        val root = window.decorView.findViewById<ViewGroup>(android.R.id.content) ?: return
        val overlay = FrameLayout(this)

        // Bottom-left: Steering Left / Right
        val steerRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(makeOverlayBtn("< STEER") { pressed ->
                steerLeft = pressed
                syncControls()
                if (pressed) nativeSendKey(0, 0x4B)
            }, LinearLayout.LayoutParams(220, 140).apply { rightMargin = 16 })
            addView(makeOverlayBtn("STEER >") { pressed ->
                steerRight = pressed
                syncControls()
                if (pressed) nativeSendKey(0, 0x4D)
            }, LinearLayout.LayoutParams(220, 140))
        }
        overlay.addView(
            steerRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.START
            ).apply { setMargins(28, 0, 0, 28) }
        )

        // Bottom-right: Gear Up/Down + Brake + Gas
        val pedalCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            val gearRow = LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(makeOverlayBtn("GEAR -") { pressed ->
                    gearDown = pressed
                    syncControls()
                    if (pressed) nativeSendKey('z'.code, 0x2C)
                }, LinearLayout.LayoutParams(180, 100).apply { rightMargin = 14 })
                addView(makeOverlayBtn("GEAR +") { pressed ->
                    gearUp = pressed
                    syncControls()
                    if (pressed) nativeSendKey('a'.code, 0x1E)
                }, LinearLayout.LayoutParams(180, 100))
            }
            val gasBrakeRow = LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(makeOverlayBtn("BRAKE") { pressed ->
                    brake = pressed
                    syncControls()
                    if (pressed) nativeSendKey(0, 0x50)
                }, LinearLayout.LayoutParams(180, 140).apply { rightMargin = 14 })
                addView(makeOverlayBtn("GAS") { pressed ->
                    throttle = pressed
                    syncControls()
                    if (pressed) nativeSendKey(0, 0x48)
                }, LinearLayout.LayoutParams(180, 140))
            }
            addView(gearRow, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { bottomMargin = 12 })
            addView(gasBrakeRow)
        }
        overlay.addView(
            pedalCol,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.END
            ).apply { setMargins(0, 0, 28, 28) }
        )

        // Top-right: Menu (ESC) / Select (ENTER)
        val menuRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(makeOverlayBtn("ESC") { pressed ->
                if (pressed) nativeSendKey(27, 0x01)
            }, LinearLayout.LayoutParams(140, 90).apply { rightMargin = 12 })
            addView(makeOverlayBtn("ENTER") { pressed ->
                if (pressed) nativeSendKey(13, 0x1C)
            }, LinearLayout.LayoutParams(160, 90))
        }
        overlay.addView(
            menuRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP or Gravity.END
            ).apply { setMargins(0, 24, 24, 0) }
        )

        root.addView(
            overlay,
            ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        )
    }
}
