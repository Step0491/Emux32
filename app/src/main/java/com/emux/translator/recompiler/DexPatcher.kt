package com.emux.translator.recompiler

import com.emux.translator.util.EmuxLogger
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.MessageDigest
import java.util.zip.Adler32

/**
 * In-place DEX bytecode patcher for neutralizing legacy repackager anti-tamper hooks
 * (e.g. Muzhiwan PopUtils.xiaozemaliya signature-hash check calling System.exit(0) after APK re-signing).
 * Recomputes valid DEX SHA-1 signature and Adler32 checksum after patching.
 */
object DexPatcher {
    private const val TAG = "DexPatcher"

    // (classDescriptor, methodName) pairs whose body is neutralized to `return-void` (0x000e)
    private val VOID_NOOP_METHODS = setOf(
        "Lcom/muzhiwan/embed/sdk/PopUtils;" to "xiaozemaliya"
    )

    fun patchDexIfNeeded(rawBytes: ByteArray): ByteArray {
        if (rawBytes.size < 112) return rawBytes
        if (rawBytes[0] != 'd'.code.toByte() ||
            rawBytes[1] != 'e'.code.toByte() ||
            rawBytes[2] != 'x'.code.toByte() ||
            rawBytes[3] != '\n'.code.toByte()
        ) {
            return rawBytes
        }

        val out = rawBytes.copyOf()
        val buf = ByteBuffer.wrap(out).order(ByteOrder.LITTLE_ENDIAN)

        val stringIdsSize = buf.getInt(56)
        val stringIdsOff = buf.getInt(60)
        val typeIdsSize = buf.getInt(64)
        val typeIdsOff = buf.getInt(68)
        val methodIdsSize = buf.getInt(88)
        val methodIdsOff = buf.getInt(92)
        val classDefsSize = buf.getInt(96)
        val classDefsOff = buf.getInt(100)

        if (stringIdsSize <= 0 || typeIdsSize <= 0 || methodIdsSize <= 0 || classDefsSize <= 0) {
            return rawBytes
        }

        fun readUleb128(posRef: IntArray): Int {
            var result = 0
            var shift = 0
            while (posRef[0] < out.size) {
                val b = out[posRef[0]++].toInt() and 0xFF
                result = result or ((b and 0x7F) shl shift)
                if ((b and 0x80) == 0) break
                shift += 7
            }
            return result
        }

        fun readDexString(strIdx: Int): String? {
            if (strIdx < 0 || strIdx >= stringIdsSize) return null
            val dataOff = buf.getInt(stringIdsOff + strIdx * 4)
            if (dataOff <= 0 || dataOff >= out.size) return null
            val p = intArrayOf(dataOff)
            readUleb128(p) // utf16_size
            val start = p[0]
            var end = start
            while (end < out.size && out[end] != 0.toByte()) end++
            return String(out, start, end - start, Charsets.UTF_8)
        }

        fun readTypeDescriptor(typeIdx: Int): String? {
            if (typeIdx < 0 || typeIdx >= typeIdsSize) return null
            val descIdx = buf.getInt(typeIdsOff + typeIdx * 4)
            return readDexString(descIdx)
        }

        fun readMethodName(methodIdx: Int): String? {
            if (methodIdx < 0 || methodIdx >= methodIdsSize) return null
            val nameIdx = buf.getInt(methodIdsOff + methodIdx * 8 + 4)
            return readDexString(nameIdx)
        }

        val targetClasses = VOID_NOOP_METHODS.map { it.first }.toSet()
        var patchedCount = 0

        for (i in 0 until classDefsSize) {
            val cdPos = classDefsOff + i * 32
            if (cdPos + 32 > out.size) break
            val classTypeIdx = buf.getInt(cdPos)
            val classDesc = readTypeDescriptor(classTypeIdx) ?: continue
            if (classDesc !in targetClasses) continue

            val classDataOff = buf.getInt(cdPos + 24)
            if (classDataOff <= 0 || classDataOff >= out.size) continue

            val p = intArrayOf(classDataOff)
            val staticFieldsSize = readUleb128(p)
            val instanceFieldsSize = readUleb128(p)
            val directMethodsSize = readUleb128(p)
            val virtualMethodsSize = readUleb128(p)

            // Skip encoded_field entries (field_idx_diff, access_flags)
            repeat(staticFieldsSize + instanceFieldsSize) {
                readUleb128(p)
                readUleb128(p)
            }

            fun processMethods(count: Int) {
                var methodIdx = 0
                repeat(count) {
                    methodIdx += readUleb128(p)
                    readUleb128(p) // access_flags
                    val codeOff = readUleb128(p)
                    val mName = readMethodName(methodIdx)
                    if (mName != null && (classDesc to mName) in VOID_NOOP_METHODS && codeOff > 0 && codeOff + 18 <= out.size) {
                        val insnsSize = buf.getInt(codeOff + 12)
                        if (insnsSize >= 1) {
                            // Patch first 16-bit code unit to `return-void` (0x000e)
                            buf.putShort(codeOff + 16, 0x000E.toShort())
                            patchedCount++
                            EmuxLogger.i(TAG, "Neutralized anti-tamper method $classDesc->$mName at codeOff=0x${codeOff.toString(16)}")
                        }
                    }
                }
            }

            processMethods(directMethodsSize)
            processMethods(virtualMethodsSize)
        }

        if (patchedCount == 0) return rawBytes

        // Recompute DEX SHA-1 signature (bytes 12..31 over 32..end)
        val sha1 = MessageDigest.getInstance("SHA-1")
        sha1.update(out, 32, out.size - 32)
        val digest = sha1.digest()
        System.arraycopy(digest, 0, out, 12, 20)

        // Recompute DEX Adler32 checksum (bytes 8..11 over 12..end)
        val adler = Adler32()
        adler.update(out, 12, out.size - 12)
        buf.putInt(8, adler.value.toInt())

        return out
    }
}
