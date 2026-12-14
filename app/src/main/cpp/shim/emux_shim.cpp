#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#define SHIM_TAG "EmuxShim64"
#define SHIM_LOGI(...) __android_log_print(ANDROID_LOG_INFO, SHIM_TAG, __VA_ARGS__)
#define SHIM_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, SHIM_TAG, __VA_ARGS__)

namespace {

struct GuestToA64Entry {
    uint32_t guestVaddr;
    uint32_t a64Offset;
};

struct RegisteredModule {
    const GuestToA64Entry* table{nullptr};
    uint64_t count{0};
    uint8_t* textBase{nullptr};
};

struct JniNativeMethod32 {
    uint32_t namePtr32;
    uint32_t sigPtr32;
    uint32_t fnPtr32;
};

std::mutex g_arenaMutex;
void* g_guestArenaBase = nullptr;
constexpr size_t kGuestArenaSize = 128u * 1024u * 1024u; // 128 MB 32-bit pointer arena

std::mutex g_jniMapMutex;
std::unordered_map<uint32_t, JNIEnv*> g_envMap;
std::unordered_map<uint32_t, JavaVM*> g_vmMap;
uint32_t g_nextEnvToken = 0x10010000u;
uint32_t g_nextVmToken  = 0x20010000u;

std::mutex g_moduleMutex;
std::vector<RegisteredModule> g_modules;

} // namespace

