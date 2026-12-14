#include "emux_module_desc.h"

#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define SHIM_TAG "EmuxShim64"
#define SHIM_LOGI(...) __android_log_print(ANDROID_LOG_INFO, SHIM_TAG, __VA_ARGS__)
#define SHIM_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, SHIM_TAG, __VA_ARGS__)

namespace {

constexpr size_t   kGuestArenaSize     = 512u * 1024u * 1024u; // 512 MB total 32-bit guest arena
constexpr uint32_t kGuestImageMinBound = 0x01000000u;
constexpr uint32_t kGuestHeapStart     = 0x14000000u;
constexpr uint32_t kGuestHeapEnd       = 0x1C000000u;
constexpr uint32_t kGuestStackTopBase  = 0x1E000000u;
constexpr uint32_t kGuestStackStride   = 0x00200000u;          // 2 MB per thread
constexpr uint32_t kImportTokenBase    = 0x1E000000u;

struct RegisteredModule {
    const emux::EmuxGuestToA64* table{nullptr};
    uint64_t count{0};
    uint8_t* textBase{nullptr};
};

struct JniNativeMethod32 {
    uint32_t namePtr32;
    uint32_t sigPtr32;
    uint32_t fnPtr32;
};

std::mutex g_arenaMutex;
uint8_t* g_guestArenaBase = nullptr;

std::mutex g_heapMutex;
uint32_t g_heapBump = kGuestHeapStart;
std::unordered_map<uint32_t, uint32_t> g_allocSizes;

std::atomic<uint32_t> g_nextThreadStackIdx{0};
thread_local uint32_t tls_guestStackTop = 0;

std::mutex g_jniMapMutex;
std::unordered_map<uint32_t, JNIEnv*> g_envMap;
std::unordered_map<uint32_t, JavaVM*> g_vmMap;
uint32_t g_nextEnvToken = 0x10010000u;
uint32_t g_nextVmToken  = 0x20010000u;

std::mutex g_moduleMutex;
std::vector<RegisteredModule> g_modules;
std::unordered_map<uint32_t, std::string> g_importTokens;
uint32_t g_nextImportId = 0;

inline bool isGuestPtr(uint64_t val) {
    uint32_t v32 = static_cast<uint32_t>(val & 0xFFFFFFFFULL);
    return v32 >= kGuestImageMinBound && v32 < kImportTokenBase;
}

inline void* guestToHost(uint64_t val) {
    if (!g_guestArenaBase) return nullptr;
    uint32_t v32 = static_cast<uint32_t>(val & 0xFFFFFFFFULL);
    if (v32 == 0) return nullptr;
    if (v32 < kImportTokenBase) {
        return g_guestArenaBase + v32;
    }
    return reinterpret_cast<void*>(static_cast<uintptr_t>(val));
}

inline uint64_t marshalArg(uint64_t val) {
    if (isGuestPtr(val) && g_guestArenaBase) {
        return reinterpret_cast<uint64_t>(g_guestArenaBase + static_cast<uint32_t>(val));
    }
    return val;
}

uint32_t guestMalloc(uint32_t size) {
    uint32_t aligned = (size + 15u) & ~15u;
    if (aligned == 0) aligned = 16u;
    std::lock_guard<std::mutex> lock(g_heapMutex);
    if (g_heapBump + aligned > kGuestHeapEnd) {
        SHIM_LOGE("Guest 32-bit heap exhausted (requested %u bytes)", size);
        return 0;
    }
    uint32_t ptr = g_heapBump;
    g_heapBump += aligned;
    g_allocSizes[ptr] = aligned;
    return ptr;
}

uint32_t guestCalloc(uint32_t nmemb, uint32_t size) {
    uint64_t total = static_cast<uint64_t>(nmemb) * size;
    if (total > 64ULL * 1024ULL * 1024ULL) return 0;
    uint32_t ptr = guestMalloc(static_cast<uint32_t>(total));
    if (ptr && g_guestArenaBase) {
        std::memset(g_guestArenaBase + ptr, 0, static_cast<size_t>(total));
    }
    return ptr;
}

uint32_t guestRealloc(uint32_t oldPtr, uint32_t newSize) {
    if (oldPtr == 0) return guestMalloc(newSize);
    if (newSize == 0) return 0;
    uint32_t oldSize = 0;
    {
        std::lock_guard<std::mutex> lock(g_heapMutex);
        auto it = g_allocSizes.find(oldPtr);
        if (it != g_allocSizes.end()) oldSize = it->second;
    }
    uint32_t newPtr = guestMalloc(newSize);
    if (newPtr && g_guestArenaBase && oldSize > 0) {
        std::memcpy(g_guestArenaBase + newPtr, g_guestArenaBase + oldPtr, std::min(oldSize, newSize));
    }
    return newPtr;
}

uint64_t invokeGuestWithState(void* hostFn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint32_t guestSp) {
    if (!hostFn || !g_guestArenaBase) return 0;
    uint64_t ret = 0;
#ifdef __aarch64__
    register uint64_t x0 asm("x0") = a0;
    register uint64_t x1 asm("x1") = a1;
    register uint64_t x2 asm("x2") = a2;
    register uint64_t x3 asm("x3") = a3;
    register uint64_t x19 asm("x19") = guestSp;
    register uint64_t x28 asm("x28") = reinterpret_cast<uint64_t>(g_guestArenaBase);
    register void* x16 asm("x16") = hostFn;
    asm volatile(
        "blr %[fn]\n"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x19), "+r"(x28)
        : [fn] "r"(x16)
        : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
          "x14", "x15", "x17", "x30", "memory", "cc"
    );
    ret = x0;
#else
    (void)a0; (void)a1; (void)a2; (void)a3; (void)guestSp;
#endif
    return ret;
}

} // namespace

