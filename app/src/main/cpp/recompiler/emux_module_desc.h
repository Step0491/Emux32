#pragma once

#include <cstdint>

namespace emux {

constexpr uint64_t kEmuxModuleMagic = 0x454D555836345633ULL; // "EMUX64V3"

struct EmuxGuestToA64 {
    uint32_t guestVaddr;
    uint32_t a64Offset;
};

struct EmuxGuestImportSlot {
    uint32_t guestSlotVaddr;
    uint32_t dynstrNameOffset;
};

struct EmuxGuestExportSlot {
    uint32_t guestVaddr;
    uint32_t dynstrNameOffset;
};

struct EmuxModuleDesc {
    uint64_t magic;
    uint64_t textBase;
    uint64_t lookupTable;
    uint64_t lookupCount;
    uint64_t guestImage;
    uint64_t guestImageSize;
    uint64_t guestMinVaddr;
    uint64_t importSlots;
    uint64_t importSlotCount;
    uint64_t exportSlots;
    uint64_t exportSlotCount;
    uint64_t initFuncArray;
    uint64_t initFuncCount;
    uint64_t dynstrBase;
    uint64_t exidxVaddr;
    uint64_t exidxCount;
};

} // namespace emux
