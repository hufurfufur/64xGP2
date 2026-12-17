package com.gp2recomp.android

import android.content.Context
import android.net.Uri
import androidx.documentfile.provider.DocumentFile
import java.io.File
import java.io.FileOutputStream

data class ByoaCheckResult(
    val valid: Boolean,
    val localPath: String,
    val report: String
)

object SafAssetCopier {
    private val requiredDirs = setOf("circuits", "gamejams", "sound", "bitmaps")

    fun syncTreeToInternal(
        context: Context,
        treeUri: Uri,
        onProgress: (String) -> Unit
    ): ByoaCheckResult {
        val rootDoc = DocumentFile.fromTreeUri(context, treeUri)
            ?: return ByoaCheckResult(false, "", context.getString(R.string.status_saf_open_failed))

        val targetDir = File(context.filesDir, "byoa_assets")
        if (!targetDir.exists()) {
            targetDir.mkdirs()
        }

        val foundDirs = mutableSetOf<String>()
        var hasGp2Exe = false
        var copiedFiles = 0

        fun copyRecursive(doc: DocumentFile, destDir: File, depth: Int) {
            for (child in doc.listFiles()) {
                val name = child.name ?: continue
                val lower = name.lowercase()
                if (child.isDirectory) {
                    if (depth == 0 && lower in requiredDirs) {
                        foundDirs.add(lower)
                    }
                    val subDir = File(destDir, name)
                    if (!subDir.exists()) subDir.mkdirs()
                    copyRecursive(child, subDir, depth + 1)
                } else if (child.isFile) {
                    if (depth == 0 && lower == "gp2.exe") {
                        hasGp2Exe = true
                    }
                    val outFile = File(destDir, name)
                    val expectedLen = child.length()
                    if (!outFile.exists() || (expectedLen > 0 && outFile.length() != expectedLen)) {
                        context.contentResolver.openInputStream(child.uri)?.use { input ->
                            FileOutputStream(outFile).use { output ->
                                input.copyTo(output, bufferSize = 65536)
                            }
                        }
                    }
                    copiedFiles++
                    if (copiedFiles % 20 == 0) {
                        onProgress(context.getString(R.string.status_synced_progress, copiedFiles))
                    }
                }
            }
        }

        copyRecursive(rootDoc, targetDir, 0)

        val missing = requiredDirs.filter { it !in foundDirs }.toMutableList()
        if (!hasGp2Exe) missing.add(0, "GP2.EXE")

        val okLabel = context.getString(R.string.status_item_ok)
        val missingLabel = context.getString(R.string.status_item_missing)
        val report = buildString {
            appendLine(context.getString(R.string.status_report_folder, targetDir.absolutePath))
            appendLine(context.getString(R.string.status_report_synced, copiedFiles))
            appendLine("GP2.EXE: ${if (hasGp2Exe) okLabel else missingLabel}")
            for (d in requiredDirs) {
                appendLine("${d.uppercase()}/: ${if (d in foundDirs) okLabel else missingLabel}")
            }
            if (missing.isNotEmpty()) {
                appendLine("\n" + context.getString(R.string.status_report_missing, missing.joinToString(", ")))
            } else {
                appendLine("\n" + context.getString(R.string.status_report_ready))
            }
        }

        return ByoaCheckResult(
            valid = missing.isEmpty(),
            localPath = targetDir.absolutePath,
            report = report
        )
    }

    fun checkExistingInternal(context: Context): ByoaCheckResult {
        val targetDir = File(context.filesDir, "byoa_assets")
        if (!targetDir.exists()) {
            return ByoaCheckResult(false, "", context.getString(R.string.status_no_cached))
        }
        val names = targetDir.listFiles()?.map { it.name.lowercase() }?.toSet() ?: emptySet()
        val hasExe = "gp2.exe" in names
        val hasDirs = requiredDirs.all { it in names }
        return ByoaCheckResult(
            valid = hasExe && hasDirs,
            localPath = targetDir.absolutePath,
            report = if (hasExe && hasDirs) {
                context.getString(R.string.status_cached_ready, targetDir.absolutePath)
            } else {
                context.getString(R.string.status_waiting)
            }
        )
    }
}
