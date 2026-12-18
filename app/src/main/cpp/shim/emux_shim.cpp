#include "emux_module_desc.h"
#include "arm32_decoder.h"
#include "a64_emitter.h"
#include "elf32_parser.h"

#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/configuration.h>
#include <android/input.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <locale.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <condition_variable>
#include <cstddef>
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

struct EmuxRet2 {
    uint64_t r0;
    uint64_t r1;
};
static_assert(sizeof(EmuxRet2) == 16, "EmuxRet2 must be 16 bytes for AAPCS64 X0+X1 return");

extern "C" {
void* emux_shim_get_arena();
uint32_t emux_shim_get_thread_sp();
void emux_shim_marshal_export_args(uint32_t exportKind, uint64_t* savedArgs4);
void* emux_shim_lookup_target(uint32_t guestAddr);
void emux_shim_init_module(const emux::EmuxModuleDesc* desc);
EmuxRet2 emux_shim_call_import(const char* symName, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint32_t guestSp);
EmuxRet2 emux_shim_dispatch_indirect(uint32_t targetGuestAddr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint32_t guestSp);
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
constexpr uint32_t kSlItfTokenBase     = 0x1E900000u;
constexpr uint32_t kNdkHandleTokenBase = 0x1EC00000u;
constexpr uint32_t kDlopenTokenBase    = 0x1F000000u;
constexpr uint32_t kFileTokenBase      = 0x1F200000u;
constexpr uint32_t kJniHandleTokenBase = 0x1F400000u;
constexpr uint32_t kDirTokenBase       = 0x1F800000u;

constexpr uint32_t kJniEnvSlotCount    = 240u;
constexpr uint32_t kJavaVmSlotCount    = 16u;

struct RegisteredModule {
    const emux::EmuxGuestToA64* table{nullptr};
    uint64_t count{0};
    uint8_t* textBase{nullptr};
    uint32_t guestMinVaddr{0};
    uint32_t guestMaxVaddr{0};
    uint32_t exidxVaddr{0};
    uint32_t exidxCount{0};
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
    pthread_t hostThr{0};
};

struct RegisteredNativeMeta {
    uint32_t guestFn32{0};
    std::string signature;
};

struct GuestSigActionState {
    uint32_t handler32{0};
    uint32_t flags{0};
};

std::mutex g_arenaMutex;
uint8_t* g_guestArenaBase = nullptr;

std::mutex g_heapMutex;
uint32_t g_heapBump = kGuestHeapStart;
std::unordered_map<uint32_t, uint32_t> g_allocSizes;
std::vector<std::pair<uint32_t, uint32_t>> g_freeBlocks; // (guestPtr, capBytes)

std::atomic<uint32_t> g_nextThreadStackIdx{0};
thread_local uint32_t tls_guestStackTop = 0;
thread_local uint32_t tls_guestSpCursor = 0;
thread_local int32_t tls_guestErrno = 0;

uint32_t g_bionicStackGuardAddr = 0;
uint32_t g_bionicCtypeAddr = 0;
uint32_t g_bionicTolowerAddr = 0;
uint32_t g_bionicToupperAddr = 0;
uint32_t g_bionicSFileAddr = 0;
uint32_t g_bionicStdinPtrAddr = 0;
uint32_t g_bionicStdoutPtrAddr = 0;
uint32_t g_bionicStderrPtrAddr = 0;
uint32_t g_bionicPageSizeAddr = 0;
uint32_t g_bionicErrnoSlotAddr = 0;
thread_local uint32_t tls_guestErrnoPtr = 0;

struct sigaction g_prevHostSigActions[64]{};
GuestSigActionState g_guestSigHandlers[64];
std::mutex g_signalMutex;

uint8_t* g_nativeStubPage = nullptr;
size_t g_nativeStubUsed = 0;
std::vector<RegisteredNativeMeta*> g_nativeMetas;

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
std::unordered_map<uint32_t, pthread_rwlock_t*> g_guestRwlocks;
std::unordered_map<uint32_t, pthread_key_t> g_guestKeys;
std::unordered_map<uint32_t, PthreadRecord> g_guestThreads;
uint32_t g_nextPthreadId = 100;
uint32_t g_nextKeyId = 1;
thread_local uint32_t tls_guestTid = 0;

uint32_t ensureCurrentGuestTid() {
    if (tls_guestTid != 0) return tls_guestTid;
    std::lock_guard<std::mutex> lock(g_pthreadMutex);
    if (tls_guestTid == 0) {
        uint32_t tid = g_nextPthreadId++;
        tls_guestTid = tid;
        g_guestThreads[tid] = PthreadRecord{nullptr, pthread_self()};
    }
    return tls_guestTid;
}

pthread_rwlock_t* getOrCreateGuestRwlock(uint32_t addr) {
    std::lock_guard<std::mutex> lock(g_pthreadMutex);
    auto it = g_guestRwlocks.find(addr);
    if (it != g_guestRwlocks.end()) return it->second;
    auto* rw = new pthread_rwlock_t;
    pthread_rwlock_init(rw, nullptr);
    g_guestRwlocks[addr] = rw;
    return rw;
}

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

inline double u64PairToF64(uint64_t lo, uint64_t hi) {
    uint64_t bits = (lo & 0xFFFFFFFFULL) | ((hi & 0xFFFFFFFFULL) << 32);
    double d = 0.0;
    std::memcpy(&d, &bits, 8);
    return d;
}

inline EmuxRet2 ret1(uint64_t r0) {
    return EmuxRet2{r0, 0};
}

inline EmuxRet2 ret2(uint64_t r0, uint64_t r1) {
    return EmuxRet2{r0, r1};
}

inline EmuxRet2 f64ToRet2(double d) {
    uint64_t bits = 0;
    std::memcpy(&bits, &d, 8);
    return EmuxRet2{bits & 0xFFFFFFFFULL, (bits >> 32) & 0xFFFFFFFFULL};
}

inline EmuxRet2 u64ToRet2(uint64_t v) {
    return EmuxRet2{v & 0xFFFFFFFFULL, (v >> 32) & 0xFFFFFFFFULL};
}

inline EmuxRet2 s64ToRet2(int64_t v) {
    uint64_t u = static_cast<uint64_t>(v);
    return EmuxRet2{u & 0xFFFFFFFFULL, (u >> 32) & 0xFFFFFFFFULL};
}

inline uint64_t u32PairToU64(uint64_t lo, uint64_t hi) {
    return (lo & 0xFFFFFFFFULL) | ((hi & 0xFFFFFFFFULL) << 32);
}

struct GuestSpScope {
    uint32_t prev;
    explicit GuestSpScope(uint32_t sp) : prev(tls_guestSpCursor) {
        if (sp >= kGuestHeapEnd && sp < kGuestStackTopBase) {
            tls_guestSpCursor = sp;
        }
    }
    ~GuestSpScope() { tls_guestSpCursor = prev; }
};

std::mutex g_cxaGuardMutex;
std::condition_variable g_cxaGuardCv;

std::mutex g_moduleMutex;
std::vector<RegisteredModule> g_modules;
std::vector<DynamicJitBlock> g_jitBlocks;
std::vector<DynamicJitBlock> g_retiredJitBlocks;
std::unordered_map<std::string, uint32_t> g_guestExports;
std::unordered_map<uint32_t, std::string> g_importTokens;
std::unordered_map<std::string, uint32_t> g_importNameToToken;
std::unordered_map<uint32_t, void*> g_dlopenHandles;
std::unordered_map<uint32_t, FILE*> g_fileHandles;
std::unordered_map<uint32_t, DIR*> g_dirHandles;
std::unordered_map<uint32_t, void*> g_ndkHandles;
std::unordered_map<void*, uint32_t> g_hostToNdk;
std::unordered_map<void*, uint32_t> g_assetBufferCache;
struct CriticalArrayShadow {
    jarray arr{nullptr};
    jsize len{0};
    uint32_t elemSize{1};
};
std::unordered_map<uint32_t, CriticalArrayShadow> g_criticalArrayShadows;
uint32_t g_nextImportId = 0;
uint32_t g_nextDlopenId = 0;
uint32_t g_nextFileId = 1;
uint32_t g_nextDirId = 1;
uint32_t g_nextNdkId = 1;

uint32_t wrapNdkPtr(void* p) {
    if (!p) return 0;
    std::lock_guard<std::mutex> lock(g_moduleMutex);
    auto it = g_hostToNdk.find(p);
    if (it != g_hostToNdk.end()) return it->second;
    uint32_t tok = kNdkHandleTokenBase + (g_nextNdkId++) * 4u;
    g_hostToNdk[p] = tok;
    g_ndkHandles[tok] = p;
    return tok;
}

template <typename T>
T unwrapNdkPtr(uint64_t val) {
    uint32_t tok = static_cast<uint32_t>(val & 0xFFFFFFFFULL);
    if (tok == 0) return nullptr;
    if (tok >= kNdkHandleTokenBase && tok < kDlopenTokenBase) {
        std::lock_guard<std::mutex> lock(g_moduleMutex);
        auto it = g_ndkHandles.find(tok);
        if (it != g_ndkHandles.end()) return reinterpret_cast<T>(it->second);
    }
    return reinterpret_cast<T>(static_cast<uintptr_t>(val));
}

uint32_t wrapDirPtr(DIR* d) {
    if (!d) return 0;
    std::lock_guard<std::mutex> lock(g_moduleMutex);
    uint32_t tok = kDirTokenBase + (g_nextDirId++) * 4u;
    g_dirHandles[tok] = d;
    return tok;
}

DIR* unwrapDirPtr(uint64_t val) {
    uint32_t tok = static_cast<uint32_t>(val & 0xFFFFFFFFULL);
    if (tok >= kDirTokenBase) {
        std::lock_guard<std::mutex> lock(g_moduleMutex);
        auto it = g_dirHandles.find(tok);
        if (it != g_dirHandles.end()) return it->second;
    }
    return nullptr;
}

uint32_t wrapFilePtr(FILE* f) {
    if (!f) return 0;
    std::lock_guard<std::mutex> lock(g_moduleMutex);
    uint32_t tok = kFileTokenBase + (g_nextFileId++) * 4u;
    g_fileHandles[tok] = f;
    return tok;
}

FILE* unwrapFilePtr(uint64_t val) {
    uint32_t tok = static_cast<uint32_t>(val & 0xFFFFFFFFULL);
    if (g_bionicSFileAddr != 0) {
        if (tok == g_bionicSFileAddr) return stdin;
        if (tok == g_bionicSFileAddr + 84u || tok == g_bionicSFileAddr + 152u) return stdout;
        if (tok == g_bionicSFileAddr + 168u || tok == g_bionicSFileAddr + 304u) return stderr;
    }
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
    if (val == 0) return nullptr;
    if (val < kImportTokenBase) {
        return g_guestArenaBase + val;
    }
    // Any 32-bit value in [kImportTokenBase .. 0xFFFFFFFF] is never a valid 64-bit host pointer
    if (val <= 0xFFFFFFFFULL) {
        return nullptr;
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

inline uint64_t readGuestU64AlignedArg(uint32_t& idx, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint32_t guestSp) {
    if (idx & 1u) idx++;
    uint64_t lo = readGuestArg(idx, a0, a1, a2, a3, guestSp);
    uint64_t hi = readGuestArg(idx + 1u, a0, a1, a2, a3, guestSp);
    idx += 2u;
    return u32PairToU64(lo, hi);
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
    // Best-fit / first-fit reuse from freed blocks to prevent 120MB guest heap exhaustion
    size_t bestIdx = SIZE_MAX;
    uint32_t bestCap = UINT32_MAX;
    for (size_t i = 0; i < g_freeBlocks.size(); ++i) {
        uint32_t cap = g_freeBlocks[i].second;
        if (cap >= aligned && cap < bestCap) {
            bestCap = cap;
            bestIdx = i;
            if (cap == aligned) break;
        }
    }
    if (bestIdx != SIZE_MAX) {
        auto blk = g_freeBlocks[bestIdx];
        g_freeBlocks[bestIdx] = g_freeBlocks.back();
        g_freeBlocks.pop_back();
        if (blk.second - aligned >= 32u) {
            uint32_t remPtr = blk.first + aligned;
            uint32_t remCap = blk.second - aligned;
            g_freeBlocks.emplace_back(remPtr, remCap);
            g_allocSizes[blk.first] = aligned;
        } else {
            g_allocSizes[blk.first] = blk.second;
        }
        return blk.first;
    }
    if (g_heapBump + aligned > kGuestHeapEnd) {
        SHIM_LOGE("Guest 32-bit heap exhausted (requested %u bytes)", size);
        return 0;
    }
    uint32_t ptr = g_heapBump;
    g_heapBump += aligned;
    g_allocSizes[ptr] = aligned;
    return ptr;
}

void guestFree(uint32_t ptr) {
    if (ptr < kGuestHeapStart || ptr >= kGuestHeapEnd) return;
    std::lock_guard<std::mutex> lock(g_heapMutex);
    auto it = g_allocSizes.find(ptr);
    if (it == g_allocSizes.end()) return;
    uint32_t cap = it->second;
    g_allocSizes.erase(it);
    if (cap >= 16u) {
        g_freeBlocks.emplace_back(ptr, cap);
    }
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
    if (newSize == 0) {
        guestFree(oldPtr);
        return 0;
    }
    uint32_t oldSize = 0;
    {
        std::lock_guard<std::mutex> lock(g_heapMutex);
        auto it = g_allocSizes.find(oldPtr);
        if (it != g_allocSizes.end()) {
            oldSize = it->second;
            if (oldSize >= newSize) return oldPtr;
        }
    }
    uint32_t newPtr = guestMalloc(newSize);
    if (newPtr && g_guestArenaBase && oldSize > 0) {
        std::memcpy(g_guestArenaBase + newPtr, g_guestArenaBase + oldPtr, std::min(oldSize, newSize));
        guestFree(oldPtr);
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
    for (auto it = g_jitBlocks.begin(); it != g_jitBlocks.end();) {
        if (it->guestStart < endGuest && it->guestEnd > begGuest) {
            g_retiredJitBlocks.push_back(std::move(*it));
            it = g_jitBlocks.erase(it);
        } else {
            ++it;
        }
    }
    g_jitBlocks.push_back(std::move(block));
    SHIM_LOGI("JIT-translated runtime ARM32 block [0x%x..0x%x) -> %p (%zu A64 bytes)",
              begGuest, endGuest, execMem, res.textBytes.size());
}

EmuxRet2 invokeGuestWithState(void* hostFn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint32_t guestSp) {
    if (!hostFn || !g_guestArenaBase) return ret1(0);
    GuestSpScope spScope(guestSp);
    EmuxRet2 ret{};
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
          "x14", "x15", "x17", "x20", "x30", "memory", "cc"
    );
    ret.r0 = x0;
    ret.r1 = x1;
#else
    (void)a0; (void)a1; (void)a2; (void)a3; (void)guestSp;
#endif
    return ret;
}

uint64_t emux_shim_invoke_registered_native(
    RegisteredNativeMeta* meta,
    uint64_t* gpr8,
    double* fpr8,
    uint64_t* hostStack
) {
    if (!meta || !gpr8 || !fpr8 || !hostStack) return 0;
    void* target = emux_shim_lookup_target(meta->guestFn32);
    if (!target) {
        SHIM_LOGE("RegisterNatives trampoline: unresolved guest fn 0x%x (sig %s)",
                  meta->guestFn32, meta->signature.c_str());
        return 0;
    }

    uint32_t gIdx = 2; // x0 = JNIEnv*, x1 = jobject/jclass
    uint32_t fIdx = 0; // d0..d7
    uint32_t sIdx = 0; // overflow stack slots

    std::vector<uint32_t> guestWords;
    guestWords.reserve(16);
    guestWords.push_back(wrapJniEnv(reinterpret_cast<JNIEnv*>(gpr8[0])));
    guestWords.push_back(wrapJniHandle(reinterpret_cast<void*>(gpr8[1])));

    const std::string& sig = meta->signature;
    size_t pos = sig.find('(');
    char retKind = 'V';
    if (pos != std::string::npos) {
        ++pos;
        while (pos < sig.size() && sig[pos] != ')') {
            char ch = sig[pos];
            if (ch == 'F') {
                uint64_t rawBits = 0;
                if (fIdx < 8) {
                    std::memcpy(&rawBits, &fpr8[fIdx++], 8);
                } else {
                    rawBits = hostStack[sIdx++];
                }
                guestWords.push_back(static_cast<uint32_t>(rawBits & 0xFFFFFFFFULL));
                ++pos;
            } else if (ch == 'D') {
                uint64_t rawBits = 0;
                if (fIdx < 8) {
                    std::memcpy(&rawBits, &fpr8[fIdx++], 8);
                } else {
                    rawBits = hostStack[sIdx++];
                }
                if (guestWords.size() & 1u) guestWords.push_back(0); // AAPCS32 8-byte alignment
                guestWords.push_back(static_cast<uint32_t>(rawBits & 0xFFFFFFFFULL));
                guestWords.push_back(static_cast<uint32_t>((rawBits >> 32) & 0xFFFFFFFFULL));
                ++pos;
            } else if (ch == 'J') {
                uint64_t rawVal = (gIdx < 8) ? gpr8[gIdx++] : hostStack[sIdx++];
                if (guestWords.size() & 1u) guestWords.push_back(0);
                guestWords.push_back(static_cast<uint32_t>(rawVal & 0xFFFFFFFFULL));
                guestWords.push_back(static_cast<uint32_t>((rawVal >> 32) & 0xFFFFFFFFULL));
                ++pos;
            } else if (ch == 'L') {
                uint64_t rawObj = (gIdx < 8) ? gpr8[gIdx++] : hostStack[sIdx++];
                guestWords.push_back(wrapJniHandle(reinterpret_cast<void*>(rawObj)));
                size_t semi = sig.find(';', pos);
                pos = (semi != std::string::npos) ? (semi + 1) : sig.size();
            } else if (ch == '[') {
                uint64_t rawObj = (gIdx < 8) ? gpr8[gIdx++] : hostStack[sIdx++];
                guestWords.push_back(wrapJniHandle(reinterpret_cast<void*>(rawObj)));
                while (pos < sig.size() && sig[pos] == '[') ++pos;
                if (pos < sig.size()) {
                    if (sig[pos] == 'L') {
                        size_t semi = sig.find(';', pos);
                        pos = (semi != std::string::npos) ? (semi + 1) : sig.size();
                    } else {
                        ++pos;
                    }
                }
            } else {
                // Z, B, C, S, I
                uint64_t rawVal = (gIdx < 8) ? gpr8[gIdx++] : hostStack[sIdx++];
                guestWords.push_back(static_cast<uint32_t>(rawVal & 0xFFFFFFFFULL));
                ++pos;
            }
        }
        if (pos < sig.size() && sig[pos] == ')' && pos + 1 < sig.size()) {
            retKind = sig[pos + 1];
        }
    }

    uint32_t guestSp = emux_shim_get_thread_sp();
    if (guestWords.size() > 4 && g_guestArenaBase) {
        uint32_t extraCount = static_cast<uint32_t>(guestWords.size() - 4);
        uint32_t frameBytes = (extraCount * 4u + 15u) & ~15u;
        guestSp -= frameBytes;
        for (uint32_t i = 0; i < extraCount; ++i) {
            uint32_t w = guestWords[4 + i];
            std::memcpy(g_guestArenaBase + guestSp + i * 4u, &w, 4);
        }
    }

    uint64_t wa0 = guestWords.size() > 0 ? guestWords[0] : 0;
    uint64_t wa1 = guestWords.size() > 1 ? guestWords[1] : 0;
    uint64_t wa2 = guestWords.size() > 2 ? guestWords[2] : 0;
    uint64_t wa3 = guestWords.size() > 3 ? guestWords[3] : 0;
    SHIM_LOGI("invoke_registered_native ENTER fn=0x%x sig=%s wa0=0x%llx wa1=0x%llx wa2=0x%llx",
              meta->guestFn32, sig.c_str(),
              static_cast<unsigned long long>(wa0),
              static_cast<unsigned long long>(wa1),
              static_cast<unsigned long long>(wa2));
    EmuxRet2 gRet = invokeGuestWithState(target, wa0, wa1, wa2, wa3, guestSp);
    SHIM_LOGI("invoke_registered_native EXIT fn=0x%x -> r0=0x%llx",
              meta->guestFn32, static_cast<unsigned long long>(gRet.r0));

    if (retKind == 'V') return 0;
    if (retKind == 'D') {
        uint64_t bits = u32PairToU64(gRet.r0, gRet.r1);
        std::memcpy(&fpr8[0], &bits, 8);
        return bits;
    }
    if (retKind == 'F') {
        uint64_t bits = gRet.r0 & 0xFFFFFFFFULL;
        std::memcpy(&fpr8[0], &bits, 8);
        return bits;
    }
    if (retKind == 'J') {
        return u32PairToU64(gRet.r0, gRet.r1);
    }
    if (retKind == 'L' || retKind == '[') {
        return reinterpret_cast<uint64_t>(unwrapJniHandle<void*>(gRet.r0));
    }
    return gRet.r0 & 0xFFFFFFFFULL;
}

void sealCurrentNativeStubPageLocked() {
    if (g_nativeStubPage) {
        mprotect(g_nativeStubPage, 4096u, PROT_READ | PROT_EXEC);
        g_nativeStubPage = nullptr;
        g_nativeStubUsed = 0;
    }
}

void* createRegisteredNativeStub(uint32_t guestFn32, const char* sig) {
    constexpr size_t kStubStride = 96u;
    constexpr size_t kStubPageSize = 4096u;
    std::lock_guard<std::mutex> lock(g_jniMutex);
    if (!g_nativeStubPage || g_nativeStubUsed + kStubStride > kStubPageSize) {
        if (g_nativeStubPage) {
            mprotect(g_nativeStubPage, kStubPageSize, PROT_READ | PROT_EXEC);
        }
        void* p = mmap(nullptr, kStubPageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return nullptr;
        g_nativeStubPage = reinterpret_cast<uint8_t*>(p);
        g_nativeStubUsed = 0;
    }

    auto* meta = new RegisteredNativeMeta{guestFn32, sig ? std::string(sig) : std::string("()V")};
    g_nativeMetas.push_back(meta);

    uint8_t* stub = g_nativeStubPage + g_nativeStubUsed;
    g_nativeStubUsed += kStubStride;

    const uint32_t code[18] = {
        0xA9B77BFDu, // STP X29, X30, [SP, #-144]!
        0xA90107E0u, // STP X0, X1, [SP, #16]
        0xA9020FE2u, // STP X2, X3, [SP, #32]
        0xA90317E4u, // STP X4, X5, [SP, #48]
        0xA9041FE6u, // STP X6, X7, [SP, #64]
        0x6D0507E0u, // STP D0, D1, [SP, #80]
        0x6D060FE2u, // STP D2, D3, [SP, #96]
        0x6D0717E4u, // STP D4, D5, [SP, #112]
        0x6D081FE6u, // STP D6, D7, [SP, #128]
        0x58000120u, // LDR X0, [PC, #0x24] -> offset 0x48 (metaPtr)
        0x910043E1u, // ADD X1, SP, #16
        0x910143E2u, // ADD X2, SP, #80
        0x910243E3u, // ADD X3, SP, #144
        0x580000F0u, // LDR X16, [PC, #0x1C] -> offset 0x50 (invokeFnPtr)
        0xD63F0200u, // BLR X16
        0xFD402BE0u, // LDR D0, [SP, #80]
        0xA8C97BFDu, // LDP X29, X30, [SP], #144
        0xD65F03C0u  // RET
    };
    std::memcpy(stub, code, sizeof(code));
    uint64_t metaPtr = reinterpret_cast<uint64_t>(meta);
    uint64_t fnPtr = reinterpret_cast<uint64_t>(&emux_shim_invoke_registered_native);
    std::memcpy(stub + 0x48, &metaPtr, 8);
    std::memcpy(stub + 0x50, &fnPtr, 8);

    __builtin___clear_cache(reinterpret_cast<char*>(stub), reinterpret_cast<char*>(stub + kStubStride));
    return stub;
}

EmuxRet2 dispatchJavaVmCall(uint32_t slotIdx, uint64_t a0, uint64_t a1, uint64_t a2) {
    JavaVM* vm = resolveJavaVmFrom32(a0);
    if (!vm) return ret1(static_cast<uint64_t>(JNI_ERR));
    switch (slotIdx) {
        case 3: return ret1(static_cast<uint64_t>(vm->DestroyJavaVM()));
        case 4: { // AttachCurrentThread(vm, p_env32*, thr_args)
            JNIEnv* env = nullptr;
            jint r = vm->AttachCurrentThread(&env, guestToHost(a2));
            if (r == JNI_OK && env && isGuestPtr(a1)) {
                uint32_t env32 = wrapJniEnv(env);
                std::memcpy(guestToHost(a1), &env32, 4);
            }
            return ret1(static_cast<uint64_t>(r));
        }
        case 5: return ret1(static_cast<uint64_t>(vm->DetachCurrentThread()));
        case 6: { // GetEnv(vm, void** p_env32, jint version)
            void* envPtr = nullptr;
            jint r = vm->GetEnv(&envPtr, static_cast<jint>(a2));
            SHIM_LOGI("JavaVM->GetEnv(ver=0x%x) -> r=%d env=%p", static_cast<uint32_t>(a2), r, envPtr);
            if (r == JNI_OK && envPtr && isGuestPtr(a1)) {
                uint32_t env32 = wrapJniEnv(reinterpret_cast<JNIEnv*>(envPtr));
                std::memcpy(guestToHost(a1), &env32, 4);
            }
            return ret1(static_cast<uint64_t>(r));
        }
        case 7: { // AttachCurrentThreadAsDaemon
            JNIEnv* env = nullptr;
            jint r = vm->AttachCurrentThreadAsDaemon(&env, guestToHost(a2));
            if (r == JNI_OK && env && isGuestPtr(a1)) {
                uint32_t env32 = wrapJniEnv(env);
                std::memcpy(guestToHost(a1), &env32, 4);
            }
            return ret1(static_cast<uint64_t>(r));
        }
        default: return ret1(static_cast<uint64_t>(JNI_ERR));
    }
}

bool isJniHandleToken(uint64_t raw) {
    uint32_t tok = static_cast<uint32_t>(raw & 0xFFFFFFFFULL);
    if (tok < kJniHandleTokenBase || tok >= kDirTokenBase) return false;
    std::lock_guard<std::mutex> lock(g_jniMutex);
    return g_handle32ToHost.find(tok) != g_handle32ToHost.end();
}

EmuxRet2 dispatchJniEnvCall(uint32_t slotIdx, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint32_t guestSp) {
    JNIEnv* env = resolveJniEnvFrom32(a0);
    if (!env) {
        SHIM_LOGE("JNIEnv32 call slot %u with invalid env token 0x%llx", slotIdx, static_cast<unsigned long long>(a0));
        return ret1(0);
    }

    // kind: 0 = variadic ..., 1 = va_list, 2 = const jvalue*
    auto collectMethodJValues = [&](uint32_t kind, uint32_t startIdx) -> std::vector<jvalue> {
        constexpr uint32_t kMaxArgs = 12;
        std::vector<jvalue> vals(kMaxArgs);
        if (kind == 2) {
            uint32_t ptr32 = static_cast<uint32_t>(readGuestArg(startIdx, a0, a1, a2, a3, guestSp) & 0xFFFFFFFFULL);
            if (isGuestPtr(ptr32) && g_guestArenaBase) {
                for (uint32_t i = 0; i < kMaxArgs; ++i) {
                    if (ptr32 + (i + 1u) * 8u > kGuestStackTopBase) break;
                    uint64_t raw = 0;
                    std::memcpy(&raw, g_guestArenaBase + ptr32 + i * 8u, 8);
                    if ((raw >> 32) == 0 && isJniHandleToken(raw)) {
                        vals[i].l = unwrapJniHandle<jobject>(raw);
                    } else {
                        vals[i].j = static_cast<jlong>(raw);
                    }
                }
            }
            return vals;
        }
        if (kind == 1) {
            uint32_t ap32 = static_cast<uint32_t>(readGuestArg(startIdx, a0, a1, a2, a3, guestSp) & 0xFFFFFFFFULL);
            if (isGuestPtr(ap32) && g_guestArenaBase) {
                for (uint32_t i = 0; i < kMaxArgs; ++i) {
                    if (ap32 + (i + 1u) * 4u > kGuestStackTopBase) break;
                    uint32_t w = 0;
                    std::memcpy(&w, g_guestArenaBase + ap32 + i * 4u, 4);
                    if (isJniHandleToken(w)) {
                        vals[i].l = unwrapJniHandle<jobject>(w);
                    } else {
                        vals[i].j = static_cast<jlong>(w);
                    }
                }
            }
            return vals;
        }
        for (uint32_t i = 0; i < kMaxArgs; ++i) {
            uint64_t raw = readGuestArg(startIdx + i, a0, a1, a2, a3, guestSp);
            if (isJniHandleToken(raw)) {
                vals[i].l = unwrapJniHandle<jobject>(raw);
            } else {
                vals[i].j = static_cast<jlong>(raw);
            }
        }
        return vals;
    };

    if (slotIdx >= 34 && slotIdx <= 63) {
        uint32_t family = (slotIdx - 34u) / 3u;
        uint32_t kind = (slotIdx - 34u) % 3u;
        auto vals = collectMethodJValues(kind, 3);
        jobject obj = unwrapJniHandle<jobject>(a1);
        jmethodID mid = unwrapJniHandle<jmethodID>(a2);
        switch (family) {
            case 0: return ret1(wrapJniHandle(env->CallObjectMethodA(obj, mid, vals.data())));
            case 1: return ret1(static_cast<uint64_t>(env->CallBooleanMethodA(obj, mid, vals.data())));
            case 2: return ret1(static_cast<uint64_t>(static_cast<uint8_t>(env->CallByteMethodA(obj, mid, vals.data()))));
            case 3: return ret1(static_cast<uint64_t>(env->CallCharMethodA(obj, mid, vals.data())));
            case 4: return ret1(static_cast<uint64_t>(static_cast<uint16_t>(env->CallShortMethodA(obj, mid, vals.data()))));
            case 5: return ret1(static_cast<uint64_t>(static_cast<uint32_t>(env->CallIntMethodA(obj, mid, vals.data()))));
            case 6: return s64ToRet2(env->CallLongMethodA(obj, mid, vals.data()));
            case 7: return ret1(f32ToU64(env->CallFloatMethodA(obj, mid, vals.data())));
            case 8: return f64ToRet2(env->CallDoubleMethodA(obj, mid, vals.data()));
            case 9: env->CallVoidMethodA(obj, mid, vals.data()); return ret1(0);
        }
    }

    if (slotIdx >= 64 && slotIdx <= 93) {
        uint32_t family = (slotIdx - 64u) / 3u;
        uint32_t kind = (slotIdx - 64u) % 3u;
        auto vals = collectMethodJValues(kind, 4); // Nonvirtual has jclass at a2, mid at a3!
        jobject obj = unwrapJniHandle<jobject>(a1);
        jclass cls = unwrapJniHandle<jclass>(a2);
        jmethodID mid = unwrapJniHandle<jmethodID>(a3);
        switch (family) {
            case 0: return ret1(wrapJniHandle(env->CallNonvirtualObjectMethodA(obj, cls, mid, vals.data())));
            case 1: return ret1(static_cast<uint64_t>(env->CallNonvirtualBooleanMethodA(obj, cls, mid, vals.data())));
            case 2: return ret1(static_cast<uint64_t>(static_cast<uint8_t>(env->CallNonvirtualByteMethodA(obj, cls, mid, vals.data()))));
            case 3: return ret1(static_cast<uint64_t>(env->CallNonvirtualCharMethodA(obj, cls, mid, vals.data())));
            case 4: return ret1(static_cast<uint64_t>(static_cast<uint16_t>(env->CallNonvirtualShortMethodA(obj, cls, mid, vals.data()))));
            case 5: return ret1(static_cast<uint64_t>(static_cast<uint32_t>(env->CallNonvirtualIntMethodA(obj, cls, mid, vals.data()))));
            case 6: return s64ToRet2(env->CallNonvirtualLongMethodA(obj, cls, mid, vals.data()));
            case 7: return ret1(f32ToU64(env->CallNonvirtualFloatMethodA(obj, cls, mid, vals.data())));
            case 8: return f64ToRet2(env->CallNonvirtualDoubleMethodA(obj, cls, mid, vals.data()));
            case 9: env->CallNonvirtualVoidMethodA(obj, cls, mid, vals.data()); return ret1(0);
        }
    }

    if (slotIdx >= 114 && slotIdx <= 143) {
        uint32_t family = (slotIdx - 114u) / 3u;
        uint32_t kind = (slotIdx - 114u) % 3u;
        auto vals = collectMethodJValues(kind, 3);
        jclass cls = unwrapJniHandle<jclass>(a1);
        jmethodID mid = unwrapJniHandle<jmethodID>(a2);
        switch (family) {
            case 0: return ret1(wrapJniHandle(env->CallStaticObjectMethodA(cls, mid, vals.data())));
            case 1: return ret1(static_cast<uint64_t>(env->CallStaticBooleanMethodA(cls, mid, vals.data())));
            case 2: return ret1(static_cast<uint64_t>(static_cast<uint8_t>(env->CallStaticByteMethodA(cls, mid, vals.data()))));
            case 3: return ret1(static_cast<uint64_t>(env->CallStaticCharMethodA(cls, mid, vals.data())));
            case 4: return ret1(static_cast<uint64_t>(static_cast<uint16_t>(env->CallStaticShortMethodA(cls, mid, vals.data()))));
            case 5: return ret1(static_cast<uint64_t>(static_cast<uint32_t>(env->CallStaticIntMethodA(cls, mid, vals.data()))));
            case 6: return s64ToRet2(env->CallStaticLongMethodA(cls, mid, vals.data()));
            case 7: return ret1(f32ToU64(env->CallStaticFloatMethodA(cls, mid, vals.data())));
            case 8: return f64ToRet2(env->CallStaticDoubleMethodA(cls, mid, vals.data()));
            case 9: env->CallStaticVoidMethodA(cls, mid, vals.data()); return ret1(0);
        }
    }

    switch (slotIdx) {
        case 4:  return ret1(static_cast<uint64_t>(env->GetVersion()));
        case 5: {
            uint64_t bufArg = readGuestArg(3, a0, a1, a2, a3, guestSp);
            uint64_t lenArg = readGuestArg(4, a0, a1, a2, a3, guestSp);
            return ret1(wrapJniHandle(env->DefineClass(
                reinterpret_cast<const char*>(guestToHost(a1)),
                unwrapJniHandle<jobject>(a2),
                reinterpret_cast<const jbyte*>(guestToHost(bufArg)),
                static_cast<jsize>(lenArg)
            )));
        }
        case 6: {
            const char* clsName = reinterpret_cast<const char*>(guestToHost(a1));
            jclass c = env->FindClass(clsName);
            SHIM_LOGI("JNI->FindClass(%s) -> %p", clsName ? clsName : "(null)", c);
            return ret1(wrapJniHandle(c));
        }
        case 7:  return ret1(wrapJniHandle(env->FromReflectedMethod(unwrapJniHandle<jobject>(a1))));
        case 8:  return ret1(wrapJniHandle(env->FromReflectedField(unwrapJniHandle<jobject>(a1))));
        case 9:  return ret1(wrapJniHandle(env->ToReflectedMethod(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jmethodID>(a2), static_cast<jboolean>(a3))));
        case 10: return ret1(wrapJniHandle(env->GetSuperclass(unwrapJniHandle<jclass>(a1))));
        case 11: return ret1(static_cast<uint64_t>(env->IsAssignableFrom(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jclass>(a2))));
        case 12: return ret1(wrapJniHandle(env->ToReflectedField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2), static_cast<jboolean>(a3))));
        case 13: return ret1(static_cast<uint64_t>(env->Throw(unwrapJniHandle<jthrowable>(a1))));
        case 14: return ret1(static_cast<uint64_t>(env->ThrowNew(unwrapJniHandle<jclass>(a1), reinterpret_cast<const char*>(guestToHost(a2)))));
        case 15: return ret1(wrapJniHandle(env->ExceptionOccurred()));
        case 16: env->ExceptionDescribe(); return ret1(0);
        case 17: env->ExceptionClear(); return ret1(0);
        case 18: env->FatalError(reinterpret_cast<const char*>(guestToHost(a1))); return ret1(0);
        case 19: return ret1(static_cast<uint64_t>(env->PushLocalFrame(static_cast<jint>(a1))));
        case 20: return ret1(wrapJniHandle(env->PopLocalFrame(unwrapJniHandle<jobject>(a1))));
        case 21: return ret1(wrapJniHandle(env->NewGlobalRef(unwrapJniHandle<jobject>(a1))));
        case 22: env->DeleteGlobalRef(unwrapJniHandle<jobject>(a1)); return ret1(0);
        case 23: env->DeleteLocalRef(unwrapJniHandle<jobject>(a1)); return ret1(0);
        case 24: return ret1(static_cast<uint64_t>(env->IsSameObject(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jobject>(a2))));
        case 25: return ret1(wrapJniHandle(env->NewLocalRef(unwrapJniHandle<jobject>(a1))));
        case 26: return ret1(static_cast<uint64_t>(env->EnsureLocalCapacity(static_cast<jint>(a1))));
        case 27: return ret1(wrapJniHandle(env->AllocObject(unwrapJniHandle<jclass>(a1))));
        case 28: case 29: case 30: {
            auto vals = collectMethodJValues(slotIdx - 28u, 3);
            return ret1(wrapJniHandle(env->NewObjectA(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jmethodID>(a2), vals.data())));
        }
        case 31: return ret1(wrapJniHandle(env->GetObjectClass(unwrapJniHandle<jobject>(a1))));
        case 32: return ret1(static_cast<uint64_t>(env->IsInstanceOf(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jclass>(a2))));
        case 33: return ret1(wrapJniHandle(env->GetMethodID(
            unwrapJniHandle<jclass>(a1),
            reinterpret_cast<const char*>(guestToHost(a2)),
            reinterpret_cast<const char*>(guestToHost(a3))
        )));
        case 94: return ret1(wrapJniHandle(env->GetFieldID(
            unwrapJniHandle<jclass>(a1),
            reinterpret_cast<const char*>(guestToHost(a2)),
            reinterpret_cast<const char*>(guestToHost(a3))
        )));
        case 95:  return ret1(wrapJniHandle(env->GetObjectField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2))));
        case 96:  return ret1(static_cast<uint64_t>(env->GetBooleanField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2))));
        case 97:  return ret1(static_cast<uint64_t>(static_cast<uint8_t>(env->GetByteField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2)))));
        case 98:  return ret1(static_cast<uint64_t>(env->GetCharField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2))));
        case 99:  return ret1(static_cast<uint64_t>(static_cast<uint16_t>(env->GetShortField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2)))));
        case 100: return ret1(static_cast<uint64_t>(static_cast<uint32_t>(env->GetIntField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2)))));
        case 101: return s64ToRet2(env->GetLongField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2)));
        case 102: return ret1(f32ToU64(env->GetFloatField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2))));
        case 103: return f64ToRet2(env->GetDoubleField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2)));
        case 104: env->SetObjectField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2), unwrapJniHandle<jobject>(a3)); return ret1(0);
        case 105: env->SetBooleanField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2), static_cast<jboolean>(a3)); return ret1(0);
        case 106: env->SetByteField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2), static_cast<jbyte>(a3)); return ret1(0);
        case 107: env->SetCharField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2), static_cast<jchar>(a3)); return ret1(0);
        case 108: env->SetShortField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2), static_cast<jshort>(a3)); return ret1(0);
        case 109: env->SetIntField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2), static_cast<jint>(a3)); return ret1(0);
        case 110: {
            uint32_t idx = 3;
            uint64_t val = readGuestU64AlignedArg(idx, a0, a1, a2, a3, guestSp);
            env->SetLongField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2), static_cast<jlong>(val));
            return ret1(0);
        }
        case 111: env->SetFloatField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2), u32ToF32(a3)); return ret1(0);
        case 112: {
            uint32_t idx = 3;
            uint64_t lo = readGuestArg(idx, a0, a1, a2, a3, guestSp);
            if (idx & 1u) { lo = readGuestArg(++idx, a0, a1, a2, a3, guestSp); }
            uint64_t hi = readGuestArg(idx + 1u, a0, a1, a2, a3, guestSp);
            env->SetDoubleField(unwrapJniHandle<jobject>(a1), unwrapJniHandle<jfieldID>(a2), u64PairToF64(lo, hi));
            return ret1(0);
        }
        case 113: return ret1(wrapJniHandle(env->GetStaticMethodID(
            unwrapJniHandle<jclass>(a1),
            reinterpret_cast<const char*>(guestToHost(a2)),
            reinterpret_cast<const char*>(guestToHost(a3))
        )));
        case 144: return ret1(wrapJniHandle(env->GetStaticFieldID(
            unwrapJniHandle<jclass>(a1),
            reinterpret_cast<const char*>(guestToHost(a2)),
            reinterpret_cast<const char*>(guestToHost(a3))
        )));
        case 145: return ret1(wrapJniHandle(env->GetStaticObjectField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2))));
        case 146: return ret1(static_cast<uint64_t>(env->GetStaticBooleanField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2))));
        case 147: return ret1(static_cast<uint64_t>(static_cast<uint8_t>(env->GetStaticByteField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2)))));
        case 148: return ret1(static_cast<uint64_t>(env->GetStaticCharField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2))));
        case 149: return ret1(static_cast<uint64_t>(static_cast<uint16_t>(env->GetStaticShortField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2)))));
        case 150: return ret1(static_cast<uint64_t>(static_cast<uint32_t>(env->GetStaticIntField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2)))));
        case 151: return s64ToRet2(env->GetStaticLongField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2)));
        case 152: return ret1(f32ToU64(env->GetStaticFloatField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2))));
        case 153: return f64ToRet2(env->GetStaticDoubleField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2)));
        case 154: env->SetStaticObjectField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2), unwrapJniHandle<jobject>(a3)); return ret1(0);
        case 155: env->SetStaticBooleanField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2), static_cast<jboolean>(a3)); return ret1(0);
        case 156: env->SetStaticByteField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2), static_cast<jbyte>(a3)); return ret1(0);
        case 157: env->SetStaticCharField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2), static_cast<jchar>(a3)); return ret1(0);
        case 158: env->SetStaticShortField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2), static_cast<jshort>(a3)); return ret1(0);
        case 159: env->SetStaticIntField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2), static_cast<jint>(a3)); return ret1(0);
        case 160: {
            uint32_t idx = 3;
            uint64_t val = readGuestU64AlignedArg(idx, a0, a1, a2, a3, guestSp);
            env->SetStaticLongField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2), static_cast<jlong>(val));
            return ret1(0);
        }
        case 161: env->SetStaticFloatField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2), u32ToF32(a3)); return ret1(0);
        case 162: {
            uint32_t idx = 3;
            uint64_t lo = readGuestArg(idx, a0, a1, a2, a3, guestSp);
            if (idx & 1u) lo = readGuestArg(++idx, a0, a1, a2, a3, guestSp);
            uint64_t hi = readGuestArg(idx + 1u, a0, a1, a2, a3, guestSp);
            env->SetStaticDoubleField(unwrapJniHandle<jclass>(a1), unwrapJniHandle<jfieldID>(a2), u64PairToF64(lo, hi));
            return ret1(0);
        }
        case 163: return ret1(wrapJniHandle(env->NewString(reinterpret_cast<const jchar*>(guestToHost(a1)), static_cast<jsize>(a2))));
        case 164: return ret1(static_cast<uint64_t>(env->GetStringLength(unwrapJniHandle<jstring>(a1))));
        case 165: {
            jstring s = unwrapJniHandle<jstring>(a1);
            jsize len = env->GetStringLength(s);
            uint32_t gPtr = guestMalloc(static_cast<uint32_t>(len + 1) * 2u);
            if (gPtr && g_guestArenaBase && len > 0) {
                env->GetStringRegion(s, 0, len, reinterpret_cast<jchar*>(g_guestArenaBase + gPtr));
            }
            if (isGuestPtr(a2)) {
                jboolean one = JNI_TRUE;
                std::memcpy(guestToHost(a2), &one, 1);
            }
            return ret1(gPtr);
        }
        case 166: guestFree(static_cast<uint32_t>(a2)); return ret1(0);
        case 167: return ret1(wrapJniHandle(env->NewStringUTF(reinterpret_cast<const char*>(guestToHost(a1)))));
        case 168: return ret1(static_cast<uint64_t>(env->GetStringUTFLength(unwrapJniHandle<jstring>(a1))));
        case 169: {
            jboolean isCopy = JNI_FALSE;
            const char* utf = env->GetStringUTFChars(unwrapJniHandle<jstring>(a1), &isCopy);
            SHIM_LOGI("JNI->GetStringUTFChars(str=0x%llx) -> %s",
                      static_cast<unsigned long long>(a1), utf ? utf : "(null)");
            if (!utf) return ret1(0);
            uint32_t gPtr = copyHostStrToGuest(utf);
            if (gPtr && isGuestPtr(a2)) {
                jboolean one = JNI_TRUE;
                std::memcpy(guestToHost(a2), &one, 1);
            }
            std::lock_guard<std::mutex> lock(g_jniMutex);
            g_utfStringShadowToHost[gPtr] = utf;
            return ret1(gPtr);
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
            guestFree(gPtr);
            return ret1(0);
        }
        case 171: return ret1(static_cast<uint64_t>(env->GetArrayLength(unwrapJniHandle<jarray>(a1))));
        case 172: return ret1(wrapJniHandle(env->NewObjectArray(static_cast<jsize>(a1), unwrapJniHandle<jclass>(a2), unwrapJniHandle<jobject>(a3))));
        case 173: return ret1(wrapJniHandle(env->GetObjectArrayElement(unwrapJniHandle<jobjectArray>(a1), static_cast<jsize>(a2))));
        case 174: env->SetObjectArrayElement(unwrapJniHandle<jobjectArray>(a1), static_cast<jsize>(a2), unwrapJniHandle<jobject>(a3)); return ret1(0);
        case 175: return ret1(wrapJniHandle(env->NewBooleanArray(static_cast<jsize>(a1))));
        case 176: return ret1(wrapJniHandle(env->NewByteArray(static_cast<jsize>(a1))));
        case 177: return ret1(wrapJniHandle(env->NewCharArray(static_cast<jsize>(a1))));
        case 178: return ret1(wrapJniHandle(env->NewShortArray(static_cast<jsize>(a1))));
        case 179: return ret1(wrapJniHandle(env->NewIntArray(static_cast<jsize>(a1))));
        case 180: return ret1(wrapJniHandle(env->NewLongArray(static_cast<jsize>(a1))));
        case 181: return ret1(wrapJniHandle(env->NewFloatArray(static_cast<jsize>(a1))));
        case 182: return ret1(wrapJniHandle(env->NewDoubleArray(static_cast<jsize>(a1))));
        case 183: case 184: case 185: case 186: case 187: case 188: case 189: case 190: {
            jarray arr = unwrapJniHandle<jarray>(a1);
            jsize len = arr ? env->GetArrayLength(arr) : 0;
            static constexpr uint32_t kElemSizes[8] = {1, 1, 2, 2, 4, 8, 4, 8};
            uint32_t elemSz = kElemSizes[slotIdx - 183u];
            uint32_t gPtr = guestMalloc(std::max<uint32_t>(16u, static_cast<uint32_t>(len) * elemSz));
            if (gPtr && g_guestArenaBase && len > 0) {
                void* dst = g_guestArenaBase + gPtr;
                switch (slotIdx) {
                    case 183: env->GetBooleanArrayRegion(reinterpret_cast<jbooleanArray>(arr), 0, len, reinterpret_cast<jboolean*>(dst)); break;
                    case 184: env->GetByteArrayRegion(reinterpret_cast<jbyteArray>(arr), 0, len, reinterpret_cast<jbyte*>(dst)); break;
                    case 185: env->GetCharArrayRegion(reinterpret_cast<jcharArray>(arr), 0, len, reinterpret_cast<jchar*>(dst)); break;
                    case 186: env->GetShortArrayRegion(reinterpret_cast<jshortArray>(arr), 0, len, reinterpret_cast<jshort*>(dst)); break;
                    case 187: env->GetIntArrayRegion(reinterpret_cast<jintArray>(arr), 0, len, reinterpret_cast<jint*>(dst)); break;
                    case 188: env->GetLongArrayRegion(reinterpret_cast<jlongArray>(arr), 0, len, reinterpret_cast<jlong*>(dst)); break;
                    case 189: env->GetFloatArrayRegion(reinterpret_cast<jfloatArray>(arr), 0, len, reinterpret_cast<jfloat*>(dst)); break;
                    case 190: env->GetDoubleArrayRegion(reinterpret_cast<jdoubleArray>(arr), 0, len, reinterpret_cast<jdouble*>(dst)); break;
                }
            }
            if (isGuestPtr(a2)) {
                jboolean one = JNI_TRUE;
                std::memcpy(guestToHost(a2), &one, 1);
            }
            return ret1(gPtr);
        }
        case 191: case 192: case 193: case 194: case 195: case 196: case 197: case 198: {
            jarray arr = unwrapJniHandle<jarray>(a1);
            uint32_t gPtr = static_cast<uint32_t>(a2 & 0xFFFFFFFFULL);
            jint mode = static_cast<jint>(a3);
            if (arr && isGuestPtr(gPtr) && mode != JNI_ABORT) {
                jsize len = env->GetArrayLength(arr);
                const void* src = g_guestArenaBase + gPtr;
                if (len > 0) {
                    switch (slotIdx) {
                        case 191: env->SetBooleanArrayRegion(reinterpret_cast<jbooleanArray>(arr), 0, len, reinterpret_cast<const jboolean*>(src)); break;
                        case 192: env->SetByteArrayRegion(reinterpret_cast<jbyteArray>(arr), 0, len, reinterpret_cast<const jbyte*>(src)); break;
                        case 193: env->SetCharArrayRegion(reinterpret_cast<jcharArray>(arr), 0, len, reinterpret_cast<const jchar*>(src)); break;
                        case 194: env->SetShortArrayRegion(reinterpret_cast<jshortArray>(arr), 0, len, reinterpret_cast<const jshort*>(src)); break;
                        case 195: env->SetIntArrayRegion(reinterpret_cast<jintArray>(arr), 0, len, reinterpret_cast<const jint*>(src)); break;
                        case 196: env->SetLongArrayRegion(reinterpret_cast<jlongArray>(arr), 0, len, reinterpret_cast<const jlong*>(src)); break;
                        case 197: env->SetFloatArrayRegion(reinterpret_cast<jfloatArray>(arr), 0, len, reinterpret_cast<const jfloat*>(src)); break;
                        case 198: env->SetDoubleArrayRegion(reinterpret_cast<jdoubleArray>(arr), 0, len, reinterpret_cast<const jdouble*>(src)); break;
                    }
                }
            }
            if (mode != JNI_COMMIT) guestFree(gPtr);
            return ret1(0);
        }
        case 199: case 200: case 201: case 202: case 203: case 204: case 205: case 206: {
            jarray arr = unwrapJniHandle<jarray>(a1);
            jsize start = static_cast<jsize>(a2);
            jsize len = static_cast<jsize>(a3);
            void* dst = guestToHost(readGuestArg(4, a0, a1, a2, a3, guestSp));
            if (arr && dst && len > 0) {
                switch (slotIdx) {
                    case 199: env->GetBooleanArrayRegion(reinterpret_cast<jbooleanArray>(arr), start, len, reinterpret_cast<jboolean*>(dst)); break;
                    case 200: env->GetByteArrayRegion(reinterpret_cast<jbyteArray>(arr), start, len, reinterpret_cast<jbyte*>(dst)); break;
                    case 201: env->GetCharArrayRegion(reinterpret_cast<jcharArray>(arr), start, len, reinterpret_cast<jchar*>(dst)); break;
                    case 202: env->GetShortArrayRegion(reinterpret_cast<jshortArray>(arr), start, len, reinterpret_cast<jshort*>(dst)); break;
                    case 203: env->GetIntArrayRegion(reinterpret_cast<jintArray>(arr), start, len, reinterpret_cast<jint*>(dst)); break;
                    case 204: env->GetLongArrayRegion(reinterpret_cast<jlongArray>(arr), start, len, reinterpret_cast<jlong*>(dst)); break;
                    case 205: env->GetFloatArrayRegion(reinterpret_cast<jfloatArray>(arr), start, len, reinterpret_cast<jfloat*>(dst)); break;
                    case 206: env->GetDoubleArrayRegion(reinterpret_cast<jdoubleArray>(arr), start, len, reinterpret_cast<jdouble*>(dst)); break;
                }
            }
            return ret1(0);
        }
        case 207: case 208: case 209: case 210: case 211: case 212: case 213: case 214: {
            jarray arr = unwrapJniHandle<jarray>(a1);
            jsize start = static_cast<jsize>(a2);
            jsize len = static_cast<jsize>(a3);
            const void* src = guestToHost(readGuestArg(4, a0, a1, a2, a3, guestSp));
            if (arr && src && len > 0) {
                switch (slotIdx) {
                    case 207: env->SetBooleanArrayRegion(reinterpret_cast<jbooleanArray>(arr), start, len, reinterpret_cast<const jboolean*>(src)); break;
                    case 208: env->SetByteArrayRegion(reinterpret_cast<jbyteArray>(arr), start, len, reinterpret_cast<const jbyte*>(src)); break;
                    case 209: env->SetCharArrayRegion(reinterpret_cast<jcharArray>(arr), start, len, reinterpret_cast<const jchar*>(src)); break;
                    case 210: env->SetShortArrayRegion(reinterpret_cast<jshortArray>(arr), start, len, reinterpret_cast<const jshort*>(src)); break;
                    case 211: env->SetIntArrayRegion(reinterpret_cast<jintArray>(arr), start, len, reinterpret_cast<const jint*>(src)); break;
                    case 212: env->SetLongArrayRegion(reinterpret_cast<jlongArray>(arr), start, len, reinterpret_cast<const jlong*>(src)); break;
                    case 213: env->SetFloatArrayRegion(reinterpret_cast<jfloatArray>(arr), start, len, reinterpret_cast<const jfloat*>(src)); break;
                    case 214: env->SetDoubleArrayRegion(reinterpret_cast<jdoubleArray>(arr), start, len, reinterpret_cast<const jdouble*>(src)); break;
                }
            }
            return ret1(0);
        }
        case 215: { // RegisterNatives(env, clazz, methods32, nMethods)
            jclass clazz = unwrapJniHandle<jclass>(a1);
            const void* m32 = guestToHost(a2);
            jint n = static_cast<jint>(a3);
            if (!clazz || !m32 || n <= 0) return ret1(static_cast<uint64_t>(JNI_ERR));
            const auto* arr = reinterpret_cast<const JniNativeMethod32*>(m32);
            std::vector<JNINativeMethod> m64;
            m64.reserve(static_cast<size_t>(n));
            for (jint i = 0; i < n; ++i) {
                const char* nm = reinterpret_cast<const char*>(g_guestArenaBase + arr[i].namePtr32);
                const char* sg = reinterpret_cast<const char*>(g_guestArenaBase + arr[i].sigPtr32);
                void* stubFn = createRegisteredNativeStub(arr[i].fnPtr32, sg);
                SHIM_LOGI("RegisterNatives[%d/%d]: %s %s fn32=0x%x stub=%p",
                          i, n, nm ? nm : "?", sg ? sg : "?", arr[i].fnPtr32, stubFn);
                if (stubFn) m64.push_back(JNINativeMethod{nm, sg, stubFn});
            }
            {
                std::lock_guard<std::mutex> lock(g_jniMutex);
                sealCurrentNativeStubPageLocked();
            }
            if (m64.empty()) {
                SHIM_LOGE("RegisterNatives: m64 empty -> JNI_ERR");
                return ret1(static_cast<uint64_t>(JNI_ERR));
            }
            jint regRes = env->RegisterNatives(clazz, m64.data(), static_cast<jint>(m64.size()));
            SHIM_LOGI("RegisterNatives(%d methods) -> %d", static_cast<int>(m64.size()), regRes);
            return ret1(static_cast<uint64_t>(regRes));
        }
        case 216: return ret1(static_cast<uint64_t>(env->UnregisterNatives(unwrapJniHandle<jclass>(a1))));
        case 217: return ret1(static_cast<uint64_t>(env->MonitorEnter(unwrapJniHandle<jobject>(a1))));
        case 218: return ret1(static_cast<uint64_t>(env->MonitorExit(unwrapJniHandle<jobject>(a1))));
        case 219: { // GetJavaVM(env, JavaVM** p_vm32)
            JavaVM* vm = nullptr;
            jint r = env->GetJavaVM(&vm);
            if (r == JNI_OK && vm && isGuestPtr(a1)) {
                uint32_t vm32 = wrapJavaVM(vm);
                std::memcpy(guestToHost(a1), &vm32, 4);
            }
            return ret1(static_cast<uint64_t>(r));
        }
        case 220: {
            void* dst = guestToHost(readGuestArg(4, a0, a1, a2, a3, guestSp));
            env->GetStringRegion(unwrapJniHandle<jstring>(a1), static_cast<jsize>(a2), static_cast<jsize>(a3), reinterpret_cast<jchar*>(dst));
            return ret1(0);
        }
        case 221: {
            void* dst = guestToHost(readGuestArg(4, a0, a1, a2, a3, guestSp));
            env->GetStringUTFRegion(unwrapJniHandle<jstring>(a1), static_cast<jsize>(a2), static_cast<jsize>(a3), reinterpret_cast<char*>(dst));
            return ret1(0);
        }
        case 222: { // GetPrimitiveArrayCritical
            jarray arr = unwrapJniHandle<jarray>(a1);
            if (!arr) return ret1(0);
            jsize len = env->GetArrayLength(arr);
            uint32_t elemSize = 1;
            auto checkArrType = [&](const char* desc, uint32_t sz) {
                jclass cls = env->FindClass(desc);
                if (cls) {
                    if (env->IsInstanceOf(arr, cls)) elemSize = sz;
                    env->DeleteLocalRef(cls);
                } else if (env->ExceptionCheck()) {
                    env->ExceptionClear();
                }
            };
            checkArrType("[D", 8);
            if (elemSize == 1) checkArrType("[J", 8);
            if (elemSize == 1) checkArrType("[F", 4);
            if (elemSize == 1) checkArrType("[I", 4);
            if (elemSize == 1) checkArrType("[S", 2);
            if (elemSize == 1) checkArrType("[C", 2);
            uint32_t totalBytes = static_cast<uint32_t>(len) * elemSize;
            uint32_t gPtr = guestMalloc(std::max<uint32_t>(16u, totalBytes));
            jboolean isCopy = JNI_FALSE;
            void* crit = env->GetPrimitiveArrayCritical(arr, &isCopy);
            if (crit && gPtr && g_guestArenaBase && totalBytes > 0) {
                std::memcpy(g_guestArenaBase + gPtr, crit, totalBytes);
            }
            if (crit) env->ReleasePrimitiveArrayCritical(arr, crit, JNI_ABORT);
            {
                std::lock_guard<std::mutex> lock(g_jniMutex);
                g_criticalArrayShadows[gPtr] = CriticalArrayShadow{arr, len, elemSize};
            }
            if (isGuestPtr(a2)) {
                jboolean one = JNI_TRUE;
                std::memcpy(guestToHost(a2), &one, 1);
            }
            return ret1(gPtr);
        }
        case 223: { // ReleasePrimitiveArrayCritical
            uint32_t gPtr = static_cast<uint32_t>(a2 & 0xFFFFFFFFULL);
            jint mode = static_cast<jint>(a3);
            CriticalArrayShadow info{};
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(g_jniMutex);
                auto it = g_criticalArrayShadows.find(gPtr);
                if (it != g_criticalArrayShadows.end()) {
                    info = it->second;
                    found = true;
                    if (mode != JNI_COMMIT) g_criticalArrayShadows.erase(it);
                }
            }
            if (found && info.arr && isGuestPtr(gPtr) && g_guestArenaBase && mode != JNI_ABORT) {
                jboolean isCopy = JNI_FALSE;
                void* crit = env->GetPrimitiveArrayCritical(info.arr, &isCopy);
                if (crit) {
                    size_t totalBytes = static_cast<size_t>(info.len) * info.elemSize;
                    if (totalBytes > 0) {
                        std::memcpy(crit, g_guestArenaBase + gPtr, totalBytes);
                    }
                    env->ReleasePrimitiveArrayCritical(info.arr, crit, 0);
                }
            }
            if (mode != JNI_COMMIT) guestFree(gPtr);
            return ret1(0);
        }
        case 224: {
            jstring s = unwrapJniHandle<jstring>(a1);
            jsize len = env->GetStringLength(s);
            uint32_t gPtr = guestMalloc(static_cast<uint32_t>(len + 1) * 2u);
            if (gPtr && g_guestArenaBase && len > 0) {
                env->GetStringRegion(s, 0, len, reinterpret_cast<jchar*>(g_guestArenaBase + gPtr));
            }
            if (isGuestPtr(a2)) {
                jboolean one = JNI_TRUE;
                std::memcpy(guestToHost(a2), &one, 1);
            }
            return ret1(gPtr);
        }
        case 225: guestFree(static_cast<uint32_t>(a2)); return ret1(0);
        case 226: return ret1(wrapJniHandle(env->NewWeakGlobalRef(unwrapJniHandle<jobject>(a1))));
        case 227: env->DeleteWeakGlobalRef(unwrapJniHandle<jobject>(a1)); return ret1(0);
        case 228: return ret1(static_cast<uint64_t>(env->ExceptionCheck()));
        case 229: return ret1(wrapJniHandle(env->NewDirectByteBuffer(guestToHost(a1), static_cast<jlong>(a2))));
        case 230: {
            void* p = env->GetDirectBufferAddress(unwrapJniHandle<jobject>(a1));
            if (g_guestArenaBase && p >= g_guestArenaBase && p < g_guestArenaBase + kGuestArenaSize) {
                return ret1(static_cast<uint64_t>(reinterpret_cast<uint8_t*>(p) - g_guestArenaBase));
            }
            return ret1(0);
        }
        case 231: return s64ToRet2(env->GetDirectBufferCapacity(unwrapJniHandle<jobject>(a1)));
        case 232: return ret1(static_cast<uint64_t>(env->GetObjectRefType(unwrapJniHandle<jobject>(a1))));
        default:
            SHIM_LOGI("Unhandled JNIEnv32 slot #%u", slotIdx);
            return ret1(0);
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

