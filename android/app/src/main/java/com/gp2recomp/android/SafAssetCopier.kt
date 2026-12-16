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
            ?: return ByoaCheckResult(false, "", "Failed to open SAF folder URI.")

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
                        onProgress("Synced $copiedFiles files...")
                    }
                }
            }
        }

        copyRecursive(rootDoc, targetDir, 0)

        val missing = requiredDirs.filter { it !in foundDirs }.toMutableList()
        if (!hasGp2Exe) missing.add(0, "GP2.EXE")

        val report = buildString {
            appendLine("BYOA Folder: ${targetDir.absolutePath}")
            appendLine("Synced files: $copiedFiles")
            appendLine("GP2.EXE: ${if (hasGp2Exe) "OK" else "MISSING"}")
            for (d in requiredDirs) {
                appendLine("${d.uppercase()}/: ${if (d in foundDirs) "OK" else "MISSING"}")
            }
            if (missing.isNotEmpty()) {
                appendLine("\nMissing required items: ${missing.joinToString(", ")}")
            } else {
                appendLine("\nReady to launch!")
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
            return ByoaCheckResult(false, "", "No cached BYOA assets found yet.")
        }
        val names = targetDir.listFiles()?.map { it.name.lowercase() }?.toSet() ?: emptySet()
        val hasExe = "gp2.exe" in names
        val hasDirs = requiredDirs.all { it in names }
        return ByoaCheckResult(
            valid = hasExe && hasDirs,
            localPath = targetDir.absolutePath,
            report = if (hasExe && hasDirs) {
                "Cached BYOA assets ready at:\n${targetDir.absolutePath}"
            } else {
                "Waiting for Grand Prix 2 folder selection..."
            }
        )
    }
}
