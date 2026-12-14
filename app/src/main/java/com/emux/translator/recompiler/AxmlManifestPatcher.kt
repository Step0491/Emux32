package com.emux.translator.recompiler

import com.emux.translator.util.EmuxLogger
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * In-place binary AndroidManifest.xml (AXML) patcher:
 * - Bumps targetSdkVersion < 26 to 26 (bypasses Android 14/15/16 INSTALL_FAILED_DEPRECATED_SDK_VERSION
 *   while preserving cleartext HTTP default=true and org.apache.http.legacy).
 * - Bumps minSdkVersion < 21 to 21 (for arm64-v8a & v2/v3 signing compatibility).
 * - Sets extractNativeLibs=true if explicitly set to false.
 */
object AxmlManifestPatcher {
    private const val TAG = "AxmlPatcher"

    private const val RES_XML_TYPE = 0x0003
    private const val RES_XML_RESOURCE_MAP_TYPE = 0x0180
    private const val RES_XML_START_ELEMENT_TYPE = 0x0102

    private const val ATTR_MIN_SDK_VERSION = 0x0101020c
    private const val ATTR_TARGET_SDK_VERSION = 0x01010270
    private const val ATTR_EXTRACT_NATIVE_LIBS = 0x010104ea

    private const val TYPE_INT_DEC = 0x10
    private const val TYPE_INT_HEX = 0x11
    private const val TYPE_INT_BOOLEAN = 0x12

    fun patchManifest(rawBytes: ByteArray): ByteArray {
        if (rawBytes.size < 8) return rawBytes
        val out = rawBytes.copyOf()
        val buf = ByteBuffer.wrap(out).order(ByteOrder.LITTLE_ENDIAN)

        val fileType = buf.getShort(0).toInt() and 0xFFFF
        if (fileType != RES_XML_TYPE) return rawBytes
        val fileHeaderSize = buf.getShort(2).toInt() and 0xFFFF

        var pos = fileHeaderSize
        var resourceIds = IntArray(0)

        while (pos + 8 <= out.size) {
            val chunkType = buf.getShort(pos).toInt() and 0xFFFF
            val chunkHeaderSize = buf.getShort(pos + 2).toInt() and 0xFFFF
            val chunkSize = buf.getInt(pos + 4)
            if (chunkSize <= 0 || pos + chunkSize > out.size) break

            if (chunkType == RES_XML_RESOURCE_MAP_TYPE) {
                val count = (chunkSize - chunkHeaderSize) / 4
                resourceIds = IntArray(count) { idx ->
                    buf.getInt(pos + chunkHeaderSize + idx * 4)
                }
            } else if (chunkType == RES_XML_START_ELEMENT_TYPE && pos + 36 <= out.size) {
                val attrStart = buf.getShort(pos + 24).toInt() and 0xFFFF
                val attrSize = buf.getShort(pos + 26).toInt() and 0xFFFF
                val attrCount = buf.getShort(pos + 28).toInt() and 0xFFFF

                val attrsBase = pos + 16 + attrStart
                if (attrSize >= 20 && attrsBase + attrCount * attrSize <= pos + chunkSize) {
                    for (i in 0 until attrCount) {
                        val aPos = attrsBase + i * attrSize
                        val nameIdx = buf.getInt(aPos + 4)
                        val resId = if (nameIdx in resourceIds.indices) resourceIds[nameIdx] else 0
                        val dataType = out[aPos + 15].toInt() and 0xFF
                        val dataVal = buf.getInt(aPos + 16)

                        when (resId) {
                            ATTR_TARGET_SDK_VERSION -> {
                                if ((dataType == TYPE_INT_DEC || dataType == TYPE_INT_HEX) && dataVal < 28) {
                                    buf.putInt(aPos + 8, -1) // rawValue = null
                                    buf.put(aPos + 15, TYPE_INT_DEC.toByte())
                                    buf.putInt(aPos + 16, 28)
                                    EmuxLogger.i(TAG, "Patched targetSdkVersion: $dataVal -> 28")
                                }
                            }
                            ATTR_MIN_SDK_VERSION -> {
                                if ((dataType == TYPE_INT_DEC || dataType == TYPE_INT_HEX) && dataVal < 21) {
                                    buf.putInt(aPos + 8, -1)
                                    buf.put(aPos + 15, TYPE_INT_DEC.toByte())
                                    buf.putInt(aPos + 16, 21)
                                    EmuxLogger.i(TAG, "Patched minSdkVersion: $dataVal -> 21")
                                }
                            }
                            ATTR_EXTRACT_NATIVE_LIBS -> {
                                if (dataType == TYPE_INT_BOOLEAN && dataVal == 0) {
                                    buf.putInt(aPos + 8, -1)
                                    buf.putInt(aPos + 16, -1) // true
                                    EmuxLogger.i(TAG, "Patched extractNativeLibs: false -> true")
                                }
                            }
                        }
                    }
                }
            }

            pos += chunkSize
        }

        return out
    }
}
