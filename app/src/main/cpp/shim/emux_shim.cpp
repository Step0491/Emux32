#include "emux_module_desc.h"
#include "arm32_decoder.h"
#include "a64_emitter.h"
#include "elf32_parser.h"

#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#define SHIM_TAG "EmuxShim64"
#define SHIM_LOGI(...) __android_log_print(ANDROID_LOG_INFO, SHIM_TAG, __VA_ARGS__)
#define SHIM_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, SHIM_TAG, __VA_ARGS__)

extern "C" {
void* emux_shim_get_arena();
uint32_t emux_shim_get_thread_sp();
void emux_shim_marshal_export_args(uint32_t exportKind, uint64_t* savedArgs4);
void* emux_shim_lookup_target(uint32_t guestAddr);
void emux_shim_init_module(const emux::EmuxModuleDesc* desc);
uint64_t emux_shim_call_import(const char* symName, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint32_t guestSp);
uint64_t emux_shim_dispatch_indirect(uint32_t targetGuestAddr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint32_t guestSp);
int64_t emux_shim_syscall(int64_t sysno, int64_t a0, int64_t a1, int64_t a2, int64_t a3);
}

namespace {

constexpr size_t   kGuestArenaSize     = 512u * 1024u * 1024u; // 512 MB total 32-bit guest arena
constexpr uint32_t kGuestImageMinBound = 0x01000000u;
constexpr uint32_t kGuestHeapStart     = 0x14000000u;
constexpr uint32_t kGuestHeapEnd       = 0x1B800000u;
constexpr uint32_t kJniStructArenaBase = 0x1B800000u;          // 8 MB inside arena for JNIEnv32/JavaVM32 vtables
constexpr uint32_t kGuestStackTopBase  = 0x1E000000u;
constexpr uint32_t kGuestStackStride   = 0x00200000u;          // 2 MB per thread
constexpr uint32_t kImportTokenBase    = 0x1E000000u;
constexpr uint32_t kJniEnvTokenBase    = 0x1E400000u;
constexpr uint32_t kJavaVmTokenBase    = 0x1E800000u;
constexpr uint32_t kDlopenTokenBase    = 0x1F000000u;
constexpr uint32_t kFileTokenBase      = 0x1F200000u;
constexpr uint32_t kJniHandleTokenBase = 0x1F400000u;

constexpr uint32_t kJniEnvSlotCount    = 240u;
constexpr uint32_t kJavaVmSlotCount    = 16u;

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

struct PthreadRecord {
    std::thread* thr{nullptr};
};

std::mutex g_arenaMutex;
uint8_t* g_guestArenaBase = nullptr;

std::mutex g_heapMutex;
uint32_t g_heapBump = kGuestHeapStart;
std::unordered_map<uint32_t, uint32_t> g_allocSizes;

std::atomic<uint32_t> g_nextThreadStackIdx{0};
thread_local uint32_t tls_guestStackTop = 0;

std::mutex g_jniMutex;
uint32_t g_jniEnvVtable32Addr = 0;
uint32_t g_javaVmVtable32Addr = 0;
uint32_t g_nextJniStructOff = kJniStructArenaBase;
std::unordered_map<uint32_t, JNIEnv*> g_env32ToHost;
std::unordered_map<JNIEnv*, uint32_t> g_hostToEnv32;
std::unordered_map<uint32_t, JavaVM*> g_vm32ToHost;
std::unordered_map<JavaVM*, uint32_t> g_hostToVm32;
std::unordered_map<uint32_t, void*> g_handle32ToHost;
std::unordered_map<void*, uint32_t> g_hostToHandle32;
uint32_t g_nextJniHandleId = 1;
std::unordered_map<uint32_t, const char*> g_utfStringShadowToHost;

struct GuestSemaphore {
    std::mutex mtx;
    std::condition_variable cv;
    int32_t count{0};
};

std::mutex g_pthreadMutex;
std::unordered_map<uint32_t, std::recursive_mutex*> g_guestMutexes;
std::unordered_map<uint32_t, std::condition_variable_any*> g_guestConds;
std::unordered_map<uint32_t, GuestSemaphore*> g_guestSems;
std::unordered_map<uint32_t, pthread_key_t> g_guestKeys;
std::unordered_map<uint32_t, PthreadRecord> g_guestThreads;
uint32_t g_nextPthreadId = 100;
uint32_t g_nextKeyId = 1;
thread_local uint32_t tls_guestTid = 1;

std::condition_variable_any* getOrCreateGuestCond(uint32_t addr) {
    std::lock_guard<std::mutex> lock(g_pthreadMutex);
    auto it = g_guestConds.find(addr);
    if (it != g_guestConds.end()) return it->second;
    auto* c = new std::condition_variable_any();
    g_guestConds[addr] = c;
    return c;
}

GuestSemaphore* getOrCreateGuestSem(uint32_t addr, bool reset = false, int32_t initVal = 0) {
    std::lock_guard<std::mutex> lock(g_pthreadMutex);
    auto it = g_guestSems.find(addr);
    if (it != g_guestSems.end()) {
        if (reset) {
            std::lock_guard<std::mutex> sl(it->second->mtx);
            it->second->count = initVal;
        }
        return it->second;
    }
    auto* s = new GuestSemaphore();
    s->count = initVal;
    g_guestSems[addr] = s;
    return s;
}

inline float u32ToF32(uint64_t v) {
    uint32_t bits = static_cast<uint32_t>(v & 0xFFFFFFFFULL);
    float f = 0.0f;
    std::memcpy(&f, &bits, 4);
    return f;
}

inline uint64_t f32ToU64(float f) {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, 4);
    return static_cast<uint64_t>(bits);
}

std::mutex g_moduleMutex;
std::vector<RegisteredModule> g_modules;
std::vector<DynamicJitBlock> g_jitBlocks;
std::unordered_map<std::string, uint32_t> g_guestExports;
std::unordered_map<uint32_t, std::string> g_importTokens;
std::unordered_map<std::string, uint32_t> g_importNameToToken;
std::unordered_map<uint32_t, void*> g_dlopenHandles;
std::unordered_map<uint32_t, FILE*> g_fileHandles;
uint32_t g_nextImportId = 0;
uint32_t g_nextDlopenId = 0;
uint32_t g_nextFileId = 1;

uint32_t wrapFilePtr(FILE* f) {
    if (!f) return 0;
    std::lock_guard<std::mutex> lock(g_moduleMutex);
    uint32_t tok = kFileTokenBase + (g_nextFileId++) * 4u;
    g_fileHandles[tok] = f;
    return tok;
}

FILE* unwrapFilePtr(uint64_t val) {
    uint32_t tok = static_cast<uint32_t>(val & 0xFFFFFFFFULL);
    if (tok >= kFileTokenBase && tok < kJniHandleTokenBase) {
        std::lock_guard<std::mutex> lock(g_moduleMutex);
        auto it = g_fileHandles.find(tok);
        if (it != g_fileHandles.end()) return it->second;
    }
    return nullptr;
}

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

