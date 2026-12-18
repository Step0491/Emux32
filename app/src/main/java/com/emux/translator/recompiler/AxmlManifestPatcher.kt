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
    private const val RES_STRING_POOL_TYPE = 0x0001
    private const val RES_XML_RESOURCE_MAP_TYPE = 0x0180
    private const val RES_XML_START_ELEMENT_TYPE = 0x0102

    private const val UTF8_FLAG = 1 shl 8

    private const val ATTR_MIN_SDK_VERSION = 0x0101020c
    private const val ATTR_TARGET_SDK_VERSION = 0x01010270
    private const val ATTR_EXTRACT_NATIVE_LIBS = 0x010104ea

    private const val TYPE_INT_DEC = 0x10
    private const val TYPE_INT_HEX = 0x11
    private const val TYPE_INT_BOOLEAN = 0x12

    // Replace dead wrapper/crack launcher activities that were dynamically loaded from writable JARs
    private val STRING_REPLACEMENTS = mapOf(
        "com.muzhiwan.embed.MzwActivity" to "com.unity3d.player.UnityPlayerActivity"
    )

    fun patchManifest(rawBytes: ByteArray): ByteArray {
        if (rawBytes.size < 8) return rawBytes
        val out = rewriteStringPoolIfNeeded(rawBytes.copyOf())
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
                                if ((dataType == TYPE_INT_DEC || dataType == TYPE_INT_HEX) && dataVal < 30) {
                                    buf.putInt(aPos + 8, -1) // rawValue = null
                                    buf.put(aPos + 15, TYPE_INT_DEC.toByte())
                                    buf.putInt(aPos + 16, 30)
                                    EmuxLogger.i(TAG, "Patched targetSdkVersion: $dataVal -> 30")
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

    private fun rewriteStringPoolIfNeeded(data: ByteArray): ByteArray {
        val buf = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN)
        if ((buf.getShort(0).toInt() and 0xFFFF) != RES_XML_TYPE) return data
        val fileHeaderSize = buf.getShort(2).toInt() and 0xFFFF
        if (fileHeaderSize + 28 > data.size) return data
        val spPos = fileHeaderSize
        val spType = buf.getShort(spPos).toInt() and 0xFFFF
        val spHeaderSize = buf.getShort(spPos + 2).toInt() and 0xFFFF
        val spSize = buf.getInt(spPos + 4)
        if (spType != RES_STRING_POOL_TYPE || spSize <= spHeaderSize || spPos + spSize > data.size) return data

        val stringCount = buf.getInt(spPos + 8)
        val styleCount = buf.getInt(spPos + 12)
        val flags = buf.getInt(spPos + 16)
        val stringsStart = buf.getInt(spPos + 20)
        val stylesStart = buf.getInt(spPos + 24)
        val isUtf8 = (flags and UTF8_FLAG) != 0
        if (stringCount <= 0 || styleCount != 0) return data

        val offsetsBase = spPos + spHeaderSize
        val strDataBase = spPos + stringsStart
        val decoded = ArrayList<String>(stringCount)
        var changed = false

        for (i in 0 until stringCount) {
            val relOff = buf.getInt(offsetsBase + i * 4)
            val p = strDataBase + relOff
            if (p < strDataBase || p >= spPos + spSize) return data
            val s = if (isUtf8) {
                var c = p
                val u16Len = data[c].toInt() and 0xFF
                c += if ((u16Len and 0x80) != 0) 2 else 1
                var u8Len = data[c].toInt() and 0xFF
                if ((u8Len and 0x80) != 0) {
                    u8Len = ((u8Len and 0x7F) shl 8) or (data[c + 1].toInt() and 0xFF)
                    c += 2
                } else {
                    c += 1
                }
                if (c + u8Len > spPos + spSize) return data
                String(data, c, u8Len, Charsets.UTF_8)
            } else {
                var u16Len = buf.getShort(p).toInt() and 0xFFFF
                var c = p + 2
                if ((u16Len and 0x8000) != 0) {
                    u16Len = ((u16Len and 0x7FFF) shl 16) or (buf.getShort(c).toInt() and 0xFFFF)
                    c += 2
                }
                if (c + u16Len * 2 > spPos + spSize) return data
                String(data, c, u16Len * 2, Charsets.UTF_16LE)
            }
            val replacement = STRING_REPLACEMENTS[s]
            if (replacement != null) {
                EmuxLogger.i(TAG, "Rewriting manifest activity string: '$s' -> '$replacement'")
                decoded.add(replacement)
                changed = true
            } else {
                decoded.add(s)
            }
        }

        if (!changed) return data

        val newOffsets = IntArray(stringCount)
        val poolBytes = ArrayList<Byte>(spSize)
        fun writeU8(v: Int) { poolBytes.add((v and 0xFF).toByte()) }
        fun writeU16(v: Int) {
            poolBytes.add((v and 0xFF).toByte())
            poolBytes.add(((v ushr 8) and 0xFF).toByte())
        }

        for (i in 0 until stringCount) {
            newOffsets[i] = poolBytes.size
            val s = decoded[i]
            if (isUtf8) {
                val utf8 = s.toByteArray(Charsets.UTF_8)
                val u16Len = s.length
                if (u16Len >= 0x80) {
                    writeU8(((u16Len ushr 8) and 0x7F) or 0x80)
                    writeU8(u16Len and 0xFF)
                } else {
                    writeU8(u16Len)
                }
                if (utf8.size >= 0x80) {
                    writeU8(((utf8.size ushr 8) and 0x7F) or 0x80)
                    writeU8(utf8.size and 0xFF)
                } else {
                    writeU8(utf8.size)
                }
                for (b in utf8) poolBytes.add(b)
                writeU8(0)
            } else {
                val utf16 = s.toByteArray(Charsets.UTF_16LE)
                val u16Len = s.length
                if (u16Len >= 0x8000) {
                    writeU16(((u16Len ushr 16) and 0x7FFF) or 0x8000)
                    writeU16(u16Len and 0xFFFF)
                } else {
                    writeU16(u16Len)
                }
                for (b in utf16) poolBytes.add(b)
                writeU16(0)
            }
        }
        while (poolBytes.size % 4 != 0) writeU8(0)

        val newStringsStart = spHeaderSize + stringCount * 4
        val newSpSize = newStringsStart + poolBytes.size
        val tailStart = spPos + spSize
        val tailSize = data.size - tailStart
        val newTotalSize = fileHeaderSize + newSpSize + tailSize

        val rebuilt = ByteArray(newTotalSize)
        val outBuf = ByteBuffer.wrap(rebuilt).order(ByteOrder.LITTLE_ENDIAN)
        System.arraycopy(data, 0, rebuilt, 0, fileHeaderSize)
        outBuf.putInt(4, newTotalSize)

        outBuf.putShort(spPos, RES_STRING_POOL_TYPE.toShort())
        outBuf.putShort(spPos + 2, spHeaderSize.toShort())
        outBuf.putInt(spPos + 4, newSpSize)
        outBuf.putInt(spPos + 8, stringCount)
        outBuf.putInt(spPos + 12, 0)
        outBuf.putInt(spPos + 16, flags)
        outBuf.putInt(spPos + 20, newStringsStart)
        outBuf.putInt(spPos + 24, if (stylesStart == 0) 0 else newSpSize)

        for (i in 0 until stringCount) {
            outBuf.putInt(spPos + spHeaderSize + i * 4, newOffsets[i])
        }
        val dstStrBase = spPos + newStringsStart
        for (i in poolBytes.indices) {
            rebuilt[dstStrBase + i] = poolBytes[i]
        }
        System.arraycopy(data, tailStart, rebuilt, spPos + newSpSize, tailSize)
        return rebuilt
    }
}