extern "C" {

__attribute__((visibility("default")))
void* emux_shim_get_arena() {
    std::lock_guard<std::mutex> lock(g_arenaMutex);
    if (!g_guestArenaBase) {
        g_guestArenaBase = mmap(
            nullptr,
            kGuestArenaSize,
            PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS,
            -1,
            0
        );
        if (g_guestArenaBase == MAP_FAILED) {
            SHIM_LOGE("Failed to allocate 128MB guest arena");
            g_guestArenaBase = nullptr;
        } else {
            SHIM_LOGI("Allocated 128MB 32-bit ABI arena at %p", g_guestArenaBase);
        }
    }
    return g_guestArenaBase;
}

__attribute__((visibility("default")))
void emux_shim_register_module(const void* lookupTable, uint64_t count, void* textBase) {
    if (!lookupTable || count == 0 || !textBase) return;
    std::lock_guard<std::mutex> lock(g_moduleMutex);
    g_modules.push_back(RegisteredModule{
        reinterpret_cast<const GuestToA64Entry*>(lookupTable),
        count,
        reinterpret_cast<uint8_t*>(textBase)
    });
    SHIM_LOGI("Registered recompiled module: %llu lookup entries, textBase=%p",
              static_cast<unsigned long long>(count), textBase);
}

__attribute__((visibility("default")))
void* emux_shim_lookup_target(uint32_t guestAddr) {
    uint32_t normalized = guestAddr & ~1u; // Clear Thumb bit
    std::lock_guard<std::mutex> lock(g_moduleMutex);
    for (const auto& mod : g_modules) {
        if (!mod.table || mod.count == 0) continue;
        const GuestToA64Entry* begin = mod.table;
        const GuestToA64Entry* end = mod.table + mod.count;
        auto it = std::lower_bound(begin, end, normalized,
            [](const GuestToA64Entry& entry, uint32_t target) {
                return entry.guestVaddr < target;
            });
        if (it != end && it->guestVaddr == normalized) {
            return mod.textBase + it->a64Offset;
        }
    }
    return nullptr;
}

__attribute__((visibility("default")))
uint32_t emux_shim_register_jnienv(JNIEnv* env) {
    if (!env) return 0;
    std::lock_guard<std::mutex> lock(g_jniMapMutex);
    for (const auto& kv : g_envMap) {
        if (kv.second == env) return kv.first;
    }
    uint32_t token = g_nextEnvToken;
    g_nextEnvToken += 4;
    g_envMap[token] = env;
    return token;
}

__attribute__((visibility("default")))
JNIEnv* emux_shim_resolve_jnienv(uint32_t token) {
    std::lock_guard<std::mutex> lock(g_jniMapMutex);
    auto it = g_envMap.find(token);
    return (it != g_envMap.end()) ? it->second : nullptr;
}

__attribute__((visibility("default")))
uint32_t emux_shim_register_javavm(JavaVM* vm) {
    if (!vm) return 0;
    std::lock_guard<std::mutex> lock(g_jniMapMutex);
    for (const auto& kv : g_vmMap) {
        if (kv.second == vm) return kv.first;
    }
    uint32_t token = g_nextVmToken;
    g_nextVmToken += 4;
    g_vmMap[token] = vm;
    return token;
}

__attribute__((visibility("default")))
JavaVM* emux_shim_resolve_javavm(uint32_t token) {
    std::lock_guard<std::mutex> lock(g_jniMapMutex);
    auto it = g_vmMap.find(token);
    return (it != g_vmMap.end()) ? it->second : nullptr;
}

__attribute__((visibility("default")))
jint emux_shim_register_natives(
    JNIEnv* env,
    jclass clazz,
    const void* methods32Ptr,
    jint nMethods,
    const uint8_t* guestArenaBase
) {
    if (!env || !clazz || !methods32Ptr || nMethods <= 0 || !guestArenaBase) {
        return JNI_ERR;
    }
    const auto* m32 = reinterpret_cast<const JniNativeMethod32*>(methods32Ptr);
    std::vector<JNINativeMethod> m64;
    m64.reserve(static_cast<size_t>(nMethods));

    for (jint i = 0; i < nMethods; ++i) {
        const char* name = reinterpret_cast<const char*>(guestArenaBase + m32[i].namePtr32);
        const char* sig  = reinterpret_cast<const char*>(guestArenaBase + m32[i].sigPtr32);
        void* fn64 = emux_shim_lookup_target(m32[i].fnPtr32);
        if (!fn64) {
            SHIM_LOGE("RegisterNatives: unresolved 32-bit fnPtr 0x%x for %s%s",
                      m32[i].fnPtr32, name ? name : "?", sig ? sig : "?");
            continue;
        }
        m64.push_back(JNINativeMethod{name, sig, fn64});
    }

    if (m64.empty()) return JNI_ERR;
    return env->RegisterNatives(clazz, m64.data(), static_cast<jint>(m64.size()));
}

__attribute__((visibility("default")))
void* emux_shim_resolve_import(const char* symbolName) {
    if (!symbolName) return nullptr;
    void* sym = dlsym(RTLD_DEFAULT, symbolName);
    if (!sym) {
        SHIM_LOGE("Unresolved import symbol: %s", symbolName);
    }
    return sym;
}

__attribute__((visibility("default")))
int64_t emux_shim_syscall(int64_t sysno, int64_t a0, int64_t a1, int64_t a2, int64_t a3) {
    // Translate common ARM32 EABI Linux syscall numbers to host AArch64 POSIX/syscalls
    switch (sysno) {
        case 3:   // __NR_read
            return read(static_cast<int>(a0), reinterpret_cast<void*>(a1), static_cast<size_t>(a2));
        case 4:   // __NR_write
            return write(static_cast<int>(a0), reinterpret_cast<const void*>(a1), static_cast<size_t>(a2));
        case 6:   // __NR_close
            return close(static_cast<int>(a0));
        case 20:  // __NR_getpid
            return getpid();
        case 91:  // __NR_munmap
            return munmap(reinterpret_cast<void*>(a0), static_cast<size_t>(a1));
        case 125: // __NR_mprotect
            return mprotect(reinterpret_cast<void*>(a0), static_cast<size_t>(a1), static_cast<int>(a2));
        case 224: // __NR_gettid
            return gettid();
        case 263: // __NR_clock_gettime
            return clock_gettime(static_cast<clockid_t>(a0), reinterpret_cast<struct timespec*>(a1));
        case 1:   // __NR_exit
        case 248: // __NR_exit_group
            _exit(static_cast<int>(a0));
        default:
            (void)a3;
            SHIM_LOGI("Unhandled legacy ARM32 syscall #%lld", static_cast<long long>(sysno));
            return -1;
    }
}

} // extern "C"