uint32_t getGuestErrno32Ptr() {
    if (tls_guestErrnoPtr == 0) {
        tls_guestErrnoPtr = guestMalloc(16u);
    }
    if (tls_guestErrnoPtr != 0 && g_guestArenaBase) {
        int32_t e = errno;
        std::memcpy(g_guestArenaBase + tls_guestErrnoPtr, &e, 4);
    }
    return tls_guestErrnoPtr;
}

void syncGuestErrnoFromHost() {
    if (tls_guestErrnoPtr != 0 && g_guestArenaBase) {
        int32_t e = errno;
        std::memcpy(g_guestArenaBase + tls_guestErrnoPtr, &e, 4);
    }
}

void ensureBionicGlobalsAllocatedLocked(uint8_t* arena) {
    if (!arena || g_bionicStackGuardAddr != 0) return;
    auto allocBionic = [&](uint32_t sz) -> uint32_t {
        uint32_t aligned = (sz + 15u) & ~15u;
        uint32_t addr = g_nextJniStructOff;
        g_nextJniStructOff += aligned;
        std::memset(arena + addr, 0, aligned);
        return addr;
    };

    g_bionicStackGuardAddr = allocBionic(16u);
    uint32_t guardVal = 0xDEADBEEFu;
    std::memcpy(arena + g_bionicStackGuardAddr, &guardVal, 4);

    // 257-byte BSD/Bionic _ctype_ table: indices [0..256] correspond to c = -1..255
    g_bionicCtypeAddr = allocBionic(272u);
    uint8_t ctype[257] = {0};
    constexpr uint8_t C_U = 0x01, C_L = 0x02, C_N = 0x04, C_S = 0x08;
    constexpr uint8_t C_P = 0x10, C_C = 0x20, C_X = 0x40, C_B = 0x80;
    for (int ch = 0; ch < 256; ++ch) {
        uint8_t flags = 0;
        if (ch < 0x20 || ch == 0x7F) flags |= C_C;
        if (ch == ' ') flags |= C_B | C_S;
        if (ch >= '\t' && ch <= '\r') flags |= C_S;
        if (ch >= '0' && ch <= '9') flags |= C_N | C_X;
        if (ch >= 'A' && ch <= 'Z') flags |= C_U | (ch <= 'F' ? C_X : 0);
        if (ch >= 'a' && ch <= 'z') flags |= C_L | (ch <= 'f' ? C_X : 0);
        if ((ch >= 0x21 && ch <= 0x2F) || (ch >= 0x3A && ch <= 0x40) ||
            (ch >= 0x5B && ch <= 0x60) || (ch >= 0x7B && ch <= 0x7E)) {
            flags |= C_P;
        }
        ctype[ch + 1] = flags;
    }
    std::memcpy(arena + g_bionicCtypeAddr, ctype, sizeof(ctype));

    g_bionicTolowerAddr = allocBionic(272u);
    g_bionicToupperAddr = allocBionic(272u);
    uint16_t tol[257] = {0}, tou[257] = {0};
    tol[0] = static_cast<uint16_t>(-1);
    tou[0] = static_cast<uint16_t>(-1);
    for (int ch = 0; ch < 256; ++ch) {
        tol[ch + 1] = static_cast<uint16_t>((ch >= 'A' && ch <= 'Z') ? (ch + 32) : ch);
        tou[ch + 1] = static_cast<uint16_t>((ch >= 'a' && ch <= 'z') ? (ch - 32) : ch);
    }
    std::memcpy(arena + g_bionicTolowerAddr, tol, sizeof(tol));
    std::memcpy(arena + g_bionicToupperAddr, tou, sizeof(tou));

    // Legacy Bionic __sF[3] (84 bytes * 3 = 252 bytes; alias 152*3 as well)
    g_bionicSFileAddr = allocBionic(512u);

    uint32_t sIn = wrapFilePtr(stdin);
    uint32_t sOut = wrapFilePtr(stdout);
    uint32_t sErr = wrapFilePtr(stderr);
    g_bionicStdinPtrAddr = allocBionic(16u);
    g_bionicStdoutPtrAddr = allocBionic(16u);
    g_bionicStderrPtrAddr = allocBionic(16u);
    std::memcpy(arena + g_bionicStdinPtrAddr, &sIn, 4);
    std::memcpy(arena + g_bionicStdoutPtrAddr, &sOut, 4);
    std::memcpy(arena + g_bionicStderrPtrAddr, &sErr, 4);

    g_bionicPageSizeAddr = allocBionic(16u);
    uint32_t pg = 4096u;
    std::memcpy(arena + g_bionicPageSizeAddr, &pg, 4);
}

