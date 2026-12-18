#include <android/log.h>
#include <jni.h>

#include "a64_emitter.h"
#include "elf32_parser.h"
#include "elf64_writer.h"

#include <dlfcn.h>
#include <signal.h>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>
#include <vector>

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

JNIEXPORT jstring JNICALL
Java_com_emux_translator_nativebridge_NativeRecompiler_nativeGenerateStubSo(
    JNIEnv* env,
    jobject /* thiz */,
    jstring inputSoPath,
    jstring outputSoPath
) {
    std::string inPath = jstringToStd(env, inputSoPath);
    std::string outPath = jstringToStd(env, outputSoPath);

    REC_LOGI("Generating 64-bit neutral SDK stub: %s -> %s", inPath.c_str(), outPath.c_str());

    emux::recompiler::Elf32Parser parser;
    emux::recompiler::Elf32Image img;
    std::string err;
    if (!parser.parseFile(inPath, 0x01000000u, img, err)) {
        REC_LOGE("Stub parse failed (%s): %s", inPath.c_str(), err.c_str());
        return env->NewStringUTF(("ERROR: " + err).c_str());
    }

    uint32_t exportedCount = 0;
    if (!emux::recompiler::Elf64Writer::writeStubSharedLibrary(outPath, img, exportedCount, err)) {
        REC_LOGE("Stub ELF64 write failed (%s): %s", outPath.c_str(), err.c_str());
        return env->NewStringUTF(("ERROR: " + err).c_str());
    }

    std::ostringstream oss;
    oss << "OK|exports=" << exportedCount;
    REC_LOGI("Stub generated OK: %s (%u exports)", outPath.c_str(), exportedCount);
    return env->NewStringUTF(oss.str().c_str());
}

static int g_verifyPipeFd = -1;
static void verifySigHandler(int sig, siginfo_t* info, void* uctxVoid) {
    if (g_verifyPipeFd >= 0) {
        char buf[320];
        uintptr_t addr = info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0;
#ifdef __aarch64__
        auto* uc = reinterpret_cast<ucontext_t*>(uctxVoid);
        uint64_t pc = uc ? uc->uc_mcontext.pc : 0;
        uint64_t lr = uc ? uc->uc_mcontext.regs[30] : 0;
        uint64_t x0 = uc ? uc->uc_mcontext.regs[0] : 0;
        uint64_t w19 = uc ? (uc->uc_mcontext.regs[19] & 0xFFFFFFFFULL) : 0;
        uint64_t w20 = uc ? (uc->uc_mcontext.regs[20] & 0xFFFFFFFFULL) : 0;
        uint64_t x28 = uc ? uc->uc_mcontext.regs[28] : 0;
        int n = snprintf(buf, sizeof(buf),
            "SIGNAL %d si_addr=0x%llx pc=0x%llx lr=0x%llx w19=0x%llx w20=0x%llx x0=0x%llx x28=0x%llx",
            sig, static_cast<unsigned long long>(addr),
            static_cast<unsigned long long>(pc), static_cast<unsigned long long>(lr),
            static_cast<unsigned long long>(w19), static_cast<unsigned long long>(w20),
            static_cast<unsigned long long>(x0), static_cast<unsigned long long>(x28));
#else
        (void)uctxVoid;
        int n = snprintf(buf, sizeof(buf), "SIGNAL %d si_addr=0x%llx", sig, static_cast<unsigned long long>(addr));
#endif
        if (n > 0) write(g_verifyPipeFd, buf, static_cast<size_t>(n));
    }
    _exit(100 + sig);
}

JNIEXPORT jstring JNICALL
Java_com_emux_translator_nativebridge_NativeRecompiler_nativeVerifyElf64Load(
    JNIEnv* env,
    jobject /* thiz */,
    jstring soPath,
    jobjectArray preloadPaths
) {
    std::string so = jstringToStd(env, soPath);
    std::vector<std::string> preloads;
    if (preloadPaths) {
        jsize n = env->GetArrayLength(preloadPaths);
        for (jsize i = 0; i < n; ++i) {
            auto jstr = reinterpret_cast<jstring>(env->GetObjectArrayElement(preloadPaths, i));
            std::string p = jstringToStd(env, jstr);
            if (!p.empty()) preloads.push_back(std::move(p));
            if (jstr) env->DeleteLocalRef(jstr);
        }
    }
    int pfd[2]{-1, -1};
    if (pipe(pfd) != 0) return env->NewStringUTF("PIPE_ERR");

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return env->NewStringUTF("FORK_ERR");
    }
    if (pid == 0) {
        close(pfd[0]);
        g_verifyPipeFd = pfd[1];
        alarm(2);
        struct sigaction sa{};
        sa.sa_sigaction = verifySigHandler;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, nullptr);
        sigaction(SIGILL, &sa, nullptr);
        sigaction(SIGBUS, &sa, nullptr);
        sigaction(SIGABRT, &sa, nullptr);
        sigaction(SIGALRM, &sa, nullptr);

        for (const auto& pre : preloads) {
            if (pre == so) continue;
            dlopen(pre.c_str(), RTLD_NOW | RTLD_GLOBAL);
        }
        void* h = dlopen(so.c_str(), RTLD_NOW);
        if (!h) {
            const char* e = dlerror();
            std::string msg = std::string("DLOPEN_ERR: ") + (e ? e : "unknown");
            write(pfd[1], msg.c_str(), msg.size());
            _exit(3);
        }
        const char ok[] = "DLOPEN_OK";
        write(pfd[1], ok, sizeof(ok) - 1);
        _exit(0);
    }

    close(pfd[1]);
    char buf[512]{};
    ssize_t total = 0;
    while (total < static_cast<ssize_t>(sizeof(buf) - 1)) {
        ssize_t n = read(pfd[0], buf + total, sizeof(buf) - 1 - total);
        if (n <= 0) break;
        total += n;
    }
    close(pfd[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (total == 0) {
        snprintf(buf, sizeof(buf), "EXIT_STATUS_%d", status);
    }
    return env->NewStringUTF(buf);
}

} // extern "C"
