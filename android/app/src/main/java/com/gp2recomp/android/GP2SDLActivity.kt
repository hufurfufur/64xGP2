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

    private var raceOverlay: FrameLayout? = null
    private var drivingControlsLayer: FrameLayout? = null
    private var pitDpadLayer: FrameLayout? = null
    private var btnPitToggle: Button? = null
    private var currentRaceMode: Boolean? = null
    private var pitMenuMode = false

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
                if (!inRace) {
                    pitMenuMode = false
                    clearDrivingControls()
                }
                raceOverlay?.visibility = if (inRace) View.VISIBLE else View.GONE
                btnPitToggle?.visibility = if (inRace) View.VISIBLE else View.GONE
                updateRaceSubOverlay()
            }
            uiHandler.postDelayed(this, 150L)
        }
    }

    private fun clearDrivingControls() {
        steerLeft = false
        steerRight = false
        throttle = false
        brake = false
        gearUp = false
        gearDown = false
        syncControls()
    }

    private fun updateRaceSubOverlay() {
        val showDpad = (currentRaceMode == true) && pitMenuMode
        drivingControlsLayer?.visibility = if (showDpad) View.GONE else View.VISIBLE
        pitDpadLayer?.visibility = if (showDpad) View.VISIBLE else View.GONE
        btnPitToggle?.text = if (pitMenuMode) "DRIVE" else "PIT / MENU"
        btnPitToggle?.background = makeBtnBg(pitMenuMode)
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
        // 1) TOP-RIGHT BAR:
        //    - 2D Menu: ESC + ENTER (no D-pad; 1:1 touch mouse has full screen)
        //    - 3D Race: PIT / MENU toggle + ESC + ENTER
        // ============================================================
        val topActionLayer = FrameLayout(this)
        val topActionRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL

            val pitBtn = Button(context).apply {
                text = "PIT / MENU"
                textSize = 12f
                isAllCaps = false
                setPadding(dp(8), dp(2), dp(8), dp(2))
                setTextColor(Color.WHITE)
                background = makeBtnBg(false)
                visibility = View.GONE
                setOnClickListener {
                    pitMenuMode = !pitMenuMode
                    if (pitMenuMode) clearDrivingControls()
                    updateRaceSubOverlay()
                }
            }
            btnPitToggle = pitBtn
            addView(
                pitBtn,
                LinearLayout.LayoutParams(dp(96), dp(40)).apply { rightMargin = dp(8) }
            )

            addView(
                makeOverlayBtn("ESC") { pressed -> nativeSetKeyState(27, 0x01, pressed) },
                LinearLayout.LayoutParams(dp(64), dp(40)).apply { rightMargin = dp(8) }
            )
            addView(
                makeOverlayBtn("ENTER") { pressed -> nativeSetKeyState(13, 0x1C, pressed) },
                LinearLayout.LayoutParams(dp(74), dp(40))
            )
        }
        topActionLayer.addView(
            topActionRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP or Gravity.END
            ).apply { setMargins(0, dp(14), dp(14), 0) }
        )

        // ============================================================
        // 2) 3D RACE OVERLAY (auto-shown only during 3D race):
        //    2a) Driving Layer: < STEER / STEER >, GAS / BRAKE, GEAR - / GEAR +
        //    2b) Pit/Garage D-Pad Layer (toggled via PIT / MENU button)
        // ============================================================
        val raceLayer = FrameLayout(this).apply {
            visibility = View.GONE
        }

        // --- 2a) DRIVING CONTROLS ---
        val driveLayer = FrameLayout(this)

        // Bottom-left: Steering Left / Right (pure ',' / '.' + analog X via syncControls, zero arrow collision)
        val steerRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(makeOverlayBtn("< STEER") { pressed ->
                steerLeft = pressed
                syncControls()
            }, LinearLayout.LayoutParams(dp(94), dp(64)).apply { rightMargin = dp(10) })
            addView(makeOverlayBtn("STEER >") { pressed ->
                steerRight = pressed
                syncControls()
            }, LinearLayout.LayoutParams(dp(94), dp(64)))
        }
        driveLayer.addView(
            steerRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.START
            ).apply { setMargins(dp(16), 0, 0, dp(16)) }
        )

        // Bottom-right: Gear - / Gear + and BRAKE / GAS (isolated from menu/pit confirm latch)
        val pedalCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            val gearRow = LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(makeOverlayBtn("GEAR -") { pressed ->
                    gearDown = pressed
                    syncControls()
                }, LinearLayout.LayoutParams(dp(82), dp(46)).apply { rightMargin = dp(10) })
                addView(makeOverlayBtn("GEAR +") { pressed ->
                    gearUp = pressed
                    syncControls()
                }, LinearLayout.LayoutParams(dp(82), dp(46)))
            }
            val gasBrakeRow = LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(makeOverlayBtn("BRAKE") { pressed ->
                    brake = pressed
                    syncControls()
                }, LinearLayout.LayoutParams(dp(82), dp(64)).apply { rightMargin = dp(10) })
                addView(makeOverlayBtn("GAS") { pressed ->
                    throttle = pressed
                    syncControls()
                }, LinearLayout.LayoutParams(dp(82), dp(64)))
            }
            addView(gearRow, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { bottomMargin = dp(8) })
            addView(gasBrakeRow)
        }
        driveLayer.addView(
            pedalCol,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.END
            ).apply { setMargins(0, 0, dp(16), dp(16)) }
        )

        // --- 2b) PIT / GARAGE MENU D-PAD OVERLAY ---
        val pitLayer = FrameLayout(this).apply {
            visibility = View.GONE
        }
        val dpadSize = dp(52)
        val dpadGap = dp(4)
        val dpadCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
            addView(
                makeOverlayBtn("▲") { pressed ->
                    nativeSetKeyState(0, 0x48, pressed)
                    nativeSetKeyState('a'.code, 0x1E, pressed)
                },
                LinearLayout.LayoutParams(dpadSize, dpadSize).apply { bottomMargin = dpadGap }
            )
            val midRow = LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                addView(
                    makeOverlayBtn("◄") { pressed ->
                        nativeSetKeyState(0, 0x4B, pressed)
                        nativeSetKeyState(','.code, 0x33, pressed)
                    },
                    LinearLayout.LayoutParams(dpadSize, dpadSize).apply { rightMargin = dpadSize + dpadGap * 2 }
                )
                addView(
                    makeOverlayBtn("►") { pressed ->
                        nativeSetKeyState(0, 0x4D, pressed)
                        nativeSetKeyState('.'.code, 0x34, pressed)
                    },
                    LinearLayout.LayoutParams(dpadSize, dpadSize)
                )
            }
            addView(midRow, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { bottomMargin = dpadGap })
            addView(
                makeOverlayBtn("▼") { pressed ->
                    nativeSetKeyState(0, 0x50, pressed)
                    nativeSetKeyState('z'.code, 0x2C, pressed)
                },
                LinearLayout.LayoutParams(dpadSize, dpadSize)
            )
        }
        pitLayer.addView(
            dpadCol,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.START
            ).apply { setMargins(dp(16), 0, 0, dp(16)) }
        )

        val pitActionRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(
                makeOverlayBtn("ESC") { pressed ->
                    nativeSetKeyState(27, 0x01, pressed)
                    if (!pressed && pitMenuMode) {
                        pitMenuMode = false
                        updateRaceSubOverlay()
                    }
                },
                LinearLayout.LayoutParams(dp(74), dp(52)).apply { rightMargin = dp(10) }
            )
            addView(
                makeOverlayBtn("ENTER") { pressed ->
                    nativeSetKeyState(13, 0x1C, pressed)
                    if (!pressed && pitMenuMode) {
                        uiHandler.postDelayed({
                            if (pitMenuMode) {
                                pitMenuMode = false
                                updateRaceSubOverlay()
                            }
                        }, 250L)
                    }
                },
                LinearLayout.LayoutParams(dp(92), dp(52))
            )
        }
        pitLayer.addView(
            pitActionRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.END
            ).apply { setMargins(0, 0, dp(16), dp(20)) }
        )

        val fullParams = ViewGroup.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.MATCH_PARENT
        )
        raceLayer.addView(driveLayer, fullParams)
        raceLayer.addView(pitLayer, fullParams)

        raceOverlay = raceLayer
        drivingControlsLayer = driveLayer
        pitDpadLayer = pitLayer
        currentRaceMode = false
        pitMenuMode = false

        root.addView(raceLayer, fullParams)
        root.addView(topActionLayer, fullParams)
    }
}
