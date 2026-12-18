package com.emux.translator.recompiler

import android.content.Context
import com.emux.translator.nativebridge.NativeRecompiler
import com.emux.translator.nativebridge.RecompileSoStats
import com.emux.translator.util.EmuxLogger
import java.io.BufferedOutputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.FilterOutputStream
import java.io.OutputStream
import java.util.zip.CRC32
import java.util.zip.ZipEntry
import java.util.zip.ZipFile
import java.util.zip.ZipOutputStream

data class ApkAbiReport(
    val hasArmeabiV7a: Boolean,
    val hasArmeabi: Boolean,
    val hasArm64V8a: Boolean,
    val arm32Libraries: List<String>,
    val arm64Libraries: List<String>,
    val detectedEngine: String = "Native C/C++",
    val hasMonoJit: Boolean = false,
    val warnings: List<String> = emptyList()
) {
    val needsRecompile: Boolean
        get() = !hasArm64V8a && (hasArmeabiV7a || hasArmeabi)
}

data class ApkRecompileResult(
    val success: Boolean,
    val outputApk: File? = null,
    val recompiledLibs: List<Pair<String, RecompileSoStats>> = emptyList(),
    val errorMessage: String? = null
)

object ApkRecompilerPipeline {
    private const val TAG = "ApkRecompiler"

    // Dead / legacy ad, billing, crack-injector & analytics SDKs replaced with clean 64-bit neutral stubs
    private val DEAD_SDK_STUB_LIBS = setOf(
        "libmzwinject.so",
        "libgwallet.so",
        "libIAP.so",
        "libiapamazon.so",
        "libAmazonIapV2Bridge.so",
        "libflurry.so",
        "libtapjoy.so"
    )

    private fun shouldStubLegacySdk(libName: String): Boolean {
        if (libName in DEAD_SDK_STUB_LIBS) return true
        val lower = libName.lowercase()
        return lower.startsWith("libflurry") || lower.startsWith("libtapjoy")
    }

    fun inspectApk(apkFile: File): ApkAbiReport {
        val arm32 = mutableListOf<String>()
        val arm64 = mutableListOf<String>()
        var hasV7a = false
        var hasArm = false
        var hasV8a = false
        var hasUnity = false
        var hasMono = false
        var hasIl2Cpp = false
        var hasManagedDlls = false
        var hasUe4 = false

        ZipFile(apkFile).use { zip ->
            val entries = zip.entries()
            while (entries.hasMoreElements()) {
                val entry = entries.nextElement()
                val name = entry.name
                if (entry.isDirectory) continue
                if (name.startsWith("assets/bin/Data/Managed/") && name.endsWith(".dll")) {
                    hasManagedDlls = true
                }
                if (!name.endsWith(".so")) continue
                val libBase = name.substringAfterLast('/')
                when (libBase) {
                    "libunity.so" -> hasUnity = true
                    "libmono.so", "libmonobdwgc-2.0.so" -> hasMono = true
                    "libil2cpp.so" -> hasIl2Cpp = true
                    "libUE4.so" -> hasUe4 = true
                }
                when {
                    name.startsWith("lib/armeabi-v7a/") -> {
                        hasV7a = true
                        arm32.add(libBase)
                    }
                    name.startsWith("lib/armeabi/") -> {
                        hasArm = true
                        arm32.add(libBase)
                    }
                    name.startsWith("lib/arm64-v8a/") -> {
                        hasV8a = true
                        arm64.add(libBase)
                    }
                }
            }
        }
        val engine = when {
            hasUnity && hasIl2Cpp -> "Unity (IL2CPP)"
            hasUnity && (hasMono || hasManagedDlls) -> "Unity (Mono JIT)"
            hasUnity -> "Unity Engine"
            hasUe4 -> "Unreal Engine 4"
            else -> "Native C/C++"
        }
        val warnings = mutableListOf<String>()
        if (hasMono || hasManagedDlls) {
            warnings.add("Mono JIT detected (libmono.so + Managed/*.dll). For best results, place a matching arm64-v8a libmono.so in Emux32/shims/arm64-v8a/.")
        }
        return ApkAbiReport(
            hasArmeabiV7a = hasV7a,
            hasArmeabi = hasArm,
            hasArm64V8a = hasV8a,
            arm32Libraries = arm32.distinct(),
            arm64Libraries = arm64.distinct(),
            detectedEngine = engine,
            hasMonoJit = hasMono || hasManagedDlls,
            warnings = warnings
        )
    }

