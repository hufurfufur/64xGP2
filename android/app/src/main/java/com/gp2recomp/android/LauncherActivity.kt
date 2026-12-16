package com.gp2recomp.android

import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.widget.Button
import android.widget.TextView
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import kotlin.concurrent.thread

class LauncherActivity : AppCompatActivity() {

    private lateinit var txtStatus: TextView
    private lateinit var btnSelectFolder: Button
    private lateinit var btnLaunchGame: Button
    private var verifiedByoaPath: String = ""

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
        txtStatus.text = "Scanning and importing BYOA Grand Prix 2 files..."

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
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_launcher)

        txtStatus = findViewById(R.id.txtStatus)
        btnSelectFolder = findViewById(R.id.btnSelectFolder)
        btnLaunchGame = findViewById(R.id.btnLaunchGame)

        val existing = SafAssetCopier.checkExistingInternal(this)
        txtStatus.text = existing.report
        if (existing.valid) {
            verifiedByoaPath = existing.localPath
            btnLaunchGame.isEnabled = true
        }

        btnSelectFolder.setOnClickListener {
            openTreeLauncher.launch(null)
        }

        btnLaunchGame.setOnClickListener {
            if (verifiedByoaPath.isEmpty()) return@setOnClickListener
            val intent = Intent(this, GP2SDLActivity::class.java).apply {
                putExtra(GP2SDLActivity.EXTRA_BYOA_PATH, verifiedByoaPath)
            }
            startActivity(intent)
        }
    }
}
