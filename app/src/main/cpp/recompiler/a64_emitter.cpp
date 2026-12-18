#include "a64_emitter.h"

#include <algorithm>
#include <cstring>
#include <unordered_set>

namespace emux::recompiler {

namespace {
constexpr uint8_t kScratch0 = 16; // W16 / X16
constexpr uint8_t kScratch1 = 17; // W17 / X17
constexpr uint8_t kGuestSp  = 19; // W19 (R13)
constexpr uint8_t kGuestLr  = 20; // W20 (R14)
constexpr uint8_t kArenaReg = 28; // X28 (32-bit guest arena base)
constexpr uint8_t kHostSp   = 31; // SP
constexpr uint8_t kHostLr   = 30; // X30

constexpr size_t kInitStubBytes = 32u;
} // namespace

uint8_t A64Emitter::mapReg(uint8_t guestReg) {
    if (guestReg <= 12) return guestReg;
    if (guestReg == 13) return kGuestSp;
    if (guestReg == 14) return kGuestLr;
    return kScratch0;
}

uint32_t A64Emitter::internImportName(const std::string& name) {
    auto it = importNameIndex_.find(name);
    if (it != importNameIndex_.end()) return it->second;
    uint32_t idx = static_cast<uint32_t>(importNames_.size());
    importNameIndex_[name] = idx;
    importNames_.push_back(name);
    return idx;
}

void A64Emitter::emitU32(uint32_t insn) {
    size_t pos = code_.size();
    code_.resize(pos + 4);
    std::memcpy(code_.data() + pos, &insn, 4);
}

void A64Emitter::patchU32(size_t byteOffset, uint32_t insn) {
    if (byteOffset + 4 <= code_.size()) {
        std::memcpy(code_.data() + byteOffset, &insn, 4);
    }
}

void A64Emitter::emitGotCall(uint32_t gotSlot) {
    // Preserve X29/X30 AND guest callee-saved regs R6..R12 (X6..X12) across AAPCS64 C++ shim calls.
    // Note: use X17 (kScratch1) instead of XZR as second load target in LDP (LDP with XZR is invalid on A64).
    emitStpPre64(29, kHostLr, kHostSp, -16);
    emitStpPre64(6, 7, kHostSp, -16);
    emitStpPre64(8, 9, kHostSp, -16);
    emitStpPre64(10, 11, kHostSp, -16);
    emitStpPre64(12, kScratch1, kHostSp, -16);
    TextPatchSite ps{};
    ps.textByteOffset = static_cast<uint32_t>(code_.size());
    ps.kind = TextPatchKind::GotLoadX16;
    ps.index = gotSlot;
    patchSites_.push_back(ps);
    emitNop(); // ADRP X16, gotSlotPage
    emitNop(); // LDR X16, [X16, #gotSlotOff]
    emitBlr(kScratch0);
    emitLdpPost64(12, kScratch1, kHostSp, 16);
    emitLdpPost64(10, 11, kHostSp, 16);
    emitLdpPost64(8, 9, kHostSp, 16);
    emitLdpPost64(6, 7, kHostSp, 16);
    emitLdpPost64(29, kHostLr, kHostSp, 16);
}

void A64Emitter::emitShiftedGotCall(uint32_t gotSlot, bool passGuestSp) {
    // Save guest R4/R5 (X4/X5) BEFORE overwriting X4=X3 and W5=W19 for AAPCS64 5th/6th arguments.
    emitStpPre64(4, 5, kHostSp, -16);
    emitMovReg64(4, 3);
    emitMovReg64(3, 2);
    emitMovReg64(2, 1);
    emitMovReg64(1, 0);
    emitMovReg32(0, kScratch1);
    if (passGuestSp) {
        emitMovReg32(5, kGuestSp);
    }
    emitGotCall(gotSlot);
    emitLdpPost64(4, 5, kHostSp, 16);
}

void A64Emitter::emitModuleInitStub() {
    // 0x00: STP X29, X30, [SP, #-16]!
    emitStpPre64(29, kHostLr, kHostSp, -16);
    // 0x04..0x08: ADRP X0, moduleDesc; ADD X0, X0, #off
    TextPatchSite descPs{};
    descPs.textByteOffset = static_cast<uint32_t>(code_.size());
    descPs.kind = TextPatchKind::ModuleDescAddrX0;
    descPs.index = 0;
    patchSites_.push_back(descPs);
    emitNop();
    emitNop();
    // 0x0C..0x14: call emux_shim_init_module(X0)
    emitGotCall(kGotInitModule);
    // 0x18: LDP X29, X30, [SP], #16
    emitLdpPost64(29, kHostLr, kHostSp, 16);
    // 0x1C: RET
    emitRet(kHostLr);
}

void A64Emitter::emitExportTrampoline(size_t off, uint32_t targetTextOffset, uint32_t exportKind) {
    // 32 instructions = 128 bytes:
    // Preserves X19..X28, saves X0..X7, loads X28 & W19, pushes args 4..7 onto guest stack, marshals X0/X1, calls fn
    patchU32(off + 0x00, 0xA9B87BFDu); // STP X29, X30, [SP, #-128]!
    patchU32(off + 0x04, 0xA90153F3u); // STP X19, X20, [SP, #16]
    patchU32(off + 0x08, 0xA90273FBu); // STP X27, X28, [SP, #32]
    patchU32(off + 0x0C, 0xA90307E0u); // STP X0, X1, [SP, #48]
    patchU32(off + 0x10, 0xA9040FE2u); // STP X2, X3, [SP, #64]
    patchU32(off + 0x14, 0xA90517E4u); // STP X4, X5, [SP, #80]
    patchU32(off + 0x18, 0xA9061FE6u); // STP X6, X7, [SP, #96]

    patchSites_.push_back({static_cast<uint32_t>(off + 0x1C), TextPatchKind::GotLoadX16, kGotGetArena});
    patchU32(off + 0x1C, 0xD503201Fu); // ADRP X16
    patchU32(off + 0x20, 0xD503201Fu); // LDR X16
    patchU32(off + 0x24, 0xD63F0200u); // BLR X16
    patchU32(off + 0x28, 0xAA0003FCu); // MOV X28, X0

    patchSites_.push_back({static_cast<uint32_t>(off + 0x2C), TextPatchKind::GotLoadX16, kGotGetThreadSp});
    patchU32(off + 0x2C, 0xD503201Fu); // ADRP X16
    patchU32(off + 0x30, 0xD503201Fu); // LDR X16
    patchU32(off + 0x34, 0xD63F0200u); // BLR X16
    patchU32(off + 0x38, 0x51004013u); // SUB W19, W0, #16

    // Marshal X0..X7 FIRST (JavaVM* for JNI_OnLoad, JNIEnv*+jobject/jstring args for Java_*, ANativeActivity* for NativeActivity)
    patchU32(off + 0x3C, 0x52800000u | ((exportKind & 0xFFFFu) << 5)); // MOV W0, #exportKind
    patchU32(off + 0x40, 0x9100C3E1u); // ADD X1, SP, #48
    patchSites_.push_back({static_cast<uint32_t>(off + 0x44), TextPatchKind::GotLoadX16, kGotMarshalExport});
    patchU32(off + 0x44, 0xD503201Fu); // ADRP X16
    patchU32(off + 0x48, 0xD503201Fu); // LDR X16
    patchU32(off + 0x4C, 0xD63F0200u); // BLR X16

    // Copy marshaled args 4..7 (W4..W7) onto guest stack [W19 + 0..12]
    patchU32(off + 0x50, 0x8B334390u); // ADD X16, X28, W19, UXTW
    patchU32(off + 0x54, 0xA94517E4u); // LDP X4, X5, [SP, #80]
    patchU32(off + 0x58, 0x29001604u); // STP W4, W5, [X16, #0]
    patchU32(off + 0x5C, 0xA9461FE6u); // LDP X6, X7, [SP, #96]
    patchU32(off + 0x60, 0x29011E06u); // STP W6, W7, [X16, #8]

    patchU32(off + 0x64, 0xA94307E0u); // LDP X0, X1, [SP, #48]
    patchU32(off + 0x68, 0xA9440FE2u); // LDP X2, X3, [SP, #64]

    if (targetTextOffset != UINT32_MAX) {
        int32_t blWords = static_cast<int32_t>(targetTextOffset - (off + 0x6C)) / 4;
        patchU32(off + 0x6C, 0x94000000u | (static_cast<uint32_t>(blWords) & 0x03FFFFFFu));
    } else {
        patchU32(off + 0x6C, 0x52800000u); // MOV W0, #0
    }

    patchU32(off + 0x70, 0xA94273FBu); // LDP X27, X28, [SP, #32]
    patchU32(off + 0x74, 0xA94153F3u); // LDP X19, X20, [SP, #16]
    patchU32(off + 0x78, 0xA8C87BFDu); // LDP X29, X30, [SP], #128
    patchU32(off + 0x7C, 0xD65F03C0u); // RET
}

void A64Emitter::emitNop() { emitU32(0xD503201Fu); }
void A64Emitter::emitRet(uint8_t rn) { emitU32(0xD65F0000u | ((rn & 31u) << 5)); }

void A64Emitter::emitMovz32(uint8_t rd, uint16_t imm16, uint8_t shift16) {
    uint32_t hw = (shift16 / 16u) & 3u;
    emitU32(0x52800000u | (hw << 21) | (static_cast<uint32_t>(imm16) << 5) | (rd & 31u));
}

void A64Emitter::emitMovk32(uint8_t rd, uint16_t imm16, uint8_t shift16) {
    uint32_t hw = (shift16 / 16u) & 3u;
    emitU32(0x72800000u | (hw << 21) | (static_cast<uint32_t>(imm16) << 5) | (rd & 31u));
}

void A64Emitter::emitMovImm32(uint8_t rd, uint32_t val) {
    emitMovz32(rd, static_cast<uint16_t>(val & 0xFFFFu), 0);
    if (val >> 16) {
        emitMovk32(rd, static_cast<uint16_t>(val >> 16), 16);
    }
}

void A64Emitter::emitMovReg32(uint8_t rd, uint8_t rm) {
    emitU32(0x2A0003E0u | ((rm & 31u) << 16) | (rd & 31u));
}

void A64Emitter::emitMovReg64(uint8_t rd, uint8_t rm) {
    emitU32(0xAA0003E0u | ((rm & 31u) << 16) | (rd & 31u));
}

void A64Emitter::emitAddImm32(uint8_t rd, uint8_t rn, uint16_t imm12, bool setFlags) {
    uint32_t op = setFlags ? 0x31000000u : 0x11000000u;
    emitU32(op | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitSubImm32(uint8_t rd, uint8_t rn, uint16_t imm12, bool setFlags) {
    uint32_t op = setFlags ? 0x71000000u : 0x51000000u;
    emitU32(op | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitAddReg32(uint8_t rd, uint8_t rn, uint8_t rm, bool setFlags) {
    uint32_t op = setFlags ? 0x2B000000u : 0x0B000000u;
    emitU32(op | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitSubReg32(uint8_t rd, uint8_t rn, uint8_t rm, bool setFlags) {
    uint32_t op = setFlags ? 0x6B000000u : 0x4B000000u;
    emitU32(op | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitAdcReg32(uint8_t rd, uint8_t rn, uint8_t rm, bool setFlags) {
    uint32_t op = setFlags ? 0x3A000000u : 0x1A000000u;
    emitU32(op | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitSbcReg32(uint8_t rd, uint8_t rn, uint8_t rm, bool setFlags) {
    uint32_t op = setFlags ? 0x7A000000u : 0x5A000000u;
    emitU32(op | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitAndReg32(uint8_t rd, uint8_t rn, uint8_t rm, bool setFlags) {
    uint32_t op = setFlags ? 0x6A000000u : 0x0A000000u;
    emitU32(op | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitOrrReg32(uint8_t rd, uint8_t rn, uint8_t rm) {
    emitU32(0x2A000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitEorReg32(uint8_t rd, uint8_t rn, uint8_t rm) {
    emitU32(0x4A000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitBicReg32(uint8_t rd, uint8_t rn, uint8_t rm) {
    emitU32(0x0A200000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitMvnReg32(uint8_t rd, uint8_t rm) {
    emitU32(0x2A2003E0u | ((rm & 31u) << 16) | (rd & 31u));
}

void A64Emitter::emitMul32(uint8_t rd, uint8_t rn, uint8_t rm) {
    emitU32(0x1B007C00u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitMadd32(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra) {
    emitU32(0x1B000000u | ((rm & 31u) << 16) | ((ra & 31u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitMsub32(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra) {
    emitU32(0x1B008000u | ((rm & 31u) << 16) | ((ra & 31u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitUmull32(uint8_t rdHi, uint8_t rdLo, uint8_t rn, uint8_t rm, bool isSigned) {
    // X16 = (uint64_t/int64_t)Wn * Wm
    uint32_t op = isSigned ? 0x9B207C00u : 0x9BA07C00u;
    emitU32(op | ((rm & 31u) << 16) | ((rn & 31u) << 5) | kScratch0);
    // RdLo = W16
    emitMovReg32(rdLo, kScratch0);
    // RdHi = (X16 >> 32)
    emitU32(0xD360FC00u | (static_cast<uint32_t>(kScratch0) << 5) | (rdHi & 31u));
}

void A64Emitter::emitLdaxr32(uint8_t rt, uint8_t rn) {
    emitU32(0x885FFC00u | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitStlxr32(uint8_t rs, uint8_t rt, uint8_t rn) {
    emitU32(0x8800FC00u | ((rs & 31u) << 16) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitDmbIsh() {
    emitU32(0xD5033BBFu);
}

void A64Emitter::emitUdiv32(uint8_t rd, uint8_t rn, uint8_t rm) {
    emitU32(0x1AC00800u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitSdiv32(uint8_t rd, uint8_t rn, uint8_t rm) {
    emitU32(0x1AC00C00u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitClz32(uint8_t rd, uint8_t rn) { emitU32(0x5AC01000u | ((rn & 31u) << 5) | (rd & 31u)); }
void A64Emitter::emitRev32(uint8_t rd, uint8_t rn) { emitU32(0x5AC00800u | ((rn & 31u) << 5) | (rd & 31u)); }
void A64Emitter::emitRev16_32(uint8_t rd, uint8_t rn) { emitU32(0x5AC00400u | ((rn & 31u) << 5) | (rd & 31u)); }
void A64Emitter::emitRbit32(uint8_t rd, uint8_t rn) { emitU32(0x5AC00000u | ((rn & 31u) << 5) | (rd & 31u)); }

void A64Emitter::emitUbfm32(uint8_t rd, uint8_t rn, uint8_t immr, uint8_t imms) {
    emitU32(0x53000000u | ((immr & 31u) << 16) | ((imms & 31u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitSbfm32(uint8_t rd, uint8_t rn, uint8_t immr, uint8_t imms) {
    emitU32(0x13000000u | ((immr & 31u) << 16) | ((imms & 31u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitBfm32(uint8_t rd, uint8_t rn, uint8_t immr, uint8_t imms) {
    emitU32(0x33000000u | ((immr & 31u) << 16) | ((imms & 31u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitLslImm32(uint8_t rd, uint8_t rn, uint8_t shift) {
    shift &= 31u;
    if (shift == 0) { emitMovReg32(rd, rn); return; }
    emitUbfm32(rd, rn, static_cast<uint8_t>(32u - shift), static_cast<uint8_t>(31u - shift));
}

void A64Emitter::emitLsrImm32(uint8_t rd, uint8_t rn, uint8_t shift) {
    emitUbfm32(rd, rn, shift & 31u, 31u);
}

void A64Emitter::emitAsrImm32(uint8_t rd, uint8_t rn, uint8_t shift) {
    emitSbfm32(rd, rn, shift & 31u, 31u);
}

void A64Emitter::emitRorImm32(uint8_t rd, uint8_t rn, uint8_t shift) {
    shift &= 31u;
    if (shift == 0) { emitMovReg32(rd, rn); return; }
    emitU32(0x13800000u | ((rn & 31u) << 16) | (shift << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitComputeGuestAddr(
    uint8_t guestRn,
    bool regOffset,
    uint8_t guestRm,
    uint8_t shiftAmt,
    bool addOffset,
    uint32_t imm,
    bool preIndex,
    uint32_t pcBase
) {
    uint8_t rn = mapReg(guestRn);
    if (guestRn == 15) {
        emitMovImm32(kScratch0, pcBase);
        rn = kScratch0;
    }
    if (regOffset) {
        uint8_t rm = mapReg(guestRm);
        uint32_t s = shiftAmt & 31u;
        // Compute 32-bit guest address in W16 first so negative/wrapping offsets stay 32-bit.
        uint32_t op = addOffset ? 0x0B000000u : 0x4B000000u; // ADD/SUB W16, Wn, Wm, LSL #s
        emitU32(op | ((rm & 31u) << 16) | (s << 10) | ((rn & 31u) << 5) | kScratch0);
        emitU32(0x8B204000u | (kScratch0 << 16) | (kArenaReg << 5) | kScratch0);
    } else if (preIndex && imm != 0) {
        if (imm <= 0xFFFu) {
            uint32_t op = addOffset ? 0x11000000u : 0x51000000u; // ADD/SUB W16, Wn, #imm12
            emitU32(op | ((imm & 0xFFFu) << 10) | ((rn & 31u) << 5) | kScratch0);
        } else {
            emitMovImm32(kScratch1, imm);
            uint32_t op = addOffset ? 0x0B000000u : 0x4B000000u; // ADD/SUB W16, Wn, W17
            emitU32(op | (kScratch1 << 16) | ((rn & 31u) << 5) | kScratch0);
        }
        emitU32(0x8B204000u | (kScratch0 << 16) | (kArenaReg << 5) | kScratch0);
    } else {
        emitU32(0x8B204000u | ((rn & 31u) << 16) | (kArenaReg << 5) | kScratch0);
    }
}

void A64Emitter::emitLdrU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled) {
    emitU32(0xB9400000u | (((imm12Scaled >> 2) & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitStrU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled) {
    emitU32(0xB9000000u | (((imm12Scaled >> 2) & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitLdrbU32Off(uint8_t rt, uint8_t rn, uint32_t imm12) {
    emitU32(0x39400000u | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitStrbU32Off(uint8_t rt, uint8_t rn, uint32_t imm12) {
    emitU32(0x39000000u | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitLdrhU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled) {
    emitU32(0x79400000u | (((imm12Scaled >> 1) & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitStrhU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled) {
    emitU32(0x79000000u | (((imm12Scaled >> 1) & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitLdrsbU32Off(uint8_t rt, uint8_t rn, uint32_t imm12) {
    emitU32(0x39C00000u | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitLdrshU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled) {
    emitU32(0x79C00000u | (((imm12Scaled >> 1) & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitFmovReg(uint8_t vd, uint8_t vn, bool isDouble) {
    emitU32((isDouble ? 0x1E604000u : 0x1E204000u) | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFmovCoreToSingle(uint8_t sd, uint8_t wn) {
    emitU32(0x1E270000u | ((wn & 31u) << 5) | (sd & 31u));
}

void A64Emitter::emitFmovSingleToCore(uint8_t wd, uint8_t sn) {
    emitU32(0x1E260000u | ((sn & 31u) << 5) | (wd & 31u));
}

void A64Emitter::emitFadd(uint8_t vd, uint8_t vn, uint8_t vm, bool isDouble) {
    emitU32((isDouble ? 0x1E602800u : 0x1E202800u) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFsub(uint8_t vd, uint8_t vn, uint8_t vm, bool isDouble) {
    emitU32((isDouble ? 0x1E603800u : 0x1E203800u) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFmul(uint8_t vd, uint8_t vn, uint8_t vm, bool isDouble) {
    emitU32((isDouble ? 0x1E600800u : 0x1E200800u) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFdiv(uint8_t vd, uint8_t vn, uint8_t vm, bool isDouble) {
    emitU32((isDouble ? 0x1E601800u : 0x1E201800u) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFmadd32(uint8_t sd, uint8_t sn, uint8_t sm, uint8_t sa) {
    emitU32(0x1F000000u | ((sm & 31u) << 16) | ((sa & 31u) << 10) | ((sn & 31u) << 5) | (sd & 31u));
}

void A64Emitter::emitFmsub32(uint8_t sd, uint8_t sn, uint8_t sm, uint8_t sa) {
    emitU32(0x1F008000u | ((sm & 31u) << 16) | ((sa & 31u) << 10) | ((sn & 31u) << 5) | (sd & 31u));
}

void A64Emitter::emitFabs(uint8_t vd, uint8_t vn, bool isDouble) {
    emitU32((isDouble ? 0x1E60C000u : 0x1E20C000u) | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFneg(uint8_t vd, uint8_t vn, bool isDouble) {
    emitU32((isDouble ? 0x1E614000u : 0x1E214000u) | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFsqrt(uint8_t vd, uint8_t vn, bool isDouble) {
    emitU32((isDouble ? 0x1E61C000u : 0x1E21C000u) | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFcmp(uint8_t vn, uint8_t vm, bool isDouble, bool withZero) {
    uint32_t base = isDouble ? 0x1E602000u : 0x1E202000u;
    if (withZero) emitU32(base | 0x08u | ((vn & 31u) << 5));
    else emitU32(base | ((vm & 31u) << 16) | ((vn & 31u) << 5));
}

void A64Emitter::emitFcvt(uint8_t vd, uint8_t vn, uint8_t vcvtOp) {
    switch (vcvtOp) {
        case 0:
            emitFmovSingleToCore(kScratch0, vn);
            emitU32(0x1E220000u | (kScratch0 << 5) | (vd & 31u));
            break;
        case 1:
            emitFmovSingleToCore(kScratch0, vn);
            emitU32(0x1E230000u | (kScratch0 << 5) | (vd & 31u));
            break;
        case 2:
            emitU32(0x1E380000u | ((vn & 31u) << 5) | kScratch0);
            emitFmovCoreToSingle(vd, kScratch0);
            break;
        case 3:
            emitU32(0x1E390000u | ((vn & 31u) << 5) | kScratch0);
            emitFmovCoreToSingle(vd, kScratch0);
            break;
        case 4:
            emitU32(0x1E22C000u | ((vn & 31u) << 5) | (vd & 31u));
            break;
        case 5:
            emitU32(0x1E624000u | ((vn & 31u) << 5) | (vd & 31u));
            break;
        default:
            emitNop();
            break;
    }
}

void A64Emitter::emitVldr(uint8_t vd, uint8_t rn, bool isDouble) {
    emitU32((isDouble ? 0xFD400000u : 0xBD400000u) | ((rn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitVstr(uint8_t vd, uint8_t rn, bool isDouble) {
    emitU32((isDouble ? 0xFD000000u : 0xBD000000u) | ((rn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitNeonVecOp(A32Op op, uint8_t vd, uint8_t vn, uint8_t vm, bool isQuad, bool isFloat, uint8_t elemSize) {
    uint32_t q = isQuad ? (1u << 30) : 0u;
    uint32_t sz = (elemSize & 3u) << 22;
    uint32_t regs = ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u);
    if (isFloat) {
        if (op == A32Op::VaddVec) emitU32(0x0E20D400u | q | regs);       // FADD Vd.2S/4S
        else if (op == A32Op::VsubVec) emitU32(0x0EA0D400u | q | regs);  // FSUB Vd.2S/4S
        else if (op == A32Op::VmulVec) emitU32(0x2E20DC00u | q | regs);  // FMUL Vd.2S/4S
        else emitNop();
    } else {
        if (op == A32Op::VaddVec) emitU32(0x0E208400u | q | sz | regs);       // ADD Vd
        else if (op == A32Op::VsubVec) emitU32(0x2E208400u | q | sz | regs);  // SUB Vd
        else if (op == A32Op::VmulVec) emitU32(0x0E209C00u | q | sz | regs);  // MUL Vd
        else emitNop();
    }
}

void A64Emitter::emitB(int32_t imm26Words) { emitU32(0x14000000u | (static_cast<uint32_t>(imm26Words) & 0x03FFFFFFu)); }
void A64Emitter::emitBl(int32_t imm26Words) { emitU32(0x94000000u | (static_cast<uint32_t>(imm26Words) & 0x03FFFFFFu)); }
void A64Emitter::emitBCond(uint8_t cond, int32_t imm19Words) { emitU32(0x54000000u | ((static_cast<uint32_t>(imm19Words) & 0x7FFFFu) << 5) | (cond & 0xFu)); }
void A64Emitter::emitCbz32(uint8_t rt, int32_t imm19Words) { emitU32(0x34000000u | ((static_cast<uint32_t>(imm19Words) & 0x7FFFFu) << 5) | (rt & 31u)); }
void A64Emitter::emitCbnz32(uint8_t rt, int32_t imm19Words) { emitU32(0x35000000u | ((static_cast<uint32_t>(imm19Words) & 0x7FFFFu) << 5) | (rt & 31u)); }
void A64Emitter::emitBr(uint8_t rn) { emitU32(0xD61F0000u | ((rn & 31u) << 5)); }
void A64Emitter::emitBlr(uint8_t rn) { emitU32(0xD63F0000u | ((rn & 31u) << 5)); }

void A64Emitter::emitStpPre64(uint8_t rt1, uint8_t rt2, uint8_t rn, int32_t imm7Scaled) {
    int32_t imm7 = (imm7Scaled / 8) & 0x7F;
    emitU32(0xA9800000u | (static_cast<uint32_t>(imm7) << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt1 & 31u));
}

void A64Emitter::emitLdpPost64(uint8_t rt1, uint8_t rt2, uint8_t rn, int32_t imm7Scaled) {
    int32_t imm7 = (imm7Scaled / 8) & 0x7F;
    emitU32(0xA8C00000u | (static_cast<uint32_t>(imm7) << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt1 & 31u));
}

void A64Emitter::translateInsn(const A32Insn& insn, const Elf32Image& image, A64EmitStats& stats) {
    guestToA64Offset_[insn.pc] = static_cast<uint32_t>(code_.size());

    size_t condSkipPatch = SIZE_MAX;
    if (insn.cond < 14 && insn.op != A32Op::B) {
        condSkipPatch = code_.size();
        emitBCond(insn.cond ^ 1u, 0);
    }

    auto emitDpImm = [&](A32Op op, uint8_t rd, uint8_t rn, uint32_t imm, bool setFlags) {
        if (imm <= 0xFFFu && (op == A32Op::Add || op == A32Op::Sub || op == A32Op::Cmp || op == A32Op::Cmn)) {
            if (op == A32Op::Add) emitAddImm32(rd, rn, static_cast<uint16_t>(imm), setFlags);
            else if (op == A32Op::Sub) emitSubImm32(rd, rn, static_cast<uint16_t>(imm), setFlags);
            else if (op == A32Op::Cmp) emitSubImm32(31, rn, static_cast<uint16_t>(imm), true);
            else emitAddImm32(31, rn, static_cast<uint16_t>(imm), true);
            return;
        }
        emitMovImm32(kScratch0, imm);
        switch (op) {
            case A32Op::Mov: emitMovReg32(rd, kScratch0); break;
            case A32Op::Mvn: emitMvnReg32(rd, kScratch0); break;
            case A32Op::Add: emitAddReg32(rd, rn, kScratch0, setFlags); break;
            case A32Op::Adc: emitAdcReg32(rd, rn, kScratch0, setFlags); break;
            case A32Op::Sub: emitSubReg32(rd, rn, kScratch0, setFlags); break;
            case A32Op::Sbc: emitSbcReg32(rd, rn, kScratch0, setFlags); break;
            case A32Op::Rsb: emitSubReg32(rd, kScratch0, rn, setFlags); break;
            case A32Op::Cmp: emitSubReg32(31, rn, kScratch0, true); break;
            case A32Op::Cmn: emitAddReg32(31, rn, kScratch0, true); break;
            case A32Op::And: emitAndReg32(rd, rn, kScratch0, setFlags); break;
            case A32Op::Tst: emitAndReg32(31, rn, kScratch0, true); break;
            case A32Op::Orr:
                emitOrrReg32(rd, rn, kScratch0);
                if (setFlags) emitAddImm32(31, rd, 0, true);
                break;
            case A32Op::Orn:
                emitMvnReg32(kScratch0, kScratch0);
                emitOrrReg32(rd, rn, kScratch0);
                if (setFlags) emitAddImm32(31, rd, 0, true);
                break;
            case A32Op::Eor:
                emitEorReg32(rd, rn, kScratch0);
                if (setFlags) emitAddImm32(31, rd, 0, true);
                break;
            case A32Op::Teq:
                emitEorReg32(kScratch0, rn, kScratch0);
                emitAddImm32(31, kScratch0, 0, true); // Set exact N and Z flags for TEQ!
                break;
            case A32Op::Bic:
                emitBicReg32(rd, rn, kScratch0);
                if (setFlags) emitAddImm32(31, rd, 0, true);
                break;
            default: emitNop(); break;
        }
    };

    bool translated = true;
    uint8_t rd = mapReg(insn.rd);
    uint8_t rn = mapReg(insn.rn);
    uint8_t rm = mapReg(insn.rm);
    uint8_t ra = mapReg(insn.ra);

    switch (insn.op) {
        case A32Op::Nop:
        case A32Op::It:
        case A32Op::VmrsApsr:
            emitNop();
            break;
        case A32Op::Movw:
            emitMovz32(rd, static_cast<uint16_t>(insn.imm & 0xFFFFu), 0);
            break;
        case A32Op::Movt:
            emitMovk32(rd, static_cast<uint16_t>(insn.imm & 0xFFFFu), 16);
            break;
        case A32Op::Mov:
            if (insn.rd == 15) {
                if (!insn.hasImm && insn.rm == 14) {
                    emitRet(kHostLr);
                } else if (!insn.hasImm) {
                    emitMovReg32(kScratch1, rm);
                    emitShiftedGotCall(kGotDispatchIndirect);
                    emitRet(kHostLr);
                } else {
                    emitNop();
                }
            } else if (insn.hasImm) {
                emitMovImm32(rd, insn.imm);
                if (insn.setFlags) emitAddImm32(31, rd, 0, true);
            } else {
                uint8_t src = rm;
                if (insn.rm == 15) {
                    emitMovImm32(kScratch1, insn.pc + (insn.isThumb ? 4u : 8u));
                    src = kScratch1;
                }
                if (insn.shiftAmt > 0) {
                    if (insn.shiftType == ShiftType::Lsl) emitLslImm32(rd, src, insn.shiftAmt);
                    else if (insn.shiftType == ShiftType::Lsr) emitLsrImm32(rd, src, insn.shiftAmt);
                    else if (insn.shiftType == ShiftType::Asr) emitAsrImm32(rd, src, insn.shiftAmt);
                    else emitRorImm32(rd, src, insn.shiftAmt);
                } else {
                    emitMovReg32(rd, src);
                }
                if (insn.setFlags) emitAddImm32(31, rd, 0, true);
            }
            break;
        case A32Op::Mvn:
            if (insn.hasImm) {
                emitMovImm32(rd, ~insn.imm);
            } else if (insn.shiftAmt > 0) {
                if (insn.shiftType == ShiftType::Lsl) emitLslImm32(kScratch1, rm, insn.shiftAmt);
                else if (insn.shiftType == ShiftType::Lsr) emitLsrImm32(kScratch1, rm, insn.shiftAmt);
                else if (insn.shiftType == ShiftType::Asr) emitAsrImm32(kScratch1, rm, insn.shiftAmt);
                else emitRorImm32(kScratch1, rm, insn.shiftAmt);
                emitMvnReg32(rd, kScratch1);
            } else {
                emitMvnReg32(rd, rm);
            }
            if (insn.setFlags) emitAddImm32(31, rd, 0, true);
            break;
        case A32Op::Add:
            if (insn.rn == 15 && insn.hasImm) {
                uint32_t target = (insn.isThumb ? ((insn.pc + 4) & ~3u) : (insn.pc + 8)) + insn.imm;
                emitMovImm32(rd, target);
                break;
            }
            [[fallthrough]];
        case A32Op::Adc:
        case A32Op::Sub:
            if (insn.op == A32Op::Sub && insn.rn == 15 && insn.hasImm) {
                uint32_t target = (insn.isThumb ? ((insn.pc + 4) & ~3u) : (insn.pc + 8)) - insn.imm;
                emitMovImm32(rd, target);
                break;
            }
            [[fallthrough]];
        case A32Op::Sbc:
        case A32Op::Rsb:
        case A32Op::Cmp:
        case A32Op::Cmn:
        case A32Op::And:
        case A32Op::Tst:
        case A32Op::Orr:
        case A32Op::Orn:
        case A32Op::Eor:
        case A32Op::Teq:
        case A32Op::Bic:
            if (insn.hasImm) {
                emitDpImm(insn.op, rd, rn, insn.imm, insn.setFlags);
            } else {
                uint8_t lhs = rn;
                uint8_t rhs = rm;
                if (insn.rn == 15) {
                    emitMovImm32(kScratch0, insn.pc + (insn.isThumb ? 4u : 8u));
                    lhs = kScratch0;
                }
                if (insn.rm == 15) {
                    emitMovImm32(kScratch1, insn.pc + (insn.isThumb ? 4u : 8u));
                    rhs = kScratch1;
                }
                if (insn.shiftAmt > 0) {
                    if (insn.shiftType == ShiftType::Lsl) emitLslImm32(kScratch1, rhs, insn.shiftAmt);
                    else if (insn.shiftType == ShiftType::Lsr) emitLsrImm32(kScratch1, rhs, insn.shiftAmt);
                    else if (insn.shiftType == ShiftType::Asr) emitAsrImm32(kScratch1, rhs, insn.shiftAmt);
                    else emitRorImm32(kScratch1, rhs, insn.shiftAmt);
                    rhs = kScratch1;
                }
                uint8_t outRd = (insn.rd == 15 && insn.op == A32Op::Add) ? kScratch1 : rd;
                if (insn.op == A32Op::Add) emitAddReg32(outRd, lhs, rhs, insn.setFlags);
                else if (insn.op == A32Op::Adc) emitAdcReg32(rd, lhs, rhs, insn.setFlags);
                else if (insn.op == A32Op::Sub) emitSubReg32(rd, lhs, rhs, insn.setFlags);
                else if (insn.op == A32Op::Sbc) emitSbcReg32(rd, lhs, rhs, insn.setFlags);
                else if (insn.op == A32Op::Rsb) emitSubReg32(rd, rhs, lhs, insn.setFlags);
                else if (insn.op == A32Op::Cmp) emitSubReg32(31, lhs, rhs, true);
                else if (insn.op == A32Op::Cmn) emitAddReg32(31, lhs, rhs, true);
                else if (insn.op == A32Op::And) emitAndReg32(rd, lhs, rhs, insn.setFlags);
                else if (insn.op == A32Op::Tst) emitAndReg32(31, lhs, rhs, true);
                else if (insn.op == A32Op::Orr) {
                    emitOrrReg32(rd, lhs, rhs);
                    if (insn.setFlags) emitAddImm32(31, rd, 0, true);
                }
                else if (insn.op == A32Op::Orn) {
                    emitMvnReg32(kScratch1, rhs);
                    emitOrrReg32(rd, lhs, kScratch1);
                    if (insn.setFlags) emitAddImm32(31, rd, 0, true);
                }
                else if (insn.op == A32Op::Eor) {
                    emitEorReg32(rd, lhs, rhs);
                    if (insn.setFlags) emitAddImm32(31, rd, 0, true);
                }
                else if (insn.op == A32Op::Teq) {
                    emitEorReg32(kScratch0, lhs, rhs);
                    emitAddImm32(31, kScratch0, 0, true); // Set exact N and Z flags for TEQ!
                }
                else if (insn.op == A32Op::Bic) {
                    emitBicReg32(rd, lhs, rhs);
                    if (insn.setFlags) emitAddImm32(31, rd, 0, true);
                }
                if (insn.rd == 15 && insn.op == A32Op::Add) {
                    emitShiftedGotCall(kGotDispatchIndirect);
                    emitRet(kHostLr);
                }
            }
            break;
        case A32Op::Mul:
            emitMul32(rd, rn, rm);
            if (insn.setFlags) emitAddImm32(31, rd, 0, true);
            break;
        case A32Op::Mla:
            emitMadd32(rd, rn, rm, ra);
            if (insn.setFlags) emitAddImm32(31, rd, 0, true);
            break;
        case A32Op::Mls:
            emitMsub32(rd, rn, rm, ra);
            break;
        case A32Op::Umull: emitUmull32(rd, ra, rn, rm, false); break;
        case A32Op::Smull: emitUmull32(rd, ra, rn, rm, true); break;
        case A32Op::Udiv: emitUdiv32(rd, rn, rm); break;
        case A32Op::Sdiv: emitSdiv32(rd, rn, rm); break;
        case A32Op::Clz: emitClz32(rd, rm); break;
        case A32Op::Rev: emitRev32(rd, rm); break;
        case A32Op::Rev16: emitRev16_32(rd, rm); break;
        case A32Op::Rbit: emitRbit32(rd, rm); break;
        case A32Op::Uxtb: emitUbfm32(rd, rm, 0, 7); break;
        case A32Op::Uxth: emitUbfm32(rd, rm, 0, 15); break;
        case A32Op::Sxtb: emitSbfm32(rd, rm, 0, 7); break;
        case A32Op::Sxth: emitSbfm32(rd, rm, 0, 15); break;
        case A32Op::Ubfx: emitUbfm32(rd, rn, insn.lsb, static_cast<uint8_t>(insn.lsb + insn.width - 1)); break;
        case A32Op::Sbfx: emitSbfm32(rd, rn, insn.lsb, static_cast<uint8_t>(insn.lsb + insn.width - 1)); break;
        case A32Op::Bfi:  emitBfm32(rd, rn, static_cast<uint8_t>((32u - insn.lsb) & 31u), static_cast<uint8_t>((insn.width - 1u) & 31u)); break;
        case A32Op::Bfc:  emitBfm32(rd, 31u, static_cast<uint8_t>((32u - insn.lsb) & 31u), static_cast<uint8_t>((insn.width - 1u) & 31u)); break;
        case A32Op::Lsl:
            if (insn.hasImm) emitLslImm32(rd, rm, static_cast<uint8_t>(insn.imm));
            else emitU32(0x1AC02000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
            if (insn.setFlags) emitAddImm32(31, rd, 0, true);
            break;
        case A32Op::Lsr:
            if (insn.hasImm) emitLsrImm32(rd, rm, static_cast<uint8_t>(insn.imm));
            else emitU32(0x1AC02400u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
            if (insn.setFlags) emitAddImm32(31, rd, 0, true);
            break;
        case A32Op::Asr:
            if (insn.hasImm) emitAsrImm32(rd, rm, static_cast<uint8_t>(insn.imm));
            else emitU32(0x1AC02800u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
            if (insn.setFlags) emitAddImm32(31, rd, 0, true);
            break;
        case A32Op::Ror:
            if (insn.hasImm) emitRorImm32(rd, rm, static_cast<uint8_t>(insn.imm));
            else emitU32(0x1AC02C00u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
            if (insn.setFlags) emitAddImm32(31, rd, 0, true);
            break;

        case A32Op::Ldr:
        case A32Op::Ldrb:
        case A32Op::Ldrh:
        case A32Op::Ldrsb:
        case A32Op::Ldrsh:
        case A32Op::Str:
        case A32Op::Strb:
        case A32Op::Strh: {
            if (insn.op == A32Op::Ldr && insn.rn == 15 && insn.hasImm) {
                uint32_t base = insn.isThumb ? ((insn.pc + 4) & ~3u) : (insn.pc + 8);
                uint32_t poolAddr = insn.addOffset ? (base + insn.imm) : (base - insn.imm);
                uint32_t val = 0;
                if (image.readU32(poolAddr, val)) emitMovImm32(rd, val);
                else emitMovImm32(rd, poolAddr);
                break;
            }
            uint32_t pcBase = insn.isThumb ? ((insn.pc + 4u) & ~3u) : (insn.pc + 8u);
            emitComputeGuestAddr(insn.rn, insn.regOffset, insn.rm, insn.shiftAmt, insn.addOffset, insn.imm, insn.preIndex, pcBase);
            if (insn.op == A32Op::Ldr) emitLdrU32Off(rd, kScratch0, 0);
            else if (insn.op == A32Op::Str) emitStrU32Off(rd, kScratch0, 0);
            else if (insn.op == A32Op::Ldrb) emitLdrbU32Off(rd, kScratch0, 0);
            else if (insn.op == A32Op::Strb) emitStrbU32Off(rd, kScratch0, 0);
            else if (insn.op == A32Op::Ldrh) emitLdrhU32Off(rd, kScratch0, 0);
            else if (insn.op == A32Op::Strh) emitStrhU32Off(rd, kScratch0, 0);
            else if (insn.op == A32Op::Ldrsb) emitLdrsbU32Off(rd, kScratch0, 0);
            else if (insn.op == A32Op::Ldrsh) emitLdrshU32Off(rd, kScratch0, 0);

            if (insn.writeBack) {
                if (insn.regOffset) {
                    uint8_t rhs = rm;
                    if (insn.shiftAmt > 0) {
                        emitLslImm32(kScratch1, rm, insn.shiftAmt);
                        rhs = kScratch1;
                    }
                    if (insn.addOffset) emitAddReg32(rn, rn, rhs, false);
                    else emitSubReg32(rn, rn, rhs, false);
                } else if (insn.imm != 0 && insn.imm <= 0xFFFu) {
                    if (insn.addOffset) emitAddImm32(rn, rn, static_cast<uint16_t>(insn.imm));
                    else emitSubImm32(rn, rn, static_cast<uint16_t>(insn.imm));
                }
            }
            break;
        }
        case A32Op::Ldrd:
        case A32Op::Strd: {
            emitComputeGuestAddr(insn.rn, false, 0, 0, insn.addOffset, insn.imm, insn.preIndex, insn.isThumb ? ((insn.pc + 4u) & ~3u) : (insn.pc + 8u));
            uint8_t rt2 = mapReg(insn.rt2);
            if (insn.op == A32Op::Ldrd) {
                emitLdrU32Off(rd, kScratch0, 0);
                emitLdrU32Off(rt2, kScratch0, 4);
            } else {
                emitStrU32Off(rd, kScratch0, 0);
                emitStrU32Off(rt2, kScratch0, 4);
            }
            if (insn.writeBack && insn.imm != 0 && insn.imm <= 0xFFFu) {
                if (insn.addOffset) emitAddImm32(rn, rn, static_cast<uint16_t>(insn.imm));
                else emitSubImm32(rn, rn, static_cast<uint16_t>(insn.imm));
            }
            break;
        }
        case A32Op::Stm: {
            uint32_t count = 0;
            for (int r = 0; r <= 14; ++r) {
                if (insn.regList & (1u << r)) count++;
            }
            if (insn.rn == 13 && (insn.regList & (1u << 14))) {
                emitStpPre64(29, kHostLr, kHostSp, -16);
            }
            if (count > 0) {
                uint32_t bytes = count * 4u;
                if (insn.writeBack && !insn.addOffset) {
                    emitSubImm32(rn, rn, static_cast<uint16_t>(bytes));
                }
                emitComputeGuestAddr(insn.rn, false, 0, 0, true, 0, true);
                uint32_t slot = 0;
                for (int r = 0; r <= 14; ++r) {
                    if (insn.regList & (1u << r)) {
                        emitStrU32Off(mapReg(static_cast<uint8_t>(r)), kScratch0, slot * 4u);
                        slot++;
                    }
                }
                if (insn.writeBack && insn.addOffset) {
                    emitAddImm32(rn, rn, static_cast<uint16_t>(bytes));
                }
            }
            break;
        }
        case A32Op::Ldm: {
            uint32_t count = 0;
            for (int r = 0; r <= 15; ++r) {
                if (insn.regList & (1u << r)) count++;
            }
            if (count > 0) {
                emitComputeGuestAddr(insn.rn, false, 0, 0, true, 0, true);
                uint32_t slot = 0;
                for (int r = 0; r <= 14; ++r) {
                    if (insn.regList & (1u << r)) {
                        emitLdrU32Off(mapReg(static_cast<uint8_t>(r)), kScratch0, slot * 4u);
                        slot++;
                    }
                }
                if (insn.writeBack) {
                    if (insn.addOffset) emitAddImm32(rn, rn, static_cast<uint16_t>(count * 4u));
                    else emitSubImm32(rn, rn, static_cast<uint16_t>(count * 4u));
                }
            }
            if (insn.rn == 13 && (insn.regList & (1u << 15))) {
                emitLdpPost64(29, kHostLr, kHostSp, 16);
                emitRet(kHostLr);
            } else if (insn.rn == 13 && (insn.regList & (1u << 14))) {
                // Balanced host frame unwind for PUSH {..., lr} -> POP {..., lr}; BX lr
                emitLdpPost64(29, kHostLr, kHostSp, 16);
            }
            break;
        }
        case A32Op::Ldrex:
            emitComputeGuestAddr(insn.rn, false, 0, 0, true, 0, true);
            emitLdaxr32(rd, kScratch0);
            break;
        case A32Op::Strex:
            emitComputeGuestAddr(insn.rn, false, 0, 0, true, 0, true);
            emitStlxr32(rd, rm, kScratch0);
            break;
        case A32Op::Dmb:
            emitDmbIsh();
            break;

        // VFP / NEON
        case A32Op::Vmov: emitFmovReg(insn.vd, insn.vm, insn.isDouble); break;
        case A32Op::VmovCoreToSingle: emitFmovCoreToSingle(insn.vn, rd); break;
        case A32Op::VmovSingleToCore: emitFmovSingleToCore(rd, insn.vn); break;
        case A32Op::VaddF32: emitFadd(insn.vd, insn.vn, insn.vm, false); break;
        case A32Op::VsubF32: emitFsub(insn.vd, insn.vn, insn.vm, false); break;
        case A32Op::VmulF32: emitFmul(insn.vd, insn.vn, insn.vm, false); break;
        case A32Op::VdivF32: emitFdiv(insn.vd, insn.vn, insn.vm, false); break;
        case A32Op::VmlaF32: emitFmadd32(insn.vd, insn.vn, insn.vm, insn.vd); break;
        case A32Op::VmlsF32: emitFmsub32(insn.vd, insn.vn, insn.vm, insn.vd); break;
        case A32Op::VabsF32: emitFabs(insn.vd, insn.vm, false); break;
        case A32Op::VnegF32: emitFneg(insn.vd, insn.vm, false); break;
        case A32Op::VsqrtF32: emitFsqrt(insn.vd, insn.vm, false); break;
        case A32Op::VcmpF32: emitFcmp(insn.vd, insn.vm, false, insn.hasImm); break;
        case A32Op::VaddF64: emitFadd(insn.vd, insn.vn, insn.vm, true); break;
        case A32Op::VsubF64: emitFsub(insn.vd, insn.vn, insn.vm, true); break;
        case A32Op::VmulF64: emitFmul(insn.vd, insn.vn, insn.vm, true); break;
        case A32Op::VdivF64: emitFdiv(insn.vd, insn.vn, insn.vm, true); break;
        case A32Op::VabsF64: emitFabs(insn.vd, insn.vm, true); break;
        case A32Op::VnegF64: emitFneg(insn.vd, insn.vm, true); break;
        case A32Op::VsqrtF64: emitFsqrt(insn.vd, insn.vm, true); break;
        case A32Op::VcmpF64: emitFcmp(insn.vd, insn.vm, true, insn.hasImm); break;
        case A32Op::Vcvt: emitFcvt(insn.vd, insn.vm, insn.vcvtOp); break;
        case A32Op::Vldr:
            emitComputeGuestAddr(insn.rn, false, 0, 0, insn.addOffset, insn.imm, true, insn.isThumb ? ((insn.pc + 4u) & ~3u) : (insn.pc + 8u));
            emitVldr(insn.vd, kScratch0, insn.isDouble);
            break;
        case A32Op::Vstr:
            emitComputeGuestAddr(insn.rn, false, 0, 0, insn.addOffset, insn.imm, true, insn.isThumb ? ((insn.pc + 4u) & ~3u) : (insn.pc + 8u));
            emitVstr(insn.vd, kScratch0, insn.isDouble);
            break;
        case A32Op::Vpush:
            for (uint8_t i = 0; i < insn.vfpCount; ++i) {
                emitSubImm32(kGuestSp, kGuestSp, insn.isDouble ? 8 : 4);
                emitComputeGuestAddr(13, false, 0, 0, true, 0, true);
                emitVstr(static_cast<uint8_t>(insn.vd + i), kScratch0, insn.isDouble);
            }
            break;
        case A32Op::Vpop:
            for (uint8_t i = 0; i < insn.vfpCount; ++i) {
                emitComputeGuestAddr(13, false, 0, 0, true, 0, true);
                emitVldr(static_cast<uint8_t>(insn.vd + i), kScratch0, insn.isDouble);
                emitAddImm32(kGuestSp, kGuestSp, insn.isDouble ? 8 : 4);
            }
            break;
        case A32Op::VaddVec:
        case A32Op::VsubVec:
        case A32Op::VmulVec:
            emitNeonVecOp(insn.op, insn.vd, insn.vn, insn.vm, insn.isQuad, insn.isVecFloat, insn.vecElemSize);
            break;
        case A32Op::Vdup: {
            uint32_t q = insn.isQuad ? (1u << 30) : 0u;
            uint32_t imm5 = 1u << (insn.vecElemSize & 3u);
            uint8_t vd = insn.isQuad ? static_cast<uint8_t>(insn.vd >> 1) : insn.vd;
            emitU32(0x0E000C00u | q | (imm5 << 16) | ((rn & 31u) << 5) | (vd & 31u));
            break;
        }
        case A32Op::Vld1:
        case A32Op::Vst1:
            emitComputeGuestAddr(insn.rn, false, 0, 0, true, 0, true);
            for (uint8_t i = 0; i < insn.vfpCount; ++i) {
                if (insn.op == A32Op::Vld1) emitVldr(static_cast<uint8_t>(insn.vd + i), kScratch0, true);
                else emitVstr(static_cast<uint8_t>(insn.vd + i), kScratch0, true);
                emitU32(0x91002210u); // ADD X16, X16, #8 (preserve 64-bit arena base!)
            }
            if (insn.writeBack) {
                emitAddImm32(rn, rn, static_cast<uint16_t>(insn.vfpCount * 8u));
            }
            break;

        // Branches & External PLT / Indirect Calls
        case A32Op::B:
        case A32Op::Bl:
        case A32Op::BlxImm: {
            auto pltIt = image.pltStubMap.find(insn.branchTarget & ~1u);
            if (pltIt != image.pltStubMap.end()) {
                // Direct PLT external call: marshal (symName, a0, a1, a2, a3, guestSp) -> emux_shim_call_import
                uint32_t impIdx = internImportName(pltIt->second);
                emitStpPre64(4, 5, kHostSp, -16);
                emitMovReg64(4, 3);
                emitMovReg64(3, 2);
                emitMovReg64(2, 1);
                emitMovReg64(1, 0);
                emitMovReg32(5, kGuestSp);
                patchSites_.push_back({static_cast<uint32_t>(code_.size()), TextPatchKind::ImportStrAddrX0, impIdx});
                emitNop();
                emitNop();
                emitGotCall(kGotCallImport);
                emitLdpPost64(4, 5, kHostSp, 16);
                stats.pltCallsResolved++;
                break;
            }
            PendingBranch pb{};
            pb.a64ByteOffset = code_.size();
            pb.guestTarget = insn.branchTarget;
            pb.isLink = (insn.op == A32Op::Bl || insn.op == A32Op::BlxImm);
            pb.isCond = (insn.op == A32Op::B && insn.cond < 14);
            pb.condOrReg = insn.cond;
            if (pb.isLink) {
                emitMovImm32(kGuestLr, (insn.pc + insn.size) | (insn.isThumb ? 1u : 0u));
                pb.a64ByteOffset = code_.size();
            }
            pendingBranches_.push_back(pb);
            if (pb.isLink) emitBl(0);
            else if (pb.isCond) emitBCond(insn.cond, 0);
            else emitB(0);
            break;
        }
        case A32Op::Cbz:
        case A32Op::Cbnz: {
            PendingBranch pb{};
            pb.a64ByteOffset = code_.size();
            pb.guestTarget = insn.branchTarget;
            pb.isCbz = (insn.op == A32Op::Cbz);
            pb.isCbnz = (insn.op == A32Op::Cbnz);
            pb.condOrReg = rn;
            pendingBranches_.push_back(pb);
            if (pb.isCbz) emitCbz32(rn, 0);
            else emitCbnz32(rn, 0);
            break;
        }
        case A32Op::Bx:
            if (insn.rm == 14) {
                emitRet(kHostLr);
            } else {
                // Tail/indirect branch via shim lookup
                emitMovReg32(kScratch1, rm);
                emitShiftedGotCall(kGotDispatchIndirect);
                emitRet(kHostLr);
            }
            break;
        case A32Op::BlxReg:
            // Indirect call: W17 = targetGuestAddr, shift args X0..X3 -> X1..X4, W5 = guestSp
            emitMovReg32(kScratch1, rm);
            emitShiftedGotCall(kGotDispatchIndirect);
            break;
        case A32Op::Svc:
            emitMovReg32(kScratch1, 7); // ARM32 EABI syscall number in R7
            emitShiftedGotCall(kGotSyscall, false);
            break;
        case A32Op::Tbb:
        case A32Op::Tbh: {
            // Thumb-2 jump table: targetGuest = (pc + 4) + 2 * table[rm]
            uint32_t pcPlus4 = insn.pc + 4u;
            if (insn.rn == 15) {
                emitMovImm32(kScratch0, pcPlus4);
            } else {
                emitMovReg32(kScratch0, rn);
            }
            if (insn.op == A32Op::Tbh) {
                emitLslImm32(kScratch1, rm, 1);
                emitAddReg32(kScratch0, kScratch0, kScratch1, false);
            } else {
                emitAddReg32(kScratch0, kScratch0, rm, false);
            }
            // X16 = X28 + UXTW(W16)
            emitU32(0x8B204000u | (static_cast<uint32_t>(kScratch0) << 16) | (static_cast<uint32_t>(kArenaReg) << 5) | kScratch0);
            if (insn.op == A32Op::Tbh) emitLdrhU32Off(kScratch0, kScratch0, 0);
            else emitLdrbU32Off(kScratch0, kScratch0, 0);
            emitLslImm32(kScratch0, kScratch0, 1);
            emitMovImm32(kScratch1, pcPlus4);
            emitAddReg32(kScratch0, kScratch0, kScratch1, false);

            // Preserve caller-saved guest regs X0..X7 + X29/X30 across emux_shim_lookup_target(W0)
            emitStpPre64(0, 1, kHostSp, -16);
            emitStpPre64(2, 3, kHostSp, -16);
            emitStpPre64(4, 5, kHostSp, -16);
            emitStpPre64(6, 7, kHostSp, -16);
            emitStpPre64(29, kHostLr, kHostSp, -16);
            emitMovReg32(0, kScratch0);
            emitGotCall(kGotLookupTarget);
            emitMovReg64(kScratch0, 0);
            emitLdpPost64(29, kHostLr, kHostSp, 16);
            emitLdpPost64(6, 7, kHostSp, 16);
            emitLdpPost64(4, 5, kHostSp, 16);
            emitLdpPost64(2, 3, kHostSp, 16);
            emitLdpPost64(0, 1, kHostSp, 16);
            // CBZ X16, +2 (skip BR X16 if unresolved)
            emitU32(0xB4000040u | kScratch0);
            emitBr(kScratch0);
            break;
        }
        default:
            emitNop();
            if (insn.op == A32Op::Unknown) translated = false;
            break;
    }

    if (translated) stats.translatedInsns++;
    else stats.fallbackInsns++;

    if (condSkipPatch != SIZE_MAX) {
        int32_t words = static_cast<int32_t>((code_.size() - condSkipPatch) / 4u);
        uint32_t patched = 0x54000000u | ((static_cast<uint32_t>(words) & 0x7FFFFu) << 5) | ((insn.cond ^ 1u) & 0xFu);
        patchU32(condSkipPatch, patched);
    }
}

A64EmitResult A64Emitter::emitFromElf32(const Elf32Image& image) {
    code_.clear();
    guestToA64Offset_.clear();
    pendingBranches_.clear();
    patchSites_.clear();
    importNameIndex_.clear();
    importNames_.clear();

    A64EmitResult result{};

    std::unordered_set<uint32_t> thumbFunctions;
    for (const auto& exp : image.exports) {
        if (exp.isFunction() && exp.isThumb()) {
            thumbFunctions.insert(exp.address());
        }
    }

    std::vector<Elf32SymbolInfo> fnExports;
    for (const auto& exp : image.exports) {
        if (exp.isFunction() && exp.address() >= image.minVaddr && exp.address() < image.maxVaddr) {
            fnExports.push_back(exp);
        }
    }

    // Layout .text:
    // [0 .. 32): __emux_module_init()
    // [32 .. 32 + N*80): export trampolines
    result.moduleInitOffset = 0;
    emitModuleInitStub();
    const size_t trampBase = code_.size(); // 32
    code_.resize(trampBase + fnExports.size() * kTrampolineBytes, 0);

    // Collect sorted ISA mode anchors (ARM32 vs Thumb-2) so mixed-mode .so binaries
    // (like libunity.so, libngserv.so, libgwallet.so + ARM32 .plt stubs) decode accurately.
    struct ModeAnchor {
        uint32_t addr;
        bool isThumb;
    };
    std::vector<ModeAnchor> anchors;
    anchors.reserve(image.exports.size() + image.initArray.size() + image.finiArray.size() + image.pltStubMap.size() + 4);
    for (const auto& exp : image.exports) {
        if (exp.isFunction() && exp.address() >= image.minVaddr && exp.address() < image.maxVaddr) {
            anchors.push_back({exp.address(), exp.isThumb()});
        }
    }
    if (image.initFunc) anchors.push_back({image.initFunc & ~1u, (image.initFunc & 1u) != 0});
    for (uint32_t fn : image.initArray) {
        if (fn && fn != 0xFFFFFFFFu) anchors.push_back({fn & ~1u, (fn & 1u) != 0});
    }
    if (image.finiFunc) anchors.push_back({image.finiFunc & ~1u, (image.finiFunc & 1u) != 0});
    for (uint32_t fn : image.finiArray) {
        if (fn && fn != 0xFFFFFFFFu) anchors.push_back({fn & ~1u, (fn & 1u) != 0});
    }
    for (const auto& kv : image.pltStubMap) {
        anchors.push_back({kv.first & ~3u, false});
    }
    std::sort(anchors.begin(), anchors.end(), [](const ModeAnchor& a, const ModeAnchor& b) {
        return a.addr < b.addr;
    });
    // Deduplicate identical addresses
    std::vector<ModeAnchor> dedupAnchors;
    for (const auto& a : anchors) {
        if (dedupAnchors.empty() || dedupAnchors.back().addr != a.addr) {
            dedupAnchors.push_back(a);
        }
    }

    const bool globalDefaultThumb = (thumbFunctions.size() > (fnExports.size() / 2));

    for (const auto& range : image.codeRanges) {
        uint32_t curStart = range.start;
        bool curThumb = globalDefaultThumb;

        // Check if an anchor sits at or right before range.start
        auto it = std::upper_bound(dedupAnchors.begin(), dedupAnchors.end(), curStart,
                                   [](uint32_t v, const ModeAnchor& a) { return v < a.addr; });
        if (it != dedupAnchors.begin()) {
            curThumb = std::prev(it)->isThumb;
        }

        while (curStart < range.end) {
            auto nextIt = std::upper_bound(dedupAnchors.begin(), dedupAnchors.end(), curStart,
                                           [](uint32_t v, const ModeAnchor& a) { return v < a.addr; });
            uint32_t nextEnd = range.end;
            bool nextThumb = curThumb;
            while (nextIt != dedupAnchors.end() && nextIt->addr < range.end) {
                if (nextIt->isThumb != curThumb) {
                    nextEnd = nextIt->addr;
                    nextThumb = nextIt->isThumb;
                    break;
                }
                ++nextIt;
            }
            if (nextEnd > curStart) {
                const uint8_t* ptr = image.ptrAt(curStart, nextEnd - curStart);
                if (ptr) {
                    auto insns = Arm32Decoder::decodeRange(ptr, curStart, nextEnd, curThumb);
                    result.stats.decodedInsns += static_cast<uint32_t>(insns.size());
                    for (const auto& insn : insns) {
                        translateInsn(insn, image, result.stats);
                    }
                }
            }
            curStart = nextEnd;
            curThumb = nextThumb;
        }
    }

    for (const auto& pb : pendingBranches_) {
        auto it = guestToA64Offset_.find(pb.guestTarget);
        if (it == guestToA64Offset_.end()) {
            result.stats.unresolvedBranches++;
            patchU32(pb.a64ByteOffset, 0xD503201Fu);
            continue;
        }
        int32_t diffWords = static_cast<int32_t>(it->second - pb.a64ByteOffset) / 4;
        if (pb.isLink) {
            patchU32(pb.a64ByteOffset, 0x94000000u | (static_cast<uint32_t>(diffWords) & 0x03FFFFFFu));
        } else if (pb.isCond) {
            patchU32(pb.a64ByteOffset, 0x54000000u | ((static_cast<uint32_t>(diffWords) & 0x7FFFFu) << 5) | (pb.condOrReg & 0xFu));
        } else if (pb.isCbz) {
            patchU32(pb.a64ByteOffset, 0x34000000u | ((static_cast<uint32_t>(diffWords) & 0x7FFFFu) << 5) | (pb.condOrReg & 31u));
        } else if (pb.isCbnz) {
            patchU32(pb.a64ByteOffset, 0x35000000u | ((static_cast<uint32_t>(diffWords) & 0x7FFFFu) << 5) | (pb.condOrReg & 31u));
        } else {
            patchU32(pb.a64ByteOffset, 0x14000000u | (static_cast<uint32_t>(diffWords) & 0x03FFFFFFu));
        }
    }

    for (size_t i = 0; i < fnExports.size(); ++i) {
        const auto& exp = fnExports[i];
        uint32_t trampOff = static_cast<uint32_t>(trampBase + i * kTrampolineBytes);
        auto it = guestToA64Offset_.find(exp.address());
        uint32_t targetOff = (it != guestToA64Offset_.end()) ? it->second : UINT32_MAX;
        uint32_t exportKind = 0;
        if (exp.name == "JNI_OnLoad" || exp.name == "JNI_OnUnload") exportKind = 1;
        else if (exp.name.rfind("Java_", 0) == 0) exportKind = 2;
        else if (exp.name == "ANativeActivity_onCreate") exportKind = 3;
        emitExportTrampoline(trampOff, targetOff, exportKind);

        RecompiledExport re{};
        re.name = exp.name;
        re.guestVaddr = exp.address();
        re.a64Offset = trampOff;
        re.isFunction = true;
        result.exports.push_back(std::move(re));
    }

    // Also export global data symbols (STT_OBJECT / STT_NOTYPE, e.g. _MotionEvent_getAxisValue, mono_use_imt)
    // so cross-module GOT relocations resolve to the real 32-bit guest data address instead of synthetic import tokens.
    for (const auto& exp : image.exports) {
        if (!exp.isFunction() && exp.address() >= image.minVaddr && exp.address() < image.maxVaddr) {
            RecompiledExport re{};
            re.name = exp.name;
            re.guestVaddr = exp.address();
            re.a64Offset = 0;
            re.isFunction = false;
            result.exports.push_back(std::move(re));
        }
    }

    result.lookupTable.reserve(guestToA64Offset_.size());
    for (const auto& kv : guestToA64Offset_) {
        result.lookupTable.push_back({kv.first, kv.second});
    }
    std::sort(result.lookupTable.begin(), result.lookupTable.end(),
              [](const GuestToA64Entry& a, const GuestToA64Entry& b) {
                  return a.guestVaddr < b.guestVaddr;
              });

    result.stats.exportedFunctions = static_cast<uint32_t>(fnExports.size());
    result.textBytes = std::move(code_);
    result.importNamesUsed = std::move(importNames_);
    result.patchSites = std::move(patchSites_);
    return result;
}

} // namespace emux::recompiler
