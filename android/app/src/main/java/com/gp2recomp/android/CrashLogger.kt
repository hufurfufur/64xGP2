package com.gp2recomp.android

import android.content.Context
import android.os.Build
import android.os.Environment
import java.io.File
import java.io.PrintWriter
import java.io.StringWriter
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

object CrashLogger {

    private const val CRASH_FILENAME = "gp2_crash.txt"
    private const val MAX_READ_BYTES = 32 * 1024

    @Volatile
    private var installed = false

    @Volatile
    private var stateProvider: (() -> String)? = null

    fun getPrimaryCrashFile(context: Context): File {
        val baseDir = context.getExternalFilesDir(null) ?: context.filesDir
        return File(baseDir, CRASH_FILENAME)
    }

    fun getSecondaryCrashFile(): File {
        val downloads = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS)
        return File(downloads, CRASH_FILENAME)
    }

    fun getDeviceInfo(): String {
        return "${Build.MANUFACTURER} ${Build.MODEL} | Android ${Build.VERSION.RELEASE} (SDK ${Build.VERSION.SDK_INT}) | ABI ${Build.SUPPORTED_ABIS.firstOrNull() ?: "arm64"}"
    }

    fun installJavaHandler(context: Context, provider: (() -> String)? = null) {
        if (provider != null) {
            stateProvider = provider
        }
        if (installed) return
        installed = true
        val appCtx = context.applicationContext
        val previous = Thread.getDefaultUncaughtExceptionHandler()
        Thread.setDefaultUncaughtExceptionHandler { thread, throwable ->
            try {
                writeJavaCrash(appCtx, thread, throwable)
            } catch (_: Throwable) {
            }
            previous?.uncaughtException(thread, throwable)
        }
    }

    private fun writeJavaCrash(context: Context, thread: Thread, throwable: Throwable) {
        val sw = StringWriter()
        throwable.printStackTrace(PrintWriter(sw))
        val ts = SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.US).format(Date())
        val extraState = try {
            stateProvider?.invoke() ?: ""
        } catch (_: Throwable) {
            ""
        }
        val report = buildString {
            appendLine("=== GP2 Recomp Android Crash Report ===")
            appendLine("Time: $ts")
            appendLine("Device: ${getDeviceInfo()}")
            appendLine("Thread: ${thread.name} (id=${thread.id})")
            if (extraState.isNotBlank()) {
                appendLine("AppState: $extraState")
            }
            appendLine()
            append(sw.toString())
        }
        try {
            val primary = getPrimaryCrashFile(context)
            primary.parentFile?.mkdirs()
            primary.writeText(report)
        } catch (_: Throwable) {
        }
        try {
            val secondary = getSecondaryCrashFile()
            if (secondary.parentFile?.exists() == true && secondary.parentFile?.canWrite() == true) {
                secondary.writeText(report)
            }
        } catch (_: Throwable) {
        }
    }

    fun hasCrashLog(context: Context): Boolean {
        val f = getPrimaryCrashFile(context)
        return f.exists() && f.isFile && f.length() > 0L
    }

    fun readCrashLog(context: Context): String {
        val f = getPrimaryCrashFile(context)
        if (!f.exists() || !f.isFile) return ""
        return try {
            val bytes = f.readBytes()
            if (bytes.size <= MAX_READ_BYTES) {
                String(bytes, Charsets.UTF_8)
            } else {
                String(bytes, 0, MAX_READ_BYTES, Charsets.UTF_8) + "\n... (truncated)"
            }
        } catch (_: Throwable) {
            ""
        }
    }

    fun clearCrashLog(context: Context) {
        try {
            getPrimaryCrashFile(context).delete()
        } catch (_: Throwable) {
        }
        try {
            val sec = getSecondaryCrashFile()
            if (sec.exists()) sec.delete()
        } catch (_: Throwable) {
        }
    }
}
