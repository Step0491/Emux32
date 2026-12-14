package com.emux.translator

import android.Manifest
import android.content.Context
import android.content.Intent
import android.content.SharedPreferences
import android.content.pm.ActivityInfo
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.provider.Settings
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.content.ContextCompat
import androidx.core.content.FileProvider
import androidx.lifecycle.lifecycleScope
import com.emux.translator.model.EmuxRom
import com.emux.translator.model.scanEmuxStorage
import com.emux.translator.nativebridge.NativeRecompiler
import com.emux.translator.recompiler.ApkRecompileResult
import com.emux.translator.recompiler.ApkRecompilerPipeline
import com.emux.translator.ui.grid.EmuxGridScreen
import com.emux.translator.ui.log.SystemLogViewerDialog
import com.emux.translator.ui.recompiler.RecompilerDialog
import com.emux.translator.ui.theme.EmuxTranslatorTheme
import com.emux.translator.util.AppUpdater
import com.emux.translator.util.EmuxLogger
import com.emux.translator.util.ReleaseInfo
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream

class MainActivity : ComponentActivity() {

    private lateinit var prefs: SharedPreferences
    private var customRootPath: String? = null

    private val permissionLauncher = registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions()
    ) {
    }

    private val manageStorageLauncher = registerForActivityResult(
        ActivityResultContracts.StartActivityForResult()
    ) {
    }

    private val chooseFolderLauncher = registerForActivityResult(
        ActivityResultContracts.OpenDocumentTree()
    ) { uri: Uri? ->
        if (uri != null) {
            contentResolver.takePersistableUriPermission(
                uri,
                Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_WRITE_URI_PERMISSION
            )
            handleCustomTreeUri(uri)
        }
    }

    private var onFolderSelectedCallback: ((File) -> Unit)? = null
    private var onApkPickedCallback: ((File) -> Unit)? = null
    private var pendingSaveSourceApk: File? = null

    private val saveApkLauncher = registerForActivityResult(
        ActivityResultContracts.CreateDocument("application/vnd.android.package-archive")
    ) { uri: Uri? ->
        val src = pendingSaveSourceApk
        if (uri != null && src != null && src.exists()) {
            lifecycleScope.launch(Dispatchers.IO) {
                try {
                    contentResolver.openOutputStream(uri)?.use { out ->
                        FileInputStream(src).use { inp -> inp.copyTo(out) }
                    }
                    withContext(Dispatchers.Main) {
                        Toast.makeText(this@MainActivity, "64-bit APK saved successfully!", Toast.LENGTH_SHORT).show()
                    }
                } catch (e: Exception) {
                    withContext(Dispatchers.Main) {
                        Toast.makeText(this@MainActivity, "Save failed: ${e.message}", Toast.LENGTH_LONG).show()
                    }
                }
            }
        }
    }

    private val pickApkLauncher = registerForActivityResult(
        ActivityResultContracts.OpenDocument()
    ) { uri: Uri? ->
        if (uri != null) {
            lifecycleScope.launch(Dispatchers.IO) {
                try {
                    val destDir = resolveEmuxDirectory()?.let { File(it, "apk") } ?: cacheDir
                    destDir.mkdirs()
                    val fileName = "input_${System.currentTimeMillis()}.apk"
                    val destFile = File(destDir, fileName)
                    contentResolver.openInputStream(uri)?.use { input ->
                        FileOutputStream(destFile).use { output -> input.copyTo(output) }
                    }
                    withContext(Dispatchers.Main) {
                        onApkPickedCallback?.invoke(destFile)
                    }
                } catch (e: Exception) {
                    withContext(Dispatchers.Main) {
                        Toast.makeText(this@MainActivity, "Failed to import APK: ${e.message}", Toast.LENGTH_LONG).show()
                    }
                }
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        prefs = getSharedPreferences("emux_prefs", Context.MODE_PRIVATE)
        customRootPath = prefs.getString("custom_emux_path", null)

        requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_PORTRAIT

        val emuxDir = resolveEmuxDirectory()
        if (emuxDir != null) {
            ensureDirectoryTreeSafe(emuxDir)
            EmuxLogger.initLogFiles(cacheDir, emuxDir)
        } else {
            EmuxLogger.initLogFiles(cacheDir, null)
        }
        EmuxLogger.startLogcatCapture(lifecycleScope)
        EmuxLogger.i("Emux32", "Emux32 APK Recompiler (32->64) started on Android SDK ${Build.VERSION.SDK_INT}. NativeRecompiler loaded=${NativeRecompiler.isLoaded}")

        setContent {
            EmuxTranslatorTheme {
                var games by remember { mutableStateOf<List<EmuxRom>>(emptyList()) }
                var selectedRom by remember { mutableStateOf<EmuxRom?>(null) }
                var isRecompiling by remember { mutableStateOf(false) }
                var recompileProgress by remember { mutableStateOf(0f) }
                var recompileStatus by remember { mutableStateOf("") }
                var recompileResult by remember { mutableStateOf<ApkRecompileResult?>(null) }
                var showSetupDialog by remember { mutableStateOf(false) }
                var showLogDialog by remember { mutableStateOf(false) }
                var showUpdateDialog by remember { mutableStateOf(false) }
                var currentEmuxDir by remember { mutableStateOf<File?>(resolveEmuxDirectory()) }

                val scope = rememberCoroutineScope()

                val refreshGames: () -> Unit = {
                    scope.launch(Dispatchers.IO) {
                        val base = resolveEmuxDirectory()
                        if (base == null) {
                            withContext(Dispatchers.Main) {
                                games = emptyList()
                                currentEmuxDir = null
                            }
                            return@launch
                        }

                        val apkDir = File(base, "apk")
                        val obbDir = File(base, "obb")

                        ensureDirectoryTreeSafe(base)

                        EmuxLogger.i("Emux32", "Scanning APKs in: ${base.absolutePath}")
                        val scanned = scanEmuxStorage(this@MainActivity, apkDir, obbDir)
                        EmuxLogger.i("Emux32", "Scan complete: found ${scanned.size} APKs.")

                        withContext(Dispatchers.Main) {
                            games = scanned
                            currentEmuxDir = base
                        }
                    }
                }

                LaunchedEffect(Unit) {
                    requestPermissionsIfNeeded()
                    val configuredDir = resolveEmuxDirectory()
                    if (configuredDir == null) {
                        showSetupDialog = true
                    } else {
                        refreshGames()
                    }
                }

                if (showSetupDialog) {
                    SetupStorageDialog(
                        onChooseFolder = {
                            onFolderSelectedCallback = { chosenDir ->
                                prefs.edit()
                                    .putBoolean("emux_setup_completed", true)
                                    .putString("custom_emux_path", chosenDir.absolutePath)
                                    .apply()
                                customRootPath = chosenDir.absolutePath
                                EmuxLogger.initLogFiles(cacheDir, chosenDir)
                                showSetupDialog = false
                                refreshGames()
                            }
                            chooseFolderLauncher.launch(null)
                        }
                    )
                }

                if (showLogDialog) {
                    SystemLogViewerDialog(
                        onDismiss = { showLogDialog = false }
                    )
                }

                if (showUpdateDialog) {
                    UpdateCheckDialog(
                        context = this@MainActivity,
                        onDismiss = { showUpdateDialog = false }
                    )
                }

                selectedRom?.let { rom ->
                    RecompilerDialog(
                        rom = rom,
                        isRecompiling = isRecompiling,
                        progress = recompileProgress,
                        statusText = recompileStatus,
                        result = recompileResult,
                        onStartRecompile = {
                            isRecompiling = true
                            recompileProgress = 0f
                            recompileStatus = "Starting recompilation..."
                            recompileResult = null
                            scope.launch(Dispatchers.IO) {
                                val outDir = currentEmuxDir?.let { File(it, "output") } ?: File(filesDir, "output")
                                outDir.mkdirs()
                                val baseName = rom.apkFile.nameWithoutExtension
                                val outApk = File(outDir, "${baseName}_arm64.apk")
                                val res = ApkRecompilerPipeline.recompileApk(
                                    context = this@MainActivity,
                                    inputApk = rom.apkFile,
                                    outputApk = outApk
                                ) { step, pct ->
                                    runOnUiThread {
                                        recompileStatus = step
                                        recompileProgress = pct
                                    }
                                }
                                withContext(Dispatchers.Main) {
                                    isRecompiling = false
                                    recompileResult = res
                                }
                            }
                        },
                        onInstallApk = { apkFile -> installApkFile(apkFile) },
                        onSaveAsApk = { apkFile ->
                            pendingSaveSourceApk = apkFile
                            saveApkLauncher.launch(apkFile.name)
                        },
                        onShareApk = { apkFile -> shareApkFile(apkFile) },
                        onDismiss = {
                            if (!isRecompiling) {
                                selectedRom = null
                                recompileResult = null
                            }
                        }
                    )
                }

                EmuxGridScreen(
                    games = games,
                    currentPathLabel = currentEmuxDir?.absolutePath ?: "",
                    onGameClick = { rom ->
                        recompileResult = null
                        selectedRom = rom
                    },
                    onPickApkClick = {
                        onApkPickedCallback = { pickedFile ->
                            refreshGames()
                            recompileResult = null
                            selectedRom = EmuxRom(
                                title = pickedFile.nameWithoutExtension,
                                coverUri = null,
                                apkFile = pickedFile
                            )
                        }
                        pickApkLauncher.launch(arrayOf("application/vnd.android.package-archive", "*/*"))
                    },
                    onChangePathClick = {
                        onFolderSelectedCallback = { chosenDir ->
                            prefs.edit()
                                .putBoolean("emux_setup_completed", true)
                                .putString("custom_emux_path", chosenDir.absolutePath)
                                .apply()
                            customRootPath = chosenDir.absolutePath
                            EmuxLogger.initLogFiles(cacheDir, chosenDir)
                            refreshGames()
                        }
                        chooseFolderLauncher.launch(null)
                    },
                    onShowLogsClick = {
                        showLogDialog = true
                    },
                    onCheckUpdatesClick = {
                        showUpdateDialog = true
                    }
                )
            }
        }
    }

    private fun handleCustomTreeUri(treeUri: Uri) {
        val rawPath = treeUri.path ?: ""
        val target: File? = when {
            rawPath.contains("primary:") -> {
                val relative = rawPath.substringAfter("primary:").trimStart('/')
                if (relative.isEmpty()) {
                    Environment.getExternalStorageDirectory()
                } else {
                    File(Environment.getExternalStorageDirectory(), relative)
                }
            }
            rawPath.contains("/tree/") -> {
                val docId = rawPath.substringAfter("/tree/")
                val colonIdx = docId.indexOf(':')
                if (colonIdx > 0) {
                    val volId = docId.substring(0, colonIdx)
                    val relative = docId.substring(colonIdx + 1).trimStart('/')
                    if (relative.isEmpty()) File("/storage/$volId") else File("/storage/$volId/$relative")
                } else {
                    null
                }
            }
            else -> null
        }

        if (target == null) {
            Toast.makeText(this, "Percorso selezionato non supportato. Seleziona una cartella nella memoria del dispositivo.", Toast.LENGTH_LONG).show()
            return
        }

        val resolvedDir = if (target.name.equals("Emux32", ignoreCase = true)) {
            target
        } else {
            File(target, "Emux32")
        }

        ensureDirectoryTreeSafe(resolvedDir)
        onFolderSelectedCallback?.invoke(resolvedDir)
    }

    private fun resolveEmuxDirectory(): File? {
        val saved = prefs.getString("custom_emux_path", null)
        return if (!saved.isNullOrBlank()) {
            File(saved)
        } else {
            null
        }
    }

    private fun ensureDirectoryTreeSafe(emuxDir: File) {
        try {
            if (!emuxDir.exists()) {
                emuxDir.mkdirs()
            }
            val apkDir = File(emuxDir, "apk")
            if (!apkDir.exists()) {
                apkDir.mkdirs()
            }
            val obbDir = File(emuxDir, "obb")
            if (!obbDir.exists()) {
                obbDir.mkdirs()
            }
            val dataDir = File(emuxDir, "data")
            if (!dataDir.exists()) {
                dataDir.mkdirs()
            }
            val logDir = File(emuxDir, "log")
            if (!logDir.exists()) {
                logDir.mkdirs()
            }
        } catch (e: Exception) {
            EmuxLogger.e("Emux32", "Errore creazione directory Emux: ${e.message}")
        }
    }

    private fun requestPermissionsIfNeeded() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            if (!Environment.isExternalStorageManager()) {
                try {
                    val intent = Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION).apply {
                        data = Uri.parse("package:$packageName")
                    }
                    manageStorageLauncher.launch(intent)
                } catch (e: Exception) {
                    val intent = Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION)
                    manageStorageLauncher.launch(intent)
                }
            }
        } else {
            val permissionsNeeded = mutableListOf<String>()
            if (ContextCompat.checkSelfPermission(this, Manifest.permission.READ_EXTERNAL_STORAGE) != PackageManager.PERMISSION_GRANTED) {
                permissionsNeeded.add(Manifest.permission.READ_EXTERNAL_STORAGE)
            }
            if (ContextCompat.checkSelfPermission(this, Manifest.permission.WRITE_EXTERNAL_STORAGE) != PackageManager.PERMISSION_GRANTED) {
                permissionsNeeded.add(Manifest.permission.WRITE_EXTERNAL_STORAGE)
            }
            if (permissionsNeeded.isNotEmpty()) {
                permissionLauncher.launch(permissionsNeeded.toTypedArray())
            }
        }
    }

    private fun installApkFile(apkFile: File) {
        try {
            val uri = FileProvider.getUriForFile(this, "${packageName}.fileprovider", apkFile)
            val intent = Intent(Intent.ACTION_VIEW).apply {
                setDataAndType(uri, "application/vnd.android.package-archive")
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_ACTIVITY_NEW_TASK)
            }
            startActivity(intent)
        } catch (e: Exception) {
            EmuxLogger.e("Emux32", "Failed to launch APK installer: ${e.message}")
            Toast.makeText(this, "Install error: ${e.message}", Toast.LENGTH_LONG).show()
        }
    }

    private fun shareApkFile(apkFile: File) {
        try {
            val uri = FileProvider.getUriForFile(this, "${packageName}.fileprovider", apkFile)
            val intent = Intent(Intent.ACTION_SEND).apply {
                type = "application/vnd.android.package-archive"
                putExtra(Intent.EXTRA_STREAM, uri)
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
            startActivity(Intent.createChooser(intent, "Share 64-bit APK"))
        } catch (e: Exception) {
            EmuxLogger.e("Emux32", "Failed to share APK: ${e.message}")
            Toast.makeText(this, "Share error: ${e.message}", Toast.LENGTH_LONG).show()
        }
    }
}