struct alignas(8) Arm32Stat64 {
    uint64_t dev;
    uint32_t pad0;
    uint32_t short_ino;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint64_t rdev;
    uint32_t pad3;
    int64_t  size;
    uint32_t blksize;
    uint64_t blocks;
    int32_t  atime_sec;
    int32_t  atime_nsec;
    int32_t  mtime_sec;
    int32_t  mtime_nsec;
    int32_t  ctime_sec;
    int32_t  ctime_nsec;
    uint64_t ino;
};
static_assert(sizeof(Arm32Stat64) == 104, "ARM32 struct stat64 must be 104 bytes");
static_assert(offsetof(Arm32Stat64, size) == 48, "ARM32 st_size must be at offset 48");
static_assert(offsetof(Arm32Stat64, ino) == 96, "ARM32 st_ino must be at offset 96");

void writeArm32Stat(uint32_t dstGuestAddr, const struct stat& st) {
    if (!isGuestPtr(dstGuestAddr) || !g_guestArenaBase) return;
    Arm32Stat64 s32{};
    s32.dev = static_cast<uint64_t>(st.st_dev);
    s32.short_ino = static_cast<uint32_t>(st.st_ino);
    s32.mode = static_cast<uint32_t>(st.st_mode);
    s32.nlink = static_cast<uint32_t>(st.st_nlink);
    s32.uid = static_cast<uint32_t>(st.st_uid);
    s32.gid = static_cast<uint32_t>(st.st_gid);
    s32.rdev = static_cast<uint64_t>(st.st_rdev);
    s32.size = static_cast<int64_t>(st.st_size);
    s32.blksize = static_cast<uint32_t>(st.st_blksize);
    s32.blocks = static_cast<uint64_t>(st.st_blocks);
    s32.atime_sec = static_cast<int32_t>(st.st_atim.tv_sec);
    s32.atime_nsec = static_cast<int32_t>(st.st_atim.tv_nsec);
    s32.mtime_sec = static_cast<int32_t>(st.st_mtim.tv_sec);
    s32.mtime_nsec = static_cast<int32_t>(st.st_mtim.tv_nsec);
    s32.ctime_sec = static_cast<int32_t>(st.st_ctim.tv_sec);
    s32.ctime_nsec = static_cast<int32_t>(st.st_ctim.tv_nsec);
    s32.ino = static_cast<uint64_t>(st.st_ino);
    std::memcpy(g_guestArenaBase + dstGuestAddr, &s32, sizeof(s32));
}

struct Arm32SigInfo {
    int32_t signo;
    int32_t err;
    int32_t code;
    uint32_t fault_addr;
    uint8_t pad[112];
};
static_assert(sizeof(Arm32SigInfo) == 128, "Arm32SigInfo must be 128 bytes");

struct Arm32SigContext {
    uint32_t trap_no;
    uint32_t error_code;
    uint32_t oldmask;
    uint32_t arm_r0, arm_r1, arm_r2, arm_r3, arm_r4, arm_r5, arm_r6, arm_r7;
    uint32_t arm_r8, arm_r9, arm_r10, arm_fp, arm_ip, arm_sp, arm_lr, arm_pc;
    uint32_t arm_cpsr;
    uint32_t fault_address;
};

struct Arm32UContext {
    uint32_t uc_flags;
    uint32_t uc_link;
    uint32_t ss_sp;
    uint32_t ss_flags;
    uint32_t ss_size;
    Arm32SigContext uc_mcontext;
    uint32_t uc_sigmask[2];
};

void hostSignalTrampoline(int sig, siginfo_t* info, void* uctxVoid) {
    GuestSigActionState state{};
    struct sigaction prevAct{};
    {
        std::lock_guard<std::mutex> lock(g_signalMutex);
        if (sig >= 0 && sig < 64) {
            state = g_guestSigHandlers[sig];
            prevAct = g_prevHostSigActions[sig];
        }
    }

    uintptr_t faultAddr = info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0;
    bool faultInArena = g_guestArenaBase &&
                        faultAddr >= reinterpret_cast<uintptr_t>(g_guestArenaBase) &&
                        faultAddr < reinterpret_cast<uintptr_t>(g_guestArenaBase + kGuestArenaSize);
    bool haveGuestHandler = (state.handler32 > 1u);

    auto invokePrevHost = [&]() {
        if ((prevAct.sa_flags & SA_SIGINFO) && prevAct.sa_sigaction) {
            prevAct.sa_sigaction(sig, info, uctxVoid);
            return;
        }
        if (prevAct.sa_handler && prevAct.sa_handler != SIG_IGN && prevAct.sa_handler != SIG_DFL) {
            prevAct.sa_handler(sig);
            return;
        }
        if (sig == SIGSEGV || sig == SIGILL || sig == SIGFPE || sig == SIGBUS) {
            struct sigaction dfl{};
            dfl.sa_handler = SIG_DFL;
            sigaction(sig, &dfl, nullptr);
            raise(sig);
        }
    };

    // Preserve host ART/JVM NPE & GC barriers when fault did not hit guest arena and signal is SIGSEGV
    if (!haveGuestHandler || (sig == SIGSEGV && !faultInArena && state.handler32 == 0)) {
        invokePrevHost();
        return;
    }

    void* guestFn = emux_shim_lookup_target(state.handler32);
    if (!guestFn) {
        if (sig == SIGSEGV && !faultInArena) invokePrevHost();
        return;
    }

    uint32_t sp = emux_shim_get_thread_sp();
#ifdef __aarch64__
    auto* uc64 = reinterpret_cast<ucontext_t*>(uctxVoid);
    if (uc64) {
        uint64_t gsp64 = uc64->uc_mcontext.regs[19];
        if (gsp64 >= kGuestHeapEnd && gsp64 < kGuestStackTopBase) {
            sp = static_cast<uint32_t>(gsp64);
        }
    }
#endif
    sp = (sp - 128u) & ~15u;
    uint32_t siGuest = sp - sizeof(Arm32SigInfo);
    uint32_t ucGuest = (siGuest - sizeof(Arm32UContext)) & ~15u;
    uint32_t handlerSp = (ucGuest - 32u) & ~15u;

    Arm32SigInfo si32{};
    si32.signo = sig;
    si32.err = info ? info->si_errno : 0;
    si32.code = info ? info->si_code : 0;
    si32.fault_addr = faultInArena
        ? static_cast<uint32_t>(faultAddr - reinterpret_cast<uintptr_t>(g_guestArenaBase))
        : 0u;

    Arm32UContext uc32{};
    uc32.uc_mcontext.fault_address = si32.fault_addr;
#ifdef __aarch64__
    if (uc64) {
        uc32.uc_mcontext.arm_r0 = static_cast<uint32_t>(uc64->uc_mcontext.regs[0]);
        uc32.uc_mcontext.arm_r1 = static_cast<uint32_t>(uc64->uc_mcontext.regs[1]);
        uc32.uc_mcontext.arm_r2 = static_cast<uint32_t>(uc64->uc_mcontext.regs[2]);
        uc32.uc_mcontext.arm_r3 = static_cast<uint32_t>(uc64->uc_mcontext.regs[3]);
        uc32.uc_mcontext.arm_r4 = static_cast<uint32_t>(uc64->uc_mcontext.regs[4]);
        uc32.uc_mcontext.arm_r5 = static_cast<uint32_t>(uc64->uc_mcontext.regs[5]);
        uc32.uc_mcontext.arm_r6 = static_cast<uint32_t>(uc64->uc_mcontext.regs[6]);
        uc32.uc_mcontext.arm_r7 = static_cast<uint32_t>(uc64->uc_mcontext.regs[7]);
        uc32.uc_mcontext.arm_r8 = static_cast<uint32_t>(uc64->uc_mcontext.regs[8]);
        uc32.uc_mcontext.arm_r9 = static_cast<uint32_t>(uc64->uc_mcontext.regs[9]);
        uc32.uc_mcontext.arm_r10 = static_cast<uint32_t>(uc64->uc_mcontext.regs[10]);
        uc32.uc_mcontext.arm_fp = static_cast<uint32_t>(uc64->uc_mcontext.regs[11]);
        uc32.uc_mcontext.arm_ip = static_cast<uint32_t>(uc64->uc_mcontext.regs[12]);
        uc32.uc_mcontext.arm_sp = static_cast<uint32_t>(uc64->uc_mcontext.regs[19]);
        uc32.uc_mcontext.arm_lr = static_cast<uint32_t>(uc64->uc_mcontext.regs[14]);
        uc32.uc_mcontext.arm_cpsr = static_cast<uint32_t>(uc64->uc_mcontext.pstate);
    }
#endif
    uint32_t origPc = uc32.uc_mcontext.arm_pc;
    if (g_guestArenaBase) {
        std::memcpy(g_guestArenaBase + siGuest, &si32, sizeof(si32));
        std::memcpy(g_guestArenaBase + ucGuest, &uc32, sizeof(uc32));
    }

    invokeGuestWithState(guestFn, static_cast<uint64_t>(sig), siGuest, ucGuest, 0, handlerSp);

#ifdef __aarch64__
    if (uc64 && g_guestArenaBase) {
        std::memcpy(&uc32, g_guestArenaBase + ucGuest, sizeof(uc32));
        if (uc32.uc_mcontext.arm_pc != origPc && uc32.uc_mcontext.arm_pc != 0) {
            void* redirect = emux_shim_lookup_target(uc32.uc_mcontext.arm_pc);
            if (redirect) {
                uc64->uc_mcontext.regs[0] = uc32.uc_mcontext.arm_r0;
                uc64->uc_mcontext.regs[1] = uc32.uc_mcontext.arm_r1;
                uc64->uc_mcontext.regs[2] = uc32.uc_mcontext.arm_r2;
                uc64->uc_mcontext.regs[3] = uc32.uc_mcontext.arm_r3;
                uc64->uc_mcontext.regs[4] = uc32.uc_mcontext.arm_r4;
                uc64->uc_mcontext.regs[5] = uc32.uc_mcontext.arm_r5;
                uc64->uc_mcontext.regs[6] = uc32.uc_mcontext.arm_r6;
                uc64->uc_mcontext.regs[7] = uc32.uc_mcontext.arm_r7;
                uc64->uc_mcontext.regs[8] = uc32.uc_mcontext.arm_r8;
                uc64->uc_mcontext.regs[9] = uc32.uc_mcontext.arm_r9;
                uc64->uc_mcontext.regs[10] = uc32.uc_mcontext.arm_r10;
                uc64->uc_mcontext.regs[11] = uc32.uc_mcontext.arm_fp;
                uc64->uc_mcontext.regs[12] = uc32.uc_mcontext.arm_ip;
                uc64->uc_mcontext.regs[19] = uc32.uc_mcontext.arm_sp;
                uc64->uc_mcontext.regs[14] = uc32.uc_mcontext.arm_lr;
                uc64->uc_mcontext.pc = reinterpret_cast<uint64_t>(redirect);
            }
        }
    }
#endif
}

