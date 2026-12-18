package com.emux.translator.nativebridge

import android.util.Log

data class RecompileSoStats(
    val success: Boolean,
    val decodedInsns: Int = 0,
    val translatedInsns: Int = 0,
    val fallbackInsns: Int = 0,
    val exportedFunctions: Int = 0,
    val pltResolved: Int = 0,
    val unresolvedBranches: Int = 0,
    val codeBytes: Long = 0,
    val nextGuestBias: Long = 0x01000000L,
    val errorMessage: String? = null
)

object NativeRecompiler {
    private const val TAG = "NativeRecompiler"

    @Volatile
    var isLoaded: Boolean = false
        private set

    init {
        try {
            System.loadLibrary("emux_recompiler")
            isLoaded = true
            Log.i(TAG, "libemux_recompiler.so loaded successfully.")
        } catch (e: UnsatisfiedLinkError) {
            Log.e(TAG, "Failed to load libemux_recompiler.so", e)
        }
    }

    external fun nativeInspectElf(inputSoPath: String): String
    external fun nativeRecompileSo(inputSoPath: String, outputSoPath: String, guestBias: Long): String
    external fun nativeGenerateStubSo(inputSoPath: String, outputSoPath: String): String
    external fun nativeVerifyElf64Load(soPath: String, preloadPaths: Array<String>): String

    fun verifyRecompiledSo(soPath: String, preloadPaths: List<String>): String {
        if (!isLoaded) return "NOT_LOADED"
        return nativeVerifyElf64Load(soPath, preloadPaths.toTypedArray())
    }

    fun generateStubSharedLibrary(
        inputSoPath: String,
        outputSoPath: String
    ): RecompileSoStats {
        if (!isLoaded) {
            return RecompileSoStats(success = false, errorMessage = "Native recompiler library not loaded")
        }
        val raw = nativeGenerateStubSo(inputSoPath, outputSoPath)
        if (!raw.startsWith("OK|")) {
            return RecompileSoStats(success = false, errorMessage = raw.removePrefix("ERROR: "))
        }
        val exports = raw.substringAfter("exports=", "0").toIntOrNull() ?: 0
        return RecompileSoStats(
            success = true,
            exportedFunctions = exports
        )
    }

    fun recompileSharedLibrary(
        inputSoPath: String,
        outputSoPath: String,
        guestBias: Long = 0x01000000L
    ): RecompileSoStats {
        if (!isLoaded) {
            return RecompileSoStats(success = false, errorMessage = "Native recompiler library not loaded")
        }
        val raw = nativeRecompileSo(inputSoPath, outputSoPath, guestBias)
        if (!raw.startsWith("OK|")) {
            return RecompileSoStats(success = false, errorMessage = raw.removePrefix("ERROR: "))
        }
        val map = raw.removePrefix("OK|")
            .split("|")
            .mapNotNull { part ->
                val idx = part.indexOf('=')
                if (idx > 0) part.substring(0, idx) to part.substring(idx + 1) else null
            }
            .toMap()

        return RecompileSoStats(
            success = true,
            decodedInsns = map["decoded"]?.toIntOrNull() ?: 0,
            translatedInsns = map["translated"]?.toIntOrNull() ?: 0,
            fallbackInsns = map["fallback"]?.toIntOrNull() ?: 0,
            exportedFunctions = map["exports"]?.toIntOrNull() ?: 0,
            pltResolved = map["pltResolved"]?.toIntOrNull() ?: 0,
            unresolvedBranches = map["unresolvedBranches"]?.toIntOrNull() ?: 0,
            codeBytes = map["codeBytes"]?.toLongOrNull() ?: 0L,
            nextGuestBias = map["nextBias"]?.toLongOrNull() ?: (guestBias + 0x01000000L)
        )
    }
}