@Composable
fun SetupStorageDialog(
    onChooseFolder: () -> Unit
) {
    AlertDialog(
        onDismissRequest = { },
        shape = RoundedCornerShape(18.dp),
        containerColor = Color(0xFF1E1E1E),
        titleContentColor = Color.White,
        textContentColor = Color.LightGray,
        title = {
            Text("Seleziona Cartella Emux32", fontWeight = FontWeight.Bold)
        },
        text = {
            Column {
                Text(
                    text = "Scegli una cartella nel tuo dispositivo in cui creare o utilizzare la directory Emux32 (con le sottocartelle apk, obb, data e log).",
                    fontSize = 14.sp
                )
                Spacer(modifier = Modifier.height(8.dp))
                Text(
                    text = "Emux32 non crea cartelle predefinite e leggerÃ  i file di gioco esclusivamente dalla cartella selezionata.",
                    fontSize = 12.sp,
                    color = Color.Gray
                )
            }
        },
        confirmButton = {
            Button(
                onClick = onChooseFolder,
                colors = ButtonDefaults.buttonColors(containerColor = Color(0xFF38BDF8), contentColor = Color.Black)
            ) {
                Text("Seleziona Cartella", fontWeight = FontWeight.Bold)
            }
        }
    )
}

@Composable
fun UpdateCheckDialog(
    context: Context,
    onDismiss: () -> Unit
) {
    var isChecking by remember { mutableStateOf(true) }
    var isDownloading by remember { mutableStateOf(false) }
    var downloadProgress by remember { mutableStateOf(0f) }
    var downloadedMb by remember { mutableStateOf(0f) }
    var totalMb by remember { mutableStateOf(0f) }
    var releaseInfo by remember { mutableStateOf<ReleaseInfo?>(null) }
    var errorMessage by remember { mutableStateOf<String?>(null) }
    var isAlreadyLatest by remember { mutableStateOf(false) }

    val scope = rememberCoroutineScope()

    val runCheck: () -> Unit = {
        isChecking = true
        errorMessage = null
        releaseInfo = null
        scope.launch {
            val res = AppUpdater.fetchLatestRelease()
            isChecking = false
            res.onSuccess { info ->
                releaseInfo = info
                isAlreadyLatest = AppUpdater.isSameAsLastInstalled(context, info)
            }.onFailure { err ->
                errorMessage = err.message ?: "Errore durante il controllo aggiornamenti."
            }
        }
    }

    LaunchedEffect(Unit) {
        runCheck()
    }

    AlertDialog(
        onDismissRequest = { if (!isDownloading) onDismiss() },
        shape = RoundedCornerShape(18.dp),
        containerColor = Color(0xFF1E1E1E),
        titleContentColor = Color.White,
        textContentColor = Color.LightGray,
        title = {
            Text("Aggiornamenti Emux32", fontWeight = FontWeight.Bold)
        },
        text = {
            Column(modifier = Modifier.fillMaxWidth()) {
                Surface(
                    color = Color(0xFF121212),
                    shape = RoundedCornerShape(8.dp),
                    modifier = Modifier.fillMaxWidth()
                ) {
                    Column(modifier = Modifier.padding(10.dp)) {
                        Text(
                            text = "Versione attuale installata:",
                            color = Color.Gray,
                            fontSize = 11.sp
                        )
                        Text(
                            text = AppUpdater.getCurrentBuildTag(),
                            color = Color(0xFF38BDF8),
                            fontWeight = FontWeight.Bold,
                            fontSize = 13.sp
                        )
                        Text(
                            text = "Data/Ora build: ${AppUpdater.getCurrentBuildTime()}",
                            color = Color.LightGray,
                            fontSize = 12.sp
                        )
                    }
                }
                Spacer(modifier = Modifier.height(12.dp))
                when {
                    isChecking -> {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(12.dp)
                        ) {
                            CircularProgressIndicator(
                                modifier = Modifier.size(22.dp),
                                color = Color(0xFF38BDF8),
                                strokeWidth = 2.5.dp
                            )
                            Text("Verifica ultima build su GitHub...", fontSize = 14.sp)
                        }
                    }
                    isDownloading -> {
                        Text(
                            text = "Download in corso: ${releaseInfo?.apkName ?: "APK"}",
                            fontSize = 14.sp,
                            color = Color.White
                        )
                        Spacer(modifier = Modifier.height(10.dp))
                        LinearProgressIndicator(
                            progress = { downloadProgress.coerceIn(0f, 1f) },
                            modifier = Modifier.fillMaxWidth(),
                            color = Color(0xFF4ADE80),
                            trackColor = Color(0xFF334155)
                        )
                        Spacer(modifier = Modifier.height(6.dp))
                        val pct = (downloadProgress * 100f).toInt().coerceIn(0, 100)
                        val sizeText = if (totalMb > 0f) {
                            String.format("%.1f / %.1f MB (%d%%)", downloadedMb, totalMb, pct)
                        } else {
                            String.format("%.1f MB", downloadedMb)
                        }
                        Text(text = sizeText, fontSize = 12.sp, color = Color.Gray)
                    }
                    errorMessage != null -> {
                        Text(
                            text = "Errore: $errorMessage",
                            color = Color(0xFFF87171),
                            fontSize = 14.sp
                        )
                    }
                    releaseInfo != null -> {
                        val info = releaseInfo!!
                        if (isAlreadyLatest) {
                            Text(
                                text = "Latest version already installed",
                                color = Color(0xFF4ADE80),
                                fontWeight = FontWeight.Bold,
                                fontSize = 15.sp
                            )
                            Spacer(modifier = Modifier.height(6.dp))
                        } else {
                            Text(
                                text = "Nuova build disponibile su GitHub:",
                                fontSize = 14.sp
                            )
                            Spacer(modifier = Modifier.height(8.dp))
                        }
                        Surface(
                            color = Color(0xFF121212),
                            shape = RoundedCornerShape(8.dp),
                            modifier = Modifier.fillMaxWidth()
                        ) {
                            Column(modifier = Modifier.padding(10.dp)) {
                                Text(
                                    text = info.title,
                                    color = Color(0xFF4ADE80),
                                    fontWeight = FontWeight.Bold,
                                    fontSize = 13.sp
                                )
                                Text(
                                    text = "File: ${info.apkName}",
                                    color = Color.LightGray,
                                    fontSize = 12.sp
                                )
                                if (info.sizeBytes > 0L) {
                                    Text(
                                        text = String.format("Dimensione: %.1f MB", info.sizeBytes / (1024f * 1024f)),
                                        color = Color.Gray,
                                        fontSize = 12.sp
                                    )
                                }
                            }
                        }
                    }
                }
            }
        },
        confirmButton = {
            if (!isChecking && !isDownloading && releaseInfo != null && !isAlreadyLatest) {
                Button(
                    onClick = {
                        if (!AppUpdater.canRequestPackageInstalls(context)) {
                            Toast.makeText(
                                context,
                                "Consenti l'installazione da questa sorgente e riprova.",
                                Toast.LENGTH_LONG
                            ).show()
                            context.startActivity(AppUpdater.buildInstallPermissionIntent(context))
                            return@Button
                        }
                        val info = releaseInfo!!
                        isDownloading = true
                        downloadProgress = 0f
                        errorMessage = null
                        scope.launch {
                            val downloadRes = AppUpdater.downloadApk(context, info) { dl, total ->
                                downloadedMb = dl / (1024f * 1024f)
                                totalMb = if (total > 0L) total / (1024f * 1024f) else 0f
                                downloadProgress = if (total > 0L) dl.toFloat() / total.toFloat() else 0f
                            }
                            isDownloading = false
                            downloadRes.onSuccess { apkFile ->
                                try {
                                    AppUpdater.launchApkInstaller(context, apkFile)
                                    onDismiss()
                                } catch (e: Throwable) {
                                    errorMessage = "Impossibile avviare l'installer: ${e.message}"
                                }
                            }.onFailure { err ->
                                errorMessage = err.message ?: "Download fallito."
                            }
                        }
                    },
                    colors = ButtonDefaults.buttonColors(containerColor = Color(0xFF4ADE80), contentColor = Color.Black)
                ) {
                    Text("Scarica e Installa", fontWeight = FontWeight.Bold)
                }
            } else if (!isChecking && !isDownloading && errorMessage != null) {
                Button(
                    onClick = runCheck,
                    colors = ButtonDefaults.buttonColors(containerColor = Color(0xFF38BDF8), contentColor = Color.Black)
                ) {
                    Text("Riprova", fontWeight = FontWeight.Bold)
                }
            }
        },
        dismissButton = {
            if (!isDownloading) {
                OutlinedButton(
                    onClick = onDismiss,
                    colors = ButtonDefaults.outlinedButtonColors(contentColor = Color.White)
                ) {
                    Text("Chiudi")
                }
            }
        }
    )
}
