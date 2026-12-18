#pragma once

#include "arm32_decoder.h"
#include "elf32_parser.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace emux::recompiler {

struct RecompiledExport {
    std::string name;
    uint32_t guestVaddr{0};
    uint32_t a64Offset{0}; // Offset inside emitted .text
    bool isFunction{true};
};

struct GuestToA64Entry {
    uint32_t guestVaddr{0};
    uint32_t a64Offset{0};
};

enum class TextPatchKind : uint8_t {
    GotLoadX16 = 0,     // ADRP X16, GOT[index]; LDR X16, [X16, #off]
    ImportStrAddrX0,    // ADRP X0, dynstr[index]; ADD X0, X0, #off
    ModuleDescAddrX0    // ADRP X0, moduleDesc; ADD X0, X0, #off
};

struct TextPatchSite {
    uint32_t textByteOffset{0};
    TextPatchKind kind{TextPatchKind::GotLoadX16};
    uint32_t index{0};          // GOT slot index or importedSymNames index
};

struct A64EmitStats {
    uint32_t decodedInsns{0};
    uint32_t translatedInsns{0};
    uint32_t fallbackInsns{0};
    uint32_t exportedFunctions{0};
    uint32_t pltCallsResolved{0};
    uint32_t unresolvedBranches{0};
};

struct A64EmitResult {
    std::vector<uint8_t> textBytes;
    std::vector<RecompiledExport> exports;
    std::vector<GuestToA64Entry> lookupTable;
    std::vector<std::string> importNamesUsed;
    std::vector<TextPatchSite> patchSites;
    uint32_t moduleInitOffset{0};
    A64EmitStats stats;
};

class A64Emitter {
public:
    static constexpr uint32_t kGotGetArena         = 0;
    static constexpr uint32_t kGotGetThreadSp      = 1;
    static constexpr uint32_t kGotInitModule       = 2;
    static constexpr uint32_t kGotCallImport       = 3;
    static constexpr uint32_t kGotDispatchIndirect = 4;
    static constexpr uint32_t kGotSyscall          = 5;
    static constexpr uint32_t kGotMarshalExport    = 6;
    static constexpr uint32_t kGotLookupTarget     = 7;
    static constexpr uint32_t kGotCount            = 8;
    static constexpr size_t   kTrampolineBytes     = 128;

    A64EmitResult emitFromElf32(const Elf32Image& image);

private:
    void emitU32(uint32_t insn);
    void patchU32(size_t byteOffset, uint32_t insn);
    void emitGotCall(uint32_t gotSlot);
    void emitShiftedGotCall(uint32_t gotSlot, bool passGuestSp = true);
    void emitModuleInitStub();
    void emitExportTrampoline(size_t byteOffset, uint32_t targetTextOffset, uint32_t exportKind);

    // Core AArch64 encodings
    void emitNop();
    void emitRet(uint8_t rn = 30);
    void emitMovz32(uint8_t rd, uint16_t imm16, uint8_t shift16 = 0);
    void emitMovk32(uint8_t rd, uint16_t imm16, uint8_t shift16 = 0);
    void emitMovImm32(uint8_t rd, uint32_t val);
    void emitMovReg32(uint8_t rd, uint8_t rm);
    void emitMovReg64(uint8_t rd, uint8_t rm);
    void emitAddImm32(uint8_t rd, uint8_t rn, uint16_t imm12, bool setFlags = false);
    void emitSubImm32(uint8_t rd, uint8_t rn, uint16_t imm12, bool setFlags = false);
    void emitAddReg32(uint8_t rd, uint8_t rn, uint8_t rm, bool setFlags = false);
    void emitSubReg32(uint8_t rd, uint8_t rn, uint8_t rm, bool setFlags = false);
    void emitAdcReg32(uint8_t rd, uint8_t rn, uint8_t rm, bool setFlags = false);
    void emitSbcReg32(uint8_t rd, uint8_t rn, uint8_t rm, bool setFlags = false);
    void emitAndReg32(uint8_t rd, uint8_t rn, uint8_t rm, bool setFlags = false);
    void emitOrrReg32(uint8_t rd, uint8_t rn, uint8_t rm);
    void emitEorReg32(uint8_t rd, uint8_t rn, uint8_t rm);
    void emitBicReg32(uint8_t rd, uint8_t rn, uint8_t rm);
    void emitMvnReg32(uint8_t rd, uint8_t rm);
    void emitMul32(uint8_t rd, uint8_t rn, uint8_t rm);
    void emitMadd32(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra);
    void emitMsub32(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra);
    void emitUmull32(uint8_t rdHi, uint8_t rdLo, uint8_t rn, uint8_t rm, bool isSigned);
    void emitLdaxr32(uint8_t rt, uint8_t rn);
    void emitStlxr32(uint8_t rs, uint8_t rt, uint8_t rn);
    void emitDmbIsh();
    void emitUdiv32(uint8_t rd, uint8_t rn, uint8_t rm);
    void emitSdiv32(uint8_t rd, uint8_t rn, uint8_t rm);
    void emitClz32(uint8_t rd, uint8_t rn);
    void emitRev32(uint8_t rd, uint8_t rn);
    void emitRev16_32(uint8_t rd, uint8_t rn);
    void emitRbit32(uint8_t rd, uint8_t rn);
    void emitUbfm32(uint8_t rd, uint8_t rn, uint8_t immr, uint8_t imms);
    void emitSbfm32(uint8_t rd, uint8_t rn, uint8_t immr, uint8_t imms);
    void emitBfm32(uint8_t rd, uint8_t rn, uint8_t immr, uint8_t imms);
    void emitLslImm32(uint8_t rd, uint8_t rn, uint8_t shift);
    void emitLsrImm32(uint8_t rd, uint8_t rn, uint8_t shift);
    void emitAsrImm32(uint8_t rd, uint8_t rn, uint8_t shift);
    void emitRorImm32(uint8_t rd, uint8_t rn, uint8_t shift);