    fun recompileApk(
        context: Context,
        inputApk: File,
        outputApk: File,
        onProgress: (step: String, progress: Float) -> Unit
    ): ApkRecompileResult {
        val workDir = File(context.cacheDir, "recompiler_work_${System.currentTimeMillis()}")
        workDir.mkdirs()

        val unsignedApk = File(workDir, "unsigned.apk")
        val recompiledStats = mutableListOf<Pair<String, RecompileSoStats>>()

        try {
            onProgress("Inspecting 32-bit APK structure...", 0.05f)
            val report = inspectApk(inputApk)
            if (!report.hasArmeabiV7a && !report.hasArmeabi) {
                return ApkRecompileResult(
                    success = false,
                    errorMessage = if (report.hasArm64V8a) {
                        "This APK already contains native arm64-v8a libraries."
                    } else {
                        "No 32-bit ARM native libraries (armeabi-v7a / armeabi) found in APK."
                    }
                )
            }

            val sourceAbiPrefix = if (report.hasArmeabiV7a) "lib/armeabi-v7a/" else "lib/armeabi/"
            val soTempInDir = File(workDir, "in_so").apply { mkdirs() }
            val soTempOutDir = File(workDir, "out_so").apply { mkdirs() }

            // Extract and recompile all 32-bit .so files (both lib/<abi>/ and assets/**/armeabi*/**/*.so)
            val recompiledFiles = mutableMapOf<String, File>()
            val recompiledAssetFiles = mutableMapOf<String, File>()
            val promotedAssetEntryNames = mutableSetOf<String>()
            ZipFile(inputApk).use { zip ->
                val targetEntries = zip.entries().asSequence()
                    .filter { !it.isDirectory && it.name.startsWith(sourceAbiPrefix) && it.name.endsWith(".so") }
                    .toList()
                val assetSoEntries = zip.entries().asSequence()
                    .filter {
                        !it.isDirectory &&
                            it.name.startsWith("assets/") &&
                            it.name.endsWith(".so") &&
                            (it.name.contains("/armeabi-v7a/") || it.name.contains("/armeabi/"))
                    }
                    .toList()

                // Map real engine .so hidden inside assets/libs/armeabi*/ (e.g. Blood & Glory 6.3MB libunity.so / 3.7MB libmono.so)
                val assetSoByName = mutableMapOf<String, ZipEntry>()
                for (ae in assetSoEntries) {
                    val base = ae.name.substringAfterLast('/')
                    val existing = assetSoByName[base]
                    if (existing == null || ae.size > existing.size) {
                        assetSoByName[base] = ae
                    }
                }

                val totalLibs = targetEntries.size.coerceAtLeast(1)
                val customShimDir = outputApk.parentFile?.parentFile?.let { File(it, "shims/arm64-v8a") }
                var currentGuestBias = 0x01000000L
                targetEntries.forEachIndexed { idx, entry ->
                    val libName = entry.name.substringAfterLast('/')
                    val pct = 0.10f + (idx.toFloat() / totalLibs) * 0.55f

                    if (libName == "libc++_shared.so") {
                        EmuxLogger.i(TAG, "Skipping 32-bit libc++_shared.so; bundling host arm64-v8a STL for libemux_shim.so")
                        return@forEachIndexed
                    }

                    val customOverride = customShimDir?.let { File(it, libName) }?.takeIf { it.exists() && it.isFile }
                    if (customOverride != null) {
                        onProgress("Using native arm64-v8a override for $libName...", pct)
                        EmuxLogger.i(TAG, "Using custom arm64-v8a override: ${customOverride.absolutePath}")
                        recompiledFiles["lib/arm64-v8a/$libName"] = customOverride
                        recompiledStats.add(libName to RecompileSoStats(success = true))
                        return@forEachIndexed
                    }

                    val inSo = File(soTempInDir, libName)
                    val outSo = File(soTempOutDir, libName)

                    // Replace dead/legacy SDKs (e.g. libmzwinject.so, libgwallet.so, libIAP.so, libAmazonIapV2Bridge.so)
                    // with a clean 16KB-aligned 64-bit neutral stub exporting identical JNI_OnLoad/Java_* symbols.
                    if (shouldStubLegacySdk(libName)) {
                        onProgress("Generating 64-bit neutral stub for $libName...", pct)
                        EmuxLogger.i(TAG, "Stubbing dead/legacy SDK $libName (preserving all JNI_OnLoad/Java_* exports)")
                        zip.getInputStream(entry).use { input ->
                            FileOutputStream(inSo).use { output -> input.copyTo(output) }
                        }
                        val stubStats = NativeRecompiler.generateStubSharedLibrary(inSo.absolutePath, outSo.absolutePath)
                        recompiledStats.add("$libName [STUB]" to stubStats)
                        if (!stubStats.success || !outSo.exists()) {
                            return ApkRecompileResult(
                                success = false,
                                recompiledLibs = recompiledStats,
                                errorMessage = "Failed to generate 64-bit stub for $libName: ${stubStats.errorMessage}"
                            )
                        }
                        EmuxLogger.i(TAG, "$libName -> 64-bit STUB OK (exports=${stubStats.exportedFunctions})")
                        recompiledFiles["lib/arm64-v8a/$libName"] = outSo
                        return@forEachIndexed
                    }

                    // Promote real engine .so from assets/libs/armeabi*/ directly to lib/arm64-v8a/
                    // when lib/armeabi-v7a/ only holds a tiny custom ELF32 proxy linker (W^X/SELinux safe).
                    val assetCandidate = assetSoByName[libName]
                    val sourceEntry = if (assetCandidate != null && assetCandidate.size > entry.size * 2) {
                        promotedAssetEntryNames.add(assetCandidate.name)
                        EmuxLogger.i(
                            TAG,
                            "Promoting ${assetCandidate.name} (${assetCandidate.size}B) over proxy ${entry.name} (${entry.size}B) -> lib/arm64-v8a/$libName"
                        )
                        assetCandidate
                    } else {
                        entry
                    }

                    onProgress("Recompiling $libName (ARM32 -> AArch64)...", pct)
                    EmuxLogger.i(TAG, "Recompiling $libName at guestBias=0x${currentGuestBias.toString(16)}...")

                    zip.getInputStream(sourceEntry).use { input ->
                        FileOutputStream(inSo).use { output -> input.copyTo(output) }
                    }

                    val stats = NativeRecompiler.recompileSharedLibrary(
                        inSo.absolutePath,
                        outSo.absolutePath,
                        currentGuestBias
                    )
                    recompiledStats.add(libName to stats)
                    if (!stats.success || !outSo.exists()) {
                        return ApkRecompileResult(
                            success = false,
                            recompiledLibs = recompiledStats,
                            errorMessage = "Failed to recompile $libName: ${stats.errorMessage}"
                        )
                    }
                    // Align next library bias to 1MB boundary
                    currentGuestBias = (stats.nextGuestBias + 0xFFFFFL) and -0x100000L
                    EmuxLogger.i(
                        TAG,
                        "$libName -> AArch64 OK (decoded=${stats.decodedInsns}, translated=${stats.translatedInsns}, plt=${stats.pltResolved}, exports=${stats.exportedFunctions})"
                    )
                    recompiledFiles["lib/arm64-v8a/$libName"] = outSo
                }

                // Recompile any remaining non-promoted 32-bit .so files hidden inside assets/
                assetSoEntries.forEachIndexed { idx, entry ->
                    if (entry.name in promotedAssetEntryNames) return@forEachIndexed
                    val libName = entry.name.substringAfterLast('/')
                    onProgress("Recompiling asset $libName (ARM32 -> AArch64)...", 0.65f)
                    EmuxLogger.i(TAG, "Recompiling asset .so ${entry.name} at guestBias=0x${currentGuestBias.toString(16)}...")

                    val inSo = File(soTempInDir, "asset_${idx}_$libName")
                    val outSo = File(soTempOutDir, "asset_${idx}_$libName")
                    zip.getInputStream(entry).use { input ->
                        FileOutputStream(inSo).use { output -> input.copyTo(output) }
                    }
                    val stats = NativeRecompiler.recompileSharedLibrary(
                        inSo.absolutePath,
                        outSo.absolutePath,
                        currentGuestBias
                    )
                    recompiledStats.add("assets/$libName" to stats)
                    if (stats.success && outSo.exists()) {
                        currentGuestBias = (stats.nextGuestBias + 0xFFFFFL) and -0x100000L
                        recompiledAssetFiles[entry.name] = outSo
                        EmuxLogger.i(TAG, "asset/$libName -> AArch64 OK (decoded=${stats.decodedInsns}, exports=${stats.exportedFunctions})")
                    } else {
                        EmuxLogger.w(TAG, "Failed to recompile asset ${entry.name}: ${stats.errorMessage}")
                    }
                }

                // Inject libemux_shim.so and libc++_shared.so (from nativeLibraryDir or fallback to host APK lib/arm64-v8a/)
                val shimFile = resolveHostNativeLib(context, workDir, "libemux_shim.so")
                    ?: return ApkRecompileResult(
                        success = false,
                        recompiledLibs = recompiledStats,
                        errorMessage = "Internal error: libemux_shim.so not found in Emux32 host package."
                    )
                recompiledFiles["lib/arm64-v8a/libemux_shim.so"] = shimFile

                val cppShared = resolveHostNativeLib(context, workDir, "libc++_shared.so")
                if (cppShared != null) {
                    recompiledFiles["lib/arm64-v8a/libc++_shared.so"] = cppShared
                } else {
                    EmuxLogger.w(TAG, "libc++_shared.so not found in host package; relying on static STL or system STL")
                }

                // Isolated fork() dlopen verification of recompiled .so libraries (preloading host STL, shim & sibling .so)
                val preloadList = buildList {
                    cppShared?.let { add(it.absolutePath) }
                    add(shimFile.absolutePath)
                    for ((p, f) in recompiledFiles) {
                        if (!p.endsWith("libemux_shim.so") && !p.endsWith("libc++_shared.so")) {
                            add(f.absolutePath)
                        }
                    }
                }
                for ((entryPath, soFile) in recompiledFiles) {
                    if (entryPath.endsWith("libemux_shim.so") || entryPath.endsWith("libc++_shared.so")) continue
                    val verify = NativeRecompiler.verifyRecompiledSo(soFile.absolutePath, preloadList)
                    EmuxLogger.i(TAG, "[VerifyLoad] ${entryPath.substringAfterLast('/')} -> $verify")
                }

                onProgress("Repackaging, patching manifest & aligning 64-bit APK...", 0.72f)
                val countingOut = CountingOutputStream(BufferedOutputStream(FileOutputStream(unsignedApk)))
                ZipOutputStream(countingOut).use { zos ->
                    // Copy non-native, non-signature entries
                    val allEntries = zip.entries().asSequence().toList()
                    for (entry in allEntries) {
                        val name = entry.name
                        if (entry.isDirectory) continue
                        if (isSignatureEntry(name)) continue
                        if (name.startsWith("lib/armeabi-v7a/") ||
                            name.startsWith("lib/armeabi/") ||
                            name.startsWith("lib/x86/") ||
                            name.startsWith("lib/x86_64/") ||
                            name.startsWith("lib/arm64-v8a/")
                        ) {
                            continue
                        }

                        if (recompiledAssetFiles.containsKey(name) || name in promotedAssetEntryNames) {
                            continue
                        }

                        var bytes = zip.getInputStream(entry).use { it.readBytes() }
                        if (name == "AndroidManifest.xml") {
                            bytes = AxmlManifestPatcher.patchManifest(bytes)
                        } else if (name.endsWith(".dex") && !name.contains('/')) {
                            bytes = DexPatcher.patchDexIfNeeded(bytes)
                        }
                        if (name == "resources.arsc") {
                            zos.flush()
                            writeStoredAligned(zos, name, bytes, 4, countingOut.bytesWritten)
                        } else {
                            val outEntry = ZipEntry(name).apply {
                                method = ZipEntry.DEFLATED
                            }
                            zos.putNextEntry(outEntry)
                            zos.write(bytes)
                            zos.closeEntry()
                        }
                    }

                    for ((entryName, file) in recompiledAssetFiles) {
                        val bytes = FileInputStream(file).use { it.readBytes() }
                        val outEntry = ZipEntry(entryName).apply { method = ZipEntry.DEFLATED }
                        zos.putNextEntry(outEntry)
                        zos.write(bytes)
                        zos.closeEntry()
                    }

                    // Write all recompiled arm64-v8a .so files + libemux_shim.so as STORED with exact 16KB alignment (compatible with both 4KB & 16KB page devices)
                    for ((entryName, file) in recompiledFiles) {
                        val bytes = FileInputStream(file).use { it.readBytes() }
                        zos.flush()
                        writeStoredAligned(zos, entryName, bytes, 16384, countingOut.bytesWritten)
                    }
                }
            }

            onProgress("Signing 64-bit APK (v1/v2/v3)...", 0.88f)
            outputApk.parentFile?.mkdirs()
            if (outputApk.exists()) outputApk.delete()
            ApkSignerHelper.signApk(context, unsignedApk, outputApk, minSdkVersion = 21)

            onProgress("Recompilation complete!", 1.0f)
            EmuxLogger.i(TAG, "Generated signed 64-bit APK: ${outputApk.absolutePath}")
            return ApkRecompileResult(
                success = true,
                outputApk = outputApk,
                recompiledLibs = recompiledStats
            )
        } catch (t: Throwable) {
            EmuxLogger.e(TAG, "APK recompilation failed: ${t.message}")
            return ApkRecompileResult(
                success = false,
                recompiledLibs = recompiledStats,
                errorMessage = t.message ?: "Unknown error during APK recompilation"
            )
        } finally {
            workDir.deleteRecursively()
        }
    }