int installGuestSigAction(int sig, uint32_t actGuestPtr, uint32_t oldActGuestPtr) {
    if (sig <= 0 || sig >= 64) {
        errno = EINVAL;
        return -1;
    }
    if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGABRT) {
        return 0;
    }
    GuestSigActionState prevState{};
    {
        std::lock_guard<std::mutex> lock(g_signalMutex);
        prevState = g_guestSigHandlers[sig];
        if (isGuestPtr(oldActGuestPtr) && g_guestArenaBase) {
            uint32_t oldWords[4] = {prevState.handler32, 0, prevState.flags, 0};
            std::memcpy(g_guestArenaBase + oldActGuestPtr, oldWords, sizeof(oldWords));
        }
        if (isGuestPtr(actGuestPtr) && g_guestArenaBase) {
            uint32_t words[4] = {0};
            std::memcpy(words, g_guestArenaBase + actGuestPtr, sizeof(words));
            uint32_t w0 = words[0];
            uint32_t w1 = words[1];
            uint32_t handler = 0;
            uint32_t flags = 0;
            // Distinguish legacy ARM32 uapi sigaction {handler, mask, flags} vs unified Bionic {flags, handler, mask}
            if ((w0 <= 1u) || (isGuestPtr(w0 & ~1u) && w0 < kGuestHeapStart)) {
                handler = w0;
                flags = words[2];
            } else {
                flags = w0;
                handler = w1;
            }
            g_guestSigHandlers[sig] = GuestSigActionState{handler, flags};

            struct sigaction sa{};
            if (handler == 1u) {
                sa.sa_handler = SIG_IGN;
            } else if (handler == 0u) {
                sa.sa_handler = SIG_DFL;
            } else {
                sa.sa_sigaction = hostSignalTrampoline;
                sa.sa_flags = SA_SIGINFO | SA_RESTART;
                if (flags & SA_ONSTACK) sa.sa_flags |= SA_ONSTACK;
            }
            sigemptyset(&sa.sa_mask);
            struct sigaction oldHost{};
            if (sigaction(sig, &sa, &oldHost) == 0) {
                if (oldHost.sa_sigaction != hostSignalTrampoline) {
                    g_prevHostSigActions[sig] = oldHost;
                }
            }
        }
    }
    return 0;
}

struct Arm32NativeActivity {
    uint32_t callbacks;
    uint32_t vm;
    uint32_t env;
    uint32_t clazz;
    uint32_t internalDataPath;
    uint32_t externalDataPath;
    int32_t  sdkVersion;
    uint32_t instance;
    uint32_t assetManager;
    uint32_t obbPath;
};

struct NativeActivityBridge {
    ANativeActivity* hostAct{nullptr};
    uint32_t guestActAddr{0};
    uint32_t guestCbAddr{0};
};

std::mutex g_nativeActMutex;
std::unordered_map<ANativeActivity*, NativeActivityBridge> g_nativeActByHost;
std::unordered_map<uint32_t, NativeActivityBridge> g_nativeActByGuest;

uint32_t getGuestActivityCbSlot(const NativeActivityBridge& br, uint32_t slotIdx) {
    if (!g_guestArenaBase || br.guestCbAddr == 0) return 0;
    uint32_t fn32 = 0;
    std::memcpy(&fn32, g_guestArenaBase + br.guestCbAddr + slotIdx * 4u, 4);
    return fn32;
}

void syncNativeActivityInstance(NativeActivityBridge& br) {
    if (!g_guestArenaBase || !br.hostAct || !br.guestActAddr) return;
    uint32_t inst32 = 0;
    std::memcpy(&inst32, g_guestArenaBase + br.guestActAddr + 28u, 4);
    br.hostAct->instance = reinterpret_cast<void*>(static_cast<uintptr_t>(inst32));
}

void invokeActivityCb(ANativeActivity* act, uint32_t slotIdx, uint64_t a1 = 0, uint64_t a2 = 0) {
    NativeActivityBridge br{};
    {
        std::lock_guard<std::mutex> lock(g_nativeActMutex);
        auto it = g_nativeActByHost.find(act);
        if (it == g_nativeActByHost.end()) return;
        br = it->second;
    }
    uint32_t fn32 = getGuestActivityCbSlot(br, slotIdx);
    if (!fn32) return;
    void* target = emux_shim_lookup_target(fn32);
    if (!target) return;
    uint32_t sp = emux_shim_get_thread_sp();
    invokeGuestWithState(target, br.guestActAddr, a1, a2, 0, sp);
    syncNativeActivityInstance(br);
}

void cbOnStart(ANativeActivity* act) { invokeActivityCb(act, 0); }
void cbOnResume(ANativeActivity* act) { invokeActivityCb(act, 1); }
void* cbOnSaveInstanceState(ANativeActivity* act, size_t* outSize) {
    if (outSize) *outSize = 0;
    NativeActivityBridge br{};
    {
        std::lock_guard<std::mutex> lock(g_nativeActMutex);
        auto it = g_nativeActByHost.find(act);
        if (it == g_nativeActByHost.end()) return nullptr;
        br = it->second;
    }
    uint32_t fn32 = getGuestActivityCbSlot(br, 2);
    if (!fn32) return nullptr;
    void* target = emux_shim_lookup_target(fn32);
    if (!target) return nullptr;
    uint32_t szGuest = guestMalloc(16u);
    uint32_t sp = emux_shim_get_thread_sp();
    EmuxRet2 r = invokeGuestWithState(target, br.guestActAddr, szGuest, 0, 0, sp);
    uint32_t sz32 = 0;
    if (szGuest && g_guestArenaBase) std::memcpy(&sz32, g_guestArenaBase + szGuest, 4);
    guestFree(szGuest);
    uint32_t ptr32 = static_cast<uint32_t>(r.r0);
    if (!isGuestPtr(ptr32) || sz32 == 0) return nullptr;
    void* hostCopy = std::malloc(sz32);
    if (hostCopy && g_guestArenaBase) std::memcpy(hostCopy, g_guestArenaBase + ptr32, sz32);
    if (outSize) *outSize = sz32;
    return hostCopy;
}
void cbOnPause(ANativeActivity* act) { invokeActivityCb(act, 3); }
void cbOnStop(ANativeActivity* act) { invokeActivityCb(act, 4); }
void cbOnDestroy(ANativeActivity* act) { invokeActivityCb(act, 5); }
void cbOnWindowFocusChanged(ANativeActivity* act, int focused) { invokeActivityCb(act, 6, static_cast<uint64_t>(focused)); }
void cbOnNativeWindowCreated(ANativeActivity* act, ANativeWindow* win) { invokeActivityCb(act, 7, wrapNdkPtr(win)); }
void cbOnNativeWindowResized(ANativeActivity* act, ANativeWindow* win) { invokeActivityCb(act, 8, wrapNdkPtr(win)); }
void cbOnNativeWindowRedrawNeeded(ANativeActivity* act, ANativeWindow* win) { invokeActivityCb(act, 9, wrapNdkPtr(win)); }
void cbOnNativeWindowDestroyed(ANativeActivity* act, ANativeWindow* win) { invokeActivityCb(act, 10, wrapNdkPtr(win)); }
void cbOnInputQueueCreated(ANativeActivity* act, AInputQueue* q) { invokeActivityCb(act, 11, wrapNdkPtr(q)); }
void cbOnInputQueueDestroyed(ANativeActivity* act, AInputQueue* q) { invokeActivityCb(act, 12, wrapNdkPtr(q)); }
void cbOnContentRectChanged(ANativeActivity* act, const ARect* rect) {
    uint32_t r32 = rect ? guestMalloc(16u) : 0;
    if (r32 && g_guestArenaBase && rect) std::memcpy(g_guestArenaBase + r32, rect, 16);
    invokeActivityCb(act, 13, r32);
    if (r32) guestFree(r32);
}
void cbOnConfigurationChanged(ANativeActivity* act) { invokeActivityCb(act, 14); }
void cbOnLowMemory(ANativeActivity* act) { invokeActivityCb(act, 15); }

struct PendingImportSlot {
    uint32_t guestSlotVaddr;
    std::string symName;
};
std::vector<PendingImportSlot> g_allImportSlots;

enum SlItfKind : uint32_t {
    kSlObjItf = 0,
    kSlEngineItf = 1,
    kSlPlayItf = 2,
    kSlBufQueueItf = 3,
    kSlVolumeItf = 4,
    kSlKindCount = 5
};

std::mutex g_slMutex;
uint32_t g_slVtableAddrs[kSlKindCount]{};
std::unordered_map<uint32_t, const void*> g_slGuestToHost;
std::unordered_map<const void*, uint32_t> g_slHostToGuest;
std::unordered_map<uint32_t, SLInterfaceID> g_slIidGuestToHost;

struct SlCallbackEntry {
    uint32_t itf32{0};
    uint32_t cb32{0};
    uint32_t ctx32{0};
};
std::unordered_map<const void*, SlCallbackEntry> g_slCallbacks;

void ensureSlVtablesLocked() {
    if (!g_guestArenaBase || g_slVtableAddrs[0] != 0) return;
    static constexpr uint32_t kSlots[kSlKindCount] = {10, 12, 12, 4, 12};
    for (uint32_t k = 0; k < kSlKindCount; ++k) {
        g_slVtableAddrs[k] = g_nextJniStructOff;
        g_nextJniStructOff += kSlots[k] * 4u;
        for (uint32_t i = 0; i < kSlots[k]; ++i) {
            uint32_t tok = kSlItfTokenBase + k * 0x10000u + i * 4u;
            std::memcpy(g_guestArenaBase + g_slVtableAddrs[k] + i * 4u, &tok, 4);
        }
    }
}

uint32_t wrapSlItf(const void* hostItf, uint32_t kind) {
    if (!hostItf || kind >= kSlKindCount) return 0;
    if (!g_guestArenaBase) emux_shim_get_arena();
    std::lock_guard<std::mutex> jlock(g_jniMutex);
    std::lock_guard<std::mutex> lock(g_slMutex);
    ensureSlVtablesLocked();
    auto it = g_slHostToGuest.find(hostItf);
    if (it != g_slHostToGuest.end()) return it->second;
    uint32_t addr = g_nextJniStructOff;
    g_nextJniStructOff += 4u;
    std::memcpy(g_guestArenaBase + addr, &g_slVtableAddrs[kind], 4);
    g_slHostToGuest[hostItf] = addr;
    g_slGuestToHost[addr] = hostItf;
    return addr;
}

template <typename T>
T unwrapSlItf(uint64_t val) {
    uint32_t addr = static_cast<uint32_t>(val & 0xFFFFFFFFULL);
    if (addr == 0) return nullptr;
    std::lock_guard<std::mutex> lock(g_slMutex);
    auto it = g_slGuestToHost.find(addr);
    if (it != g_slGuestToHost.end()) return reinterpret_cast<T>(const_cast<void*>(it->second));
    return nullptr;
}

SLInterfaceID unwrapSlIid(uint32_t iid32) {
    if (!isGuestPtr(iid32) || !g_guestArenaBase) return nullptr;
    {
        std::lock_guard<std::mutex> lock(g_slMutex);
        auto it = g_slIidGuestToHost.find(iid32);
        if (it != g_slIidGuestToHost.end()) return it->second;
    }
    // Fallback: match by 16-byte GUID value
    static const SLInterfaceID kKnownIids[] = {
        SL_IID_OBJECT, SL_IID_ENGINE, SL_IID_PLAY, SL_IID_VOLUME,
        SL_IID_OUTPUTMIX, SL_IID_BUFFERQUEUE, SL_IID_ANDROIDSIMPLEBUFFERQUEUE,
        SL_IID_ANDROIDCONFIGURATION, SL_IID_SEEK, SL_IID_MUTESOLO
    };
    for (SLInterfaceID id : kKnownIids) {
        if (id && std::memcmp(g_guestArenaBase + iid32, id, sizeof(SLInterfaceID_)) == 0) {
            return id;
        }
    }
    return nullptr;
}

void SLAPIENTRY slBqHostCallback(SLAndroidSimpleBufferQueueItf caller, void* /*pContext*/) {
    SlCallbackEntry entry{};
    {
        std::lock_guard<std::mutex> lock(g_slMutex);
        auto it = g_slCallbacks.find(static_cast<const void*>(caller));
        if (it == g_slCallbacks.end()) return;
        entry = it->second;
    }
    void* target = emux_shim_lookup_target(entry.cb32);
    if (!target) return;
    uint32_t sp = emux_shim_get_thread_sp();
    invokeGuestWithState(target, entry.itf32, entry.ctx32, 0, 0, sp);
}

void SLAPIENTRY slPlayHostCallback(SLPlayItf caller, void* /*pContext*/, SLuint32 event) {
    SlCallbackEntry entry{};
    {
        std::lock_guard<std::mutex> lock(g_slMutex);
        auto it = g_slCallbacks.find(static_cast<const void*>(caller));
        if (it == g_slCallbacks.end()) return;
        entry = it->second;
    }
    void* target = emux_shim_lookup_target(entry.cb32);
    if (!target) return;
    uint32_t sp = emux_shim_get_thread_sp();
    invokeGuestWithState(target, entry.itf32, entry.ctx32, event, 0, sp);
}

void SLAPIENTRY slObjHostCallback(SLObjectItf caller, const void* /*pContext*/, SLuint32 event, SLresult result, SLuint32 param, void* pInterface) {
    SlCallbackEntry entry{};
    {
        std::lock_guard<std::mutex> lock(g_slMutex);
        auto it = g_slCallbacks.find(static_cast<const void*>(caller));
        if (it == g_slCallbacks.end()) return;
        entry = it->second;
    }
    void* target = emux_shim_lookup_target(entry.cb32);
    if (!target) return;
    uint32_t sp = emux_shim_get_thread_sp();
    uint32_t stackWords[2] = {param, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pInterface) & 0xFFFFFFFFULL)};
    if (g_guestArenaBase && sp >= kGuestHeapEnd + 32u) {
        sp -= 16u;
        std::memcpy(g_guestArenaBase + sp, stackWords, 8);
    }
    invokeGuestWithState(target, entry.itf32, entry.ctx32, event, result, sp);
}

EmuxRet2 dispatchOpenSlCall(uint32_t kind, uint32_t slot, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint32_t guestSp) {
    auto readIids = [&](uint32_t numIfs, uint32_t ids32, std::vector<SLInterfaceID>& outIids) {
        outIids.resize(numIfs, nullptr);
        if (numIfs > 0 && isGuestPtr(ids32) && g_guestArenaBase) {
            for (uint32_t i = 0; i < numIfs; ++i) {
                uint32_t idPtr = 0;
                std::memcpy(&idPtr, g_guestArenaBase + ids32 + i * 4u, 4);
                outIids[i] = unwrapSlIid(idPtr);
            }
        }
    };

    if (kind == kSlObjItf) {
        SLObjectItf obj = unwrapSlItf<SLObjectItf>(a0);
        if (!obj || !(*obj)) return ret1(SL_RESULT_PARAMETER_INVALID);
        switch (slot) {
            case 0: return ret1((*obj)->Realize(obj, static_cast<SLboolean>(a1)));
            case 1: return ret1((*obj)->Resume(obj, static_cast<SLboolean>(a1)));
            case 2: return ret1((*obj)->GetState(obj, reinterpret_cast<SLuint32*>(guestToHost(a1))));
            case 3: { // GetInterface(self, iid, pInterface32*)
                SLInterfaceID iid = unwrapSlIid(static_cast<uint32_t>(a1));
                void* hostItf = nullptr;
                SLresult r = (*obj)->GetInterface(obj, iid, &hostItf);
                if (r == SL_RESULT_SUCCESS && hostItf && isGuestPtr(a2) && g_guestArenaBase) {
                    uint32_t outKind = kSlObjItf;
                    if (iid == SL_IID_ENGINE) outKind = kSlEngineItf;
                    else if (iid == SL_IID_PLAY) outKind = kSlPlayItf;
                    else if (iid == SL_IID_ANDROIDSIMPLEBUFFERQUEUE || iid == SL_IID_BUFFERQUEUE) outKind = kSlBufQueueItf;
                    else if (iid == SL_IID_VOLUME) outKind = kSlVolumeItf;
                    uint32_t tok = wrapSlItf(hostItf, outKind);
                    std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a2), &tok, 4);
                }
                return ret1(r);
            }
            case 4: { // RegisterCallback(self, cb32, ctx32)
                uint32_t cb32 = static_cast<uint32_t>(a1);
                {
                    std::lock_guard<std::mutex> lock(g_slMutex);
                    g_slCallbacks[static_cast<const void*>(obj)] = SlCallbackEntry{static_cast<uint32_t>(a0), cb32, static_cast<uint32_t>(a2)};
                }
                return ret1((*obj)->RegisterCallback(obj, cb32 ? slObjHostCallback : nullptr, nullptr));
            }
            case 5: (*obj)->AbortAsyncOperation(obj); return ret1(0);
            case 6: (*obj)->Destroy(obj); return ret1(0);
            case 7: return ret1((*obj)->SetPriority(obj, static_cast<SLint32>(a1), static_cast<SLboolean>(a2)));
            case 8: return ret1((*obj)->GetPriority(obj, reinterpret_cast<SLint32*>(guestToHost(a1)), reinterpret_cast<SLboolean*>(guestToHost(a2))));
            case 9: {
                SLint16 numIfs = static_cast<SLint16>(a1);
                std::vector<SLInterfaceID> iids;
                if (numIfs > 0) readIids(static_cast<uint32_t>(numIfs), static_cast<uint32_t>(a2), iids);
                return ret1((*obj)->SetLossOfControlInterfaces(obj, numIfs, iids.empty() ? nullptr : iids.data(), static_cast<SLboolean>(a3)));
            }
            default: return ret1(SL_RESULT_FEATURE_UNSUPPORTED);
        }
    }

    if (kind == kSlEngineItf) {
        SLEngineItf eng = unwrapSlItf<SLEngineItf>(a0);
        if (!eng || !(*eng)) return ret1(SL_RESULT_PARAMETER_INVALID);
        switch (slot) {
            case 2: { // CreateAudioPlayer(self, pPlayer32, pAudioSrc32, pAudioSink32, numIfs, pIfIds32, pIfReq32)
                uint32_t numIfs = static_cast<uint32_t>(readGuestArg(4, a0, a1, a2, a3, guestSp));
                uint32_t ids32 = static_cast<uint32_t>(readGuestArg(5, a0, a1, a2, a3, guestSp));
                uint32_t req32 = static_cast<uint32_t>(readGuestArg(6, a0, a1, a2, a3, guestSp));

                struct DataPair32 { uint32_t pLocator; uint32_t pFormat; };
                SLDataSource src{};
                SLDataSink sink{};
                SLDataLocator_OutputMix outMixLoc{};

                if (isGuestPtr(a2) && g_guestArenaBase) {
                    DataPair32 s32{};
                    std::memcpy(&s32, g_guestArenaBase + static_cast<uint32_t>(a2), 8);
                    src.pLocator = guestToHost(s32.pLocator);
                    src.pFormat = guestToHost(s32.pFormat);
                }
                if (isGuestPtr(a3) && g_guestArenaBase) {
                    DataPair32 k32{};
                    std::memcpy(&k32, g_guestArenaBase + static_cast<uint32_t>(a3), 8);
                    if (isGuestPtr(k32.pLocator)) {
                        struct { SLuint32 type; uint32_t outMix32; } loc32{};
                        std::memcpy(&loc32, g_guestArenaBase + k32.pLocator, 8);
                        if (loc32.type == SL_DATALOCATOR_OUTPUTMIX) {
                            outMixLoc.locatorType = SL_DATALOCATOR_OUTPUTMIX;
                            outMixLoc.outputMix = unwrapSlItf<SLObjectItf>(loc32.outMix32);
                            sink.pLocator = &outMixLoc;
                        } else {
                            sink.pLocator = guestToHost(k32.pLocator);
                        }
                    }
                    sink.pFormat = guestToHost(k32.pFormat);
                }
                std::vector<SLInterfaceID> iids;
                readIids(numIfs, ids32, iids);
                SLObjectItf player = nullptr;
                SLresult r = (*eng)->CreateAudioPlayer(
                    eng, &player, &src, &sink, numIfs,
                    numIfs ? iids.data() : nullptr,
                    reinterpret_cast<const SLboolean*>(guestToHost(req32))
                );
                if (r == SL_RESULT_SUCCESS && player && isGuestPtr(a1) && g_guestArenaBase) {
                    uint32_t tok = wrapSlItf(player, kSlObjItf);
                    std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &tok, 4);
                }
                return ret1(r);
            }
            case 7: { // CreateOutputMix(self, pMix32, numIfs, pIfIds32, pIfReq32)
                uint32_t numIfs = static_cast<uint32_t>(a2);
                uint32_t req32 = static_cast<uint32_t>(readGuestArg(4, a0, a1, a2, a3, guestSp));
                std::vector<SLInterfaceID> iids;
                readIids(numIfs, static_cast<uint32_t>(a3), iids);
                SLObjectItf mix = nullptr;
                SLresult r = (*eng)->CreateOutputMix(
                    eng, &mix, numIfs,
                    numIfs ? iids.data() : nullptr,
                    reinterpret_cast<const SLboolean*>(guestToHost(req32))
                );
                if (r == SL_RESULT_SUCCESS && mix && isGuestPtr(a1) && g_guestArenaBase) {
                    uint32_t tok = wrapSlItf(mix, kSlObjItf);
                    std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &tok, 4);
                }
                return ret1(r);
            }
            default: return ret1(SL_RESULT_FEATURE_UNSUPPORTED);
        }
    }

    if (kind == kSlPlayItf) {
        SLPlayItf play = unwrapSlItf<SLPlayItf>(a0);
        if (!play || !(*play)) return ret1(SL_RESULT_PARAMETER_INVALID);
        switch (slot) {
            case 0: return ret1((*play)->SetPlayState(play, static_cast<SLuint32>(a1)));
            case 1: return ret1((*play)->GetPlayState(play, reinterpret_cast<SLuint32*>(guestToHost(a1))));
            case 2: return ret1((*play)->GetDuration(play, reinterpret_cast<SLmillisecond*>(guestToHost(a1))));
            case 3: return ret1((*play)->GetPosition(play, reinterpret_cast<SLmillisecond*>(guestToHost(a1))));
            case 4: {
                uint32_t cb32 = static_cast<uint32_t>(a1);
                {
                    std::lock_guard<std::mutex> lock(g_slMutex);
                    g_slCallbacks[static_cast<const void*>(play)] = SlCallbackEntry{static_cast<uint32_t>(a0), cb32, static_cast<uint32_t>(a2)};
                }
                return ret1((*play)->RegisterCallback(play, cb32 ? slPlayHostCallback : nullptr, nullptr));
            }
            case 5: return ret1((*play)->SetCallbackEventsMask(play, static_cast<SLuint32>(a1)));
            case 6: return ret1((*play)->GetCallbackEventsMask(play, reinterpret_cast<SLuint32*>(guestToHost(a1))));
            default: return ret1(SL_RESULT_FEATURE_UNSUPPORTED);
        }
    }

    if (kind == kSlBufQueueItf) {
        SLAndroidSimpleBufferQueueItf bq = unwrapSlItf<SLAndroidSimpleBufferQueueItf>(a0);
        if (!bq || !(*bq)) return ret1(SL_RESULT_PARAMETER_INVALID);
        switch (slot) {
            case 0: return ret1((*bq)->Enqueue(bq, guestToHost(a1), static_cast<SLuint32>(a2)));
            case 1: return ret1((*bq)->Clear(bq));
            case 2: return ret1((*bq)->GetState(bq, reinterpret_cast<SLAndroidSimpleBufferQueueState*>(guestToHost(a1))));
            case 3: {
                uint32_t cb32 = static_cast<uint32_t>(a1);
                {
                    std::lock_guard<std::mutex> lock(g_slMutex);
                    g_slCallbacks[static_cast<const void*>(bq)] = SlCallbackEntry{static_cast<uint32_t>(a0), cb32, static_cast<uint32_t>(a2)};
                }
                return ret1((*bq)->RegisterCallback(bq, cb32 ? slBqHostCallback : nullptr, nullptr));
            }
            default: return ret1(SL_RESULT_FEATURE_UNSUPPORTED);
        }
    }

    if (kind == kSlVolumeItf) {
        SLVolumeItf vol = unwrapSlItf<SLVolumeItf>(a0);
        if (!vol || !(*vol)) return ret1(SL_RESULT_PARAMETER_INVALID);
        switch (slot) {
            case 0: return ret1((*vol)->SetVolumeLevel(vol, static_cast<SLmillibel>(a1)));
            case 1: return ret1((*vol)->GetVolumeLevel(vol, reinterpret_cast<SLmillibel*>(guestToHost(a1))));
            case 2: return ret1((*vol)->GetMaxVolumeLevel(vol, reinterpret_cast<SLmillibel*>(guestToHost(a1))));
            case 3: return ret1((*vol)->SetMute(vol, static_cast<SLboolean>(a1)));
            case 4: return ret1((*vol)->GetMute(vol, reinterpret_cast<SLboolean*>(guestToHost(a1))));
            default: return ret1(SL_RESULT_FEATURE_UNSUPPORTED);
        }
    }

    return ret1(SL_RESULT_FEATURE_UNSUPPORTED);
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
    if (tls_guestSpCursor >= kGuestHeapEnd && tls_guestSpCursor < kGuestStackTopBase) {
        return (tls_guestSpCursor - 64u) & ~15u;
    }
    return tls_guestStackTop;
}

