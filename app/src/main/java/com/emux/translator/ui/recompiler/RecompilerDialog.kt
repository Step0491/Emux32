package com.emux.translator.ui.recompiler

import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Build
import androidx.compose.material.icons.filled.CheckCircle
import androidx.compose.material.icons.filled.Error
import androidx.compose.material.icons.filled.InstallMobile
import androidx.compose.material.icons.filled.SaveAs
import androidx.compose.material.icons.filled.Share
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.window.Dialog
import com.emux.translator.model.EmuxRom
import com.emux.translator.recompiler.ApkAbiReport
import com.emux.translator.recompiler.ApkRecompileResult
import com.emux.translator.recompiler.ApkRecompilerPipeline
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.File

@Composable
fun RecompilerDialog(
    rom: EmuxRom,
    isRecompiling: Boolean,
    progress: Float,
    statusText: String,
    result: ApkRecompileResult?,
    onStartRecompile: () -> Unit,
    onInstallApk: (File) -> Unit,
    onSaveAsApk: (File) -> Unit,
    onShareApk: (File) -> Unit,
    onDismiss: () -> Unit
) {
    var abiReport by remember(rom.apkFile) { mutableStateOf<ApkAbiReport?>(null) }

    LaunchedEffect(rom.apkFile) {
        abiReport = withContext(Dispatchers.IO) {
            runCatching { ApkRecompilerPipeline.inspectApk(rom.apkFile) }.getOrNull()
        }
    }

    Dialog(onDismissRequest = { if (!isRecompiling) onDismiss() }) {
        Surface(
            shape = RoundedCornerShape(16.dp),
            color = Color(0xFF1E293B),
            tonalElevation = 8.dp,
            modifier = Modifier.fillMaxWidth()
        ) {
            Column(
                modifier = Modifier
                    .padding(20.dp)
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(12.dp)
            ) {
                Text(
                    text = rom.title,
                    color = Color.White,
                    fontSize = 18.sp,
                    fontWeight = FontWeight.Bold
                )
                if (!rom.packageName.isNullOrBlank()) {
                    Text(
                        text = rom.packageName,
                        color = Color(0xFF94A3B8),
                        fontSize = 12.sp
                    )
                }

                Divider(color = Color(0xFF334155))

                abiReport?.let { report ->
                    val abiText = buildString {
                        if (report.hasArmeabiV7a) append("armeabi-v7a ")
                        if (report.hasArmeabi) append("armeabi ")
                        if (report.hasArm64V8a) append("arm64-v8a ")
                        if (isBlank()) append("Pure DEX (no native .so)")
                    }.trim()

                    Text(
                        text = "Engine: ${report.detectedEngine} | ABIs: $abiText",
                        color = if (report.needsRecompile) Color(0xFF38BDF8) else Color(0xFFFBBF24),
                        fontSize = 13.sp,
                        fontWeight = FontWeight.SemiBold
                    )

                    if (report.arm32Libraries.isNotEmpty()) {
                        Text(
                            text = "32-bit libraries (${report.arm32Libraries.size}): ${report.arm32Libraries.joinToString(", ")}",
                            color = Color(0xFFCBD5E1),
                            fontSize = 12.sp
                        )
                    }
                    report.warnings.forEach { warn ->
                        Text(
                            text = "⚠ $warn",
                            color = Color(0xFFFBBF24),
                            fontSize = 11.sp
                        )
                    }
                    if ((rom.hasObb || rom.hasData) && !rom.packageName.isNullOrBlank()) {
                        Text(
                            text = "OBB/Data: copy to /sdcard/Android/obb/${rom.packageName}/",
                            color = Color(0xFF34D399),
                            fontSize = 11.sp
                        )
                    }
                } ?: Text(
                    text = "Inspecting APK...",
                    color = Color(0xFF94A3B8),
                    fontSize = 12.sp
                )

                if (isRecompiling) {
                    Spacer(modifier = Modifier.height(4.dp))
                    LinearProgressIndicator(
                        progress = progress.coerceIn(0f, 1f),
                        modifier = Modifier.fillMaxWidth(),
                        color = Color(0xFF38BDF8),
                        trackColor = Color(0xFF334155)
                    )
                    Text(
                        text = statusText,
                        color = Color(0xFFE2E8F0),
                        fontSize = 12.sp
                    )
                }

                if (result != null) {
                    Surface(
                        color = if (result.success) Color(0xFF064E3B) else Color(0xFF7F1D1D),
                        shape = RoundedCornerShape(10.dp),
                        modifier = Modifier.fillMaxWidth()
                    ) {
                        Column(
                            modifier = Modifier.padding(12.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp)
                        ) {
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(8.dp)
                            ) {
                                Icon(
                                    imageVector = if (result.success) Icons.Default.CheckCircle else Icons.Default.Error,
                                    contentDescription = null,
                                    tint = if (result.success) Color(0xFF34D399) else Color(0xFFF87171)
                                )
                                Text(
                                    text = if (result.success) "64-bit APK Ready!" else "Recompilation Failed",
                                    color = Color.White,
                                    fontWeight = FontWeight.Bold,
                                    fontSize = 14.sp
                                )
                            }
                            if (!result.success && !result.errorMessage.isNullOrBlank()) {
                                Text(
                                    text = result.errorMessage,
                                    color = Color(0xFFFECACA),
                                    fontSize = 12.sp
                                )
                            }
                            result.recompiledLibs.forEach { (lib, stats) ->
                                Text(
                                    text = if (stats.success) {
                                        "• $lib: ${stats.translatedInsns}/${stats.decodedInsns} insns, ${stats.exportedFunctions} exports"
                                    } else {
                                        "• $lib: ERROR (${stats.errorMessage})"
                                    },
                                    color = Color(0xFFE2E8F0),
                                    fontSize = 11.sp
                                )
                            }
                        }
                    }
                }

                Spacer(modifier = Modifier.height(4.dp))

                if (result?.success == true && result.outputApk != null) {
                    Text(
                        text = "Saved to: ${result.outputApk.absolutePath}",
                        color = Color(0xFF94A3B8),
                        fontSize = 11.sp
                    )
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(8.dp)
                    ) {
                        Button(
                            onClick = { onInstallApk(result.outputApk) },
                            modifier = Modifier.weight(1f),
                            colors = ButtonDefaults.buttonColors(containerColor = Color(0xFF10B981))
                        ) {
                            Icon(Icons.Default.InstallMobile, contentDescription = null, modifier = Modifier.size(18.dp))
                            Spacer(modifier = Modifier.width(6.dp))
                            Text("Install")
                        }
                        OutlinedButton(
                            onClick = { onSaveAsApk(result.outputApk) },
                            modifier = Modifier.weight(1f),
                            colors = ButtonDefaults.outlinedButtonColors(contentColor = Color(0xFF38BDF8))
                        ) {
                            Icon(Icons.Default.SaveAs, contentDescription = null, modifier = Modifier.size(18.dp))
                            Spacer(modifier = Modifier.width(6.dp))
                            Text("Save As")
                        }
                    }
                    OutlinedButton(
                        onClick = { onShareApk(result.outputApk) },
                        modifier = Modifier.fillMaxWidth(),
                        colors = ButtonDefaults.outlinedButtonColors(contentColor = Color(0xFFCBD5E1))
                    ) {
                        Icon(Icons.Default.Share, contentDescription = null, modifier = Modifier.size(18.dp))
                        Spacer(modifier = Modifier.width(6.dp))
                        Text("Share APK")
                    }
                } else {
                    Button(
                        onClick = onStartRecompile,
                        enabled = !isRecompiling && (abiReport?.needsRecompile == true),
                        modifier = Modifier.fillMaxWidth(),
                        colors = ButtonDefaults.buttonColors(containerColor = Color(0xFF0284C7))
                    ) {
                        Icon(Icons.Default.Build, contentDescription = null, modifier = Modifier.size(18.dp))
                        Spacer(modifier = Modifier.width(8.dp))
                        Text(
                            if (isRecompiling) "Recompiling..."
                            else "Recompile to 64-bit (ARM64)"
                        )
                    }
                }

                if (!isRecompiling) {
                    TextButton(
                        onClick = onDismiss,
                        modifier = Modifier.align(Alignment.End)
                    ) {
                        Text("Close", color = Color(0xFF94A3B8))
                    }
                }
            }
        }
    }
}