extern "C" {

__attribute__((visibility("default")))
void* emux_shim_get_arena() {
    std::lock_guard<std::mutex> lock(g_arenaMutex);
    if (!g_guestArenaBase) {
        void* p = mmap(
            nullptr,
            kGuestArenaSize,
            PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
            -1,
            0
        );
        if (p == MAP_FAILED) {
            SHIM_LOGE("Failed to reserve 512MB guest arena");
            return nullptr;
        }
        g_guestArenaBase = reinterpret_cast<uint8_t*>(p);
        SHIM_LOGI("Reserved 512MB 32-bit guest arena at %p", g_guestArenaBase);
    }
    return g_guestArenaBase;
}

__attribute__((visibility("default")))
uint32_t emux_shim_get_thread_sp() {
    if (tls_guestStackTop == 0) {
        uint32_t idx = g_nextThreadStackIdx.fetch_add(1u);
        uint32_t top = kGuestStackTopBase - idx * kGuestStackStride;
        if (top < kGuestHeapEnd + 0x10000u) {
            top = kGuestStackTopBase - 0x10000u;
        }
        tls_guestStackTop = top;
    }
    return tls_guestStackTop;
}

__attribute__((visibility("default")))
void* emux_shim_lookup_target(uint32_t guestAddr) {
    uint32_t normalized = guestAddr & ~1u;
    std::lock_guard<std::mutex> lock(g_moduleMutex);
    for (const auto& mod : g_modules) {
        if (!mod.table || mod.count == 0) continue;
        const auto* begin = mod.table;
        const auto* end = mod.table + mod.count;
        auto it = std::lower_bound(begin, end, normalized,
            [](const emux::EmuxGuestToA64& entry, uint32_t target) {
                return entry.guestVaddr < target;
            });
        if (it != end && it->guestVaddr == normalized) {
            return mod.textBase + it->a64Offset;
        }
    }
    return nullptr;
}

__attribute__((visibility("default")))
void emux_shim_init_module(const emux::EmuxModuleDesc* desc) {
    if (!desc || desc->magic != emux::kEmuxModuleMagic) {
        SHIM_LOGE("Invalid EmuxModuleDesc passed to emux_shim_init_module");
        return;
    }

    uint8_t* arena = reinterpret_cast<uint8_t*>(emux_shim_get_arena());
    if (!arena) return;

    // 1. Copy guest image snapshot (.rodata/.data/.bss) into arena at guestMinVaddr
    if (desc->guestImage && desc->guestImageSize > 0 &&
        desc->guestMinVaddr + desc->guestImageSize <= kGuestHeapStart) {
        std::memcpy(
            arena + desc->guestMinVaddr,
            reinterpret_cast<const void*>(desc->guestImage),
            static_cast<size_t>(desc->guestImageSize)
        );
    }

    // 2. Register lookup table & map imported GOT slots to synthetic tokens
    {
        std::lock_guard<std::mutex> lock(g_moduleMutex);
        g_modules.push_back(RegisteredModule{
            reinterpret_cast<const emux::EmuxGuestToA64*>(desc->lookupTable),
            desc->lookupCount,
            reinterpret_cast<uint8_t*>(desc->textBase)
        });

        const auto* slots = reinterpret_cast<const emux::EmuxGuestImportSlot*>(desc->importSlots);
        const char* dynstr = reinterpret_cast<const char*>(desc->dynstrBase);
        if (slots && dynstr) {
            for (uint64_t i = 0; i < desc->importSlotCount; ++i) {
                uint32_t token = kImportTokenBase + g_nextImportId * 4u;
                g_nextImportId++;
                g_importTokens[token] = std::string(dynstr + slots[i].dynstrNameOffset);
                if (slots[i].guestSlotVaddr + 4 <= kGuestHeapStart) {
                    std::memcpy(arena + slots[i].guestSlotVaddr, &token, 4);
                }
            }
        }
    }

    SHIM_LOGI("Initialized module: guest=[0x%llx..0x%llx), lookup=%llu, imports=%llu",
              static_cast<unsigned long long>(desc->guestMinVaddr),
              static_cast<unsigned long long>(desc->guestMinVaddr + desc->guestImageSize),
              static_cast<unsigned long long>(desc->lookupCount),
              static_cast<unsigned long long>(desc->importSlotCount));

    // 3. Execute guest DT_INIT / DT_INIT_ARRAY C++ constructors
    const uint32_t* initFns = reinterpret_cast<const uint32_t*>(desc->initFuncArray);
    if (initFns && desc->initFuncCount > 0) {
        uint32_t sp = emux_shim_get_thread_sp();
        for (uint64_t i = 0; i < desc->initFuncCount; ++i) {
            void* target = emux_shim_lookup_target(initFns[i]);
            if (target) {
                invokeGuestWithState(target, 0, 0, 0, 0, sp);
            }
        }
    }
}

__attribute__((visibility("default")))
uint64_t emux_shim_call_import(
    const char* symName,
    uint64_t a0,
    uint64_t a1,
    uint64_t a2,
    uint64_t a3,
    uint32_t guestSp
) {
    (void)guestSp;
    if (!symName) return 0;

    // 32-bit guest heap & memory primitives
    if (std::strcmp(symName, "malloc") == 0 || std::strcmp(symName, "_Znwj") == 0 || std::strcmp(symName, "_Znaj") == 0) {
        return guestMalloc(static_cast<uint32_t>(a0));
    }
    if (std::strcmp(symName, "calloc") == 0) {
        return guestCalloc(static_cast<uint32_t>(a0), static_cast<uint32_t>(a1));
    }
    if (std::strcmp(symName, "realloc") == 0) {
        return guestRealloc(static_cast<uint32_t>(a0), static_cast<uint32_t>(a1));
    }
    if (std::strcmp(symName, "free") == 0 || std::strcmp(symName, "_ZdlPv") == 0 || std::strcmp(symName, "_ZdaPv") == 0) {
        return 0;
    }
    if (std::strcmp(symName, "memcpy") == 0 || std::strncmp(symName, "__aeabi_memcpy", 14) == 0) {
        void* dst = guestToHost(a0);
        const void* src = guestToHost(a1);
        if (dst && src) std::memcpy(dst, src, static_cast<size_t>(a2));
        return a0;
    }
    if (std::strcmp(symName, "memmove") == 0 || std::strncmp(symName, "__aeabi_memmove", 15) == 0) {
        void* dst = guestToHost(a0);
        const void* src = guestToHost(a1);
        if (dst && src) std::memmove(dst, src, static_cast<size_t>(a2));
        return a0;
    }
    if (std::strcmp(symName, "memset") == 0 || std::strncmp(symName, "__aeabi_memset", 14) == 0) {
        void* dst = guestToHost(a0);
        if (dst) std::memset(dst, static_cast<int>(a1), static_cast<size_t>(a2));
        return a0;
    }
    if (std::strcmp(symName, "__android_log_write") == 0 || std::strcmp(symName, "__android_log_print") == 0) {
        const char* tag = reinterpret_cast<const char*>(guestToHost(a1));
        const char* msg = reinterpret_cast<const char*>(guestToHost(a2));
        return __android_log_write(static_cast<int>(a0), tag ? tag : "Guest32", msg ? msg : "");
    }

    void* sym = dlsym(RTLD_DEFAULT, symName);
    if (!sym) {
        SHIM_LOGE("Unresolved import: %s", symName);
        return 0;
    }

    using HostFn4 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t);
    auto fn = reinterpret_cast<HostFn4>(sym);
    return fn(marshalArg(a0), marshalArg(a1), marshalArg(a2), marshalArg(a3));
}

