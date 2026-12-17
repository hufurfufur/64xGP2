package com.gp2recomp.android

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.res.Configuration
import android.net.Uri
import android.os.Bundle
import android.view.View
import android.widget.Button
import android.widget.CheckBox
import android.widget.LinearLayout
import android.widget.RadioButton
import android.widget.RadioGroup
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import java.util.Locale
import kotlin.concurrent.thread

class LauncherActivity : AppCompatActivity() {

    companion object {
        private const val PREFS_NAME = "gp2_prefs"
        private const val KEY_SHOW_PERF_HUD = "show_perf_hud"
        private const val KEY_COCKPIT_WHEEL = "cockpit_wheel_overlay"
        private const val KEY_CAM_INCLUDE_TV = "cam_include_tv"
        private const val KEY_APP_LANG = "app_lang"
    }

    private lateinit var txtStatus: TextView
    private lateinit var btnSelectFolder: Button
    private lateinit var btnLaunchGame: Button
    private lateinit var btnLangToggle: Button
    private lateinit var chkPerfHud: CheckBox
    private lateinit var chkCockpitWheel: CheckBox
    private lateinit var rgCamCycle: RadioGroup
    private lateinit var rbCamDriving: RadioButton
    private lateinit var rbCamAll: RadioButton
    private lateinit var crashLogBar: LinearLayout
    private lateinit var btnShareCrashLog: Button
    private lateinit var btnClearCrashLog: Button
    private var verifiedByoaPath: String = ""
    private var currentLang: String = "en"

    override fun attachBaseContext(newBase: Context) {
        val prefs = newBase.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val saved = prefs.getString(KEY_APP_LANG, null)
        val lang = if (saved == "tr" || saved == "en") {
            saved
        } else {
            val sysLang = Locale.getDefault().language.lowercase(Locale.US)
            if (sysLang == "tr") "tr" else "en"
        }
        currentLang = lang
        val locale = Locale(lang)
        val cfg = Configuration(newBase.resources.configuration)
        cfg.setLocale(locale)
        super.attachBaseContext(newBase.createConfigurationContext(cfg))
    }

