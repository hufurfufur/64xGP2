package com.gp2recomp.android

import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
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

    private var menuOverlay: FrameLayout? = null
    private var raceOverlay: FrameLayout? = null
    private var currentRaceMode: Boolean? = null

    private val uiHandler = Handler(Looper.getMainLooper())
    private val modePollRunnable = object : Runnable {
        override fun run() {
            val inRace = try {
                nativeIsInRaceMode()
            } catch (_: UnsatisfiedLinkError) {
                false
            }
            if (currentRaceMode != inRace) {
                currentRaceMode = inRace
                menuOverlay?.visibility = if (inRace) View.GONE else View.VISIBLE
                raceOverlay?.visibility = if (inRace) View.VISIBLE else View.GONE
            }
            uiHandler.postDelayed(this, 150L)
        }
    }

    external fun nativeSetByoaPath(path: String)
    external fun nativeSetTouchControls(
        steer: Float,
        throttle: Boolean,
        brake: Boolean,
        gearUp: Boolean,
        gearDown: Boolean
    )
    external fun nativeSendKey(ascii: Int, scancode: Int)
    external fun nativeSetKeyState(ascii: Int, scancode: Int, pressed: Boolean)
    external fun nativeIsInRaceMode(): Boolean

    override fun getLibraries(): Array<String> {
        return arrayOf("main")
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableImmersiveFullscreen()
        val byoaPath = intent?.getStringExtra(EXTRA_BYOA_PATH) ?: ""
        if (byoaPath.isNotEmpty()) {
            nativeSetByoaPath(byoaPath)
        }
        addDynamicTouchOverlays()
    }

    override fun onResume() {
        super.onResume()
        enableImmersiveFullscreen()
        uiHandler.removeCallbacks(modePollRunnable)
        uiHandler.post(modePollRunnable)
    }

    override fun onPause() {
        uiHandler.removeCallbacks(modePollRunnable)
        super.onPause()
    }

    override fun onDestroy() {
        uiHandler.removeCallbacks(modePollRunnable)
        super.onDestroy()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            enableImmersiveFullscreen()
        }
    }

    @Suppress("DEPRECATION")
    private fun enableImmersiveFullscreen() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            window.attributes = window.attributes.apply {
                layoutInDisplayCutoutMode =
                    WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            }
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false)
            window.insetsController?.let { controller ->
                controller.hide(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
                controller.systemBarsBehavior =
                    WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        } else {
            window.decorView.systemUiVisibility = (
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                    or View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                    or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    or View.SYSTEM_UI_FLAG_FULLSCREEN
            )
        }
    }

    private fun dp(value: Int): Int {
        return (value * resources.displayMetrics.density).toInt()
    }

    private fun syncControls() {
        val steer = when {
            steerLeft && !steerRight -> -1.0f
            steerRight && !steerLeft -> 1.0f
            else -> 0.0f
        }
        nativeSetTouchControls(steer, throttle, brake, gearUp, gearDown)
    }

    private fun makeBtnBg(pressed: Boolean): GradientDrawable {
        return GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(10).toFloat()
            setColor(
                if (pressed) Color.argb(185, 30, 136, 229)
                else Color.argb(110, 22, 30, 44)
            )
            setStroke(dp(1), Color.argb(140, 190, 210, 235))
        }
    }

    private fun makeOverlayBtn(label: String, onHold: (Boolean) -> Unit): Button {
        return Button(this).apply {
            text = label
            textSize = 13f
            isAllCaps = false
            setPadding(dp(4), dp(2), dp(4), dp(2))
            setTextColor(Color.WHITE)
            background = makeBtnBg(false)
            setOnTouchListener { v, event ->
                when (event.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        v.background = makeBtnBg(true)
                        onHold(true)
                        true
                    }
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                        v.background = makeBtnBg(false)
                        onHold(false)
                        true
                    }
                    else -> false
                }
            }
        }
    }

    private fun addDynamicTouchOverlays() {
        val root = window.decorView.findViewById<ViewGroup>(android.R.id.content) ?: return

        // ============================================================
        // 1) 2D MENU OVERLAY: D-pad (Up/Down/Left/Right) + ENTER / ESC
        // ============================================================
        val menuLayer = FrameLayout(this)

        val dpadBtnSize = dp(52)
        val dpadGap = dp(4)

        val dpadCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL

            // Top: UP
            addView(
                makeOverlayBtn("▲") { pressed -> nativeSetKeyState(0, 0x48, pressed) },
                LinearLayout.LayoutParams(dpadBtnSize, dpadBtnSize).apply { bottomMargin = dpadGap }
            )

            // Middle: LEFT + spacer + RIGHT
            val midRow = LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                addView(
                    makeOverlayBtn("◄") { pressed -> nativeSetKeyState(0, 0x4B, pressed) },
                    LinearLayout.LayoutParams(dpadBtnSize, dpadBtnSize).apply { rightMargin = dpadBtnSize + dpadGap * 2 }
                )
                addView(
                    makeOverlayBtn("►") { pressed -> nativeSetKeyState(0, 0x4D, pressed) },
                    LinearLayout.LayoutParams(dpadBtnSize, dpadBtnSize)
                )
            }
            addView(midRow, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { bottomMargin = dpadGap })

            // Bottom: DOWN
            addView(
                makeOverlayBtn("▼") { pressed -> nativeSetKeyState(0, 0x50, pressed) },
                LinearLayout.LayoutParams(dpadBtnSize, dpadBtnSize)
            )
        }
        menuLayer.addView(
            dpadCol,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.START
            ).apply { setMargins(dp(16), 0, 0, dp(16)) }
        )

        // Menu bottom-right: ESC + ENTER
        val menuActionRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(
                makeOverlayBtn("ESC") { pressed -> nativeSetKeyState(27, 0x01, pressed) },
                LinearLayout.LayoutParams(dp(72), dp(48)).apply { rightMargin = dp(10) }
            )
            addView(
                makeOverlayBtn("ENTER") { pressed -> nativeSetKeyState(13, 0x1C, pressed) },
                LinearLayout.LayoutParams(dp(86), dp(48))
            )
        }
        menuLayer.addView(
            menuActionRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.END
            ).apply { setMargins(0, 0, dp(16), dp(18)) }
        )

        // ============================================================
        // 2) 3D RACE OVERLAY: < STEER / STEER >, GAS / BRAKE, GEAR +/-
        // ============================================================
        val raceLayer = FrameLayout(this).apply {
            visibility = View.GONE
        }

        // Bottom-left: Steering Left / Right
        val steerRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(makeOverlayBtn("< STEER") { pressed ->
                steerLeft = pressed
                syncControls()
                nativeSetKeyState(','.code, 0x33, pressed)
                nativeSetKeyState(0, 0x4B, pressed)
            }, LinearLayout.LayoutParams(dp(92), dp(62)).apply { rightMargin = dp(10) })
            addView(makeOverlayBtn("STEER >") { pressed ->
                steerRight = pressed
                syncControls()
                nativeSetKeyState('.'.code, 0x34, pressed)
                nativeSetKeyState(0, 0x4D, pressed)
            }, LinearLayout.LayoutParams(dp(92), dp(62)))
        }
        raceLayer.addView(
            steerRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.START
            ).apply { setMargins(dp(16), 0, 0, dp(16)) }
        )

        // Bottom-right: Gear - / Gear + and BRAKE / GAS
        val pedalCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            val gearRow = LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(makeOverlayBtn("GEAR -") { pressed ->
                    gearDown = pressed
                    syncControls()
                    nativeSetKeyState('z'.code, 0x2C, brake || gearDown)
                    nativeSetKeyState(' '.code, 0x39, gearUp || gearDown)
                }, LinearLayout.LayoutParams(dp(80), dp(44)).apply { rightMargin = dp(10) })
                addView(makeOverlayBtn("GEAR +") { pressed ->
                    gearUp = pressed
                    syncControls()
                    nativeSetKeyState(' '.code, 0x39, gearUp || gearDown)
                }, LinearLayout.LayoutParams(dp(80), dp(44)))
            }
            val gasBrakeRow = LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(makeOverlayBtn("BRAKE") { pressed ->
                    brake = pressed
                    syncControls()
                    nativeSetKeyState('z'.code, 0x2C, brake || gearDown)
                    nativeSetKeyState(0, 0x50, pressed)
                }, LinearLayout.LayoutParams(dp(80), dp(62)).apply { rightMargin = dp(10) })
                addView(makeOverlayBtn("GAS") { pressed ->
                    throttle = pressed
                    syncControls()
                    nativeSetKeyState('a'.code, 0x1E, pressed)
                    nativeSetKeyState(0, 0x48, pressed)
                }, LinearLayout.LayoutParams(dp(80), dp(62)))
            }
            addView(gearRow, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { bottomMargin = dp(8) })
            addView(gasBrakeRow)
        }
        raceLayer.addView(
            pedalCol,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.END
            ).apply { setMargins(0, 0, dp(16), dp(16)) }
        )

        // Top-right in race: ESC (pause/menu) + ENTER
        val raceMenuRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(
                makeOverlayBtn("ESC") { pressed -> nativeSetKeyState(27, 0x01, pressed) },
                LinearLayout.LayoutParams(dp(64), dp(40)).apply { rightMargin = dp(8) }
            )
            addView(
                makeOverlayBtn("ENTER") { pressed -> nativeSetKeyState(13, 0x1C, pressed) },
                LinearLayout.LayoutParams(dp(74), dp(40))
            )
        }
        raceLayer.addView(
            raceMenuRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP or Gravity.END
            ).apply { setMargins(0, dp(14), dp(14), 0) }
        )

        menuOverlay = menuLayer
        raceOverlay = raceLayer
        currentRaceMode = false

        val fullParams = ViewGroup.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.MATCH_PARENT
        )
        root.addView(menuLayer, fullParams)
        root.addView(raceLayer, fullParams)
    }
}