    void emitComputeGuestAddr(uint8_t guestRn, bool regOffset, uint8_t guestRm, uint8_t shiftAmt, bool addOffset, uint32_t imm, bool preIndex, uint32_t pcBase = 0);
    void emitLdrU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled);
    void emitStrU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled);
    void emitLdrbU32Off(uint8_t rt, uint8_t rn, uint32_t imm12);
    void emitStrbU32Off(uint8_t rt, uint8_t rn, uint32_t imm12);
    void emitLdrhU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled);
    void emitStrhU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled);
    void emitLdrsbU32Off(uint8_t rt, uint8_t rn, uint32_t imm12);
    void emitLdrshU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled);

    // VFP / NEON
    void emitFmovReg(uint8_t vd, uint8_t vn, bool isDouble);
    void emitFmovCoreToSingle(uint8_t sd, uint8_t wn);
    void emitFmovSingleToCore(uint8_t wd, uint8_t sn);
    void emitFadd(uint8_t vd, uint8_t vn, uint8_t vm, bool isDouble);
    void emitFsub(uint8_t vd, uint8_t vn, uint8_t vm, bool isDouble);
    void emitFmul(uint8_t vd, uint8_t vn, uint8_t vm, bool isDouble);
    void emitFdiv(uint8_t vd, uint8_t vn, uint8_t vm, bool isDouble);
    void emitFmadd32(uint8_t sd, uint8_t sn, uint8_t sm, uint8_t sa);
    void emitFmsub32(uint8_t sd, uint8_t sn, uint8_t sm, uint8_t sa);
    void emitFabs(uint8_t vd, uint8_t vn, bool isDouble);
    void emitFneg(uint8_t vd, uint8_t vn, bool isDouble);
    void emitFsqrt(uint8_t vd, uint8_t vn, bool isDouble);
    void emitFcmp(uint8_t vn, uint8_t vm, bool isDouble, bool withZero);
    void emitFcvt(uint8_t vd, uint8_t vn, uint8_t vcvtOp);
    void emitVldr(uint8_t vd, uint8_t rn, bool isDouble);
    void emitVstr(uint8_t vd, uint8_t rn, bool isDouble);
    void emitNeonVecOp(A32Op op, uint8_t vd, uint8_t vn, uint8_t vm, bool isQuad, bool isFloat, uint8_t elemSize);

    // Branches & Stack
    void emitB(int32_t imm26Words);
    void emitBl(int32_t imm26Words);
    void emitBCond(uint8_t cond, int32_t imm19Words);
    void emitCbz32(uint8_t rt, int32_t imm19Words);
    void emitCbnz32(uint8_t rt, int32_t imm19Words);
    void emitBr(uint8_t rn);
    void emitBlr(uint8_t rn);
    void emitStpPre64(uint8_t rt1, uint8_t rt2, uint8_t rn, int32_t imm7Scaled);
    void emitLdpPost64(uint8_t rt1, uint8_t rt2, uint8_t rn, int32_t imm7Scaled);

    static uint8_t mapReg(uint8_t guestReg);
    uint32_t internImportName(const std::string& name);
    void translateInsn(const A32Insn& insn, const Elf32Image& image, A64EmitStats& stats);

    struct PendingBranch {
        size_t a64ByteOffset{0};
        uint32_t guestTarget{0};
        bool isCond{false};
        bool isLink{false};
        bool isCbz{false};
        bool isCbnz{false};
        uint8_t condOrReg{0};
    };

    std::vector<uint8_t> code_;
    std::unordered_map<uint32_t, uint32_t> guestToA64Offset_;
    std::vector<PendingBranch> pendingBranches_;
    std::vector<TextPatchSite> patchSites_;
    std::unordered_map<std::string, uint32_t> importNameIndex_;
    std::vector<std::string> importNames_;
};

} // namespace emux::recompiler