inline uint64_t readGuestArg(uint32_t idx, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint32_t guestSp) {
    switch (idx) {
        case 0: return a0;
        case 1: return a1;
        case 2: return a2;
        case 3: return a3;
        default: {
            if (!g_guestArenaBase || guestSp < kGuestHeapEnd || guestSp >= kGuestStackTopBase) return 0;
            uint32_t addr = guestSp + (idx - 4u) * 4u;
            if (addr + 4u > kGuestStackTopBase) return 0;
            uint32_t val = 0;
            std::memcpy(&val, g_guestArenaBase + addr, 4);
            return val;
        }
    }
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

uint32_t copyHostStrToGuest(const char* s) {
    if (!s || !g_guestArenaBase) return 0;
    size_t len = std::strlen(s) + 1;
    uint32_t gPtr = guestMalloc(static_cast<uint32_t>(len));
    if (gPtr) {
        std::memcpy(g_guestArenaBase + gPtr, s, len);
    }
    return gPtr;
}

void ensureJniVtablesLocked() {
    if (!g_guestArenaBase) return;
    if (g_jniEnvVtable32Addr == 0) {
        g_jniEnvVtable32Addr = g_nextJniStructOff;
        g_nextJniStructOff += kJniEnvSlotCount * 4u;
        for (uint32_t i = 0; i < kJniEnvSlotCount; ++i) {
            uint32_t tok = kJniEnvTokenBase + i * 4u;
            std::memcpy(g_guestArenaBase + g_jniEnvVtable32Addr + i * 4u, &tok, 4);
        }
    }
    if (g_javaVmVtable32Addr == 0) {
        g_javaVmVtable32Addr = g_nextJniStructOff;
        g_nextJniStructOff += kJavaVmSlotCount * 4u;
        for (uint32_t i = 0; i < kJavaVmSlotCount; ++i) {
            uint32_t tok = kJavaVmTokenBase + i * 4u;
            std::memcpy(g_guestArenaBase + g_javaVmVtable32Addr + i * 4u, &tok, 4);
        }
    }
}

uint32_t wrapJniEnv(JNIEnv* env) {
    if (!env) return 0;
    if (!g_guestArenaBase) emux_shim_get_arena();
    std::lock_guard<std::mutex> lock(g_jniMutex);
    ensureJniVtablesLocked();
    auto it = g_hostToEnv32.find(env);
    if (it != g_hostToEnv32.end()) return it->second;
    uint32_t env32 = g_nextJniStructOff;
    g_nextJniStructOff += 4u;
    std::memcpy(g_guestArenaBase + env32, &g_jniEnvVtable32Addr, 4);
    g_hostToEnv32[env] = env32;
    g_env32ToHost[env32] = env;
    return env32;
}

uint32_t wrapJavaVM(JavaVM* vm) {
    if (!vm) return 0;
    if (!g_guestArenaBase) emux_shim_get_arena();
    std::lock_guard<std::mutex> lock(g_jniMutex);
    ensureJniVtablesLocked();
    auto it = g_hostToVm32.find(vm);
    if (it != g_hostToVm32.end()) return it->second;
    uint32_t vm32 = g_nextJniStructOff;
    g_nextJniStructOff += 4u;
    std::memcpy(g_guestArenaBase + vm32, &g_javaVmVtable32Addr, 4);
    g_hostToVm32[vm] = vm32;
    g_vm32ToHost[vm32] = vm;
    return vm32;
}

uint32_t wrapJniHandle(void* ptr64) {
    if (!ptr64) return 0;
    std::lock_guard<std::mutex> lock(g_jniMutex);
    auto it = g_hostToHandle32.find(ptr64);
    if (it != g_hostToHandle32.end()) return it->second;
    uint32_t tok = kJniHandleTokenBase + (g_nextJniHandleId++) * 4u;
    g_hostToHandle32[ptr64] = tok;
    g_handle32ToHost[tok] = ptr64;
    return tok;
}

template <typename T>
T unwrapJniHandle(uint64_t val) {
    uint32_t tok = static_cast<uint32_t>(val & 0xFFFFFFFFULL);
    if (tok == 0) return nullptr;
    if (tok >= kJniHandleTokenBase) {
        std::lock_guard<std::mutex> lock(g_jniMutex);
        auto it = g_handle32ToHost.find(tok);
        if (it != g_handle32ToHost.end()) return reinterpret_cast<T>(it->second);
    }
    return reinterpret_cast<T>(static_cast<uintptr_t>(val));
}

JNIEnv* resolveJniEnvFrom32(uint64_t envArg) {
    uint32_t v32 = static_cast<uint32_t>(envArg & 0xFFFFFFFFULL);
    std::lock_guard<std::mutex> lock(g_jniMutex);
    auto it = g_env32ToHost.find(v32);
    if (it != g_env32ToHost.end()) return it->second;
    return nullptr;
}

JavaVM* resolveJavaVmFrom32(uint64_t vmArg) {
    uint32_t v32 = static_cast<uint32_t>(vmArg & 0xFFFFFFFFULL);
    std::lock_guard<std::mutex> lock(g_jniMutex);
    auto it = g_vm32ToHost.find(v32);
    if (it != g_vm32ToHost.end()) return it->second;
    return nullptr;
}

std::string formatGuestPrintf(
    const char* fmt,
    uint32_t firstVarIdx,
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint32_t guestSp
) {
    if (!fmt) return "";
    std::string out;
    uint32_t argIdx = firstVarIdx;
    for (const char* p = fmt; *p; ++p) {
        if (*p != '%') {
            out.push_back(*p);
            continue;
        }
        ++p;
        if (*p == '%') { out.push_back('%'); continue; }
        std::string spec = "%";
        while (*p && (std::strchr("-+ #0123456789.*", *p) != nullptr)) {
            if (*p == '*') {
                uint64_t w = readGuestArg(argIdx++, a0, a1, a2, a3, guestSp);
                spec += std::to_string(static_cast<int>(w));
            } else {
                spec.push_back(*p);
            }
            ++p;
        }
        bool isLongLong = false;
        if (*p == 'l') {
            spec.push_back(*p++);
            if (*p == 'l') { isLongLong = true; spec.push_back(*p++); }
        } else if (*p == 'z' || *p == 'h') {
            spec.push_back(*p++);
        }
        if (!*p) break;
        char conv = *p;
        spec.push_back(conv);
        uint64_t val = readGuestArg(argIdx++, a0, a1, a2, a3, guestSp);
        char tmp[256]{};
        if (conv == 's') {
            const char* s = reinterpret_cast<const char*>(guestToHost(val));
            out += (s ? s : "(null)");
        } else if (conv == 'f' || conv == 'F' || conv == 'g' || conv == 'G' || conv == 'e' || conv == 'E') {
            uint64_t hi = readGuestArg(argIdx++, a0, a1, a2, a3, guestSp);
            uint64_t bits = (hi << 32) | (val & 0xFFFFFFFFULL);
            double d = 0.0;
            std::memcpy(&d, &bits, 8);
            std::snprintf(tmp, sizeof(tmp), spec.c_str(), d);
            out += tmp;
        } else if (conv == 'p') {
            std::snprintf(tmp, sizeof(tmp), "0x%llx", static_cast<unsigned long long>(val));
            out += tmp;
        } else if (isLongLong) {
            uint64_t hi = readGuestArg(argIdx++, a0, a1, a2, a3, guestSp);
            uint64_t v64 = (hi << 32) | (val & 0xFFFFFFFFULL);
            std::snprintf(tmp, sizeof(tmp), spec.c_str(), v64);
            out += tmp;
        } else {
            std::snprintf(tmp, sizeof(tmp), spec.c_str(), static_cast<uint32_t>(val));
            out += tmp;
        }
    }
    return out;
}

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

    // Layout inside execMem: [textBytes (aligned 8)] [uint64_t got[7]] [importStrings...]
    size_t textSizeAligned = (res.textBytes.size() + 7u) & ~7u;
    size_t gotBytes = emux::recompiler::A64Emitter::kGotCount * sizeof(uint64_t);
    size_t strBytes = 0;
    std::vector<size_t> strRelOffsets;
    strRelOffsets.reserve(res.importNamesUsed.size());
    for (const auto& s : res.importNamesUsed) {
        strRelOffsets.push_back(strBytes);
        strBytes += s.size() + 1;
    }

    size_t totalBytes = textSizeAligned + gotBytes + strBytes;
    size_t mapSize = (totalBytes + 4095u) & ~4095u;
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

    auto* basePtr = reinterpret_cast<uint8_t*>(execMem);
    std::memcpy(basePtr, res.textBytes.data(), res.textBytes.size());

    auto* gotPtr = reinterpret_cast<uint64_t*>(basePtr + textSizeAligned);
    gotPtr[0] = reinterpret_cast<uint64_t>(&emux_shim_get_arena);
    gotPtr[1] = reinterpret_cast<uint64_t>(&emux_shim_get_thread_sp);
    gotPtr[2] = reinterpret_cast<uint64_t>(&emux_shim_init_module);
    gotPtr[3] = reinterpret_cast<uint64_t>(&emux_shim_call_import);
    gotPtr[4] = reinterpret_cast<uint64_t>(&emux_shim_dispatch_indirect);
    gotPtr[5] = reinterpret_cast<uint64_t>(&emux_shim_syscall);
    gotPtr[6] = reinterpret_cast<uint64_t>(&emux_shim_marshal_export_args);
    gotPtr[7] = reinterpret_cast<uint64_t>(&emux_shim_lookup_target);

    auto* strBase = basePtr + textSizeAligned + gotBytes;
    for (size_t i = 0; i < res.importNamesUsed.size(); ++i) {
        std::memcpy(strBase + strRelOffsets[i], res.importNamesUsed[i].c_str(), res.importNamesUsed[i].size() + 1);
    }

    auto encodeAdrp = [](uint8_t rd, uint64_t pc, uint64_t target) -> uint32_t {
        int64_t dp = (static_cast<int64_t>(target & ~0xFFFULL) - static_cast<int64_t>(pc & ~0xFFFULL)) >> 12;
        return 0x90000000u | ((static_cast<uint32_t>(dp) & 3u) << 29) |
               (((static_cast<uint32_t>(dp) >> 2) & 0x7FFFFu) << 5) | (rd & 31u);
    };
    for (const auto& ps : res.patchSites) {
        if (ps.textByteOffset + 8 > res.textBytes.size()) continue;
        uint64_t pc = reinterpret_cast<uint64_t>(basePtr + ps.textByteOffset);
        uint32_t i0 = 0xD503201Fu, i1 = 0xD503201Fu;
        if (ps.kind == emux::recompiler::TextPatchKind::GotLoadX16 && ps.index < emux::recompiler::A64Emitter::kGotCount) {
            uint64_t target = reinterpret_cast<uint64_t>(&gotPtr[ps.index]);
            i0 = encodeAdrp(16, pc, target);
            i1 = 0xF9400000u | (static_cast<uint32_t>((target & 0xFF8ULL) >> 3) << 10) | (16u << 5) | 16u;
        } else if (ps.kind == emux::recompiler::TextPatchKind::ImportStrAddrX0 && ps.index < strRelOffsets.size()) {
            uint64_t target = reinterpret_cast<uint64_t>(strBase + strRelOffsets[ps.index]);
            i0 = encodeAdrp(0, pc, target);
            i1 = 0x91000000u | (static_cast<uint32_t>(target & 0xFFFULL) << 10);
        }
        std::memcpy(basePtr + ps.textByteOffset, &i0, 4);
        std::memcpy(basePtr + ps.textByteOffset + 4, &i1, 4);
    }

    __builtin___clear_cache(
        reinterpret_cast<char*>(execMem),
        reinterpret_cast<char*>(execMem) + totalBytes
    );

    DynamicJitBlock block{};
    block.guestStart = begGuest;
    block.guestEnd = endGuest;
    block.hostText = basePtr;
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

uint64_t dispatchJavaVmCall(uint32_t slotIdx, uint64_t a0, uint64_t a1, uint64_t a2) {
    JavaVM* vm = resolveJavaVmFrom32(a0);
    if (!vm) return static_cast<uint64_t>(JNI_ERR);
    switch (slotIdx) {
        case 3: return static_cast<uint64_t>(vm->DestroyJavaVM());
        case 4: { // AttachCurrentThread(vm, p_env32*, thr_args)
            JNIEnv* env = nullptr;
            jint r = vm->AttachCurrentThread(&env, guestToHost(a2));
            if (r == JNI_OK && env && isGuestPtr(a1)) {
                uint32_t env32 = wrapJniEnv(env);
                std::memcpy(guestToHost(a1), &env32, 4);
            }
            return static_cast<uint64_t>(r);
        }
        case 5: return static_cast<uint64_t>(vm->DetachCurrentThread());
        case 6: { // GetEnv(vm, void** p_env32, jint version)
            void* envPtr = nullptr;
            jint r = vm->GetEnv(&envPtr, static_cast<jint>(a2));
            if (r == JNI_OK && envPtr && isGuestPtr(a1)) {
                uint32_t env32 = wrapJniEnv(reinterpret_cast<JNIEnv*>(envPtr));
                std::memcpy(guestToHost(a1), &env32, 4);
            }
            return static_cast<uint64_t>(r);
        }
        case 7: { // AttachCurrentThreadAsDaemon
            JNIEnv* env = nullptr;
            jint r = vm->AttachCurrentThreadAsDaemon(&env, guestToHost(a2));
            if (r == JNI_OK && env && isGuestPtr(a1)) {
                uint32_t env32 = wrapJniEnv(env);
                std::memcpy(guestToHost(a1), &env32, 4);
            }
            return static_cast<uint64_t>(r);
        }
        default: return static_cast<uint64_t>(JNI_ERR);
    }
}

uint64_t dispatchJniEnvCall(uint32_t slotIdx, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint32_t guestSp) {
    JNIEnv* env = resolveJniEnvFrom32(a0);
    if (!env) {
        SHIM_LOGE("JNIEnv32 call slot %u with invalid env token 0x%llx", slotIdx, static_cast<unsigned long long>(a0));
        return 0;
    }

    // Read up to 4 jvalue args from stack/regs for Call*Method helpers
    auto collectVarJValues = [&](uint32_t startIdx) -> std::vector<jvalue> {
        std::vector<jvalue> vals(6);
        for (uint32_t i = 0; i < 6; ++i) {
            uint64_t raw = readGuestArg(startIdx + i, a0, a1, a2, a3, guestSp);
            if (static_cast<uint32_t>(raw) >= kJniHandleTokenBase) {
                vals[i].l = unwrapJniHandle<jobject>(raw);
            } else {
                vals[i].j = static_cast<jlong>(raw);
            }
        }
        return vals;
    };

    switch (slotIdx) {
        case 4:  return static_cast<uint64_t>(env->GetVersion());
        case 6:  return wrapJniHandle(env->FindClass(reinterpret_cast<const char*>(guestToHost(a1))));
        case 10: return wrapJniHandle(env->GetSuperclass(unwrapJniHandle<jclass>(a1)));
        case 11: return static_cast<uint64_t>(env->IsAssignableFrom(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jclass>(a2)));
        case 13: return static_cast<uint64_t>(env->Throw(unwrapJniHandle<jthrowable>(a1)));
        case 14: return static_cast<uint64_t>(env->ThrowNew(unwrapJniHandle<jclass>(a1), reinterpret_cast<const char*>(guestToHost(a2))));
        case 15: return wrapJniHandle(env->ExceptionOccurred());
        case 16: env->ExceptionDescribe(); return 0;
        case 17: env->ExceptionClear(); return 0;
        case 19: return static_cast<uint64_t>(env->PushLocalFrame(static_cast<jint>(a1)));
        case 20: return wrapJniHandle(env->PopLocalFrame(unwrapJniHandle<jobject>(a1)));
        case 21: return wrapJniHandle(env->NewGlobalRef(unwrapJniHandle<jobject>(a1)));
        case 22: env->DeleteGlobalRef(unwrapJniHandle<jobject>(a1)); return 0;
        case 23: env->DeleteLocalRef(unwrapJniHandle<jobject>(a1)); return 0;
        case 24: return static_cast<uint64_t>(env->IsSameObject(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jobject>(a2)));
        case 25: return wrapJniHandle(env->NewLocalRef(unwrapJniHandle<jobject>(a1)));
        case 26: return static_cast<uint64_t>(env->EnsureLocalCapacity(static_cast<jint>(a1)));
        case 27: return wrapJniHandle(env->AllocObject(unwrapJniHandle<jclass>(a1)));
        case 28: case 29: case 30: {
            auto vals = collectVarJValues(3);
            return wrapJniHandle(env->NewObjectA(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jmethodID>(a2), vals.data()));
        }
        case 31: return wrapJniHandle(env->GetObjectClass(unwrapJniHandle<jobject>(a1)));
        case 32: return static_cast<uint64_t>(env->IsInstanceOf(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jclass>(a2)));
        case 33: return wrapJniHandle(env->GetMethodID(
            unwrapJniHandle<jclass>(a1),
            reinterpret_cast<const char*>(guestToHost(a2)),
            reinterpret_cast<const char*>(guestToHost(a3))
        ));
        case 34: case 35: case 36: {
            auto vals = collectVarJValues(3);
            return wrapJniHandle(env->CallObjectMethodA(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jmethodID>(a2), vals.data()));
        }
        case 37: case 38: case 39: {
            auto vals = collectVarJValues(3);
            return static_cast<uint64_t>(env->CallBooleanMethodA(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jmethodID>(a2), vals.data()));
        }
        case 49: case 50: case 51: {
            auto vals = collectVarJValues(3);
            return static_cast<uint64_t>(env->CallIntMethodA(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jmethodID>(a2), vals.data()));
        }
        case 61: case 62: case 63: {
            auto vals = collectVarJValues(3);
            env->CallVoidMethodA(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jmethodID>(a2), vals.data());
            return 0;
        }
        case 94: return wrapJniHandle(env->GetFieldID(
            unwrapJniHandle<jclass>(a1),
            reinterpret_cast<const char*>(guestToHost(a2)),
            reinterpret_cast<const char*>(guestToHost(a3))
        ));
        case 95:  return wrapJniHandle(env->GetObjectField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2)));
        case 100: return static_cast<uint64_t>(env->GetIntField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2)));
        case 104: env->SetObjectField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2), unwrapJniHandle<jobject>(a3)); return 0;
        case 109: env->SetIntField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2), static_cast<jint>(a3)); return 0;
        case 113: return wrapJniHandle(env->GetStaticMethodID(
            unwrapJniHandle<jclass>(a1),
            reinterpret_cast<const char*>(guestToHost(a2)),
            reinterpret_cast<const char*>(guestToHost(a3))
        ));
        case 114: case 115: case 116: {
            auto vals = collectVarJValues(3);
            return wrapJniHandle(env->CallStaticObjectMethodA(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jmethodID>(a2), vals.data()));
        }
        case 117: case 118: case 119: {
            auto vals = collectVarJValues(3);
            return static_cast<uint64_t>(env->CallStaticBooleanMethodA(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jmethodID>(a2), vals.data()));
        }
        case 129: case 130: case 131: {
            auto vals = collectVarJValues(3);
            return static_cast<uint64_t>(env->CallStaticIntMethodA(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jmethodID>(a2), vals.data()));
        }
        case 141: case 142: case 143: {
            auto vals = collectVarJValues(3);
            env->CallStaticVoidMethodA(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jmethodID>(a2), vals.data());
            return 0;
        }
        case 144: return wrapJniHandle(env->GetStaticFieldID(
            unwrapJniHandle<jclass>(a1),
            reinterpret_cast<const char*>(guestToHost(a2)),
            reinterpret_cast<const char*>(guestToHost(a3))
        ));
        case 145: return wrapJniHandle(env->GetStaticObjectField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2)));
        case 150: return static_cast<uint64_t>(env->GetStaticIntField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2)));
        case 167: return wrapJniHandle(env->NewStringUTF(reinterpret_cast<const char*>(guestToHost(a1))));
        case 168: return static_cast<uint64_t>(env->GetStringUTFLength(unwrapJniHandle<jstring>(a1)));
        case 169: {
            jboolean isCopy = JNI_FALSE;
            const char* utf = env->GetStringUTFChars(unwrapJniHandle<jstring>(a1), &isCopy);
            if (!utf) return 0;
            uint32_t gPtr = copyHostStrToGuest(utf);
            if (gPtr && isGuestPtr(a2)) {
                jboolean one = JNI_TRUE;
                std::memcpy(guestToHost(a2), &one, 1);
            }
            std::lock_guard<std::mutex> lock(g_jniMutex);
            g_utfStringShadowToHost[gPtr] = utf;
            return gPtr;
        }
        case 170: {
            uint32_t gPtr = static_cast<uint32_t>(a2 & 0xFFFFFFFFULL);
            const char* hostUtf = nullptr;
            {
                std::lock_guard<std::mutex> lock(g_jniMutex);
                auto it = g_utfStringShadowToHost.find(gPtr);
                if (it != g_utfStringShadowToHost.end()) {
                    hostUtf = it->second;
                    g_utfStringShadowToHost.erase(it);
                }
            }
            if (hostUtf) env->ReleaseStringUTFChars(unwrapJniHandle<jstring>(a1), hostUtf);
            return 0;
        }
        case 171: return static_cast<uint64_t>(env->GetArrayLength(unwrapJniHandle<jarray>(a1)));
        case 172: return wrapJniHandle(env->NewObjectArray(static_cast<jsize>(a1), unwrapJniHandle<jclass>(a2), unwrapJniHandle<jobject>(a3)));
        case 173: return wrapJniHandle(env->GetObjectArrayElement(unwrapJniHandle<jobjectArray>(a1), static_cast<jsize>(a2)));
        case 174: env->SetObjectArrayElement(unwrapJniHandle<jobjectArray>(a1), static_cast<jsize>(a2), unwrapJniHandle<jobject>(a3)); return 0;
        case 199: case 200: { // GetBooleanArrayRegion / GetByteArrayRegion
            uint64_t bufArg = readGuestArg(4, a0, a1, a2, a3, guestSp);
            env->GetByteArrayRegion(unwrapJniHandle<jbyteArray>(a1), static_cast<jsize>(a2), static_cast<jsize>(a3),
                                    reinterpret_cast<jbyte*>(guestToHost(bufArg)));
            return 0;
        }
        case 208: { // SetByteArrayRegion
            uint64_t bufArg = readGuestArg(4, a0, a1, a2, a3, guestSp);
            env->SetByteArrayRegion(unwrapJniHandle<jbyteArray>(a1), static_cast<jsize>(a2), static_cast<jsize>(a3),
                                    reinterpret_cast<const jbyte*>(guestToHost(bufArg)));
            return 0;
        }
        case 215: { // RegisterNatives(env, clazz, methods32, nMethods)
            jclass clazz = unwrapJniHandle<jclass>(a1);
            const void* m32 = guestToHost(a2);
            jint n = static_cast<jint>(a3);
            if (!clazz || !m32 || n <= 0) return static_cast<uint64_t>(JNI_ERR);
            const auto* arr = reinterpret_cast<const JniNativeMethod32*>(m32);
            std::vector<JNINativeMethod> m64;
            m64.reserve(static_cast<size_t>(n));
            for (jint i = 0; i < n; ++i) {
                const char* nm = reinterpret_cast<const char*>(g_guestArenaBase + arr[i].namePtr32);
                const char* sg = reinterpret_cast<const char*>(g_guestArenaBase + arr[i].sigPtr32);
                void* fn64 = emux_shim_lookup_target(arr[i].fnPtr32);
                if (fn64) m64.push_back(JNINativeMethod{nm, sg, fn64});
            }
            if (m64.empty()) return static_cast<uint64_t>(JNI_ERR);
            return static_cast<uint64_t>(env->RegisterNatives(clazz, m64.data(), static_cast<jint>(m64.size())));
        }
        case 219: { // GetJavaVM(env, JavaVM** p_vm32)
            JavaVM* vm = nullptr;
            jint r = env->GetJavaVM(&vm);
            if (r == JNI_OK && vm && isGuestPtr(a1)) {
                uint32_t vm32 = wrapJavaVM(vm);
                std::memcpy(guestToHost(a1), &vm32, 4);
            }
            return static_cast<uint64_t>(r);
        }
        case 228: return static_cast<uint64_t>(env->ExceptionCheck());
        default:
            SHIM_LOGI("Unhandled JNIEnv32 slot #%u", slotIdx);
            return 0;
    }
}

