#include "emux_module_desc.h"
#include "arm32_decoder.h"
#include "a64_emitter.h"
#include "elf32_parser.h"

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
constexpr uint32_t kDlopenTokenBase    = 0x1F000000u;

struct RegisteredModule {
    const emux::EmuxGuestToA64* table{nullptr};
    uint64_t count{0};
    uint8_t* textBase{nullptr};
};

struct DynamicJitBlock {
    uint32_t guestStart{0};
    uint32_t guestEnd{0};
    uint8_t* hostText{nullptr};
    size_t hostSize{0};
    std::vector<emux::recompiler::GuestToA64Entry> lookup;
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
uint32_t g_nextEnvToken = 0x10010000u;

std::mutex g_moduleMutex;
std::vector<RegisteredModule> g_modules;
std::vector<DynamicJitBlock> g_jitBlocks;
std::unordered_map<std::string, uint32_t> g_guestExports;
std::unordered_map<uint32_t, std::string> g_importTokens;
std::unordered_map<std::string, uint32_t> g_importNameToToken;
std::unordered_map<uint32_t, void*> g_dlopenHandles;
uint32_t g_nextImportId = 0;
uint32_t g_nextDlopenId = 0;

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

uint32_t internImportTokenLocked(const std::string& symName) {
    auto it = g_importNameToToken.find(symName);
    if (it != g_importNameToToken.end()) return it->second;
    uint32_t token = kImportTokenBase + g_nextImportId * 4u;
    g_nextImportId++;
    g_importTokens[token] = symName;
    g_importNameToToken[symName] = token;
    return token;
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

// On-the-fly ARM32 -> AArch64 translator for Mono JIT runtime-emitted code buffers
void translateDynamicJitBuffer(uint32_t begGuest, uint32_t endGuest) {
    if (!g_guestArenaBase || endGuest <= begGuest || begGuest < kGuestImageMinBound || endGuest >= kImportTokenBase) {
        return;
    }
    uint32_t len = endGuest - begGuest;
    if (len > 4u * 1024u * 1024u) return;

    emux::recompiler::Elf32Image jitImg{};
    jitImg.minVaddr = begGuest;
    jitImg.maxVaddr = endGuest;
    jitImg.flatImage.assign(g_guestArenaBase + begGuest, g_guestArenaBase + endGuest);
    jitImg.codeRanges.push_back({begGuest, endGuest});

    emux::recompiler::A64Emitter emitter;
    emux::recompiler::A64EmitResult res = emitter.emitFromElf32(jitImg);
    if (res.textBytes.empty()) return;

    size_t mapSize = (res.textBytes.size() + 4095u) & ~4095u;
    void* execMem = mmap(
        nullptr,
        mapSize,
        PROT_READ | PROT_WRITE | PROT_EXEC,
        MAP_PRIVATE | MAP_ANONYMOUS,
        -1,
        0
    );
    if (execMem == MAP_FAILED) {
        SHIM_LOGE("Failed to allocate PROT_EXEC page for Mono JIT buffer [0x%x..0x%x)", begGuest, endGuest);
        return;
    }

    std::memcpy(execMem, res.textBytes.data(), res.textBytes.size());
    __builtin___clear_cache(
        reinterpret_cast<char*>(execMem),
        reinterpret_cast<char*>(execMem) + res.textBytes.size()
    );

    DynamicJitBlock block{};
    block.guestStart = begGuest;
    block.guestEnd = endGuest;
    block.hostText = reinterpret_cast<uint8_t*>(execMem);
    block.hostSize = mapSize;
    block.lookup = std::move(res.lookupTable);

    std::lock_guard<std::mutex> lock(g_moduleMutex);
    g_jitBlocks.push_back(std::move(block));
    SHIM_LOGI("JIT-translated runtime ARM32 block [0x%x..0x%x) -> %p (%zu A64 bytes)",
              begGuest, endGuest, execMem, res.textBytes.size());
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
    // Check dynamic Mono JIT blocks (latest first)
    for (auto rIt = g_jitBlocks.rbegin(); rIt != g_jitBlocks.rend(); ++rIt) {
        if (normalized < rIt->guestStart || normalized >= rIt->guestEnd) continue;
        auto it = std::lower_bound(rIt->lookup.begin(), rIt->lookup.end(), normalized,
            [](const emux::recompiler::GuestToA64Entry& entry, uint32_t target) {
                return entry.guestVaddr < target;
            });
        if (it != rIt->lookup.end() && it->guestVaddr == normalized) {
            return rIt->hostText + it->a64Offset;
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

    if (desc->guestImage && desc->guestImageSize > 0 &&
        desc->guestMinVaddr + desc->guestImageSize <= kGuestHeapStart) {
        std::memcpy(
            arena + desc->guestMinVaddr,
            reinterpret_cast<const void*>(desc->guestImage),
            static_cast<size_t>(desc->guestImageSize)
        );
    }

    {
        std::lock_guard<std::mutex> lock(g_moduleMutex);
        g_modules.push_back(RegisteredModule{
            reinterpret_cast<const emux::EmuxGuestToA64*>(desc->lookupTable),
            desc->lookupCount,
            reinterpret_cast<uint8_t*>(desc->textBase)
        });

        const char* dynstr = reinterpret_cast<const char*>(desc->dynstrBase);
        const auto* exps = reinterpret_cast<const emux::EmuxGuestExportSlot*>(desc->exportSlots);
        if (exps && dynstr) {
            for (uint64_t i = 0; i < desc->exportSlotCount; ++i) {
                const char* name = dynstr + exps[i].dynstrNameOffset;
                if (name && name[0] != '\0') {
                    g_guestExports[std::string(name)] = exps[i].guestVaddr;
                }
            }
        }

        const auto* slots = reinterpret_cast<const emux::EmuxGuestImportSlot*>(desc->importSlots);
        if (slots && dynstr) {
            for (uint64_t i = 0; i < desc->importSlotCount; ++i) {
                std::string symName(dynstr + slots[i].dynstrNameOffset);
                uint32_t token = internImportTokenLocked(symName);
                if (slots[i].guestSlotVaddr + 4 <= kGuestHeapStart) {
                    std::memcpy(arena + slots[i].guestSlotVaddr, &token, 4);
                }
            }
        }
    }

    SHIM_LOGI("Initialized module: guest=[0x%llx..0x%llx), lookup=%llu, exports=%llu, imports=%llu",
              static_cast<unsigned long long>(desc->guestMinVaddr),
              static_cast<unsigned long long>(desc->guestMinVaddr + desc->guestImageSize),
              static_cast<unsigned long long>(desc->lookupCount),
              static_cast<unsigned long long>(desc->exportSlotCount),
              static_cast<unsigned long long>(desc->importSlotCount));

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
    if (!symName) return 0;

    // 1. Cross-module call to another recompiled 32-bit .so (e.g. libmain -> libunity -> libmono)
    uint32_t crossGuestVaddr = 0;
    {
        std::lock_guard<std::mutex> lock(g_moduleMutex);
        auto it = g_guestExports.find(symName);
        if (it != g_guestExports.end()) crossGuestVaddr = it->second;
    }
    if (crossGuestVaddr != 0) {
        void* target = emux_shim_lookup_target(crossGuestVaddr);
        if (target) {
            return invokeGuestWithState(target, a0, a1, a2, a3, guestSp);
        }
    }

    // 2. 32-bit guest heap & memory primitives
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

    // 3. Dynamic JIT support for Mono (mmap/mprotect PROT_EXEC & cacheflush)
    if (std::strcmp(symName, "mmap") == 0) {
        uint32_t ptr = guestCalloc(1u, static_cast<uint32_t>(a1));
        return ptr ? static_cast<uint64_t>(ptr) : static_cast<uint64_t>(-1);
    }
    if (std::strcmp(symName, "mprotect") == 0) {
        uint32_t addr32 = static_cast<uint32_t>(a0);
        uint32_t len32  = static_cast<uint32_t>(a1);
        int prot        = static_cast<int>(a2);
        if ((prot & PROT_EXEC) && isGuestPtr(addr32) && len32 > 0) {
            translateDynamicJitBuffer(addr32, addr32 + len32);
        }
        return 0;
    }
    if (std::strcmp(symName, "__clear_cache") == 0 || std::strcmp(symName, "__aeabi_clear_cache") == 0) {
        translateDynamicJitBuffer(static_cast<uint32_t>(a0), static_cast<uint32_t>(a1));
        return 0;
    }

    // 4. Dynamic linker 32-bit handle bridging (dlopen / dlsym)
    if (std::strcmp(symName, "dlopen") == 0) {
        const char* path = reinterpret_cast<const char*>(guestToHost(a0));
        void* h = dlopen(path, static_cast<int>(a1));
        if (!h) return 0;
        std::lock_guard<std::mutex> lock(g_moduleMutex);
        uint32_t tok = kDlopenTokenBase + g_nextDlopenId * 4u;
        g_nextDlopenId++;
        g_dlopenHandles[tok] = h;
        return tok;
    }
    if (std::strcmp(symName, "dlsym") == 0) {
        const char* targetSym = reinterpret_cast<const char*>(guestToHost(a1));
        if (!targetSym) return 0;
        std::lock_guard<std::mutex> lock(g_moduleMutex);
        auto expIt = g_guestExports.find(targetSym);
        if (expIt != g_guestExports.end()) {
            return expIt->second;
        }
        return internImportTokenLocked(targetSym);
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
    if (targetGuestAddr >= kImportTokenBase && targetGuestAddr < kDlopenTokenBase) {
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
        case 0xF0002: // __ARM_NR_cacheflush(beg, end, flags) -> Mono JIT hook!
            translateDynamicJitBuffer(static_cast<uint32_t>(a0), static_cast<uint32_t>(a1));
            return 0;
        case 1:
        case 248: _exit(static_cast<int>(a0));
        default:
            SHIM_LOGI("Unhandled legacy ARM32 syscall #0x%llx", static_cast<long long>(sysno));
            return -1;
    }
}

} // extern "C"