__attribute__((visibility("default")))
uint64_t emux_shim_dispatch_indirect(
    uint32_t targetGuestAddr,
    uint64_t a0,
    uint64_t a1,
    uint64_t a2,
    uint64_t a3,
    uint32_t guestSp
) {
    if (targetGuestAddr >= kImportTokenBase) {
        std::string symName;
        {
            std::lock_guard<std::mutex> lock(g_moduleMutex);
            auto it = g_importTokens.find(targetGuestAddr);
            if (it != g_importTokens.end()) symName = it->second;
        }
        if (!symName.empty()) {
            return emux_shim_call_import(symName.c_str(), a0, a1, a2, a3, guestSp);
        }
        return 0;
    }

    void* target = emux_shim_lookup_target(targetGuestAddr);
    if (!target) {
        SHIM_LOGE("Unresolved indirect guest target: 0x%x", targetGuestAddr);
        return 0;
    }
    return invokeGuestWithState(target, a0, a1, a2, a3, guestSp);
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
int64_t emux_shim_syscall(int64_t sysno, int64_t a0, int64_t a1, int64_t a2, int64_t a3) {
    (void)a3;
    switch (sysno) {
        case 3:   return read(static_cast<int>(a0), guestToHost(a1), static_cast<size_t>(a2));
        case 4:   return write(static_cast<int>(a0), guestToHost(a1), static_cast<size_t>(a2));
        case 6:   return close(static_cast<int>(a0));
        case 20:  return getpid();
        case 224: return gettid();
        case 263: return clock_gettime(static_cast<clockid_t>(a0), reinterpret_cast<struct timespec*>(guestToHost(a1)));
        case 1:
        case 248: _exit(static_cast<int>(a0));
        default:
            SHIM_LOGI("Unhandled legacy ARM32 syscall #%lld", static_cast<long long>(sysno));
            return -1;
    }
}

} // extern "C"