    private val openTreeLauncher = registerForActivityResult(
        ActivityResultContracts.OpenDocumentTree()
    ) { uri: Uri? ->
        if (uri == null) return@registerForActivityResult
        try {
            contentResolver.takePersistableUriPermission(
                uri,
                Intent.FLAG_GRANT_READ_URI_PERMISSION
            )
        } catch (_: SecurityException) {
        }

        btnSelectFolder.isEnabled = false
        btnLaunchGame.isEnabled = false
        txtStatus.text = getString(R.string.status_scanning)

        thread {
            val result = SafAssetCopier.syncTreeToInternal(this, uri) { msg ->
                runOnUiThread { txtStatus.text = msg }
            }
            runOnUiThread {
                btnSelectFolder.isEnabled = true
                txtStatus.text = result.report
                if (result.valid) {
                    verifiedByoaPath = result.localPath
                    btnLaunchGame.isEnabled = true
                }
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        CrashLogger.installJavaHandler(this) { "activity=LauncherActivity" }
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_launcher)

        txtStatus = findViewById(R.id.txtStatus)
        btnSelectFolder = findViewById(R.id.btnSelectFolder)
        btnLaunchGame = findViewById(R.id.btnLaunchGame)
        btnLangToggle = findViewById(R.id.btnLangToggle)
        chkPerfHud = findViewById(R.id.chkPerfHud)
        chkCockpitWheel = findViewById(R.id.chkCockpitWheel)
        rgCamCycle = findViewById(R.id.rgCamCycle)
        rbCamDriving = findViewById(R.id.rbCamDriving)
        rbCamAll = findViewById(R.id.rbCamAll)
        crashLogBar = findViewById(R.id.crashLogBar)
        btnShareCrashLog = findViewById(R.id.btnShareCrashLog)
        btnClearCrashLog = findViewById(R.id.btnClearCrashLog)

        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        if (!prefs.contains(KEY_APP_LANG)) {
            prefs.edit().putString(KEY_APP_LANG, currentLang).apply()
        }
        btnLangToggle.text = if (currentLang == "tr") "TR · EN" else "EN · TR"
        btnLangToggle.setOnClickListener {
            val nextLang = if (currentLang == "tr") "en" else "tr"
            prefs.edit().putString(KEY_APP_LANG, nextLang).apply()
            recreate()
        }

        chkPerfHud.isChecked = prefs.getBoolean(KEY_SHOW_PERF_HUD, true)
        chkPerfHud.setOnCheckedChangeListener { _, isChecked ->
            prefs.edit().putBoolean(KEY_SHOW_PERF_HUD, isChecked).apply()
        }
        chkCockpitWheel.isChecked = prefs.getBoolean(KEY_COCKPIT_WHEEL, false)
        chkCockpitWheel.setOnCheckedChangeListener { _, isChecked ->
            prefs.edit().putBoolean(KEY_COCKPIT_WHEEL, isChecked).apply()
        }
        val includeTv = prefs.getBoolean(KEY_CAM_INCLUDE_TV, false)
        if (includeTv) rbCamAll.isChecked = true else rbCamDriving.isChecked = true
        rgCamCycle.setOnCheckedChangeListener { _, checkedId ->
            prefs.edit().putBoolean(KEY_CAM_INCLUDE_TV, checkedId == R.id.rbCamAll).apply()
        }

        val existing = SafAssetCopier.checkExistingInternal(this)
        txtStatus.text = existing.report
        if (existing.valid) {
            verifiedByoaPath = existing.localPath
            btnLaunchGame.isEnabled = true
        }

        btnSelectFolder.setOnClickListener {
            openTreeLauncher.launch(null)
        }

        btnShareCrashLog.setOnClickListener {
            shareAndCopyCrashLog()
        }

        btnClearCrashLog.setOnClickListener {
            CrashLogger.clearCrashLog(this)
            refreshCrashLogUi()
            Toast.makeText(this, getString(R.string.toast_crash_cleared), Toast.LENGTH_SHORT).show()
        }

        btnLaunchGame.setOnClickListener {
            if (verifiedByoaPath.isEmpty()) return@setOnClickListener
            val intent = Intent(this, GP2SDLActivity::class.java).apply {
                putExtra(GP2SDLActivity.EXTRA_BYOA_PATH, verifiedByoaPath)
                putExtra(GP2SDLActivity.EXTRA_SHOW_PERF_HUD, chkPerfHud.isChecked)
                putExtra(GP2SDLActivity.EXTRA_COCKPIT_WHEEL, chkCockpitWheel.isChecked)
                putExtra(GP2SDLActivity.EXTRA_CAM_INCLUDE_TV, rbCamAll.isChecked)
            }
            startActivity(intent)
        }

        refreshCrashLogUi()
    }

    override fun onResume() {
        super.onResume()
        refreshCrashLogUi()
    }

    private fun refreshCrashLogUi() {
        crashLogBar.visibility = if (CrashLogger.hasCrashLog(this)) View.VISIBLE else View.GONE
    }

    private fun shareAndCopyCrashLog() {
        val logText = CrashLogger.readCrashLog(this)
        if (logText.isBlank()) {
            refreshCrashLogUi()
            return
        }
        val clipboard = getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
        clipboard?.setPrimaryClip(ClipData.newPlainText("64xGP2 Crash Log", logText))
        Toast.makeText(this, getString(R.string.toast_crash_copied), Toast.LENGTH_SHORT).show()

        val shareIntent = Intent(Intent.ACTION_SEND).apply {
            type = "text/plain"
            putExtra(Intent.EXTRA_SUBJECT, getString(R.string.share_crash_subject))
            putExtra(Intent.EXTRA_TEXT, logText)
        }
        startActivity(Intent.createChooser(shareIntent, getString(R.string.share_crash_chooser)))
    }
}
