#include <android/log.h>
#include <jni.h>

#include "a64_emitter.h"
#include "elf32_parser.h"
#include "elf64_writer.h"

#include <sstream>
#include <string>

#define REC_TAG "EmuxRecompiler"
#define REC_LOGI(...) __android_log_print(ANDROID_LOG_INFO, REC_TAG, __VA_ARGS__)
#define REC_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, REC_TAG, __VA_ARGS__)

namespace {

std::string jstringToStd(JNIEnv* env, jstring jstr) {
    if (!jstr) return "";
    const char* chars = env->GetStringUTFChars(jstr, nullptr);
    if (!chars) return "";
    std::string out(chars);
    env->ReleaseStringUTFChars(jstr, chars);
    return out;
}

} // namespace

extern "C" {

JNIEXPORT jstring JNICALL
Java_com_emux_translator_nativebridge_NativeRecompiler_nativeInspectElf(
    JNIEnv* env,
    jobject /* thiz */,
    jstring inputSoPath
) {
    std::string path = jstringToStd(env, inputSoPath);
    emux::recompiler::Elf32Parser parser;
    emux::recompiler::Elf32Image img;
    std::string err;

    std::ostringstream oss;
    if (!parser.parseFile(path, 0x01000000u, img, err)) {
        oss << "ERROR: " << err;
        return env->NewStringUTF(oss.str().c_str());
    }

    oss << "OK|machine=EM_ARM|segments=" << img.segments.size()
        << "|exports=" << img.exports.size()
        << "|imports=" << img.imports.size()
        << "|pltStubs=" << img.pltStubMap.size()
        << "|relocs=" << img.relocations.size()
        << "|vaddrSpan=" << (img.maxVaddr - img.minVaddr);
    return env->NewStringUTF(oss.str().c_str());
}

JNIEXPORT jstring JNICALL
Java_com_emux_translator_nativebridge_NativeRecompiler_nativeRecompileSo(
    JNIEnv* env,
    jobject /* thiz */,
    jstring inputSoPath,
    jstring outputSoPath,
    jlong guestBias
) {
    std::string inPath = jstringToStd(env, inputSoPath);
    std::string outPath = jstringToStd(env, outputSoPath);
    uint32_t bias = static_cast<uint32_t>(guestBias & 0xFFFFFFFFLL);

    REC_LOGI("Recompiling ELF32 -> ELF64 (bias=0x%x): %s -> %s", bias, inPath.c_str(), outPath.c_str());

    emux::recompiler::Elf32Parser parser;
    emux::recompiler::Elf32Image img;
    std::string err;
    if (!parser.parseFile(inPath, bias, img, err)) {
        REC_LOGE("Parse failed (%s): %s", inPath.c_str(), err.c_str());
        return env->NewStringUTF(("ERROR: " + err).c_str());
    }

    emux::recompiler::A64Emitter emitter;
    emux::recompiler::A64EmitResult emitted = emitter.emitFromElf32(img);

    if (!emux::recompiler::Elf64Writer::writeSharedLibrary(outPath, img, emitted, err)) {
        REC_LOGE("ELF64 write failed (%s): %s", outPath.c_str(), err.c_str());
        return env->NewStringUTF(("ERROR: " + err).c_str());
    }

    std::ostringstream oss;
    oss << "OK|decoded=" << emitted.stats.decodedInsns
        << "|translated=" << emitted.stats.translatedInsns
        << "|fallback=" << emitted.stats.fallbackInsns
        << "|exports=" << emitted.stats.exportedFunctions
        << "|pltResolved=" << emitted.stats.pltCallsResolved
        << "|unresolvedBranches=" << emitted.stats.unresolvedBranches
        << "|codeBytes=" << emitted.textBytes.size()
        << "|nextBias=" << img.maxVaddr;

    REC_LOGI("Recompile success: %s", oss.str().c_str());
    return env->NewStringUTF(oss.str().c_str());
}

} // extern "C"