std::recursive_mutex* getOrCreateGuestMutex(uint32_t mutex32) {
    std::lock_guard<std::mutex> lock(g_pthreadMutex);
    auto it = g_guestMutexes.find(mutex32);
    if (it != g_guestMutexes.end()) return it->second;
    auto* m = new std::recursive_mutex();
    g_guestMutexes[mutex32] = m;
    return m;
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
void emux_shim_marshal_export_args(uint32_t exportKind, uint64_t* savedArgs4) {
    if (!savedArgs4) return;
    if (exportKind == 1) {
        savedArgs4[0] = wrapJavaVM(reinterpret_cast<JavaVM*>(savedArgs4[0]));
    } else if (exportKind == 2) {
        savedArgs4[0] = wrapJniEnv(reinterpret_cast<JNIEnv*>(savedArgs4[0]));
        savedArgs4[1] = wrapJniHandle(reinterpret_cast<void*>(savedArgs4[1]));
    }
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

    // 1. Cross-module call to another recompiled 32-bit .so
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

    // 3. Variadic string formatting & Android logging
    if (std::strcmp(symName, "sprintf") == 0) {
        char* dst = reinterpret_cast<char*>(guestToHost(a0));
        const char* fmt = reinterpret_cast<const char*>(guestToHost(a1));
        std::string s = formatGuestPrintf(fmt, 2, a0, a1, a2, a3, guestSp);
        if (dst) std::memcpy(dst, s.c_str(), s.size() + 1);
        return s.size();
    }
    if (std::strcmp(symName, "snprintf") == 0) {
        char* dst = reinterpret_cast<char*>(guestToHost(a0));
        size_t maxLen = static_cast<size_t>(a1);
        const char* fmt = reinterpret_cast<const char*>(guestToHost(a2));
        std::string s = formatGuestPrintf(fmt, 3, a0, a1, a2, a3, guestSp);
        if (dst && maxLen > 0) {
            size_t copyLen = std::min(s.size(), maxLen - 1);
            std::memcpy(dst, s.c_str(), copyLen);
            dst[copyLen] = '\0';
        }
        return s.size();
    }
    if (std::strcmp(symName, "__android_log_print") == 0) {
        const char* tag = reinterpret_cast<const char*>(guestToHost(a1));
        const char* fmt = reinterpret_cast<const char*>(guestToHost(a2));
        std::string msg = formatGuestPrintf(fmt, 3, a0, a1, a2, a3, guestSp);
        return __android_log_write(static_cast<int>(a0), tag ? tag : "Guest32", msg.c_str());
    }
    if (std::strcmp(symName, "__android_log_write") == 0) {
        const char* tag = reinterpret_cast<const char*>(guestToHost(a1));
        const char* msg = reinterpret_cast<const char*>(guestToHost(a2));
        return __android_log_write(static_cast<int>(a0), tag ? tag : "Guest32", msg ? msg : "");
    }

    // 4. Guest pthread_create / mutex / cond / tls (4-byte ARM32 struct safe!)
    if (std::strcmp(symName, "pthread_create") == 0) {
        uint32_t startFn32 = static_cast<uint32_t>(a2);
        uint32_t arg32     = static_cast<uint32_t>(a3);
        uint32_t tidOut32  = static_cast<uint32_t>(a0);
        void* target = emux_shim_lookup_target(startFn32);
        if (!target) {
            SHIM_LOGE("pthread_create: unresolved start_routine 0x%x", startFn32);
            return 1;
        }
        std::lock_guard<std::mutex> lock(g_pthreadMutex);
        uint32_t tidToken = g_nextPthreadId++;
        auto* t = new std::thread([target, arg32, tidToken]() {
            tls_guestTid = tidToken;
            uint32_t sp = emux_shim_get_thread_sp();
            invokeGuestWithState(target, arg32, 0, 0, 0, sp);
        });
        g_guestThreads[tidToken] = PthreadRecord{t};
        if (isGuestPtr(tidOut32)) {
            std::memcpy(g_guestArenaBase + tidOut32, &tidToken, 4);
        }
        return 0;
    }
    if (std::strcmp(symName, "pthread_join") == 0) {
        std::thread* t = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_pthreadMutex);
            auto it = g_guestThreads.find(static_cast<uint32_t>(a0));
            if (it != g_guestThreads.end()) {
                t = it->second.thr;
                g_guestThreads.erase(it);
            }
        }
        if (t && t->joinable()) t->join();
        delete t;
        return 0;
    }
    if (std::strcmp(symName, "pthread_detach") == 0) {
        std::lock_guard<std::mutex> lock(g_pthreadMutex);
        auto it = g_guestThreads.find(static_cast<uint32_t>(a0));
        if (it != g_guestThreads.end() && it->second.thr && it->second.thr->joinable()) {
            it->second.thr->detach();
        }
        return 0;
    }
    if (std::strcmp(symName, "pthread_mutex_init") == 0) {
        getOrCreateGuestMutex(static_cast<uint32_t>(a0));
        return 0;
    }
    if (std::strcmp(symName, "pthread_mutex_lock") == 0) {
        getOrCreateGuestMutex(static_cast<uint32_t>(a0))->lock();
        return 0;
    }
    if (std::strcmp(symName, "pthread_mutex_trylock") == 0) {
        return getOrCreateGuestMutex(static_cast<uint32_t>(a0))->try_lock() ? 0 : 16;
    }
    if (std::strcmp(symName, "pthread_mutex_unlock") == 0) {
        getOrCreateGuestMutex(static_cast<uint32_t>(a0))->unlock();
        return 0;
    }
    if (std::strcmp(symName, "pthread_mutex_destroy") == 0) {
        return 0;
    }
    if (std::strcmp(symName, "pthread_cond_init") == 0) {
        getOrCreateGuestCond(static_cast<uint32_t>(a0));
        return 0;
    }
    if (std::strcmp(symName, "pthread_cond_destroy") == 0) {
        return 0;
    }
    if (std::strcmp(symName, "pthread_cond_signal") == 0) {
        getOrCreateGuestCond(static_cast<uint32_t>(a0))->notify_one();
        return 0;
    }
    if (std::strcmp(symName, "pthread_cond_broadcast") == 0) {
        getOrCreateGuestCond(static_cast<uint32_t>(a0))->notify_all();
        return 0;
    }
    if (std::strcmp(symName, "pthread_cond_wait") == 0) {
        auto* c = getOrCreateGuestCond(static_cast<uint32_t>(a0));
        auto* m = getOrCreateGuestMutex(static_cast<uint32_t>(a1));
        c->wait(*m);
        return 0;
    }
    if (std::strcmp(symName, "pthread_cond_timedwait") == 0) {
        auto* c = getOrCreateGuestCond(static_cast<uint32_t>(a0));
        auto* m = getOrCreateGuestMutex(static_cast<uint32_t>(a1));
        uint32_t tsAddr = static_cast<uint32_t>(a2);
        if (isGuestPtr(tsAddr)) {
            struct { int32_t tv_sec; int32_t tv_nsec; } ts32{};
            std::memcpy(&ts32, g_guestArenaBase + tsAddr, sizeof(ts32));
            struct timespec now{};
            clock_gettime(CLOCK_REALTIME, &now);
            int64_t diffNs = (static_cast<int64_t>(ts32.tv_sec) - now.tv_sec) * 1000000000LL + (ts32.tv_nsec - now.tv_nsec);
            if (diffNs <= 0) return ETIMEDOUT;
            auto status = c->wait_for(*m, std::chrono::nanoseconds(diffNs));
            return (status == std::cv_status::timeout) ? ETIMEDOUT : 0;
        }
        c->wait(*m);
        return 0;
    }
    if (std::strcmp(symName, "pthread_self") == 0) {
        return tls_guestTid;
    }
    if (std::strcmp(symName, "pthread_equal") == 0) {
        return (static_cast<uint32_t>(a0) == static_cast<uint32_t>(a1)) ? 1u : 0u;
    }
    if (std::strcmp(symName, "pthread_once") == 0) {
        uint32_t ctrlAddr = static_cast<uint32_t>(a0);
        uint32_t initFn32 = static_cast<uint32_t>(a1);
        uint32_t done = 0;
        if (isGuestPtr(ctrlAddr)) {
            std::memcpy(&done, g_guestArenaBase + ctrlAddr, 4);
        }
        if (done == 0) {
            uint32_t one = 1;
            if (isGuestPtr(ctrlAddr)) std::memcpy(g_guestArenaBase + ctrlAddr, &one, 4);
            void* target = emux_shim_lookup_target(initFn32);
            if (target) invokeGuestWithState(target, 0, 0, 0, 0, guestSp);
        }
        return 0;
    }
    if (std::strcmp(symName, "pthread_getattr_np") == 0) {
        uint32_t attrAddr = static_cast<uint32_t>(a1);
        if (isGuestPtr(attrAddr)) {
            uint32_t spTop = emux_shim_get_thread_sp();
            uint32_t stackBase = (spTop > kGuestStackStride) ? (spTop - kGuestStackStride + 16u) : kGuestHeapEnd;
            uint32_t words[16] = {0};
            words[1] = stackBase;
            words[2] = kGuestStackStride;
            words[3] = 4096u;
            std::memcpy(g_guestArenaBase + attrAddr, words, sizeof(words));
        }
        return 0;
    }
    if (std::strcmp(symName, "pthread_attr_getstack") == 0) {
        uint32_t spTop = emux_shim_get_thread_sp();
        uint32_t stackBase = (spTop > kGuestStackStride) ? (spTop - kGuestStackStride + 16u) : kGuestHeapEnd;
        uint32_t sz = kGuestStackStride;
        if (isGuestPtr(a1)) std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &stackBase, 4);
        if (isGuestPtr(a2)) std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a2), &sz, 4);
        return 0;
    }
    if (std::strcmp(symName, "pthread_attr_getstacksize") == 0) {
        uint32_t sz = kGuestStackStride;
        if (isGuestPtr(a1)) std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &sz, 4);
        return 0;
    }
    if (std::strncmp(symName, "pthread_mutexattr_", 18) == 0 ||
        std::strncmp(symName, "pthread_condattr_", 17) == 0 ||
        std::strncmp(symName, "pthread_attr_", 13) == 0 ||
        std::strcmp(symName, "pthread_setname_np") == 0) {
        return 0;
    }
    if (std::strcmp(symName, "sem_init") == 0) {
        getOrCreateGuestSem(static_cast<uint32_t>(a0), true, static_cast<int32_t>(a2));
        return 0;
    }
    if (std::strcmp(symName, "sem_destroy") == 0) {
        return 0;
    }
    if (std::strcmp(symName, "sem_post") == 0) {
        auto* s = getOrCreateGuestSem(static_cast<uint32_t>(a0));
        {
            std::lock_guard<std::mutex> sl(s->mtx);
            s->count++;
        }
        s->cv.notify_one();
        return 0;
    }
    if (std::strcmp(symName, "sem_wait") == 0) {
        auto* s = getOrCreateGuestSem(static_cast<uint32_t>(a0));
        std::unique_lock<std::mutex> sl(s->mtx);
        s->cv.wait(sl, [&]() { return s->count > 0; });
        s->count--;
        return 0;
    }
    if (std::strcmp(symName, "sem_trywait") == 0) {
        auto* s = getOrCreateGuestSem(static_cast<uint32_t>(a0));
        std::lock_guard<std::mutex> sl(s->mtx);
        if (s->count > 0) {
            s->count--;
            return 0;
        }
        errno = EAGAIN;
        return static_cast<uint64_t>(-1);
    }
    if (std::strcmp(symName, "sem_timedwait") == 0) {
        auto* s = getOrCreateGuestSem(static_cast<uint32_t>(a0));
        uint32_t tsAddr = static_cast<uint32_t>(a1);
        std::unique_lock<std::mutex> sl(s->mtx);
        if (s->count > 0) {
            s->count--;
            return 0;
        }
        if (isGuestPtr(tsAddr)) {
            struct { int32_t tv_sec; int32_t tv_nsec; } ts32{};
            std::memcpy(&ts32, g_guestArenaBase + tsAddr, sizeof(ts32));
            struct timespec now{};
            clock_gettime(CLOCK_REALTIME, &now);
            int64_t diffNs = (static_cast<int64_t>(ts32.tv_sec) - now.tv_sec) * 1000000000LL + (ts32.tv_nsec - now.tv_nsec);
            if (diffNs <= 0 || !s->cv.wait_for(sl, std::chrono::nanoseconds(diffNs), [&]() { return s->count > 0; })) {
                errno = ETIMEDOUT;
                return static_cast<uint64_t>(-1);
            }
            s->count--;
            return 0;
        }
        s->cv.wait(sl, [&]() { return s->count > 0; });
        s->count--;
        return 0;
    }
    if (std::strcmp(symName, "sem_getvalue") == 0) {
        auto* s = getOrCreateGuestSem(static_cast<uint32_t>(a0));
        if (isGuestPtr(a1)) {
            std::lock_guard<std::mutex> sl(s->mtx);
            int32_t c = s->count;
            std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &c, 4);
        }
        return 0;
    }
    if (std::strcmp(symName, "pthread_key_create") == 0) {
        pthread_key_t k{};
        int r = pthread_key_create(&k, nullptr);
        if (r == 0 && isGuestPtr(a0)) {
            std::lock_guard<std::mutex> lock(g_pthreadMutex);
            uint32_t kid = g_nextKeyId++;
            g_guestKeys[kid] = k;
            std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a0), &kid, 4);
        }
        return static_cast<uint64_t>(r);
    }
    if (std::strcmp(symName, "pthread_getspecific") == 0) {
        pthread_key_t k{};
        {
            std::lock_guard<std::mutex> lock(g_pthreadMutex);
            auto it = g_guestKeys.find(static_cast<uint32_t>(a0));
            if (it == g_guestKeys.end()) return 0;
            k = it->second;
        }
        return reinterpret_cast<uint64_t>(pthread_getspecific(k));
    }
    if (std::strcmp(symName, "pthread_setspecific") == 0) {
        pthread_key_t k{};
        {
            std::lock_guard<std::mutex> lock(g_pthreadMutex);
            auto it = g_guestKeys.find(static_cast<uint32_t>(a0));
            if (it == g_guestKeys.end()) return 22;
            k = it->second;
        }
        return static_cast<uint64_t>(pthread_setspecific(k, reinterpret_cast<const void*>(a1)));
    }

    // 5. Dynamic JIT support for Mono (mmap/mprotect PROT_EXEC & cacheflush)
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

    // 6. Dynamic linker & libc FILE* / string-returning pointer bridging
    if (std::strcmp(symName, "strdup") == 0) {
        return copyHostStrToGuest(reinterpret_cast<const char*>(guestToHost(a0)));
    }
    if (std::strcmp(symName, "getenv") == 0) {
        const char* name = reinterpret_cast<const char*>(guestToHost(a0));
        return name ? copyHostStrToGuest(std::getenv(name)) : 0;
    }
    if (std::strcmp(symName, "strerror") == 0) {
        return copyHostStrToGuest(std::strerror(static_cast<int>(a0)));
    }
    if (std::strcmp(symName, "fopen") == 0) {
        return wrapFilePtr(std::fopen(
            reinterpret_cast<const char*>(guestToHost(a0)),
            reinterpret_cast<const char*>(guestToHost(a1))
        ));
    }
    if (std::strcmp(symName, "fdopen") == 0) {
        return wrapFilePtr(fdopen(static_cast<int>(a0), reinterpret_cast<const char*>(guestToHost(a1))));
    }
    if (std::strcmp(symName, "fclose") == 0) {
        FILE* f = unwrapFilePtr(a0);
        if (!f) return static_cast<uint64_t>(EOF);
        {
            std::lock_guard<std::mutex> lock(g_moduleMutex);
            g_fileHandles.erase(static_cast<uint32_t>(a0));
        }
        return static_cast<uint64_t>(std::fclose(f));
    }
    if (std::strcmp(symName, "fread") == 0) {
        FILE* f = unwrapFilePtr(a3);
        return f ? std::fread(guestToHost(a0), static_cast<size_t>(a1), static_cast<size_t>(a2), f) : 0;
    }
    if (std::strcmp(symName, "fwrite") == 0) {
        FILE* f = unwrapFilePtr(a3);
        return f ? std::fwrite(guestToHost(a0), static_cast<size_t>(a1), static_cast<size_t>(a2), f) : 0;
    }
    if (std::strcmp(symName, "fseek") == 0) {
        FILE* f = unwrapFilePtr(a0);
        return f ? static_cast<uint64_t>(std::fseek(f, static_cast<long>(static_cast<int32_t>(a1)), static_cast<int>(a2))) : static_cast<uint64_t>(-1);
    }
    if (std::strcmp(symName, "ftell") == 0) {
        FILE* f = unwrapFilePtr(a0);
        return f ? static_cast<uint64_t>(std::ftell(f)) : static_cast<uint64_t>(-1);
    }
    if (std::strcmp(symName, "feof") == 0) {
        FILE* f = unwrapFilePtr(a0);
        return f ? static_cast<uint64_t>(std::feof(f)) : 1;
    }
    if (std::strcmp(symName, "ferror") == 0) {
        FILE* f = unwrapFilePtr(a0);
        return f ? static_cast<uint64_t>(std::ferror(f)) : 1;
    }
    if (std::strcmp(symName, "fflush") == 0) {
        FILE* f = unwrapFilePtr(a0);
        return f ? static_cast<uint64_t>(std::fflush(f)) : 0;
    }
    if (std::strcmp(symName, "fgets") == 0) {
        FILE* f = unwrapFilePtr(a2);
        if (!f || !guestToHost(a0)) return 0;
        char* r = std::fgets(reinterpret_cast<char*>(guestToHost(a0)), static_cast<int>(a1), f);
        return r ? a0 : 0;
    }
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

    // 6b. ARM32 softfp -> AArch64 AAPCS64 float/double ABI marshaling (libm & GLESv2)
    if (std::strcmp(symName, "sinf") == 0)   return f32ToU64(std::sin(u32ToF32(a0)));
    if (std::strcmp(symName, "cosf") == 0)   return f32ToU64(std::cos(u32ToF32(a0)));
    if (std::strcmp(symName, "tanf") == 0)   return f32ToU64(std::tan(u32ToF32(a0)));
    if (std::strcmp(symName, "asinf") == 0)  return f32ToU64(std::asin(u32ToF32(a0)));
    if (std::strcmp(symName, "acosf") == 0)  return f32ToU64(std::acos(u32ToF32(a0)));
    if (std::strcmp(symName, "atanf") == 0)  return f32ToU64(std::atan(u32ToF32(a0)));
    if (std::strcmp(symName, "atan2f") == 0) return f32ToU64(std::atan2(u32ToF32(a0), u32ToF32(a1)));
    if (std::strcmp(symName, "sqrtf") == 0)  return f32ToU64(std::sqrt(u32ToF32(a0)));
    if (std::strcmp(symName, "powf") == 0)   return f32ToU64(std::pow(u32ToF32(a0), u32ToF32(a1)));
    if (std::strcmp(symName, "expf") == 0)   return f32ToU64(std::exp(u32ToF32(a0)));
    if (std::strcmp(symName, "exp2f") == 0)  return f32ToU64(std::exp2(u32ToF32(a0)));
    if (std::strcmp(symName, "logf") == 0)   return f32ToU64(std::log(u32ToF32(a0)));
    if (std::strcmp(symName, "log2f") == 0)  return f32ToU64(std::log2(u32ToF32(a0)));
    if (std::strcmp(symName, "log10f") == 0) return f32ToU64(std::log10(u32ToF32(a0)));
    if (std::strcmp(symName, "floorf") == 0) return f32ToU64(std::floor(u32ToF32(a0)));
    if (std::strcmp(symName, "ceilf") == 0)  return f32ToU64(std::ceil(u32ToF32(a0)));
    if (std::strcmp(symName, "roundf") == 0) return f32ToU64(std::round(u32ToF32(a0)));
    if (std::strcmp(symName, "truncf") == 0) return f32ToU64(std::trunc(u32ToF32(a0)));
    if (std::strcmp(symName, "fabsf") == 0)  return f32ToU64(std::fabs(u32ToF32(a0)));
    if (std::strcmp(symName, "fmodf") == 0)  return f32ToU64(std::fmod(u32ToF32(a0), u32ToF32(a1)));
    if (std::strcmp(symName, "hypotf") == 0) return f32ToU64(std::hypot(u32ToF32(a0), u32ToF32(a1)));
    if (std::strcmp(symName, "sinhf") == 0)  return f32ToU64(std::sinh(u32ToF32(a0)));
    if (std::strcmp(symName, "coshf") == 0)  return f32ToU64(std::cosh(u32ToF32(a0)));
    if (std::strcmp(symName, "tanhf") == 0)  return f32ToU64(std::tanh(u32ToF32(a0)));
    if (std::strcmp(symName, "ldexpf") == 0) return f32ToU64(std::ldexp(u32ToF32(a0), static_cast<int>(a1)));

    // OpenGL ES float-taking APIs (must pass float args in S0..S7, not X0..X7!)
    if (std::strcmp(symName, "glClearColor") == 0 || std::strcmp(symName, "glBlendColor") == 0) {
        auto fn = reinterpret_cast<void (*)(float, float, float, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(u32ToF32(a0), u32ToF32(a1), u32ToF32(a2), u32ToF32(a3));
        return 0;
    }
    if (std::strcmp(symName, "glClearDepthf") == 0 || std::strcmp(symName, "glLineWidth") == 0) {
        auto fn = reinterpret_cast<void (*)(float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(u32ToF32(a0));
        return 0;
    }
    if (std::strcmp(symName, "glDepthRangef") == 0 || std::strcmp(symName, "glPolygonOffset") == 0) {
        auto fn = reinterpret_cast<void (*)(float, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(u32ToF32(a0), u32ToF32(a1));
        return 0;
    }
    if (std::strcmp(symName, "glSampleCoverage") == 0) {
        auto fn = reinterpret_cast<void (*)(float, uint8_t)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(u32ToF32(a0), static_cast<uint8_t>(a1));
        return 0;
    }
    if (std::strcmp(symName, "glUniform1f") == 0 || std::strcmp(symName, "glVertexAttrib1f") == 0) {
        auto fn = reinterpret_cast<void (*)(int32_t, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(static_cast<int32_t>(a0), u32ToF32(a1));
        return 0;
    }
    if (std::strcmp(symName, "glUniform2f") == 0 || std::strcmp(symName, "glVertexAttrib2f") == 0) {
        auto fn = reinterpret_cast<void (*)(int32_t, float, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(static_cast<int32_t>(a0), u32ToF32(a1), u32ToF32(a2));
        return 0;
    }
    if (std::strcmp(symName, "glUniform3f") == 0 || std::strcmp(symName, "glVertexAttrib3f") == 0) {
        auto fn = reinterpret_cast<void (*)(int32_t, float, float, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(static_cast<int32_t>(a0), u32ToF32(a1), u32ToF32(a2), u32ToF32(a3));
        return 0;
    }
    if (std::strcmp(symName, "glUniform4f") == 0 || std::strcmp(symName, "glVertexAttrib4f") == 0) {
        uint64_t a4 = readGuestArg(4, a0, a1, a2, a3, guestSp);
        auto fn = reinterpret_cast<void (*)(int32_t, float, float, float, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(static_cast<int32_t>(a0), u32ToF32(a1), u32ToF32(a2), u32ToF32(a3), u32ToF32(a4));
        return 0;
    }
    if (std::strcmp(symName, "glTexParameterf") == 0) {
        auto fn = reinterpret_cast<void (*)(uint32_t, uint32_t, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(static_cast<uint32_t>(a0), static_cast<uint32_t>(a1), u32ToF32(a2));
        return 0;
    }

    // 7. Generic 10-argument Android host forwarding (covers GLES, EGL, OpenSLES, libc, libm, libz)
    void* sym = dlsym(RTLD_DEFAULT, symName);
    if (!sym) {
        SHIM_LOGE("Unresolved import: %s", symName);
        return 0;
    }

    uint64_t a4 = readGuestArg(4, a0, a1, a2, a3, guestSp);
    uint64_t a5 = readGuestArg(5, a0, a1, a2, a3, guestSp);
    uint64_t a6 = readGuestArg(6, a0, a1, a2, a3, guestSp);
    uint64_t a7 = readGuestArg(7, a0, a1, a2, a3, guestSp);
    uint64_t a8 = readGuestArg(8, a0, a1, a2, a3, guestSp);
    uint64_t a9 = readGuestArg(9, a0, a1, a2, a3, guestSp);

    using HostFn10 = uint64_t (*)(
        uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
        uint64_t, uint64_t, uint64_t, uint64_t, uint64_t
    );
    auto fn = reinterpret_cast<HostFn10>(sym);
    uint64_t ret = fn(
        marshalArg(a0), marshalArg(a1), marshalArg(a2), marshalArg(a3), marshalArg(a4),
        marshalArg(a5), marshalArg(a6), marshalArg(a7), marshalArg(a8), marshalArg(a9)
    );
    // Convert any pointer returned inside g_guestArenaBase back to a 32-bit guest offset (e.g. strchr, strstr)
    if (g_guestArenaBase &&
        ret >= reinterpret_cast<uint64_t>(g_guestArenaBase) &&
        ret < reinterpret_cast<uint64_t>(g_guestArenaBase + kGuestArenaSize)) {
        return ret - reinterpret_cast<uint64_t>(g_guestArenaBase);
    }
    return ret;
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
    if (targetGuestAddr >= kImportTokenBase && targetGuestAddr < kJniEnvTokenBase) {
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

    if (targetGuestAddr >= kJniEnvTokenBase && targetGuestAddr < kJavaVmTokenBase) {
        uint32_t slotIdx = (targetGuestAddr - kJniEnvTokenBase) / 4u;
        return dispatchJniEnvCall(slotIdx, a0, a1, a2, a3, guestSp);
    }

    if (targetGuestAddr >= kJavaVmTokenBase && targetGuestAddr < kDlopenTokenBase) {
        uint32_t slotIdx = (targetGuestAddr - kJavaVmTokenBase) / 4u;
        return dispatchJavaVmCall(slotIdx, a0, a1, a2);
    }

    void* target = emux_shim_lookup_target(targetGuestAddr);
    if (!target) {
        SHIM_LOGE("Unresolved indirect guest target: 0x%x", targetGuestAddr);
        return 0;
    }
    return invokeGuestWithState(target, a0, a1, a2, a3, guestSp);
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
        case 0xF0002:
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