__attribute__((visibility("default")))
void emux_shim_marshal_export_args(uint32_t exportKind, uint64_t* savedArgs4) {
    if (!savedArgs4) return;
    SHIM_LOGI("marshal_export_args ENTER (kind=%u, a0=0x%llx, a1=0x%llx, a2=0x%llx, a3=0x%llx)",
              exportKind,
              static_cast<unsigned long long>(savedArgs4[0]),
              static_cast<unsigned long long>(savedArgs4[1]),
              static_cast<unsigned long long>(savedArgs4[2]),
              static_cast<unsigned long long>(savedArgs4[3]));
    if (exportKind == 1) {
        savedArgs4[0] = wrapJavaVM(reinterpret_cast<JavaVM*>(savedArgs4[0]));
        SHIM_LOGI("JNI_OnLoad/Unload marshaled vm32=0x%llx", static_cast<unsigned long long>(savedArgs4[0]));
    } else if (exportKind == 2) {
        savedArgs4[0] = wrapJniEnv(reinterpret_cast<JNIEnv*>(savedArgs4[0]));
        savedArgs4[1] = wrapJniHandle(reinterpret_cast<void*>(savedArgs4[1]));
        auto isLikelyHostJniPtr = [](uint64_t v) -> bool {
            uint64_t untagged = v & 0x00FFFFFFFFFFFFFFULL; // strip AArch64 TBI / MTE tag byte
            return untagged >= 0x0000000100000000ULL && untagged < 0x0000800000000000ULL;
        };
        for (int i = 2; i < 8; ++i) {
            if (isLikelyHostJniPtr(savedArgs4[i])) {
                uint32_t tok = wrapJniHandle(reinterpret_cast<void*>(savedArgs4[i]));
                SHIM_LOGI("Java_* arg[%d] hostJni=0x%llx -> handle32=0x%x",
                          i, static_cast<unsigned long long>(savedArgs4[i]), tok);
                savedArgs4[i] = tok;
            }
        }
    } else if (exportKind == 3) {
        auto* act = reinterpret_cast<ANativeActivity*>(savedArgs4[0]);
        const void* savedState = reinterpret_cast<const void*>(savedArgs4[1]);
        size_t savedStateSize = static_cast<size_t>(savedArgs4[2]);
        if (!act) return;
        if (!g_guestArenaBase) emux_shim_get_arena();

        uint32_t cb32 = guestCalloc(1u, 64u);
        uint32_t act32Addr = guestCalloc(1u, sizeof(Arm32NativeActivity));
        Arm32NativeActivity a32{};
        a32.callbacks = cb32;
        a32.vm = wrapJavaVM(act->vm);
        a32.env = wrapJniEnv(act->env);
        a32.clazz = wrapJniHandle(act->clazz);
        a32.internalDataPath = copyHostStrToGuest(act->internalDataPath);
        a32.externalDataPath = copyHostStrToGuest(act->externalDataPath);
        a32.sdkVersion = act->sdkVersion;
        a32.instance = 0;
        a32.assetManager = wrapNdkPtr(act->assetManager);
        a32.obbPath = copyHostStrToGuest(act->obbPath);
        if (act32Addr && g_guestArenaBase) {
            std::memcpy(g_guestArenaBase + act32Addr, &a32, sizeof(a32));
        }

        if (act->callbacks) {
            act->callbacks->onStart = cbOnStart;
            act->callbacks->onResume = cbOnResume;
            act->callbacks->onSaveInstanceState = cbOnSaveInstanceState;
            act->callbacks->onPause = cbOnPause;
            act->callbacks->onStop = cbOnStop;
            act->callbacks->onDestroy = cbOnDestroy;
            act->callbacks->onWindowFocusChanged = cbOnWindowFocusChanged;
            act->callbacks->onNativeWindowCreated = cbOnNativeWindowCreated;
            act->callbacks->onNativeWindowResized = cbOnNativeWindowResized;
            act->callbacks->onNativeWindowRedrawNeeded = cbOnNativeWindowRedrawNeeded;
            act->callbacks->onNativeWindowDestroyed = cbOnNativeWindowDestroyed;
            act->callbacks->onInputQueueCreated = cbOnInputQueueCreated;
            act->callbacks->onInputQueueDestroyed = cbOnInputQueueDestroyed;
            act->callbacks->onContentRectChanged = cbOnContentRectChanged;
            act->callbacks->onConfigurationChanged = cbOnConfigurationChanged;
            act->callbacks->onLowMemory = cbOnLowMemory;
        }

        {
            std::lock_guard<std::mutex> lock(g_nativeActMutex);
            NativeActivityBridge br{act, act32Addr, cb32};
            g_nativeActByHost[act] = br;
            g_nativeActByGuest[act32Addr] = br;
        }

        uint32_t ss32 = 0;
        if (savedState && savedStateSize > 0) {
            ss32 = guestMalloc(static_cast<uint32_t>(savedStateSize));
            if (ss32 && g_guestArenaBase) {
                std::memcpy(g_guestArenaBase + ss32, savedState, savedStateSize);
            }
        }
        savedArgs4[0] = act32Addr;
        savedArgs4[1] = ss32;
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
        std::lock_guard<std::mutex> jniLock(g_jniMutex);
        ensureBionicGlobalsAllocatedLocked(arena);
    }

    {
        std::lock_guard<std::mutex> lock(g_moduleMutex);
        g_modules.push_back(RegisteredModule{
            reinterpret_cast<const emux::EmuxGuestToA64*>(desc->lookupTable),
            desc->lookupCount,
            reinterpret_cast<uint8_t*>(desc->textBase),
            static_cast<uint32_t>(desc->guestMinVaddr),
            static_cast<uint32_t>(desc->guestMinVaddr + desc->guestImageSize),
            static_cast<uint32_t>(desc->exidxVaddr),
            static_cast<uint32_t>(desc->exidxCount)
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
                uint32_t val = 0;
                if (symName == "__stack_chk_guard") val = g_bionicStackGuardAddr;
                else if (symName == "_ctype_") val = g_bionicCtypeAddr;
                else if (symName == "_tolower_tab_") val = g_bionicTolowerAddr;
                else if (symName == "_toupper_tab_") val = g_bionicToupperAddr;
                else if (symName == "__sF") val = g_bionicSFileAddr;
                else if (symName == "stdin") val = g_bionicStdinPtrAddr;
                else if (symName == "stdout") val = g_bionicStdoutPtrAddr;
                else if (symName == "stderr") val = g_bionicStderrPtrAddr;
                else if (symName == "__page_size") val = g_bionicPageSizeAddr;
                else if (symName.rfind("SL_IID_", 0) == 0) {
                    void* sym = dlsym(RTLD_DEFAULT, symName.c_str());
                    if (sym) {
                        SLInterfaceID realId = *reinterpret_cast<SLInterfaceID*>(sym);
                        if (realId) {
                            std::lock_guard<std::mutex> jlock(g_jniMutex);
                            uint32_t iidStruct = g_nextJniStructOff;
                            g_nextJniStructOff += 16u;
                            uint32_t iidPtr = g_nextJniStructOff;
                            g_nextJniStructOff += 16u;
                            std::memcpy(arena + iidStruct, realId, sizeof(SLInterfaceID_));
                            std::memcpy(arena + iidPtr, &iidStruct, 4);
                            {
                                std::lock_guard<std::mutex> slock(g_slMutex);
                                g_slIidGuestToHost[iidStruct] = realId;
                            }
                            val = iidPtr;
                        }
                    }
                    if (val == 0) val = internImportTokenLocked(symName);
                } else {
                    auto expIt = g_guestExports.find(symName);
                    if (expIt != g_guestExports.end() && expIt->second != 0) {
                        val = expIt->second;
                    } else {
                        val = internImportTokenLocked(symName);
                    }
                }

                if (slots[i].guestSlotVaddr + 4 <= kGuestHeapStart) {
                    std::memcpy(arena + slots[i].guestSlotVaddr, &val, 4);
                    g_allImportSlots.push_back(PendingImportSlot{slots[i].guestSlotVaddr, symName});
                }
            }
        }
        // Retroactively patch previously loaded modules' import slots now exported by this module
        for (const auto& ps : g_allImportSlots) {
            auto expIt = g_guestExports.find(ps.symName);
            if (expIt != g_guestExports.end() && expIt->second != 0 && ps.guestSlotVaddr + 4 <= kGuestHeapStart) {
                std::memcpy(arena + ps.guestSlotVaddr, &expIt->second, 4);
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
        SHIM_LOGI("DT_INIT ENTER: guestMin=0x%llx count=%llu",
                  static_cast<unsigned long long>(desc->guestMinVaddr),
                  static_cast<unsigned long long>(desc->initFuncCount));
        for (uint64_t i = 0; i < desc->initFuncCount; ++i) {
            void* target = emux_shim_lookup_target(initFns[i]);
            SHIM_LOGI("DT_INIT [%llu/%llu] guest=0x%x host=%p",
                      static_cast<unsigned long long>(i + 1),
                      static_cast<unsigned long long>(desc->initFuncCount),
                      initFns[i], target);
            if (target) {
                invokeGuestWithState(target, 0, 0, 0, 0, sp);
            }
        }
        SHIM_LOGI("DT_INIT EXIT: guestMin=0x%llx",
                  static_cast<unsigned long long>(desc->guestMinVaddr));
    }
}

__attribute__((visibility("default")))
EmuxRet2 emux_shim_call_import(
    const char* symName,
    uint64_t a0,
    uint64_t a1,
    uint64_t a2,
    uint64_t a3,
    uint32_t guestSp
) {
    if (!symName) return ret1(0);
    GuestSpScope spScope(guestSp);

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
        return ret1(guestMalloc(static_cast<uint32_t>(a0)));
    }
    if (std::strcmp(symName, "calloc") == 0) {
        return ret1(guestCalloc(static_cast<uint32_t>(a0), static_cast<uint32_t>(a1)));
    }
    if (std::strcmp(symName, "realloc") == 0) {
        return ret1(guestRealloc(static_cast<uint32_t>(a0), static_cast<uint32_t>(a1)));
    }
    if (std::strcmp(symName, "free") == 0 || std::strcmp(symName, "_ZdlPv") == 0 || std::strcmp(symName, "_ZdaPv") == 0) {
        guestFree(static_cast<uint32_t>(a0));
        return ret1(0);
    }
    if (std::strcmp(symName, "memcpy") == 0 || std::strncmp(symName, "__aeabi_memcpy", 14) == 0) {
        void* dst = guestToHost(a0);
        const void* src = guestToHost(a1);
        if (dst && src) std::memcpy(dst, src, static_cast<size_t>(a2));
        return ret1(a0);
    }
    if (std::strcmp(symName, "memmove") == 0 || std::strncmp(symName, "__aeabi_memmove", 15) == 0) {
        void* dst = guestToHost(a0);
        const void* src = guestToHost(a1);
        if (dst && src) std::memmove(dst, src, static_cast<size_t>(a2));
        return ret1(a0);
    }
    if (std::strcmp(symName, "memset") == 0 || std::strncmp(symName, "__aeabi_memset", 14) == 0) {
        void* dst = guestToHost(a0);
        if (dst) std::memset(dst, static_cast<int>(a1), static_cast<size_t>(a2));
        return ret1(a0);
    }
    if (std::strncmp(symName, "__aeabi_memclr", 14) == 0) {
        void* dst = guestToHost(a0);
        if (dst) std::memset(dst, 0, static_cast<size_t>(a1));
        return ret1(a0);
    }

    // 2b. ARM32 EABI math/64-bit/division helpers & C++ static guard / atexit
    if (std::strcmp(symName, "__aeabi_idiv") == 0) {
        int32_t n = static_cast<int32_t>(a0), d = static_cast<int32_t>(a1);
        return ret1(d != 0 ? static_cast<uint32_t>(n / d) : 0u);
    }
    if (std::strcmp(symName, "__aeabi_uidiv") == 0) {
        uint32_t n = static_cast<uint32_t>(a0), d = static_cast<uint32_t>(a1);
        return ret1(d != 0 ? (n / d) : 0u);
    }
    if (std::strcmp(symName, "__aeabi_idivmod") == 0) {
        int32_t n = static_cast<int32_t>(a0), d = static_cast<int32_t>(a1);
        if (d == 0) return ret2(0, 0);
        return ret2(static_cast<uint32_t>(n / d), static_cast<uint32_t>(n % d));
    }
    if (std::strcmp(symName, "__aeabi_uidivmod") == 0) {
        uint32_t n = static_cast<uint32_t>(a0), d = static_cast<uint32_t>(a1);
        if (d == 0) return ret2(0, 0);
        return ret2(n / d, n % d);
    }
    if (std::strcmp(symName, "__aeabi_ldivmod") == 0) {
        int64_t n = static_cast<int64_t>(u32PairToU64(a0, a1));
        int64_t d = static_cast<int64_t>(u32PairToU64(a2, a3));
        return s64ToRet2(d != 0 ? (n / d) : 0LL);
    }
    if (std::strcmp(symName, "__aeabi_uldivmod") == 0) {
        uint64_t n = u32PairToU64(a0, a1);
        uint64_t d = u32PairToU64(a2, a3);
        return u64ToRet2(d != 0 ? (n / d) : 0ULL);
    }
    if (std::strcmp(symName, "__aeabi_lmul") == 0) {
        return u64ToRet2(u32PairToU64(a0, a1) * u32PairToU64(a2, a3));
    }
    if (std::strcmp(symName, "__aeabi_llsl") == 0) {
        return u64ToRet2(u32PairToU64(a0, a1) << (a2 & 63u));
    }
    if (std::strcmp(symName, "__aeabi_llsr") == 0) {
        return u64ToRet2(u32PairToU64(a0, a1) >> (a2 & 63u));
    }
    if (std::strcmp(symName, "__aeabi_lasr") == 0) {
        return s64ToRet2(static_cast<int64_t>(u32PairToU64(a0, a1)) >> (a2 & 63u));
    }
    if (std::strcmp(symName, "__aeabi_lcmp") == 0) {
        int64_t x = static_cast<int64_t>(u32PairToU64(a0, a1));
        int64_t y = static_cast<int64_t>(u32PairToU64(a2, a3));
        return ret1(x < y ? static_cast<uint64_t>(-1) : (x > y ? 1ULL : 0ULL));
    }
    if (std::strcmp(symName, "__aeabi_ulcmp") == 0) {
        uint64_t x = u32PairToU64(a0, a1), y = u32PairToU64(a2, a3);
        return ret1(x < y ? static_cast<uint64_t>(-1) : (x > y ? 1ULL : 0ULL));
    }
    // __aeabi_* float/double helpers
    if (std::strcmp(symName, "__aeabi_i2f") == 0)   return ret1(f32ToU64(static_cast<float>(static_cast<int32_t>(a0))));
    if (std::strcmp(symName, "__aeabi_ui2f") == 0)  return ret1(f32ToU64(static_cast<float>(static_cast<uint32_t>(a0))));
    if (std::strcmp(symName, "__aeabi_l2f") == 0)   return ret1(f32ToU64(static_cast<float>(static_cast<int64_t>(u32PairToU64(a0, a1)))));
    if (std::strcmp(symName, "__aeabi_ul2f") == 0)  return ret1(f32ToU64(static_cast<float>(u32PairToU64(a0, a1))));
    if (std::strcmp(symName, "__aeabi_f2iz") == 0)  return ret1(static_cast<uint32_t>(static_cast<int32_t>(u32ToF32(a0))));
    if (std::strcmp(symName, "__aeabi_f2uiz") == 0) return ret1(static_cast<uint32_t>(u32ToF32(a0)));
    if (std::strcmp(symName, "__aeabi_f2lz") == 0)  return s64ToRet2(static_cast<int64_t>(u32ToF32(a0)));
    if (std::strcmp(symName, "__aeabi_f2ulz") == 0) return u64ToRet2(static_cast<uint64_t>(u32ToF32(a0)));
    if (std::strcmp(symName, "__aeabi_f2d") == 0)   return f64ToRet2(static_cast<double>(u32ToF32(a0)));
    if (std::strcmp(symName, "__aeabi_d2f") == 0)   return ret1(f32ToU64(static_cast<float>(u64PairToF64(a0, a1))));
    if (std::strcmp(symName, "__aeabi_i2d") == 0)   return f64ToRet2(static_cast<double>(static_cast<int32_t>(a0)));
    if (std::strcmp(symName, "__aeabi_ui2d") == 0)  return f64ToRet2(static_cast<double>(static_cast<uint32_t>(a0)));
    if (std::strcmp(symName, "__aeabi_l2d") == 0)   return f64ToRet2(static_cast<double>(static_cast<int64_t>(u32PairToU64(a0, a1))));
    if (std::strcmp(symName, "__aeabi_ul2d") == 0)  return f64ToRet2(static_cast<double>(u32PairToU64(a0, a1)));
    if (std::strcmp(symName, "__aeabi_d2iz") == 0)  return ret1(static_cast<uint32_t>(static_cast<int32_t>(u64PairToF64(a0, a1))));
    if (std::strcmp(symName, "__aeabi_d2uiz") == 0) return ret1(static_cast<uint32_t>(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "__aeabi_d2lz") == 0)  return s64ToRet2(static_cast<int64_t>(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "__aeabi_d2ulz") == 0) return u64ToRet2(static_cast<uint64_t>(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "__aeabi_fadd") == 0)  return ret1(f32ToU64(u32ToF32(a0) + u32ToF32(a1)));
    if (std::strcmp(symName, "__aeabi_fsub") == 0)  return ret1(f32ToU64(u32ToF32(a0) - u32ToF32(a1)));
    if (std::strcmp(symName, "__aeabi_fmul") == 0)  return ret1(f32ToU64(u32ToF32(a0) * u32ToF32(a1)));
    if (std::strcmp(symName, "__aeabi_fdiv") == 0)  return ret1(f32ToU64(u32ToF32(a0) / u32ToF32(a1)));
    if (std::strcmp(symName, "__aeabi_fcmpeq") == 0) return ret1(u32ToF32(a0) == u32ToF32(a1) ? 1u : 0u);
    if (std::strcmp(symName, "__aeabi_fcmplt") == 0) return ret1(u32ToF32(a0) <  u32ToF32(a1) ? 1u : 0u);
    if (std::strcmp(symName, "__aeabi_fcmple") == 0) return ret1(u32ToF32(a0) <= u32ToF32(a1) ? 1u : 0u);
    if (std::strcmp(symName, "__aeabi_fcmpgt") == 0) return ret1(u32ToF32(a0) >  u32ToF32(a1) ? 1u : 0u);
    if (std::strcmp(symName, "__aeabi_fcmpge") == 0) return ret1(u32ToF32(a0) >= u32ToF32(a1) ? 1u : 0u);
    if (std::strcmp(symName, "__aeabi_fcmpun") == 0) return ret1((std::isnan(u32ToF32(a0)) || std::isnan(u32ToF32(a1))) ? 1u : 0u);
    if (std::strcmp(symName, "__aeabi_dadd") == 0)  return f64ToRet2(u64PairToF64(a0, a1) + u64PairToF64(a2, a3));
    if (std::strcmp(symName, "__aeabi_dsub") == 0)  return f64ToRet2(u64PairToF64(a0, a1) - u64PairToF64(a2, a3));
    if (std::strcmp(symName, "__aeabi_dmul") == 0)  return f64ToRet2(u64PairToF64(a0, a1) * u64PairToF64(a2, a3));
    if (std::strcmp(symName, "__aeabi_ddiv") == 0)  return f64ToRet2(u64PairToF64(a0, a1) / u64PairToF64(a2, a3));
    if (std::strcmp(symName, "__aeabi_dcmpeq") == 0) return ret1(u64PairToF64(a0, a1) == u64PairToF64(a2, a3) ? 1u : 0u);
    if (std::strcmp(symName, "__aeabi_dcmplt") == 0) return ret1(u64PairToF64(a0, a1) <  u64PairToF64(a2, a3) ? 1u : 0u);
    if (std::strcmp(symName, "__aeabi_dcmple") == 0) return ret1(u64PairToF64(a0, a1) <= u64PairToF64(a2, a3) ? 1u : 0u);
    if (std::strcmp(symName, "__aeabi_dcmpgt") == 0) return ret1(u64PairToF64(a0, a1) >  u64PairToF64(a2, a3) ? 1u : 0u);
    if (std::strcmp(symName, "__aeabi_dcmpge") == 0) return ret1(u64PairToF64(a0, a1) >= u64PairToF64(a2, a3) ? 1u : 0u);
    if (std::strcmp(symName, "__aeabi_dcmpun") == 0) return ret1((std::isnan(u64PairToF64(a0, a1)) || std::isnan(u64PairToF64(a2, a3))) ? 1u : 0u);
    if (std::strcmp(symName, "__aeabi_atexit") == 0 || std::strcmp(symName, "__cxa_atexit") == 0 || std::strcmp(symName, "__cxa_finalize") == 0) {
        return ret1(0);
    }
    if (std::strcmp(symName, "__cxa_guard_acquire") == 0) {
        uint32_t gAddr = static_cast<uint32_t>(a0);
        if (!isGuestPtr(gAddr) || !g_guestArenaBase) return ret1(0);
        std::unique_lock<std::mutex> lk(g_cxaGuardMutex);
        for (;;) {
            uint8_t b0 = g_guestArenaBase[gAddr];
            uint8_t b1 = g_guestArenaBase[gAddr + 1];
            if (b0 & 1u) return ret1(0); // already initialized
            if (b1 == 0u) {
                g_guestArenaBase[gAddr + 1] = 1u;
                return ret1(1);
            }
            g_cxaGuardCv.wait(lk);
        }
    }
    if (std::strcmp(symName, "__cxa_guard_release") == 0) {
        uint32_t gAddr = static_cast<uint32_t>(a0);
        if (isGuestPtr(gAddr) && g_guestArenaBase) {
            std::lock_guard<std::mutex> lk(g_cxaGuardMutex);
            g_guestArenaBase[gAddr] = 1u;
            g_guestArenaBase[gAddr + 1] = 0u;
        }
        g_cxaGuardCv.notify_all();
        return ret1(0);
    }
    if (std::strcmp(symName, "__cxa_guard_abort") == 0) {
        uint32_t gAddr = static_cast<uint32_t>(a0);
        if (isGuestPtr(gAddr) && g_guestArenaBase) {
            std::lock_guard<std::mutex> lk(g_cxaGuardMutex);
            g_guestArenaBase[gAddr + 1] = 0u;
        }
        g_cxaGuardCv.notify_all();
        return ret1(0);
    }

    // 3. Variadic string formatting & Android logging
    if (std::strcmp(symName, "sprintf") == 0) {
        char* dst = reinterpret_cast<char*>(guestToHost(a0));
        const char* fmt = reinterpret_cast<const char*>(guestToHost(a1));
        std::string s = formatGuestPrintf(fmt, 2, a0, a1, a2, a3, guestSp);
        if (dst) std::memcpy(dst, s.c_str(), s.size() + 1);
        return ret1(s.size());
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
        return ret1(s.size());
    }
    if (std::strcmp(symName, "__android_log_print") == 0) {
        const char* tag = reinterpret_cast<const char*>(guestToHost(a1));
        const char* fmt = reinterpret_cast<const char*>(guestToHost(a2));
        std::string msg = formatGuestPrintf(fmt, 3, a0, a1, a2, a3, guestSp);
        return ret1(static_cast<uint64_t>(__android_log_write(static_cast<int>(a0), tag ? tag : "Guest32", msg.c_str())));
    }
    if (std::strcmp(symName, "__android_log_write") == 0) {
        const char* tag = reinterpret_cast<const char*>(guestToHost(a1));
        const char* msg = reinterpret_cast<const char*>(guestToHost(a2));
        return ret1(static_cast<uint64_t>(__android_log_write(static_cast<int>(a0), tag ? tag : "Guest32", msg ? msg : "")));
    }

    // 4. Guest pthread_create / mutex / cond / tls (4-byte ARM32 struct safe!)
    if (std::strcmp(symName, "pthread_create") == 0) {
        uint32_t startFn32 = static_cast<uint32_t>(a2);
        uint32_t arg32     = static_cast<uint32_t>(a3);
        uint32_t tidOut32  = static_cast<uint32_t>(a0);
        void* target = emux_shim_lookup_target(startFn32);
        if (!target) {
            SHIM_LOGE("pthread_create: unresolved start_routine 0x%x", startFn32);
            return ret1(1);
        }
        std::lock_guard<std::mutex> lock(g_pthreadMutex);
        uint32_t tidToken = g_nextPthreadId++;
        auto* t = new std::thread([target, arg32, tidToken]() {
            tls_guestTid = tidToken;
            {
                std::lock_guard<std::mutex> plock(g_pthreadMutex);
                g_guestThreads[tidToken].hostThr = pthread_self();
            }
            uint32_t sp = emux_shim_get_thread_sp();
            invokeGuestWithState(target, arg32, 0, 0, 0, sp);
        });
        g_guestThreads[tidToken] = PthreadRecord{t, 0};
        if (isGuestPtr(tidOut32)) {
            std::memcpy(g_guestArenaBase + tidOut32, &tidToken, 4);
        }
        return ret1(0);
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
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_detach") == 0) {
        std::lock_guard<std::mutex> lock(g_pthreadMutex);
        auto it = g_guestThreads.find(static_cast<uint32_t>(a0));
        if (it != g_guestThreads.end() && it->second.thr && it->second.thr->joinable()) {
            it->second.thr->detach();
        }
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_mutex_init") == 0) {
        getOrCreateGuestMutex(static_cast<uint32_t>(a0));
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_mutex_lock") == 0) {
        getOrCreateGuestMutex(static_cast<uint32_t>(a0))->lock();
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_mutex_trylock") == 0) {
        return ret1(getOrCreateGuestMutex(static_cast<uint32_t>(a0))->try_lock() ? 0 : 16);
    }
    if (std::strcmp(symName, "pthread_mutex_unlock") == 0) {
        getOrCreateGuestMutex(static_cast<uint32_t>(a0))->unlock();
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_mutex_destroy") == 0) {
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_cond_init") == 0) {
        getOrCreateGuestCond(static_cast<uint32_t>(a0));
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_cond_destroy") == 0) {
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_cond_signal") == 0) {
        getOrCreateGuestCond(static_cast<uint32_t>(a0))->notify_one();
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_cond_broadcast") == 0) {
        getOrCreateGuestCond(static_cast<uint32_t>(a0))->notify_all();
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_cond_wait") == 0) {
        auto* c = getOrCreateGuestCond(static_cast<uint32_t>(a0));
        auto* m = getOrCreateGuestMutex(static_cast<uint32_t>(a1));
        c->wait(*m);
        return ret1(0);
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
            if (diffNs <= 0) return ret1(ETIMEDOUT);
            auto status = c->wait_for(*m, std::chrono::nanoseconds(diffNs));
            return ret1((status == std::cv_status::timeout) ? ETIMEDOUT : 0);
        }
        c->wait(*m);
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_cond_timedwait_relative_np") == 0) {
        auto* c = getOrCreateGuestCond(static_cast<uint32_t>(a0));
        auto* m = getOrCreateGuestMutex(static_cast<uint32_t>(a1));
        uint32_t tsAddr = static_cast<uint32_t>(a2);
        if (isGuestPtr(tsAddr)) {
            struct { int32_t tv_sec; int32_t tv_nsec; } ts32{};
            std::memcpy(&ts32, g_guestArenaBase + tsAddr, sizeof(ts32));
            int64_t diffNs = static_cast<int64_t>(ts32.tv_sec) * 1000000000LL + ts32.tv_nsec;
            if (diffNs <= 0) return ret1(ETIMEDOUT);
            auto status = c->wait_for(*m, std::chrono::nanoseconds(diffNs));
            return ret1((status == std::cv_status::timeout) ? ETIMEDOUT : 0);
        }
        c->wait(*m);
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_self") == 0) {
        return ret1(ensureCurrentGuestTid());
    }
    if (std::strcmp(symName, "pthread_kill") == 0) {
        uint32_t tid = static_cast<uint32_t>(a0);
        int sig = static_cast<int>(a1);
        pthread_t ht = 0;
        {
            std::lock_guard<std::mutex> lock(g_pthreadMutex);
            auto it = g_guestThreads.find(tid);
            if (it != g_guestThreads.end()) ht = it->second.hostThr;
        }
        if (ht == 0) return ret1(ESRCH);
        return ret1(static_cast<uint64_t>(pthread_kill(ht, sig)));
    }
    if (std::strcmp(symName, "pthread_rwlock_init") == 0) {
        getOrCreateGuestRwlock(static_cast<uint32_t>(a0));
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_rwlock_destroy") == 0) return ret1(0);
    if (std::strcmp(symName, "pthread_rwlock_rdlock") == 0) return ret1(static_cast<uint64_t>(pthread_rwlock_rdlock(getOrCreateGuestRwlock(static_cast<uint32_t>(a0)))));
    if (std::strcmp(symName, "pthread_rwlock_tryrdlock") == 0) return ret1(static_cast<uint64_t>(pthread_rwlock_tryrdlock(getOrCreateGuestRwlock(static_cast<uint32_t>(a0)))));
    if (std::strcmp(symName, "pthread_rwlock_wrlock") == 0) return ret1(static_cast<uint64_t>(pthread_rwlock_wrlock(getOrCreateGuestRwlock(static_cast<uint32_t>(a0)))));
    if (std::strcmp(symName, "pthread_rwlock_trywrlock") == 0) return ret1(static_cast<uint64_t>(pthread_rwlock_trywrlock(getOrCreateGuestRwlock(static_cast<uint32_t>(a0)))));
    if (std::strcmp(symName, "pthread_rwlock_unlock") == 0) return ret1(static_cast<uint64_t>(pthread_rwlock_unlock(getOrCreateGuestRwlock(static_cast<uint32_t>(a0)))));
    if (std::strncmp(symName, "pthread_rwlockattr_", 19) == 0) return ret1(0);
    if (std::strcmp(symName, "pthread_equal") == 0) {
        return ret1((static_cast<uint32_t>(a0) == static_cast<uint32_t>(a1)) ? 1u : 0u);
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
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_getattr_np") == 0) {
        uint32_t attrAddr = static_cast<uint32_t>(a1);
        if (isGuestPtr(attrAddr)) {
            uint32_t spTop = tls_guestStackTop ? tls_guestStackTop : emux_shim_get_thread_sp();
            uint32_t stackBase = (spTop > kGuestStackStride) ? (spTop - kGuestStackStride + 16u) : kGuestHeapEnd;
            uint32_t words[16] = {0};
            words[1] = stackBase;
            words[2] = kGuestStackStride;
            words[3] = 4096u;
            std::memcpy(g_guestArenaBase + attrAddr, words, sizeof(words));
        }
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_attr_getstack") == 0) {
        uint32_t spTop = tls_guestStackTop ? tls_guestStackTop : emux_shim_get_thread_sp();
        uint32_t stackBase = (spTop > kGuestStackStride) ? (spTop - kGuestStackStride + 16u) : kGuestHeapEnd;
        uint32_t sz = kGuestStackStride;
        if (isGuestPtr(a1)) std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &stackBase, 4);
        if (isGuestPtr(a2)) std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a2), &sz, 4);
        return ret1(0);
    }
    if (std::strcmp(symName, "pthread_attr_getstacksize") == 0) {
        uint32_t sz = kGuestStackStride;
        if (isGuestPtr(a1)) std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &sz, 4);
        return ret1(0);
    }
    if (std::strncmp(symName, "pthread_mutexattr_", 18) == 0 ||
        std::strncmp(symName, "pthread_condattr_", 17) == 0 ||
        std::strncmp(symName, "pthread_attr_", 13) == 0 ||
        std::strcmp(symName, "pthread_setname_np") == 0) {
        return ret1(0);
    }
    if (std::strcmp(symName, "sem_init") == 0) {
        getOrCreateGuestSem(static_cast<uint32_t>(a0), true, static_cast<int32_t>(a2));
        return ret1(0);
    }
    if (std::strcmp(symName, "sem_destroy") == 0) {
        return ret1(0);
    }
    if (std::strcmp(symName, "sem_post") == 0) {
        auto* s = getOrCreateGuestSem(static_cast<uint32_t>(a0));
        {
            std::lock_guard<std::mutex> sl(s->mtx);
            s->count++;
        }
        s->cv.notify_one();
        return ret1(0);
    }
    if (std::strcmp(symName, "sem_wait") == 0) {
        auto* s = getOrCreateGuestSem(static_cast<uint32_t>(a0));
        std::unique_lock<std::mutex> sl(s->mtx);
        s->cv.wait(sl, [&]() { return s->count > 0; });
        s->count--;
        return ret1(0);
    }
    if (std::strcmp(symName, "sem_trywait") == 0) {
        auto* s = getOrCreateGuestSem(static_cast<uint32_t>(a0));
        std::lock_guard<std::mutex> sl(s->mtx);
        if (s->count > 0) {
            s->count--;
            return ret1(0);
        }
        errno = EAGAIN;
        syncGuestErrnoFromHost();
        return ret1(static_cast<uint64_t>(-1));
    }
    if (std::strcmp(symName, "sem_timedwait") == 0) {
        auto* s = getOrCreateGuestSem(static_cast<uint32_t>(a0));
        uint32_t tsAddr = static_cast<uint32_t>(a1);
        std::unique_lock<std::mutex> sl(s->mtx);
        if (s->count > 0) {
            s->count--;
            return ret1(0);
        }
        if (isGuestPtr(tsAddr)) {
            struct { int32_t tv_sec; int32_t tv_nsec; } ts32{};
            std::memcpy(&ts32, g_guestArenaBase + tsAddr, sizeof(ts32));
            struct timespec now{};
            clock_gettime(CLOCK_REALTIME, &now);
            int64_t diffNs = (static_cast<int64_t>(ts32.tv_sec) - now.tv_sec) * 1000000000LL + (ts32.tv_nsec - now.tv_nsec);
            if (diffNs <= 0 || !s->cv.wait_for(sl, std::chrono::nanoseconds(diffNs), [&]() { return s->count > 0; })) {
                errno = ETIMEDOUT;
                syncGuestErrnoFromHost();
                return ret1(static_cast<uint64_t>(-1));
            }
            s->count--;
            return ret1(0);
        }
        s->cv.wait(sl, [&]() { return s->count > 0; });
        s->count--;
        return ret1(0);
    }
    if (std::strcmp(symName, "sem_getvalue") == 0) {
        auto* s = getOrCreateGuestSem(static_cast<uint32_t>(a0));
        if (isGuestPtr(a1)) {
            std::lock_guard<std::mutex> sl(s->mtx);
            int32_t c = s->count;
            std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &c, 4);
        }
        return ret1(0);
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
        return ret1(static_cast<uint64_t>(r));
    }
    if (std::strcmp(symName, "pthread_getspecific") == 0) {
        pthread_key_t k{};
        {
            std::lock_guard<std::mutex> lock(g_pthreadMutex);
            auto it = g_guestKeys.find(static_cast<uint32_t>(a0));
            if (it == g_guestKeys.end()) return ret1(0);
            k = it->second;
        }
        return ret1(reinterpret_cast<uint64_t>(pthread_getspecific(k)));
    }
    if (std::strcmp(symName, "pthread_setspecific") == 0) {
        pthread_key_t k{};
        {
            std::lock_guard<std::mutex> lock(g_pthreadMutex);
            auto it = g_guestKeys.find(static_cast<uint32_t>(a0));
            if (it == g_guestKeys.end()) return ret1(22);
            k = it->second;
        }
        return ret1(static_cast<uint64_t>(pthread_setspecific(k, reinterpret_cast<const void*>(a1))));
    }

    // 5. Dynamic JIT, Signals, OS Time / Stat / Dir / Errno support
    if (std::strcmp(symName, "mmap") == 0 || std::strcmp(symName, "mmap64") == 0) {
        uint32_t len = static_cast<uint32_t>(a1);
        int flags = static_cast<int>(a3);
        int fd = static_cast<int>(readGuestArg(4, a0, a1, a2, a3, guestSp));
        off_t off = (std::strcmp(symName, "mmap64") == 0)
            ? static_cast<off_t>(u32PairToU64(readGuestArg(6, a0, a1, a2, a3, guestSp), readGuestArg(7, a0, a1, a2, a3, guestSp)))
            : static_cast<off_t>(static_cast<int32_t>(readGuestArg(5, a0, a1, a2, a3, guestSp)));
        uint32_t ptr = guestCalloc(1u, len);
        if (!ptr) return ret1(static_cast<uint64_t>(-1));
        if (fd >= 0 && !(flags & MAP_ANONYMOUS) && g_guestArenaBase && len > 0) {
            uint8_t* dst = g_guestArenaBase + ptr;
            size_t total = 0;
            while (total < len) {
                ssize_t n = pread(fd, dst + total, len - total, off + static_cast<off_t>(total));
                if (n <= 0) break;
                total += static_cast<size_t>(n);
            }
        }
        return ret1(ptr);
    }
    if (std::strcmp(symName, "munmap") == 0) {
        guestFree(static_cast<uint32_t>(a0));
        return ret1(0);
    }
    if (std::strcmp(symName, "madvise") == 0) {
        uint32_t addr32 = static_cast<uint32_t>(a0);
        uint32_t len32 = static_cast<uint32_t>(a1);
        int advice = static_cast<int>(a2);
        if (advice == MADV_DONTNEED && addr32 >= kGuestHeapStart && addr32 + len32 <= kGuestHeapEnd && g_guestArenaBase) {
            std::memset(g_guestArenaBase + addr32, 0, len32);
        }
        return ret1(0);
    }
    if (std::strcmp(symName, "mprotect") == 0) {
        uint32_t addr32 = static_cast<uint32_t>(a0);
        uint32_t len32  = static_cast<uint32_t>(a1);
        int prot        = static_cast<int>(a2);
        if ((prot & PROT_EXEC) && isGuestPtr(addr32) && len32 > 0) {
            translateDynamicJitBuffer(addr32, addr32 + len32);
        }
        return ret1(0);
    }
    if (std::strcmp(symName, "__clear_cache") == 0 || std::strcmp(symName, "__aeabi_clear_cache") == 0) {
        translateDynamicJitBuffer(static_cast<uint32_t>(a0), static_cast<uint32_t>(a1));
        return ret1(0);
    }
    if (std::strcmp(symName, "sigaction") == 0 || std::strcmp(symName, "__sigaction") == 0 || std::strcmp(symName, "rt_sigaction") == 0) {
        int r = installGuestSigAction(static_cast<int>(a0), static_cast<uint32_t>(a1), static_cast<uint32_t>(a2));
        syncGuestErrnoFromHost();
        return ret1(static_cast<uint64_t>(r));
    }
    if (std::strcmp(symName, "signal") == 0 || std::strcmp(symName, "bsd_signal") == 0) {
        int sig = static_cast<int>(a0);
        uint32_t handler = static_cast<uint32_t>(a1);
        uint32_t prev = 0;
        if (sig > 0 && sig < 64) {
            std::lock_guard<std::mutex> lock(g_signalMutex);
            prev = g_guestSigHandlers[sig].handler32;
            g_guestSigHandlers[sig] = GuestSigActionState{handler, 0};
            struct sigaction sa{};
            if (handler == 1u) sa.sa_handler = SIG_IGN;
            else if (handler == 0u) sa.sa_handler = SIG_DFL;
            else {
                sa.sa_sigaction = hostSignalTrampoline;
                sa.sa_flags = SA_SIGINFO | SA_RESTART;
            }
            sigemptyset(&sa.sa_mask);
            sigaction(sig, &sa, nullptr);
        }
        return ret1(prev);
    }
    if (std::strcmp(symName, "sigemptyset") == 0) {
        if (isGuestPtr(a0) && g_guestArenaBase) std::memset(g_guestArenaBase + static_cast<uint32_t>(a0), 0, 8);
        return ret1(0);
    }
    if (std::strcmp(symName, "sigfillset") == 0) {
        if (isGuestPtr(a0) && g_guestArenaBase) std::memset(g_guestArenaBase + static_cast<uint32_t>(a0), 0xFF, 8);
        return ret1(0);
    }
    if (std::strcmp(symName, "sigaddset") == 0 || std::strcmp(symName, "sigdelset") == 0 ||
        std::strcmp(symName, "sigprocmask") == 0 || std::strcmp(symName, "pthread_sigmask") == 0 ||
        std::strcmp(symName, "sigaltstack") == 0) {
        return ret1(0);
    }
    if (std::strcmp(symName, "sigsuspend") == 0) {
        sigset_t empty{};
        sigemptyset(&empty);
        int r = sigsuspend(&empty);
        syncGuestErrnoFromHost();
        return ret1(static_cast<uint64_t>(r));
    }
    if (std::strcmp(symName, "raise") == 0) return ret1(static_cast<uint64_t>(raise(static_cast<int>(a0))));
    if (std::strcmp(symName, "kill") == 0) return ret1(static_cast<uint64_t>(kill(static_cast<pid_t>(a0), static_cast<int>(a1))));
    if (std::strcmp(symName, "sigismember") == 0) {
        return ret1(0);
    }
    if (std::strcmp(symName, "__stack_chk_fail") == 0) {
        SHIM_LOGE("Guest triggered __stack_chk_fail()");
        std::abort();
    }
    if (std::strcmp(symName, "uname") == 0) {
        struct utsname u{};
        int r = uname(&u);
        syncGuestErrnoFromHost();
        if (r == 0 && isGuestPtr(a0) && g_guestArenaBase) {
            std::strncpy(u.machine, "armv7l", sizeof(u.machine) - 1);
            u.machine[sizeof(u.machine) - 1] = '\0';
            std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a0), &u, sizeof(u));
        }
        return ret1(static_cast<uint64_t>(r));
    }
    if (std::strcmp(symName, "localtime_r") == 0 || std::strcmp(symName, "gmtime_r") == 0 ||
        std::strcmp(symName, "localtime") == 0 || std::strcmp(symName, "gmtime") == 0) {
        time_t t = 0;
        if (std::strcmp(symName, "localtime") == 0 || std::strcmp(symName, "gmtime") == 0) {
            if (isGuestPtr(a0) && g_guestArenaBase) {
                int32_t t32 = 0;
                std::memcpy(&t32, g_guestArenaBase + static_cast<uint32_t>(a0), 4);
                t = static_cast<time_t>(t32);
            }
        } else if (isGuestPtr(a0) && g_guestArenaBase) {
            int32_t t32 = 0;
            std::memcpy(&t32, g_guestArenaBase + static_cast<uint32_t>(a0), 4);
            t = static_cast<time_t>(t32);
        }
        struct tm res{};
        bool isLocal = (std::strncmp(symName, "localtime", 9) == 0);
        struct tm* p = isLocal ? localtime_r(&t, &res) : gmtime_r(&t, &res);
        if (!p) return ret1(0);
        struct {
            int32_t tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
            int32_t tm_gmtoff;
            uint32_t tm_zone;
        } tm32{};
        tm32.tm_sec = res.tm_sec; tm32.tm_min = res.tm_min; tm32.tm_hour = res.tm_hour;
        tm32.tm_mday = res.tm_mday; tm32.tm_mon = res.tm_mon; tm32.tm_year = res.tm_year;
        tm32.tm_wday = res.tm_wday; tm32.tm_yday = res.tm_yday; tm32.tm_isdst = res.tm_isdst;
        tm32.tm_gmtoff = static_cast<int32_t>(res.tm_gmtoff);
        tm32.tm_zone = res.tm_zone ? copyHostStrToGuest(res.tm_zone) : 0;
        uint32_t dst = (std::strcmp(symName, "localtime_r") == 0 || std::strcmp(symName, "gmtime_r") == 0)
            ? static_cast<uint32_t>(a1)
            : guestMalloc(sizeof(tm32));
        if (isGuestPtr(dst) && g_guestArenaBase) {
            std::memcpy(g_guestArenaBase + dst, &tm32, sizeof(tm32));
        }
        return ret1(dst);
    }
    if (std::strcmp(symName, "setlocale") == 0) {
        const char* r = setlocale(static_cast<int>(a0), reinterpret_cast<const char*>(guestToHost(a1)));
        return ret1(r ? copyHostStrToGuest(r) : 0);
    }
    if (std::strcmp(symName, "__errno") == 0) {
        return ret1(getGuestErrno32Ptr());
    }
    if (std::strcmp(symName, "sysconf") == 0) {
        int name = static_cast<int>(a0);
        if (name == _SC_PAGESIZE || name == _SC_PAGE_SIZE) return ret1(4096u);
        return ret1(static_cast<uint64_t>(sysconf(name)));
    }
    if (std::strcmp(symName, "getauxval") == 0) {
        unsigned long type = static_cast<unsigned long>(a0);
        if (type == 6 /* AT_PAGESZ */) return ret1(4096u);
        return ret1(0);
    }
    if (std::strcmp(symName, "sched_yield") == 0) {
        return ret1(static_cast<uint64_t>(sched_yield()));
    }
    if (std::strcmp(symName, "usleep") == 0) {
        return ret1(static_cast<uint64_t>(usleep(static_cast<useconds_t>(a0))));
    }
    if (std::strcmp(symName, "nanosleep") == 0) {
        struct { int32_t tv_sec; int32_t tv_nsec; } req32{}, rem32{};
        if (isGuestPtr(a0) && g_guestArenaBase) std::memcpy(&req32, g_guestArenaBase + static_cast<uint32_t>(a0), 8);
        struct timespec req{req32.tv_sec, req32.tv_nsec}, rem{};
        int r = nanosleep(&req, &rem);
        syncGuestErrnoFromHost();
        if (isGuestPtr(a1) && g_guestArenaBase) {
            rem32.tv_sec = static_cast<int32_t>(rem.tv_sec);
            rem32.tv_nsec = static_cast<int32_t>(rem.tv_nsec);
            std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &rem32, 8);
        }
        return ret1(static_cast<uint64_t>(r));
    }
    if (std::strcmp(symName, "clock_gettime") == 0 || std::strcmp(symName, "clock_getres") == 0) {
        struct timespec ts{};
        int r = (std::strcmp(symName, "clock_gettime") == 0)
            ? clock_gettime(static_cast<clockid_t>(a0), &ts)
            : clock_getres(static_cast<clockid_t>(a0), &ts);
        syncGuestErrnoFromHost();
        if (r == 0 && isGuestPtr(a1) && g_guestArenaBase) {
            struct { int32_t tv_sec; int32_t tv_nsec; } ts32{static_cast<int32_t>(ts.tv_sec), static_cast<int32_t>(ts.tv_nsec)};
            std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &ts32, 8);
        }
        return ret1(static_cast<uint64_t>(r));
    }
    if (std::strcmp(symName, "gettimeofday") == 0) {
        struct timeval tv{};
        int r = gettimeofday(&tv, nullptr);
        syncGuestErrnoFromHost();
        if (r == 0 && isGuestPtr(a0) && g_guestArenaBase) {
            struct { int32_t tv_sec; int32_t tv_usec; } tv32{static_cast<int32_t>(tv.tv_sec), static_cast<int32_t>(tv.tv_usec)};
            std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a0), &tv32, 8);
        }
        return ret1(static_cast<uint64_t>(r));
    }
    if (std::strcmp(symName, "stat") == 0 || std::strcmp(symName, "stat64") == 0) {
        struct stat st{};
        int r = stat(reinterpret_cast<const char*>(guestToHost(a0)), &st);
        syncGuestErrnoFromHost();
        if (r == 0) writeArm32Stat(static_cast<uint32_t>(a1), st);
        return ret1(static_cast<uint64_t>(r));
    }
    if (std::strcmp(symName, "lstat") == 0 || std::strcmp(symName, "lstat64") == 0) {
        struct stat st{};
        int r = lstat(reinterpret_cast<const char*>(guestToHost(a0)), &st);
        syncGuestErrnoFromHost();
        if (r == 0) writeArm32Stat(static_cast<uint32_t>(a1), st);
        return ret1(static_cast<uint64_t>(r));
    }
    if (std::strcmp(symName, "fstat") == 0 || std::strcmp(symName, "fstat64") == 0) {
        struct stat st{};
        int r = fstat(static_cast<int>(a0), &st);
        syncGuestErrnoFromHost();
        if (r == 0) writeArm32Stat(static_cast<uint32_t>(a1), st);
        return ret1(static_cast<uint64_t>(r));
    }
    if (std::strcmp(symName, "statfs") == 0 || std::strcmp(symName, "fstatfs") == 0) {
        struct statfs sf{};
        int r = (std::strcmp(symName, "statfs") == 0)
            ? statfs(reinterpret_cast<const char*>(guestToHost(a0)), &sf)
            : fstatfs(static_cast<int>(a0), &sf);
        syncGuestErrnoFromHost();
        if (r == 0 && isGuestPtr(a1) && g_guestArenaBase) {
            struct alignas(8) {
                uint32_t f_type, f_bsize;
                uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
                int32_t f_fsid[2];
                uint32_t f_namelen, f_frsize, f_flags;
                uint32_t f_spare[4];
            } sf32{};
            sf32.f_type = static_cast<uint32_t>(sf.f_type);
            sf32.f_bsize = static_cast<uint32_t>(sf.f_bsize);
            sf32.f_blocks = sf.f_blocks;
            sf32.f_bfree = sf.f_bfree;
            sf32.f_bavail = sf.f_bavail;
            sf32.f_files = sf.f_files;
            sf32.f_ffree = sf.f_ffree;
            std::memcpy(sf32.f_fsid, &sf.f_fsid, 8);
            sf32.f_namelen = static_cast<uint32_t>(sf.f_namelen);
            sf32.f_frsize = static_cast<uint32_t>(sf.f_frsize);
            sf32.f_flags = static_cast<uint32_t>(sf.f_flags);
            std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &sf32, sizeof(sf32));
        }
        return ret1(static_cast<uint64_t>(r));
    }
    if (std::strcmp(symName, "opendir") == 0) {
        DIR* d = opendir(reinterpret_cast<const char*>(guestToHost(a0)));
        syncGuestErrnoFromHost();
        return ret1(wrapDirPtr(d));
    }
    if (std::strcmp(symName, "readdir") == 0) {
        DIR* d = unwrapDirPtr(a0);
        struct dirent* de = d ? readdir(d) : nullptr;
        syncGuestErrnoFromHost();
        if (!de) return ret1(0);
        uint32_t dst = guestMalloc(sizeof(struct dirent));
        if (dst && g_guestArenaBase) {
            std::memcpy(g_guestArenaBase + dst, de, sizeof(struct dirent));
        }
        return ret1(dst);
    }
    if (std::strcmp(symName, "closedir") == 0) {
        DIR* d = unwrapDirPtr(a0);
        if (!d) return ret1(static_cast<uint64_t>(-1));
        {
            std::lock_guard<std::mutex> lock(g_moduleMutex);
            g_dirHandles.erase(static_cast<uint32_t>(a0));
        }
        int r = closedir(d);
        syncGuestErrnoFromHost();
        return ret1(static_cast<uint64_t>(r));
    }

    // 6. Dynamic linker & libc FILE* / string-returning pointer bridging
    if (std::strcmp(symName, "strdup") == 0) {
        return ret1(copyHostStrToGuest(reinterpret_cast<const char*>(guestToHost(a0))));
    }
    if (std::strcmp(symName, "getenv") == 0) {
        const char* name = reinterpret_cast<const char*>(guestToHost(a0));
        return ret1(name ? copyHostStrToGuest(std::getenv(name)) : 0);
    }
    if (std::strcmp(symName, "strerror") == 0) {
        return ret1(copyHostStrToGuest(std::strerror(static_cast<int>(a0))));
    }
    if (std::strcmp(symName, "fopen") == 0) {
        FILE* f = std::fopen(reinterpret_cast<const char*>(guestToHost(a0)), reinterpret_cast<const char*>(guestToHost(a1)));
        syncGuestErrnoFromHost();
        return ret1(wrapFilePtr(f));
    }
    if (std::strcmp(symName, "fdopen") == 0) {
        FILE* f = fdopen(static_cast<int>(a0), reinterpret_cast<const char*>(guestToHost(a1)));
        syncGuestErrnoFromHost();
        return ret1(wrapFilePtr(f));
    }
    if (std::strcmp(symName, "fclose") == 0) {
        FILE* f = unwrapFilePtr(a0);
        if (!f) return ret1(static_cast<uint64_t>(EOF));
        {
            std::lock_guard<std::mutex> lock(g_moduleMutex);
            g_fileHandles.erase(static_cast<uint32_t>(a0));
        }
        return ret1(static_cast<uint64_t>(std::fclose(f)));
    }
    if (std::strcmp(symName, "fread") == 0) {
        FILE* f = unwrapFilePtr(a3);
        return ret1(f ? std::fread(guestToHost(a0), static_cast<size_t>(a1), static_cast<size_t>(a2), f) : 0);
    }
    if (std::strcmp(symName, "fwrite") == 0) {
        FILE* f = unwrapFilePtr(a3);
        return ret1(f ? std::fwrite(guestToHost(a0), static_cast<size_t>(a1), static_cast<size_t>(a2), f) : 0);
    }
    if (std::strcmp(symName, "fseek") == 0) {
        FILE* f = unwrapFilePtr(a0);
        return ret1(f ? static_cast<uint64_t>(std::fseek(f, static_cast<long>(static_cast<int32_t>(a1)), static_cast<int>(a2))) : static_cast<uint64_t>(-1));
    }
    if (std::strcmp(symName, "ftell") == 0) {
        FILE* f = unwrapFilePtr(a0);
        return ret1(f ? static_cast<uint64_t>(std::ftell(f)) : static_cast<uint64_t>(-1));
    }
    if (std::strcmp(symName, "feof") == 0) {
        FILE* f = unwrapFilePtr(a0);
        return ret1(f ? static_cast<uint64_t>(std::feof(f)) : 1);
    }
    if (std::strcmp(symName, "ferror") == 0) {
        FILE* f = unwrapFilePtr(a0);
        return ret1(f ? static_cast<uint64_t>(std::ferror(f)) : 1);
    }
    if (std::strcmp(symName, "fflush") == 0) {
        FILE* f = unwrapFilePtr(a0);
        return ret1(f ? static_cast<uint64_t>(std::fflush(f)) : 0);
    }
    if (std::strcmp(symName, "fgets") == 0) {
        FILE* f = unwrapFilePtr(a2);
        if (!f || !guestToHost(a0)) return ret1(0);
        char* r = std::fgets(reinterpret_cast<char*>(guestToHost(a0)), static_cast<int>(a1), f);
        return ret1(r ? a0 : 0);
    }
    if (std::strcmp(symName, "fprintf") == 0) {
        FILE* f = unwrapFilePtr(a0);
        const char* fmt = reinterpret_cast<const char*>(guestToHost(a1));
        std::string s = formatGuestPrintf(fmt, 2, a0, a1, a2, a3, guestSp);
        if (f) std::fwrite(s.data(), 1, s.size(), f);
        return ret1(s.size());
    }
    if (std::strcmp(symName, "dlopen") == 0) {
        const char* rawPath = reinterpret_cast<const char*>(guestToHost(a0));
        std::string resolvedPath = rawPath ? rawPath : "";
        if (resolvedPath.rfind("/system/lib/", 0) == 0) {
            resolvedPath.replace(0, 12, "/system/lib64/");
        } else if (resolvedPath.rfind("/vendor/lib/", 0) == 0) {
            resolvedPath.replace(0, 12, "/vendor/lib64/");
        } else if (resolvedPath.rfind("/system/vendor/lib/", 0) == 0) {
            resolvedPath.replace(0, 19, "/system/vendor/lib64/");
        }
        const char* path = rawPath ? resolvedPath.c_str() : nullptr;
        void* h = dlopen(path, static_cast<int>(a1));
        if (!h && path) {
            const char* slash = std::strrchr(path, '/');
            if (slash && slash[1] != '\0') {
                h = dlopen(slash + 1, static_cast<int>(a1));
            }
        }
        __android_log_print(ANDROID_LOG_INFO, "EmuxShim64", "dlopen(%s -> %s) -> %p",
                            rawPath ? rawPath : "(null)", path ? path : "(null)", h);
        if (!h) return ret1(0);
        std::lock_guard<std::mutex> lock(g_moduleMutex);
        uint32_t tok = kDlopenTokenBase + g_nextDlopenId * 4u;
        g_nextDlopenId++;
        g_dlopenHandles[tok] = h;
        return ret1(tok);
    }
    if (std::strcmp(symName, "dlerror") == 0) {
        const char* e = dlerror();
        return ret1(e ? copyHostStrToGuest(e) : 0);
    }
    if (std::strcmp(symName, "dlclose") == 0) {
        void* h = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_moduleMutex);
            auto it = g_dlopenHandles.find(static_cast<uint32_t>(a0));
            if (it != g_dlopenHandles.end()) {
                h = it->second;
                g_dlopenHandles.erase(it);
            }
        }
        return ret1(h ? static_cast<uint64_t>(dlclose(h)) : 0);
    }
    if (std::strcmp(symName, "dl_unwind_find_exidx") == 0 || std::strcmp(symName, "__gnu_Unwind_Find_exidx") == 0) {
        uint32_t pc = static_cast<uint32_t>(a0);
        uint32_t exidx = 0;
        uint32_t count = 0;
        {
            std::lock_guard<std::mutex> lock(g_moduleMutex);
            for (const auto& mod : g_modules) {
                if (mod.exidxVaddr != 0 && pc >= mod.guestMinVaddr && pc < mod.guestMaxVaddr) {
                    exidx = mod.exidxVaddr;
                    count = mod.exidxCount;
                    break;
                }
            }
        }
        if (isGuestPtr(a1) && g_guestArenaBase) {
            std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &count, 4);
        }
        return ret1(exidx);
    }
    if (std::strcmp(symName, "dlsym") == 0 || std::strcmp(symName, "eglGetProcAddress") == 0) {
        const char* targetSym = reinterpret_cast<const char*>(guestToHost(std::strcmp(symName, "dlsym") == 0 ? a1 : a0));
        if (!targetSym) return ret1(0);
        std::lock_guard<std::mutex> lock(g_moduleMutex);
        if (std::strcmp(symName, "dlsym") == 0) {
            auto hIt = g_dlopenHandles.find(static_cast<uint32_t>(a0));
            if (hIt != g_dlopenHandles.end() && hIt->second) {
                void* realSym = dlsym(hIt->second, targetSym);
                if (!realSym) {
                    SHIM_LOGI("dlsym(handle=0x%x, %s) -> 0 (not in target .so)",
                              static_cast<uint32_t>(a0), targetSym);
                    return ret1(0);
                }
            }
        }
        auto expIt = g_guestExports.find(targetSym);
        if (expIt != g_guestExports.end()) {
            SHIM_LOGI("%s(%s) -> guestExport 0x%x", symName, targetSym, expIt->second);
            return ret1(expIt->second);
        }
        uint32_t tok = internImportTokenLocked(targetSym);
        SHIM_LOGI("%s(%s) -> importToken 0x%x", symName, targetSym, tok);
        return ret1(tok);
    }

    // 6b. ARM32 softfp -> AArch64 AAPCS64 float/double ABI marshaling (libm & GLESv2)
    if (std::strcmp(symName, "sinf") == 0)   return ret1(f32ToU64(std::sin(u32ToF32(a0))));
    if (std::strcmp(symName, "cosf") == 0)   return ret1(f32ToU64(std::cos(u32ToF32(a0))));
    if (std::strcmp(symName, "tanf") == 0)   return ret1(f32ToU64(std::tan(u32ToF32(a0))));
    if (std::strcmp(symName, "asinf") == 0)  return ret1(f32ToU64(std::asin(u32ToF32(a0))));
    if (std::strcmp(symName, "acosf") == 0)  return ret1(f32ToU64(std::acos(u32ToF32(a0))));
    if (std::strcmp(symName, "atanf") == 0)  return ret1(f32ToU64(std::atan(u32ToF32(a0))));
    if (std::strcmp(symName, "atan2f") == 0) return ret1(f32ToU64(std::atan2(u32ToF32(a0), u32ToF32(a1))));
    if (std::strcmp(symName, "sqrtf") == 0)  return ret1(f32ToU64(std::sqrt(u32ToF32(a0))));
    if (std::strcmp(symName, "powf") == 0)   return ret1(f32ToU64(std::pow(u32ToF32(a0), u32ToF32(a1))));
    if (std::strcmp(symName, "expf") == 0)   return ret1(f32ToU64(std::exp(u32ToF32(a0))));
    if (std::strcmp(symName, "exp2f") == 0)  return ret1(f32ToU64(std::exp2(u32ToF32(a0))));
    if (std::strcmp(symName, "logf") == 0)   return ret1(f32ToU64(std::log(u32ToF32(a0))));
    if (std::strcmp(symName, "log2f") == 0)  return ret1(f32ToU64(std::log2(u32ToF32(a0))));
    if (std::strcmp(symName, "log10f") == 0) return ret1(f32ToU64(std::log10(u32ToF32(a0))));
    if (std::strcmp(symName, "floorf") == 0) return ret1(f32ToU64(std::floor(u32ToF32(a0))));
    if (std::strcmp(symName, "ceilf") == 0)  return ret1(f32ToU64(std::ceil(u32ToF32(a0))));
    if (std::strcmp(symName, "roundf") == 0) return ret1(f32ToU64(std::round(u32ToF32(a0))));
    if (std::strcmp(symName, "truncf") == 0) return ret1(f32ToU64(std::trunc(u32ToF32(a0))));
    if (std::strcmp(symName, "fabsf") == 0)  return ret1(f32ToU64(std::fabs(u32ToF32(a0))));
    if (std::strcmp(symName, "fmodf") == 0)  return ret1(f32ToU64(std::fmod(u32ToF32(a0), u32ToF32(a1))));
    if (std::strcmp(symName, "hypotf") == 0) return ret1(f32ToU64(std::hypot(u32ToF32(a0), u32ToF32(a1))));
    if (std::strcmp(symName, "sinhf") == 0)  return ret1(f32ToU64(std::sinh(u32ToF32(a0))));
    if (std::strcmp(symName, "coshf") == 0)  return ret1(f32ToU64(std::cosh(u32ToF32(a0))));
    if (std::strcmp(symName, "tanhf") == 0)  return ret1(f32ToU64(std::tanh(u32ToF32(a0))));
    if (std::strcmp(symName, "ldexpf") == 0) return ret1(f32ToU64(std::ldexp(u32ToF32(a0), static_cast<int>(a1))));
    if (std::strcmp(symName, "__isnanf") == 0) return ret1(std::isnan(u32ToF32(a0)) ? 1u : 0u);

    if (std::strcmp(symName, "sin") == 0)   return f64ToRet2(std::sin(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "cos") == 0)   return f64ToRet2(std::cos(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "tan") == 0)   return f64ToRet2(std::tan(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "asin") == 0)  return f64ToRet2(std::asin(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "acos") == 0)  return f64ToRet2(std::acos(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "atan") == 0)  return f64ToRet2(std::atan(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "atan2") == 0) return f64ToRet2(std::atan2(u64PairToF64(a0, a1), u64PairToF64(a2, a3)));
    if (std::strcmp(symName, "sqrt") == 0)  return f64ToRet2(std::sqrt(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "pow") == 0)   return f64ToRet2(std::pow(u64PairToF64(a0, a1), u64PairToF64(a2, a3)));
    if (std::strcmp(symName, "exp") == 0)   return f64ToRet2(std::exp(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "exp2") == 0)  return f64ToRet2(std::exp2(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "log") == 0)   return f64ToRet2(std::log(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "log2") == 0)  return f64ToRet2(std::log2(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "log10") == 0) return f64ToRet2(std::log10(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "floor") == 0) return f64ToRet2(std::floor(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "ceil") == 0)  return f64ToRet2(std::ceil(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "round") == 0) return f64ToRet2(std::round(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "trunc") == 0) return f64ToRet2(std::trunc(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "fabs") == 0)  return f64ToRet2(std::fabs(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "fmod") == 0)  return f64ToRet2(std::fmod(u64PairToF64(a0, a1), u64PairToF64(a2, a3)));
    if (std::strcmp(symName, "hypot") == 0) return f64ToRet2(std::hypot(u64PairToF64(a0, a1), u64PairToF64(a2, a3)));
    if (std::strcmp(symName, "sinh") == 0)  return f64ToRet2(std::sinh(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "cosh") == 0)  return f64ToRet2(std::cosh(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "tanh") == 0)  return f64ToRet2(std::tanh(u64PairToF64(a0, a1)));
    if (std::strcmp(symName, "ldexp") == 0) return f64ToRet2(std::ldexp(u64PairToF64(a0, a1), static_cast<int>(a2)));
    if (std::strcmp(symName, "isnan") == 0 || std::strcmp(symName, "__isnan") == 0) return ret1(std::isnan(u64PairToF64(a0, a1)) ? 1u : 0u);
    if (std::strcmp(symName, "isinf") == 0 || std::strcmp(symName, "__isinf") == 0) return ret1(std::isinf(u64PairToF64(a0, a1)) ? 1u : 0u);
    if (std::strcmp(symName, "isfinite") == 0) return ret1(std::isfinite(u64PairToF64(a0, a1)) ? 1u : 0u);

    // 6c. Android NDK 32->64 opaque handle wrappers & EGL/GLES handle safe forwarding
    if (std::strcmp(symName, "AAssetManager_fromJava") == 0) {
        return ret1(wrapNdkPtr(AAssetManager_fromJava(resolveJniEnvFrom32(a0), unwrapJniHandle<jobject>(a1))));
    }
    if (std::strcmp(symName, "AAssetManager_openDir") == 0) {
        return ret1(wrapNdkPtr(AAssetManager_openDir(unwrapNdkPtr<AAssetManager*>(a0), reinterpret_cast<const char*>(guestToHost(a1)))));
    }
    if (std::strcmp(symName, "AAssetManager_open") == 0) {
        return ret1(wrapNdkPtr(AAssetManager_open(unwrapNdkPtr<AAssetManager*>(a0), reinterpret_cast<const char*>(guestToHost(a1)), static_cast<int>(a2))));
    }
    if (std::strcmp(symName, "AAssetDir_getNextFileName") == 0) {
        const char* nm = AAssetDir_getNextFileName(unwrapNdkPtr<AAssetDir*>(a0));
        return ret1(copyHostStrToGuest(nm));
    }
    if (std::strcmp(symName, "AAssetDir_rewind") == 0) {
        AAssetDir_rewind(unwrapNdkPtr<AAssetDir*>(a0));
        return ret1(0);
    }
    if (std::strcmp(symName, "AAssetDir_close") == 0) {
        AAssetDir_close(unwrapNdkPtr<AAssetDir*>(a0));
        return ret1(0);
    }
    if (std::strcmp(symName, "AAsset_read") == 0) {
        return ret1(static_cast<uint64_t>(AAsset_read(unwrapNdkPtr<AAsset*>(a0), guestToHost(a1), static_cast<size_t>(a2))));
    }
    if (std::strcmp(symName, "AAsset_seek") == 0) {
        return ret1(static_cast<uint64_t>(AAsset_seek(unwrapNdkPtr<AAsset*>(a0), static_cast<off_t>(static_cast<int32_t>(a1)), static_cast<int>(a2))));
    }
    if (std::strcmp(symName, "AAsset_seek64") == 0) {
        uint32_t idx = 1;
        off64_t off = static_cast<off64_t>(readGuestU64AlignedArg(idx, a0, a1, a2, a3, guestSp));
        int whence = static_cast<int>(readGuestArg(idx, a0, a1, a2, a3, guestSp));
        return s64ToRet2(AAsset_seek64(unwrapNdkPtr<AAsset*>(a0), off, whence));
    }
    if (std::strcmp(symName, "AAsset_close") == 0) {
        AAsset* asset = unwrapNdkPtr<AAsset*>(a0);
        uint32_t cached = 0;
        {
            std::lock_guard<std::mutex> lock(g_moduleMutex);
            auto it = g_assetBufferCache.find(asset);
            if (it != g_assetBufferCache.end()) {
                cached = it->second;
                g_assetBufferCache.erase(it);
            }
        }
        if (cached) guestFree(cached);
        if (asset) AAsset_close(asset);
        return ret1(0);
    }
    if (std::strcmp(symName, "AAsset_getBuffer") == 0) {
        AAsset* asset = unwrapNdkPtr<AAsset*>(a0);
        if (!asset) return ret1(0);
        {
            std::lock_guard<std::mutex> lock(g_moduleMutex);
            auto it = g_assetBufferCache.find(asset);
            if (it != g_assetBufferCache.end()) return ret1(it->second);
        }
        const void* buf = AAsset_getBuffer(asset);
        off_t len = AAsset_getLength(asset);
        if (!buf || len <= 0) return ret1(0);
        uint32_t gPtr = guestMalloc(static_cast<uint32_t>(len));
        if (gPtr && g_guestArenaBase) {
            std::memcpy(g_guestArenaBase + gPtr, buf, static_cast<size_t>(len));
            std::lock_guard<std::mutex> lock(g_moduleMutex);
            g_assetBufferCache[asset] = gPtr;
        }
        return ret1(gPtr);
    }
    if (std::strcmp(symName, "AAsset_getLength") == 0) return ret1(static_cast<uint64_t>(AAsset_getLength(unwrapNdkPtr<AAsset*>(a0))));
    if (std::strcmp(symName, "AAsset_getLength64") == 0) return s64ToRet2(AAsset_getLength64(unwrapNdkPtr<AAsset*>(a0)));
    if (std::strcmp(symName, "AAsset_getRemainingLength") == 0) return ret1(static_cast<uint64_t>(AAsset_getRemainingLength(unwrapNdkPtr<AAsset*>(a0))));
    if (std::strcmp(symName, "AAsset_getRemainingLength64") == 0) return s64ToRet2(AAsset_getRemainingLength64(unwrapNdkPtr<AAsset*>(a0)));
    if (std::strcmp(symName, "AAsset_openFileDescriptor") == 0) {
        off_t start = 0, len = 0;
        int fd = AAsset_openFileDescriptor(unwrapNdkPtr<AAsset*>(a0), &start, &len);
        if (isGuestPtr(a1) && g_guestArenaBase) { int32_t s32 = static_cast<int32_t>(start); std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &s32, 4); }
        if (isGuestPtr(a2) && g_guestArenaBase) { int32_t l32 = static_cast<int32_t>(len); std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a2), &l32, 4); }
        return ret1(static_cast<uint64_t>(fd));
    }
    if (std::strcmp(symName, "AAsset_openFileDescriptor64") == 0) {
        off64_t start = 0, len = 0;
        int fd = AAsset_openFileDescriptor64(unwrapNdkPtr<AAsset*>(a0), &start, &len);
        if (isGuestPtr(a1) && g_guestArenaBase) std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &start, 8);
        if (isGuestPtr(a2) && g_guestArenaBase) std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a2), &len, 8);
        return ret1(static_cast<uint64_t>(fd));
    }
    if (std::strcmp(symName, "AAsset_isAllocated") == 0) return ret1(static_cast<uint64_t>(AAsset_isAllocated(unwrapNdkPtr<AAsset*>(a0))));
    if (std::strcmp(symName, "ANativeWindow_fromSurface") == 0) {
        return ret1(wrapNdkPtr(ANativeWindow_fromSurface(resolveJniEnvFrom32(a0), unwrapJniHandle<jobject>(a1))));
    }
    if (std::strcmp(symName, "ANativeWindow_acquire") == 0) { ANativeWindow_acquire(unwrapNdkPtr<ANativeWindow*>(a0)); return ret1(0); }
    if (std::strcmp(symName, "ANativeWindow_release") == 0) { ANativeWindow_release(unwrapNdkPtr<ANativeWindow*>(a0)); return ret1(0); }
    if (std::strcmp(symName, "ANativeWindow_getWidth") == 0) return ret1(static_cast<uint64_t>(ANativeWindow_getWidth(unwrapNdkPtr<ANativeWindow*>(a0))));
    if (std::strcmp(symName, "ANativeWindow_getHeight") == 0) return ret1(static_cast<uint64_t>(ANativeWindow_getHeight(unwrapNdkPtr<ANativeWindow*>(a0))));
    if (std::strcmp(symName, "ANativeWindow_getFormat") == 0) return ret1(static_cast<uint64_t>(ANativeWindow_getFormat(unwrapNdkPtr<ANativeWindow*>(a0))));
    if (std::strcmp(symName, "ANativeWindow_setBuffersGeometry") == 0) {
        return ret1(static_cast<uint64_t>(ANativeWindow_setBuffersGeometry(unwrapNdkPtr<ANativeWindow*>(a0), static_cast<int32_t>(a1), static_cast<int32_t>(a2), static_cast<int32_t>(a3))));
    }
    if (std::strcmp(symName, "AConfiguration_new") == 0) return ret1(wrapNdkPtr(AConfiguration_new()));
    if (std::strcmp(symName, "AConfiguration_delete") == 0) { AConfiguration_delete(unwrapNdkPtr<AConfiguration*>(a0)); return ret1(0); }
    if (std::strcmp(symName, "AConfiguration_fromAssetManager") == 0) { AConfiguration_fromAssetManager(unwrapNdkPtr<AConfiguration*>(a0), unwrapNdkPtr<AAssetManager*>(a1)); return ret1(0); }
    if (std::strcmp(symName, "AConfiguration_getLanguage") == 0) { AConfiguration_getLanguage(unwrapNdkPtr<AConfiguration*>(a0), reinterpret_cast<char*>(guestToHost(a1))); return ret1(0); }
    if (std::strcmp(symName, "AConfiguration_getCountry") == 0) { AConfiguration_getCountry(unwrapNdkPtr<AConfiguration*>(a0), reinterpret_cast<char*>(guestToHost(a1))); return ret1(0); }
    if (std::strcmp(symName, "AConfiguration_getOrientation") == 0) return ret1(static_cast<uint64_t>(AConfiguration_getOrientation(unwrapNdkPtr<AConfiguration*>(a0))));
    if (std::strcmp(symName, "AConfiguration_getDensity") == 0) return ret1(static_cast<uint64_t>(AConfiguration_getDensity(unwrapNdkPtr<AConfiguration*>(a0))));
    if (std::strcmp(symName, "AConfiguration_getSdkVersion") == 0) return ret1(static_cast<uint64_t>(AConfiguration_getSdkVersion(unwrapNdkPtr<AConfiguration*>(a0))));
    if (std::strcmp(symName, "ALooper_forThread") == 0) return ret1(wrapNdkPtr(ALooper_forThread()));
    if (std::strcmp(symName, "ALooper_prepare") == 0) return ret1(wrapNdkPtr(ALooper_prepare(static_cast<int>(a0))));
    if (std::strcmp(symName, "ALooper_acquire") == 0) { ALooper_acquire(unwrapNdkPtr<ALooper*>(a0)); return ret1(0); }
    if (std::strcmp(symName, "ALooper_release") == 0) { ALooper_release(unwrapNdkPtr<ALooper*>(a0)); return ret1(0); }
    if (std::strcmp(symName, "ALooper_wake") == 0) { ALooper_wake(unwrapNdkPtr<ALooper*>(a0)); return ret1(0); }
    if (std::strcmp(symName, "ALooper_pollAll") == 0 || std::strcmp(symName, "ALooper_pollOnce") == 0) {
        int* fd = reinterpret_cast<int*>(guestToHost(a1));
        int* ev = reinterpret_cast<int*>(guestToHost(a2));
        int r = (std::strcmp(symName, "ALooper_pollAll") == 0)
            ? ALooper_pollAll(static_cast<int>(a0), fd, ev, nullptr)
            : ALooper_pollOnce(static_cast<int>(a0), fd, ev, nullptr);
        return ret1(static_cast<uint64_t>(r));
    }
    if (std::strcmp(symName, "ANativeActivity_finish") == 0 ||
        std::strcmp(symName, "ANativeActivity_setWindowFormat") == 0 ||
        std::strcmp(symName, "ANativeActivity_setWindowFlags") == 0 ||
        std::strcmp(symName, "ANativeActivity_showSoftInput") == 0 ||
        std::strcmp(symName, "ANativeActivity_hideSoftInput") == 0) {
        ANativeActivity* hostAct = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_nativeActMutex);
            auto it = g_nativeActByGuest.find(static_cast<uint32_t>(a0));
            if (it != g_nativeActByGuest.end()) hostAct = it->second.hostAct;
        }
        if (hostAct) {
            if (std::strcmp(symName, "ANativeActivity_finish") == 0) ANativeActivity_finish(hostAct);
            else if (std::strcmp(symName, "ANativeActivity_setWindowFormat") == 0) ANativeActivity_setWindowFormat(hostAct, static_cast<int32_t>(a1));
            else if (std::strcmp(symName, "ANativeActivity_setWindowFlags") == 0) ANativeActivity_setWindowFlags(hostAct, static_cast<uint32_t>(a1), static_cast<uint32_t>(a2));
            else if (std::strcmp(symName, "ANativeActivity_showSoftInput") == 0) ANativeActivity_showSoftInput(hostAct, static_cast<uint32_t>(a1));
            else ANativeActivity_hideSoftInput(hostAct, static_cast<uint32_t>(a1));
        }
        return ret1(0);
    }
    if (std::strcmp(symName, "AInputQueue_attachLooper") == 0) {
        AInputQueue_attachLooper(unwrapNdkPtr<AInputQueue*>(a0), unwrapNdkPtr<ALooper*>(a1), static_cast<int>(a2), nullptr, nullptr);
        return ret1(0);
    }
    if (std::strcmp(symName, "AInputQueue_detachLooper") == 0) { AInputQueue_detachLooper(unwrapNdkPtr<AInputQueue*>(a0)); return ret1(0); }
    if (std::strcmp(symName, "AInputQueue_hasEvents") == 0) return ret1(static_cast<uint64_t>(AInputQueue_hasEvents(unwrapNdkPtr<AInputQueue*>(a0))));
    if (std::strcmp(symName, "AInputQueue_getEvent") == 0) {
        AInputEvent* ev = nullptr;
        int32_t r = AInputQueue_getEvent(unwrapNdkPtr<AInputQueue*>(a0), &ev);
        if (r >= 0 && ev && isGuestPtr(a1) && g_guestArenaBase) {
            uint32_t tok = wrapNdkPtr(ev);
            std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &tok, 4);
        }
        return ret1(static_cast<uint64_t>(r));
    }
    if (std::strcmp(symName, "AInputQueue_preDispatchEvent") == 0) {
        return ret1(static_cast<uint64_t>(AInputQueue_preDispatchEvent(unwrapNdkPtr<AInputQueue*>(a0), unwrapNdkPtr<AInputEvent*>(a1))));
    }
    if (std::strcmp(symName, "AInputQueue_finishEvent") == 0) {
        AInputQueue_finishEvent(unwrapNdkPtr<AInputQueue*>(a0), unwrapNdkPtr<AInputEvent*>(a1), static_cast<int>(a2));
        return ret1(0);
    }
    if (std::strcmp(symName, "AInputEvent_getType") == 0) return ret1(static_cast<uint64_t>(AInputEvent_getType(unwrapNdkPtr<const AInputEvent*>(a0))));
    if (std::strcmp(symName, "AInputEvent_getSource") == 0) return ret1(static_cast<uint64_t>(AInputEvent_getSource(unwrapNdkPtr<const AInputEvent*>(a0))));
    if (std::strcmp(symName, "AMotionEvent_getAction") == 0) return ret1(static_cast<uint64_t>(AMotionEvent_getAction(unwrapNdkPtr<const AInputEvent*>(a0))));
    if (std::strcmp(symName, "AMotionEvent_getPointerCount") == 0) return ret1(static_cast<uint64_t>(AMotionEvent_getPointerCount(unwrapNdkPtr<const AInputEvent*>(a0))));
    if (std::strcmp(symName, "AMotionEvent_getPointerId") == 0) return ret1(static_cast<uint64_t>(AMotionEvent_getPointerId(unwrapNdkPtr<const AInputEvent*>(a0), static_cast<size_t>(a1))));
    if (std::strcmp(symName, "AMotionEvent_getX") == 0) return ret1(f32ToU64(AMotionEvent_getX(unwrapNdkPtr<const AInputEvent*>(a0), static_cast<size_t>(a1))));
    if (std::strcmp(symName, "AMotionEvent_getY") == 0) return ret1(f32ToU64(AMotionEvent_getY(unwrapNdkPtr<const AInputEvent*>(a0), static_cast<size_t>(a1))));
    if (std::strcmp(symName, "AMotionEvent_getRawX") == 0) return ret1(f32ToU64(AMotionEvent_getRawX(unwrapNdkPtr<const AInputEvent*>(a0), static_cast<size_t>(a1))));
    if (std::strcmp(symName, "AMotionEvent_getRawY") == 0) return ret1(f32ToU64(AMotionEvent_getRawY(unwrapNdkPtr<const AInputEvent*>(a0), static_cast<size_t>(a1))));
    if (std::strcmp(symName, "AMotionEvent_getPressure") == 0) return ret1(f32ToU64(AMotionEvent_getPressure(unwrapNdkPtr<const AInputEvent*>(a0), static_cast<size_t>(a1))));
    if (std::strcmp(symName, "AMotionEvent_getSize") == 0) return ret1(f32ToU64(AMotionEvent_getSize(unwrapNdkPtr<const AInputEvent*>(a0), static_cast<size_t>(a1))));
    if (std::strcmp(symName, "AMotionEvent_getAxisValue") == 0) return ret1(f32ToU64(AMotionEvent_getAxisValue(unwrapNdkPtr<const AInputEvent*>(a0), static_cast<int32_t>(a1), static_cast<size_t>(a2))));
    if (std::strcmp(symName, "AKeyEvent_getAction") == 0) return ret1(static_cast<uint64_t>(AKeyEvent_getAction(unwrapNdkPtr<const AInputEvent*>(a0))));
    if (std::strcmp(symName, "AKeyEvent_getKeyCode") == 0) return ret1(static_cast<uint64_t>(AKeyEvent_getKeyCode(unwrapNdkPtr<const AInputEvent*>(a0))));

    if (std::strcmp(symName, "slCreateEngine") == 0) {
        uint32_t numOpts = static_cast<uint32_t>(a1);
        uint32_t opts32 = static_cast<uint32_t>(a2);
        uint32_t numIfs = static_cast<uint32_t>(a3);
        uint32_t ids32 = static_cast<uint32_t>(readGuestArg(4, a0, a1, a2, a3, guestSp));
        uint32_t req32 = static_cast<uint32_t>(readGuestArg(5, a0, a1, a2, a3, guestSp));
        std::vector<SLInterfaceID> iids(numIfs, nullptr);
        if (numIfs > 0 && isGuestPtr(ids32) && g_guestArenaBase) {
            for (uint32_t i = 0; i < numIfs; ++i) {
                uint32_t idPtr = 0;
                std::memcpy(&idPtr, g_guestArenaBase + ids32 + i * 4u, 4);
                iids[i] = unwrapSlIid(idPtr);
            }
        }
        SLObjectItf eng = nullptr;
        SLresult r = slCreateEngine(
            &eng,
            numOpts,
            reinterpret_cast<const SLEngineOption*>(guestToHost(opts32)),
            numIfs,
            numIfs ? iids.data() : nullptr,
            reinterpret_cast<const SLboolean*>(guestToHost(req32))
        );
        if (r == SL_RESULT_SUCCESS && eng && isGuestPtr(a0) && g_guestArenaBase) {
            uint32_t tok = wrapSlItf(eng, kSlObjItf);
            std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a0), &tok, 4);
        }
        return ret1(r);
    }

    // 6d. EGL pointer/config safe bridging (prevents 64-bit handle truncation & EGLConfig array size mismatch)
    if (std::strcmp(symName, "eglGetDisplay") == 0) {
        using Fn = void* (*)(void*);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "eglGetDisplay"));
        return ret1(fn ? wrapNdkPtr(fn(guestToHost(a0))) : 0);
    }
    if (std::strcmp(symName, "eglInitialize") == 0) {
        using Fn = uint32_t (*)(void*, int32_t*, int32_t*);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "eglInitialize"));
        return ret1(fn ? fn(unwrapNdkPtr<void*>(a0), reinterpret_cast<int32_t*>(guestToHost(a1)), reinterpret_cast<int32_t*>(guestToHost(a2))) : 0);
    }
    if (std::strcmp(symName, "eglTerminate") == 0) {
        using Fn = uint32_t (*)(void*);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "eglTerminate"));
        return ret1(fn ? fn(unwrapNdkPtr<void*>(a0)) : 0);
    }
    if (std::strcmp(symName, "eglChooseConfig") == 0) {
        using Fn = uint32_t (*)(void*, const int32_t*, void**, int32_t, int32_t*);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "eglChooseConfig"));
        uint64_t a4 = readGuestArg(4, a0, a1, a2, a3, guestSp);
        int32_t cfgSz = static_cast<int32_t>(a3);
        if (!fn || cfgSz <= 0 || !isGuestPtr(a2)) return ret1(fn ? fn(unwrapNdkPtr<void*>(a0), reinterpret_cast<const int32_t*>(guestToHost(a1)), nullptr, 0, reinterpret_cast<int32_t*>(guestToHost(a4))) : 0);
        std::vector<void*> cfgs64(static_cast<size_t>(cfgSz), nullptr);
        int32_t count = 0;
        uint32_t ok = fn(unwrapNdkPtr<void*>(a0), reinterpret_cast<const int32_t*>(guestToHost(a1)), cfgs64.data(), cfgSz, &count);
        if (ok && g_guestArenaBase) {
            for (int32_t i = 0; i < std::min(count, cfgSz); ++i) {
                uint32_t tok = wrapNdkPtr(cfgs64[i]);
                std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a2) + static_cast<uint32_t>(i) * 4u, &tok, 4);
            }
            if (isGuestPtr(a4)) std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a4), &count, 4);
        }
        return ret1(ok);
    }
    if (std::strcmp(symName, "eglGetConfigAttrib") == 0) {
        using Fn = uint32_t (*)(void*, void*, int32_t, int32_t*);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "eglGetConfigAttrib"));
        return ret1(fn ? fn(unwrapNdkPtr<void*>(a0), unwrapNdkPtr<void*>(a1), static_cast<int32_t>(a2), reinterpret_cast<int32_t*>(guestToHost(a3))) : 0);
    }
    if (std::strcmp(symName, "eglCreateWindowSurface") == 0) {
        using Fn = void* (*)(void*, void*, void*, const int32_t*);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, symName));
        void* surf = fn ? fn(
            unwrapNdkPtr<void*>(a0),
            unwrapNdkPtr<void*>(a1),
            unwrapNdkPtr<void*>(a2),
            reinterpret_cast<const int32_t*>(guestToHost(a3))
        ) : nullptr;
        uint32_t tok = wrapNdkPtr(surf);
        SHIM_LOGI("eglCreateWindowSurface(dpy=0x%x, cfg=0x%x, win=0x%x) -> %p (tok=0x%x)",
                  static_cast<uint32_t>(a0), static_cast<uint32_t>(a1), static_cast<uint32_t>(a2), surf, tok);
        return ret1(tok);
    }
    if (std::strcmp(symName, "eglCreatePbufferSurface") == 0) {
        using Fn = void* (*)(void*, void*, const int32_t*);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, symName));
        return ret1(fn ? wrapNdkPtr(fn(
            unwrapNdkPtr<void*>(a0),
            unwrapNdkPtr<void*>(a1),
            reinterpret_cast<const int32_t*>(guestToHost(a2))
        )) : 0);
    }
    if (std::strcmp(symName, "eglCreateContext") == 0) {
        using Fn = void* (*)(void*, void*, void*, const int32_t*);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "eglCreateContext"));
        void* ctx = fn ? fn(unwrapNdkPtr<void*>(a0), unwrapNdkPtr<void*>(a1), unwrapNdkPtr<void*>(a2), reinterpret_cast<const int32_t*>(guestToHost(a3))) : nullptr;
        uint32_t tok = wrapNdkPtr(ctx);
        SHIM_LOGI("eglCreateContext(dpy=0x%x, cfg=0x%x) -> %p (tok=0x%x)",
                  static_cast<uint32_t>(a0), static_cast<uint32_t>(a1), ctx, tok);
        return ret1(tok);
    }
    if (std::strcmp(symName, "eglMakeCurrent") == 0) {
        using Fn = uint32_t (*)(void*, void*, void*, void*);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "eglMakeCurrent"));
        uint32_t ok = fn ? fn(unwrapNdkPtr<void*>(a0), unwrapNdkPtr<void*>(a1), unwrapNdkPtr<void*>(a2), unwrapNdkPtr<void*>(a3)) : 0;
        SHIM_LOGI("eglMakeCurrent(dpy=0x%x, draw=0x%x, read=0x%x, ctx=0x%x) -> %u",
                  static_cast<uint32_t>(a0), static_cast<uint32_t>(a1), static_cast<uint32_t>(a2), static_cast<uint32_t>(a3), ok);
        return ret1(ok);
    }
    if (std::strcmp(symName, "eglSwapBuffers") == 0) {
        using Fn = uint32_t (*)(void*, void*);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "eglSwapBuffers"));
        uint32_t ok = fn ? fn(unwrapNdkPtr<void*>(a0), unwrapNdkPtr<void*>(a1)) : 0;
        static std::atomic<uint32_t> sSwapCount{0};
        uint32_t n = sSwapCount.fetch_add(1) + 1;
        if (n <= 3) {
            SHIM_LOGI("eglSwapBuffers frame #%u -> %u", n, ok);
        }
        return ret1(ok);
    }
    if (std::strcmp(symName, "eglGetCurrentContext") == 0) {
        using Fn = void* (*)();
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "eglGetCurrentContext"));
        return ret1(fn ? wrapNdkPtr(fn()) : 0);
    }
    if (std::strcmp(symName, "eglGetCurrentSurface") == 0) {
        using Fn = void* (*)(int32_t);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "eglGetCurrentSurface"));
        return ret1(fn ? wrapNdkPtr(fn(static_cast<int32_t>(a0))) : 0);
    }
    if (std::strcmp(symName, "eglGetError") == 0) {
        using Fn = int32_t (*)();
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "eglGetError"));
        return ret1(fn ? static_cast<uint64_t>(fn()) : 0x3000u);
    }
    if (std::strcmp(symName, "eglSwapInterval") == 0) {
        using Fn = uint32_t (*)(void*, int32_t);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "eglSwapInterval"));
        return ret1(fn ? fn(unwrapNdkPtr<void*>(a0), static_cast<int32_t>(a1)) : 0);
    }
    if (std::strcmp(symName, "eglQuerySurface") == 0) {
        using Fn = uint32_t (*)(void*, void*, int32_t, int32_t*);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "eglQuerySurface"));
        return ret1(fn ? fn(unwrapNdkPtr<void*>(a0), unwrapNdkPtr<void*>(a1), static_cast<int32_t>(a2), reinterpret_cast<int32_t*>(guestToHost(a3))) : 0);
    }
    if (std::strcmp(symName, "eglDestroySurface") == 0 || std::strcmp(symName, "eglDestroyContext") == 0) {
        using Fn = uint32_t (*)(void*, void*);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, symName));
        return ret1(fn ? fn(unwrapNdkPtr<void*>(a0), unwrapNdkPtr<void*>(a1)) : 0);
    }
    if (std::strcmp(symName, "eglQueryString") == 0) {
        using Fn = const char* (*)(void*, int32_t);
        auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "eglQueryString"));
        return ret1(fn ? copyHostStrToGuest(fn(unwrapNdkPtr<void*>(a0), static_cast<int32_t>(a1))) : 0);
    }
    if (std::strcmp(symName, "glGetString") == 0 || std::strcmp(symName, "glGetStringi") == 0) {
        if (std::strcmp(symName, "glGetString") == 0) {
            using Fn = const char* (*)(uint32_t);
            auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "glGetString"));
            return ret1(fn ? copyHostStrToGuest(fn(static_cast<uint32_t>(a0))) : 0);
        } else {
            using Fn = const char* (*)(uint32_t, uint32_t);
            auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "glGetStringi"));
            return ret1(fn ? copyHostStrToGuest(fn(static_cast<uint32_t>(a0), static_cast<uint32_t>(a1))) : 0);
        }
    }

    // OpenGL ES float-taking APIs (must pass float args in S0..S7, not X0..X7!)
    if (std::strcmp(symName, "glClearColor") == 0 || std::strcmp(symName, "glBlendColor") == 0) {
        auto fn = reinterpret_cast<void (*)(float, float, float, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(u32ToF32(a0), u32ToF32(a1), u32ToF32(a2), u32ToF32(a3));
        return ret1(0);
    }
    if (std::strcmp(symName, "glClearDepthf") == 0 || std::strcmp(symName, "glLineWidth") == 0) {
        auto fn = reinterpret_cast<void (*)(float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(u32ToF32(a0));
        return ret1(0);
    }
    if (std::strcmp(symName, "glDepthRangef") == 0 || std::strcmp(symName, "glPolygonOffset") == 0) {
        auto fn = reinterpret_cast<void (*)(float, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(u32ToF32(a0), u32ToF32(a1));
        return ret1(0);
    }
    if (std::strcmp(symName, "glSampleCoverage") == 0) {
        auto fn = reinterpret_cast<void (*)(float, uint8_t)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(u32ToF32(a0), static_cast<uint8_t>(a1));
        return ret1(0);
    }
    if (std::strcmp(symName, "glUniform1f") == 0 || std::strcmp(symName, "glVertexAttrib1f") == 0) {
        auto fn = reinterpret_cast<void (*)(int32_t, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(static_cast<int32_t>(a0), u32ToF32(a1));
        return ret1(0);
    }
    if (std::strcmp(symName, "glUniform2f") == 0 || std::strcmp(symName, "glVertexAttrib2f") == 0) {
        auto fn = reinterpret_cast<void (*)(int32_t, float, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(static_cast<int32_t>(a0), u32ToF32(a1), u32ToF32(a2));
        return ret1(0);
    }
    if (std::strcmp(symName, "glUniform3f") == 0 || std::strcmp(symName, "glVertexAttrib3f") == 0) {
        auto fn = reinterpret_cast<void (*)(int32_t, float, float, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(static_cast<int32_t>(a0), u32ToF32(a1), u32ToF32(a2), u32ToF32(a3));
        return ret1(0);
    }
    if (std::strcmp(symName, "glUniform4f") == 0 || std::strcmp(symName, "glVertexAttrib4f") == 0) {
        uint64_t a4 = readGuestArg(4, a0, a1, a2, a3, guestSp);
        auto fn = reinterpret_cast<void (*)(int32_t, float, float, float, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(static_cast<int32_t>(a0), u32ToF32(a1), u32ToF32(a2), u32ToF32(a3), u32ToF32(a4));
        return ret1(0);
    }
    if (std::strcmp(symName, "glTexParameterf") == 0) {
        auto fn = reinterpret_cast<void (*)(uint32_t, uint32_t, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(static_cast<uint32_t>(a0), static_cast<uint32_t>(a1), u32ToF32(a2));
        return ret1(0);
    }
    // OpenGL ES 1.1 float & vector APIs (ARM32 softfp R0..R3 -> AArch64 S0..S3 / pointer translation)
    if (std::strcmp(symName, "glAlphaFunc") == 0 ||
        std::strcmp(symName, "glFogf") == 0 ||
        std::strcmp(symName, "glLightModelf") == 0) {
        auto fn = reinterpret_cast<void (*)(uint32_t, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(static_cast<uint32_t>(a0), u32ToF32(a1));
        return ret1(0);
    }
    if (std::strcmp(symName, "glColor4f") == 0) {
        auto fn = reinterpret_cast<void (*)(float, float, float, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(u32ToF32(a0), u32ToF32(a1), u32ToF32(a2), u32ToF32(a3));
        return ret1(0);
    }
    if (std::strcmp(symName, "glLightf") == 0 ||
        std::strcmp(symName, "glMaterialf") == 0 ||
        std::strcmp(symName, "glTexEnvf") == 0) {
        auto fn = reinterpret_cast<void (*)(uint32_t, uint32_t, float)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(static_cast<uint32_t>(a0), static_cast<uint32_t>(a1), u32ToF32(a2));
        return ret1(0);
    }
    if (std::strcmp(symName, "glFogfv") == 0) {
        auto fn = reinterpret_cast<void (*)(uint32_t, const float*)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(static_cast<uint32_t>(a0), reinterpret_cast<const float*>(guestToHost(a1)));
        return ret1(0);
    }
    if (std::strcmp(symName, "glLightfv") == 0 ||
        std::strcmp(symName, "glMaterialfv") == 0 ||
        std::strcmp(symName, "glTexEnvfv") == 0) {
        auto fn = reinterpret_cast<void (*)(uint32_t, uint32_t, const float*)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(static_cast<uint32_t>(a0), static_cast<uint32_t>(a1), reinterpret_cast<const float*>(guestToHost(a2)));
        return ret1(0);
    }
    if (std::strcmp(symName, "glLoadMatrixf") == 0) {
        auto fn = reinterpret_cast<void (*)(const float*)>(dlsym(RTLD_DEFAULT, symName));
        if (fn) fn(reinterpret_cast<const float*>(guestToHost(a0)));
        return ret1(0);
    }

    // 7. Generic 10-argument Android host forwarding (covers GLES, OpenSLES, libc, libm, libz)
    void* sym = dlsym(RTLD_DEFAULT, symName);
    if (!sym) {
        SHIM_LOGE("Unresolved import: %s", symName);
        return ret1(0);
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
        return ret1(ret - reinterpret_cast<uint64_t>(g_guestArenaBase));
    }
    return ret1(ret);
}

__attribute__((visibility("default")))
EmuxRet2 emux_shim_dispatch_indirect(
    uint32_t targetGuestAddr,
    uint64_t a0,
    uint64_t a1,
    uint64_t a2,
    uint64_t a3,
    uint32_t guestSp
) {
    GuestSpScope spScope(guestSp);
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
        return ret1(0);
    }

    if (targetGuestAddr >= kJniEnvTokenBase && targetGuestAddr < kJavaVmTokenBase) {
        uint32_t slotIdx = (targetGuestAddr - kJniEnvTokenBase) / 4u;
        return dispatchJniEnvCall(slotIdx, a0, a1, a2, a3, guestSp);
    }

    if (targetGuestAddr >= kJavaVmTokenBase && targetGuestAddr < kSlItfTokenBase) {
        uint32_t slotIdx = (targetGuestAddr - kJavaVmTokenBase) / 4u;
        return dispatchJavaVmCall(slotIdx, a0, a1, a2);
    }

    if (targetGuestAddr >= kSlItfTokenBase && targetGuestAddr < kNdkHandleTokenBase) {
        uint32_t rel = targetGuestAddr - kSlItfTokenBase;
        uint32_t kind = rel / 0x10000u;
        uint32_t slot = (rel % 0x10000u) / 4u;
        return dispatchOpenSlCall(kind, slot, a0, a1, a2, a3, guestSp);
    }

    void* target = emux_shim_lookup_target(targetGuestAddr);
    if (!target) {
        SHIM_LOGE("Unresolved indirect guest target: 0x%x", targetGuestAddr);
        return ret1(0);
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
        case 78: {
            struct timeval tv{};
            int r = gettimeofday(&tv, nullptr);
            if (r == 0 && isGuestPtr(a0) && g_guestArenaBase) {
                struct { int32_t tv_sec; int32_t tv_usec; } tv32{static_cast<int32_t>(tv.tv_sec), static_cast<int32_t>(tv.tv_usec)};
                std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a0), &tv32, 8);
            }
            return r;
        }
        case 195: {
            struct stat st{};
            int r = stat(reinterpret_cast<const char*>(guestToHost(a0)), &st);
            if (r == 0) writeArm32Stat(static_cast<uint32_t>(a1), st);
            return r;
        }
        case 197: {
            struct stat st{};
            int r = fstat(static_cast<int>(a0), &st);
            if (r == 0) writeArm32Stat(static_cast<uint32_t>(a1), st);
            return r;
        }
        case 224: return gettid();
        case 263: {
            struct timespec ts{};
            int r = clock_gettime(static_cast<clockid_t>(a0), &ts);
            if (r == 0 && isGuestPtr(a1) && g_guestArenaBase) {
                struct { int32_t tv_sec; int32_t tv_nsec; } ts32{static_cast<int32_t>(ts.tv_sec), static_cast<int32_t>(ts.tv_nsec)};
                std::memcpy(g_guestArenaBase + static_cast<uint32_t>(a1), &ts32, 8);
            }
            return r;
        }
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
