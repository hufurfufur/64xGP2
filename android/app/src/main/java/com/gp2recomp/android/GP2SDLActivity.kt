package com.gp2recomp.android

import android.graphics.Color
import android.graphics.Typeface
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
import android.widget.TextView
import org.libsdl.app.SDLActivity

class GP2SDLActivity : SDLActivity() {

    companion object {
        const val EXTRA_BYOA_PATH = "byoa_path"
        const val EXTRA_SHOW_PERF_HUD = "show_perf_hud"
        const val EXTRA_COCKPIT_WHEEL = "cockpit_wheel_overlay"
        const val EXTRA_CAM_INCLUDE_TV = "cam_include_tv"
        private const val MIN_KEY_HOLD_MS = 115L
        // Verified GP2.EXE XT scancodes (tested live, zero F1-F6 driving-aid conflict):
        //   0x4D = Cockpit (Right Arrow), 0x49 = Onboard/T-Cam (Page Up),
        //   0x51 = Chase 3rd-Person (Page Down), 0x4B = Trackside TV (Left Arrow)
        private val CAM_CYCLE_DRIVING = intArrayOf(0x49, 0x49, 0x51, 0x4D)
        private val CAM_CYCLE_ALL = intArrayOf(0x49, 0x49, 0x51, 0x4B, 0x4D)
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
    private var btnCam: Button? = null
    private var btnPause: Button? = null
    private var txtPerfHud: TextView? = null
    private var showPerfHud = true
    private var camIncludeTv = false
    private var camCycleIdx = 0
    private var perfPollTick = 0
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
                    camCycleIdx = 0
                    clearDrivingControls()
                }
                raceOverlay?.visibility = if (inRace) View.VISIBLE else View.GONE
                btnPitToggle?.visibility = if (inRace) View.VISIBLE else View.GONE
                btnCam?.visibility = if (inRace) View.VISIBLE else View.GONE
                btnPause?.visibility = if (inRace) View.VISIBLE else View.GONE
                updateRaceSubOverlay()
            }
            if (showPerfHud && (perfPollTick++ % 3 == 0)) {
                val hudText = try {
                    nativeGetPerfOverlayText()
                } catch (_: UnsatisfiedLinkError) {
                    ""
                }
                if (hudText.isNotEmpty()) {
                    txtPerfHud?.text = hudText
                }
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
    external fun nativeSetCrashLogConfig(primaryPath: String, secondaryPath: String, deviceInfo: String)
    external fun nativeSetTouchControls(
        steer: Float,
        throttle: Boolean,
        brake: Boolean,
        gearUp: Boolean,
        gearDown: Boolean
    )
    external fun nativeSendKey(ascii: Int, scancode: Int)
    external fun nativeSendCameraKey(scancode: Int)
    external fun nativeSetKeyState(ascii: Int, scancode: Int, pressed: Boolean)
    external fun nativeSetCockpitWheelEnabled(enabled: Boolean)
    external fun nativeIsInRaceMode(): Boolean
    external fun nativeGetPerfOverlayText(): String

    override fun getLibraries(): Array<String> {
        return arrayOf("main")
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        CrashLogger.installJavaHandler(this) {
            "activity=GP2SDLActivity inRace=${currentRaceMode == true} pitMenu=$pitMenuMode"
        }
        super.onCreate(savedInstanceState)
        enableImmersiveFullscreen()
        try {
            val primary = CrashLogger.getPrimaryCrashFile(this).apply { parentFile?.mkdirs() }.absolutePath
            val secondary = CrashLogger.getSecondaryCrashFile().absolutePath
            nativeSetCrashLogConfig(primary, secondary, CrashLogger.getDeviceInfo())
        } catch (_: UnsatisfiedLinkError) {
        }
        val byoaPath = intent?.getStringExtra(EXTRA_BYOA_PATH) ?: ""
        showPerfHud = intent?.getBooleanExtra(EXTRA_SHOW_PERF_HUD, true) ?: true
        val cockpitWheelEnabled = intent?.getBooleanExtra(EXTRA_COCKPIT_WHEEL, false) ?: false
        camIncludeTv = intent?.getBooleanExtra(EXTRA_CAM_INCLUDE_TV, false) ?: false
        camCycleIdx = 0
        try {
            nativeSetCockpitWheelEnabled(cockpitWheelEnabled)
        } catch (_: UnsatisfiedLinkError) {
        }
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
        clearDrivingControls()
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

    private fun makeBtnBg(pressed: Boolean, accentColor: Int? = null): GradientDrawable {
        return GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(10).toFloat()
            setColor(
                when {
                    pressed -> Color.argb(200, 30, 136, 229)
                    accentColor != null -> accentColor
                    else -> Color.argb(120, 22, 30, 44)
                }
            )
            setStroke(dp(1), Color.argb(160, 195, 215, 240))
        }
    }

    // Continuous-hold button for driving pedals/steering (consumes ACTION_MOVE so multi-touch never leaks to SDL)
    private fun makeOverlayBtn(
        label: String,
        textSp: Float = 13f,
        accentColor: Int? = null,
        onHold: (Boolean) -> Unit
    ): Button {
        return Button(this).apply {
            text = label
            textSize = textSp
            isAllCaps = false
            setPadding(dp(4), dp(2), dp(4), dp(2))
            setTextColor(Color.WHITE)
            background = makeBtnBg(false, accentColor)
            setOnTouchListener { v, event ->
                when (event.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        v.background = makeBtnBg(true, accentColor)
                        onHold(true)
                        true
                    }
                    MotionEvent.ACTION_MOVE -> true
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                        v.background = makeBtnBg(false, accentColor)
                        onHold(false)
                        true
                    }
                    else -> false
                }
            }
        }
    }

    // Menu/Pit key button enforcing >= 115ms hold (matching C++ HALDosDpmi minimum hold so GP2's ~16Hz poll
    // never drops quick taps on D-Pad, ENTER, or BACK/ESC)
    private fun makeTimedKeyBtn(
        label: String,
        ascii: Int,
        scancode: Int,
        textSp: Float = 14f,
        accentColor: Int? = null
    ): Button {
        var pressTimestampMs = 0L
        var pendingRelease: Runnable? = null
        return Button(this).apply {
            text = label
            textSize = textSp
            isAllCaps = false
            setPadding(dp(6), dp(2), dp(6), dp(2))
            setTextColor(Color.WHITE)
            background = makeBtnBg(false, accentColor)
            setOnTouchListener { v, event ->
                when (event.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        pendingRelease?.let { uiHandler.removeCallbacks(it) }
                        pendingRelease = null
                        pressTimestampMs = android.os.SystemClock.uptimeMillis()
                        v.background = makeBtnBg(true, accentColor)
                        nativeSetKeyState(ascii, scancode, true)
                        true
                    }
                    MotionEvent.ACTION_MOVE -> true
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                        val elapsed = android.os.SystemClock.uptimeMillis() - pressTimestampMs
                        val delay = (MIN_KEY_HOLD_MS - elapsed).coerceAtLeast(0L)
                        val rel = Runnable {
                            v.background = makeBtnBg(false, accentColor)
                            nativeSetKeyState(0, scancode, false)
                            pendingRelease = null
                        }
                        pendingRelease = rel
                        if (delay > 0L) {
                            uiHandler.postDelayed(rel, delay)
                        } else {
                            rel.run()
                        }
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
        // 1) TOP BAR:
        //    - Top-left: compact non-interactive diagnostic pill (FPS | GL/CPU | C<core> | <ms>ms)
        //    - 2D Main Menu: ONLY top-right ESC + ENTER (no D-Pad; 1:1 touch mouse intact)
        //    - 3D Race / Practice: Top-center PIT / MENU toggle + top-right PAUSE + ESC + ENTER
        // ============================================================
        val topActionLayer = FrameLayout(this)

        val perfLabel = TextView(this).apply {
            text = "-- FPS | INIT"
            textSize = 10f
            typeface = Typeface.MONOSPACE
            setTextColor(Color.argb(230, 224, 247, 250))
            setPadding(dp(7), dp(3), dp(7), dp(3))
            isClickable = false
            isFocusable = false
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                cornerRadius = dp(6).toFloat()
                setColor(Color.argb(135, 11, 16, 24))
            }
            visibility = if (showPerfHud) View.VISIBLE else View.GONE
        }
        txtPerfHud = perfLabel
        topActionLayer.addView(
            perfLabel,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP or Gravity.START
            ).apply { setMargins(dp(10), dp(10), 0, 0) }
        )

        // Top-center PIT / MENU toggle button (visible ONLY in 3D Race / Practice)
        val pitBtn = Button(this).apply {
            text = "PIT / MENU"
            textSize = 13f
            isAllCaps = false
            setPadding(dp(12), dp(4), dp(12), dp(4))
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
        topActionLayer.addView(
            pitBtn,
            FrameLayout.LayoutParams(dp(116), dp(40), Gravity.TOP or Gravity.CENTER_HORIZONTAL)
                .apply { topMargin = dp(12) }
        )

        // Top-right HUD:
        //   - 2D Main Menu: ONLY ESC + ENTER (sade ana menü korunur)
        //   - 3D Race / Practice: CAM (115ms raw camera cycle) + PAUSE (P / 0x19) + ESC + ENTER
        val camBtn = Button(this).apply {
            text = "CAM"
            textSize = 12f
            isAllCaps = false
            setPadding(dp(6), dp(2), dp(6), dp(2))
            setTextColor(Color.WHITE)
            background = makeBtnBg(false)
            visibility = View.GONE
            setOnTouchListener { v, event ->
                when (event.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        v.background = makeBtnBg(true)
                        val seq = if (camIncludeTv) CAM_CYCLE_ALL else CAM_CYCLE_DRIVING
                        val sc = seq[camCycleIdx % seq.size]
                        camCycleIdx = (camCycleIdx + 1) % seq.size
                        try {
                            nativeSendCameraKey(sc)
                        } catch (_: UnsatisfiedLinkError) {
                        }
                        true
                    }
                    MotionEvent.ACTION_MOVE -> true
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                        v.background = makeBtnBg(false)
                        true
                    }
                    else -> false
                }
            }
        }
        btnCam = camBtn

        val pauseBtn = makeTimedKeyBtn("PAUSE", 'p'.code, 0x19, 12f).apply {
            visibility = View.GONE
        }
        btnPause = pauseBtn
        val topActionRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(
                camBtn,
                LinearLayout.LayoutParams(dp(56), dp(40)).apply { rightMargin = dp(8) }
            )
            addView(
                pauseBtn,
                LinearLayout.LayoutParams(dp(68), dp(40)).apply { rightMargin = dp(8) }
            )
            addView(
                makeTimedKeyBtn("ESC", 27, 0x01, 13f),
                LinearLayout.LayoutParams(dp(64), dp(40)).apply { rightMargin = dp(8) }
            )
            addView(
                makeTimedKeyBtn("ENTER", 13, 0x1C, 13f),
                LinearLayout.LayoutParams(dp(74), dp(40))
            )
        }
        topActionLayer.addView(
            topActionRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP or Gravity.END
            ).apply { setMargins(0, dp(12), dp(14), 0) }
        )

        // ============================================================
        // 2) 3D RACE / PRACTICE OVERLAY (auto-shown only during 3D mode):
        //    2a) Driving Layer: < STEER / STEER >, GAS / BRAKE, GEAR - / GEAR +
        //    2b) PIT / MENU Layer (toggled via top PIT / MENU button):
        //        Left: D-Pad (▲, ▼, ◄, ►) | Right: large ENTER + BACK (ESC)
        // ============================================================
        val raceLayer = FrameLayout(this).apply {
            visibility = View.GONE
        }

        // --- 2a) DRIVING CONTROLS ---
        val driveLayer = FrameLayout(this)

        // Bottom-left: Continuous Steering Left / Right (',' / '.' + Gameport X, zero arrow conflict)
        val steerRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(makeOverlayBtn("< STEER") { pressed ->
                steerLeft = pressed
                syncControls()
            }, LinearLayout.LayoutParams(dp(96), dp(66)).apply { rightMargin = dp(10) })
            addView(makeOverlayBtn("STEER >") { pressed ->
                steerRight = pressed
                syncControls()
            }, LinearLayout.LayoutParams(dp(96), dp(66)))
        }
        driveLayer.addView(
            steerRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.START
            ).apply { setMargins(dp(16), 0, 0, dp(16)) }
        )

        // Bottom-right: GEAR - / GEAR + and BRAKE / GAS (isolated from menu/pit latches)
        val pedalCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            val gearRow = LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(makeOverlayBtn("GEAR -") { pressed ->
                    gearDown = pressed
                    syncControls()
                }, LinearLayout.LayoutParams(dp(84), dp(48)).apply { rightMargin = dp(10) })
                addView(makeOverlayBtn("GEAR +") { pressed ->
                    gearUp = pressed
                    syncControls()
                }, LinearLayout.LayoutParams(dp(84), dp(48)))
            }
            val gasBrakeRow = LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(makeOverlayBtn("BRAKE") { pressed ->
                    brake = pressed
                    syncControls()
                }, LinearLayout.LayoutParams(dp(84), dp(66)).apply { rightMargin = dp(10) })
                addView(makeOverlayBtn("GAS") { pressed ->
                    throttle = pressed
                    syncControls()
                }, LinearLayout.LayoutParams(dp(84), dp(66)))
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

        // --- 2b) PIT / MENU D-PAD + LARGE ENTER / BACK (ESC) OVERLAY ---
        val pitLayer = FrameLayout(this).apply {
            visibility = View.GONE
        }
        val dpadSize = dp(58)
        val dpadGap = dp(5)
        val dpadCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
            addView(
                makeTimedKeyBtn("▲", 0, 0x48, 18f),
                LinearLayout.LayoutParams(dpadSize, dpadSize).apply { bottomMargin = dpadGap }
            )
            val midRow = LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                addView(
                    makeTimedKeyBtn("◄", 0, 0x4B, 18f),
                    LinearLayout.LayoutParams(dpadSize, dpadSize).apply { rightMargin = dpadSize + dpadGap * 2 }
                )
                addView(
                    makeTimedKeyBtn("►", 0, 0x4D, 18f),
                    LinearLayout.LayoutParams(dpadSize, dpadSize)
                )
            }
            addView(midRow, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { bottomMargin = dpadGap })
            addView(
                makeTimedKeyBtn("▼", 0, 0x50, 18f),
                LinearLayout.LayoutParams(dpadSize, dpadSize)
            )
        }
        pitLayer.addView(
            dpadCol,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.START
            ).apply { setMargins(dp(18), 0, 0, dp(18)) }
        )

        // Right side: large, unmistakable BACK (ESC) and ENTER buttons (stays open until PIT / MENU toggled again)
        val pitActionRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(
                makeTimedKeyBtn("BACK\n(ESC)", 27, 0x01, 14f, Color.argb(145, 130, 36, 36)),
                LinearLayout.LayoutParams(dp(96), dp(68)).apply { rightMargin = dp(12) }
            )
            addView(
                makeTimedKeyBtn("ENTER", 13, 0x1C, 16f, Color.argb(150, 32, 118, 62)),
                LinearLayout.LayoutParams(dp(110), dp(68))
            )
        }
        pitLayer.addView(
            pitActionRow,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.END
            ).apply { setMargins(0, 0, dp(18), dp(22)) }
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