    private fun resolveHostNativeLib(context: Context, workDir: File, libName: String): File? {
        val nativeLibDir = File(context.applicationInfo.nativeLibraryDir)
        val direct = File(nativeLibDir, libName)
        if (direct.exists() && direct.isFile) return direct

        val hostApks = buildList {
            context.applicationInfo.sourceDir?.let { add(it) }
            context.applicationInfo.splitSourceDirs?.let { addAll(it) }
        }
        val entryPath = "lib/arm64-v8a/$libName"
        for (apkPath in hostApks) {
            val apkFile = File(apkPath)
            if (!apkFile.exists()) continue
            ZipFile(apkFile).use { zip ->
                val entry = zip.getEntry(entryPath)
                if (entry != null && !entry.isDirectory) {
                    val outFile = File(workDir, libName)
                    zip.getInputStream(entry).use { input ->
                        FileOutputStream(outFile).use { output -> input.copyTo(output) }
                    }
                    EmuxLogger.i(TAG, "Extracted $libName from host APK ($apkPath)")
                    return outFile
                }
            }
        }
        return null
    }

    private fun isSignatureEntry(name: String): Boolean {
        if (!name.startsWith("META-INF/")) return false
        val upper = name.uppercase()
        return upper == "META-INF/MANIFEST.MF" ||
            upper.endsWith(".SF") ||
            upper.endsWith(".RSA") ||
            upper.endsWith(".DSA") ||
            upper.endsWith(".EC")
    }

    private class CountingOutputStream(out: OutputStream) : FilterOutputStream(out) {
        var bytesWritten: Long = 0L
            private set

        override fun write(b: Int) {
            out.write(b)
            bytesWritten++
        }

        override fun write(b: ByteArray, off: Int, len: Int) {
            out.write(b, off, len)
            bytesWritten += len
        }
    }

    private fun writeStoredAligned(
        zos: ZipOutputStream,
        entryName: String,
        data: ByteArray,
        alignment: Int,
        exactOffset: Long
    ) {
        val crc = CRC32().apply { update(data) }.value
        val nameBytes = entryName.toByteArray(Charsets.UTF_8)
        val headerSize = 30L + nameBytes.size
        val rem = ((exactOffset + headerSize) % alignment).toInt()
        val pad = if (rem == 0) 0 else (alignment - rem)

        val entry = ZipEntry(entryName).apply {
            method = ZipEntry.STORED
            size = data.size.toLong()
            compressedSize = data.size.toLong()
            this.crc = crc
            if (pad > 0) {
                extra = ByteArray(pad)
            }
        }
        zos.putNextEntry(entry)
        zos.write(data)
        zos.closeEntry()
    }
}
