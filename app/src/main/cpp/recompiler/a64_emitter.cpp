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
} // namespace

uint8_t A64Emitter::mapReg(uint8_t guestReg) {
    if (guestReg <= 12) return guestReg;
    if (guestReg == 13) return kGuestSp;
    if (guestReg == 14) return kGuestLr;
    return kScratch0;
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

void A64Emitter::emitUdiv32(uint8_t rd, uint8_t rn, uint8_t rm) {
    emitU32(0x1AC00800u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitSdiv32(uint8_t rd, uint8_t rn, uint8_t rm) {
    emitU32(0x1AC00C00u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitClz32(uint8_t rd, uint8_t rn) {
    emitU32(0x5AC01000u | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitRev32(uint8_t rd, uint8_t rn) {
    emitU32(0x5AC00800u | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitRev16_32(uint8_t rd, uint8_t rn) {
    emitU32(0x5AC00400u | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitRbit32(uint8_t rd, uint8_t rn) {
    emitU32(0x5AC00000u | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitUbfm32(uint8_t rd, uint8_t rn, uint8_t immr, uint8_t imms) {
    emitU32(0x53000000u | ((immr & 31u) << 16) | ((imms & 31u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitSbfm32(uint8_t rd, uint8_t rn, uint8_t immr, uint8_t imms) {
    emitU32(0x13000000u | ((immr & 31u) << 16) | ((imms & 31u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitLslImm32(uint8_t rd, uint8_t rn, uint8_t shift) {
    shift &= 31u;
    if (shift == 0) {
        emitMovReg32(rd, rn);
        return;
    }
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
    if (shift == 0) {
        emitMovReg32(rd, rn);
        return;
    }
    // EXTR Wd, Wn, Wn, #shift
    emitU32(0x13800000u | ((rn & 31u) << 16) | (shift << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

void A64Emitter::emitComputeGuestAddr(
    uint8_t guestRn,
    bool regOffset,
    uint8_t guestRm,
    uint8_t shiftAmt,
    bool addOffset,
    uint32_t imm,
    bool preIndex
) {
    uint8_t rn = mapReg(guestRn);
    // ADD X16, X28, W_rn, UXTW  (0x8B204000 | (rn << 16) | (28 << 5) | 16)
    emitU32(0x8B204000u | ((rn & 31u) << 16) | (kArenaReg << 5) | kScratch0);

    if (regOffset) {
        uint8_t rm = mapReg(guestRm);
        uint32_t s = shiftAmt & 7u;
        // ADD/SUB X16, X16, W_rm, UXTW #s
        uint32_t op = addOffset ? 0x8B204000u : 0xCB204000u;
        emitU32(op | ((rm & 31u) << 16) | (s << 10) | (kScratch0 << 5) | kScratch0);
    } else if (preIndex && imm != 0) {
        if (imm <= 0xFFFu) {
            uint32_t op = addOffset ? 0x91000000u : 0xD1000000u;
            emitU32(op | ((imm & 0xFFFu) << 10) | (kScratch0 << 5) | kScratch0);
        } else {
            emitMovImm32(kScratch1, imm);
            uint32_t op = addOffset ? 0x8B204000u : 0xCB204000u;
            emitU32(op | (kScratch1 << 16) | (kScratch0 << 5) | kScratch0);
        }
    }
}

void A64Emitter::emitLdrU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled) {
    uint32_t idx = (imm12Scaled >> 2) & 0xFFFu;
    emitU32(0xB9400000u | (idx << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitStrU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled) {
    uint32_t idx = (imm12Scaled >> 2) & 0xFFFu;
    emitU32(0xB9000000u | (idx << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitLdrbU32Off(uint8_t rt, uint8_t rn, uint32_t imm12) {
    emitU32(0x39400000u | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitStrbU32Off(uint8_t rt, uint8_t rn, uint32_t imm12) {
    emitU32(0x39000000u | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitLdrhU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled) {
    uint32_t idx = (imm12Scaled >> 1) & 0xFFFu;
    emitU32(0x79400000u | (idx << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitStrhU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled) {
    uint32_t idx = (imm12Scaled >> 1) & 0xFFFu;
    emitU32(0x79000000u | (idx << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitLdrsbU32Off(uint8_t rt, uint8_t rn, uint32_t imm12) {
    emitU32(0x39C00000u | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

void A64Emitter::emitLdrshU32Off(uint8_t rt, uint8_t rn, uint32_t imm12Scaled) {
    uint32_t idx = (imm12Scaled >> 1) & 0xFFFu;
    emitU32(0x79C00000u | (idx << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

// VFP / NEON emitters
void A64Emitter::emitFmovReg(uint8_t vd, uint8_t vn, bool isDouble) {
    uint32_t base = isDouble ? 0x1E604000u : 0x1E204000u;
    emitU32(base | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFmovCoreToSingle(uint8_t sd, uint8_t wn) {
    emitU32(0x1E270000u | ((wn & 31u) << 5) | (sd & 31u));
}

void A64Emitter::emitFmovSingleToCore(uint8_t wd, uint8_t sn) {
    emitU32(0x1E260000u | ((sn & 31u) << 5) | (wd & 31u));
}

void A64Emitter::emitFadd(uint8_t vd, uint8_t vn, uint8_t vm, bool isDouble) {
    uint32_t base = isDouble ? 0x1E602800u : 0x1E202800u;
    emitU32(base | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFsub(uint8_t vd, uint8_t vn, uint8_t vm, bool isDouble) {
    uint32_t base = isDouble ? 0x1E603800u : 0x1E203800u;
    emitU32(base | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFmul(uint8_t vd, uint8_t vn, uint8_t vm, bool isDouble) {
    uint32_t base = isDouble ? 0x1E600800u : 0x1E200800u;
    emitU32(base | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFdiv(uint8_t vd, uint8_t vn, uint8_t vm, bool isDouble) {
    uint32_t base = isDouble ? 0x1E601800u : 0x1E201800u;
    emitU32(base | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFmadd32(uint8_t sd, uint8_t sn, uint8_t sm, uint8_t sa) {
    emitU32(0x1F000000u | ((sm & 31u) << 16) | ((sa & 31u) << 10) | ((sn & 31u) << 5) | (sd & 31u));
}

void A64Emitter::emitFabs(uint8_t vd, uint8_t vn, bool isDouble) {
    uint32_t base = isDouble ? 0x1E60C000u : 0x1E20C000u;
    emitU32(base | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFneg(uint8_t vd, uint8_t vn, bool isDouble) {
    uint32_t base = isDouble ? 0x1E614000u : 0x1E214000u;
    emitU32(base | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFsqrt(uint8_t vd, uint8_t vn, bool isDouble) {
    uint32_t base = isDouble ? 0x1E61C000u : 0x1E21C000u;
    emitU32(base | ((vn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitFcmp(uint8_t vn, uint8_t vm, bool isDouble, bool withZero) {
    uint32_t base = isDouble ? 0x1E602000u : 0x1E202000u;
    if (withZero) {
        emitU32(base | 0x08u | ((vn & 31u) << 5));
    } else {
        emitU32(base | ((vm & 31u) << 16) | ((vn & 31u) << 5));
    }
}

void A64Emitter::emitFcvt(uint8_t vd, uint8_t vn, uint8_t vcvtOp) {
    switch (vcvtOp) {
        case 0: // SCVTF Sd, Sn (via W16)
            emitFmovSingleToCore(kScratch0, vn);
            emitU32(0x1E220000u | (kScratch0 << 5) | (vd & 31u));
            break;
        case 1: // UCVTF Sd, Sn
            emitFmovSingleToCore(kScratch0, vn);
            emitU32(0x1E230000u | (kScratch0 << 5) | (vd & 31u));
            break;
        case 2: // FCVTZS W16, Sn -> Sd
            emitU32(0x1E380000u | ((vn & 31u) << 5) | kScratch0);
            emitFmovCoreToSingle(vd, kScratch0);
            break;
        case 3: // FCVTZU W16, Sn -> Sd
            emitU32(0x1E390000u | ((vn & 31u) << 5) | kScratch0);
            emitFmovCoreToSingle(vd, kScratch0);
            break;
        case 4: // FCVT Dd, Sn
            emitU32(0x1E22C000u | ((vn & 31u) << 5) | (vd & 31u));
            break;
        case 5: // FCVT Sd, Dn
            emitU32(0x1E624000u | ((vn & 31u) << 5) | (vd & 31u));
            break;
        default:
            emitNop();
            break;
    }
}

void A64Emitter::emitVldr(uint8_t vd, uint8_t rn, bool isDouble) {
    uint32_t base = isDouble ? 0xFD400000u : 0xBD400000u;
    emitU32(base | ((rn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitVstr(uint8_t vd, uint8_t rn, bool isDouble) {
    uint32_t base = isDouble ? 0xFD000000u : 0xBD000000u;
    emitU32(base | ((rn & 31u) << 5) | (vd & 31u));
}

void A64Emitter::emitB(int32_t imm26Words) {
    emitU32(0x14000000u | (static_cast<uint32_t>(imm26Words) & 0x03FFFFFFu));
}

void A64Emitter::emitBl(int32_t imm26Words) {
    emitU32(0x94000000u | (static_cast<uint32_t>(imm26Words) & 0x03FFFFFFu));
}

void A64Emitter::emitBCond(uint8_t cond, int32_t imm19Words) {
    emitU32(0x54000000u | ((static_cast<uint32_t>(imm19Words) & 0x7FFFFu) << 5) | (cond & 0xFu));
}

void A64Emitter::emitCbz32(uint8_t rt, int32_t imm19Words) {
    emitU32(0x34000000u | ((static_cast<uint32_t>(imm19Words) & 0x7FFFFu) << 5) | (rt & 31u));
}

void A64Emitter::emitCbnz32(uint8_t rt, int32_t imm19Words) {
    emitU32(0x35000000u | ((static_cast<uint32_t>(imm19Words) & 0x7FFFFu) << 5) | (rt & 31u));
}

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
            case A32Op::Orr: emitOrrReg32(rd, rn, kScratch0); break;
            case A32Op::Eor: emitEorReg32(rd, rn, kScratch0); break;
            case A32Op::Teq: emitEorReg32(31, rn, kScratch0); break;
            case A32Op::Bic: emitBicReg32(rd, rn, kScratch0); break;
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
                if (!insn.hasImm && insn.rm == 14) emitRet(kHostLr);
                else emitNop();
            } else if (insn.hasImm) {
                emitMovImm32(rd, insn.imm);
            } else {
                emitMovReg32(rd, rm);
            }
            break;
        case A32Op::Mvn:
            if (insn.hasImm) emitMovImm32(rd, ~insn.imm);
            else emitMvnReg32(rd, rm);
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
        case A32Op::Sbc:
        case A32Op::Rsb:
        case A32Op::Cmp:
        case A32Op::Cmn:
        case A32Op::And:
        case A32Op::Tst:
        case A32Op::Orr:
        case A32Op::Eor:
        case A32Op::Teq:
        case A32Op::Bic:
            if (insn.hasImm) {
                emitDpImm(insn.op, rd, rn, insn.imm, insn.setFlags);
            } else {
                uint8_t rhs = rm;
                if (insn.shiftAmt > 0) {
                    if (insn.shiftType == ShiftType::Lsl) emitLslImm32(kScratch1, rm, insn.shiftAmt);
                    else if (insn.shiftType == ShiftType::Lsr) emitLsrImm32(kScratch1, rm, insn.shiftAmt);
                    else if (insn.shiftType == ShiftType::Asr) emitAsrImm32(kScratch1, rm, insn.shiftAmt);
                    else emitRorImm32(kScratch1, rm, insn.shiftAmt);
                    rhs = kScratch1;
                }
                if (insn.op == A32Op::Add) emitAddReg32(rd, rn, rhs, insn.setFlags);
                else if (insn.op == A32Op::Adc) emitAdcReg32(rd, rn, rhs, insn.setFlags);
                else if (insn.op == A32Op::Sub) emitSubReg32(rd, rn, rhs, insn.setFlags);
                else if (insn.op == A32Op::Sbc) emitSbcReg32(rd, rn, rhs, insn.setFlags);
                else if (insn.op == A32Op::Rsb) emitSubReg32(rd, rhs, rn, insn.setFlags);
                else if (insn.op == A32Op::Cmp) emitSubReg32(31, rn, rhs, true);
                else if (insn.op == A32Op::Cmn) emitAddReg32(31, rn, rhs, true);
                else if (insn.op == A32Op::And) emitAndReg32(rd, rn, rhs, insn.setFlags);
                else if (insn.op == A32Op::Tst) emitAndReg32(31, rn, rhs, true);
                else if (insn.op == A32Op::Orr) emitOrrReg32(rd, rn, rhs);
                else if (insn.op == A32Op::Eor) emitEorReg32(rd, rn, rhs);
                else if (insn.op == A32Op::Teq) emitEorReg32(31, rn, rhs);
                else if (insn.op == A32Op::Bic) emitBicReg32(rd, rn, rhs);
            }
            break;
        case A32Op::Mul: emitMul32(rd, rn, rm); break;
        case A32Op::Mla: emitMadd32(rd, rn, rm, ra); break;
        case A32Op::Mls: emitMsub32(rd, rn, rm, ra); break;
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
        case A32Op::Lsl: emitLslImm32(rd, rm, static_cast<uint8_t>(insn.imm)); break;
        case A32Op::Lsr: emitLsrImm32(rd, rm, static_cast<uint8_t>(insn.imm)); break;
        case A32Op::Asr: emitAsrImm32(rd, rm, static_cast<uint8_t>(insn.imm)); break;
        case A32Op::Ror: emitRorImm32(rd, rm, static_cast<uint8_t>(insn.imm)); break;

        // Memory (X28 Guest Arena)
        case A32Op::Ldr:
        case A32Op::Ldrb:
        case A32Op::Ldrh:
        case A32Op::Ldrsb:
        case A32Op::Ldrsh:
        case A32Op::Str:
        case A32Op::Strb:
        case A32Op::Strh: {
            if (insn.op == A32Op::Ldr && insn.rn == 15 && insn.hasImm) {
                uint32_t poolAddr = (insn.isThumb ? ((insn.pc + 4) & ~3u) : (insn.pc + 8)) + insn.imm;
                uint32_t val = 0;
                if (image.readU32(poolAddr, val)) emitMovImm32(rd, val);
                else emitMovImm32(rd, poolAddr);
                break;
            }
            emitComputeGuestAddr(insn.rn, insn.regOffset, insn.rm, insn.shiftAmt, insn.addOffset, insn.imm, insn.preIndex);
            if (insn.op == A32Op::Ldr) emitLdrU32Off(rd, kScratch0, 0);
            else if (insn.op == A32Op::Str) emitStrU32Off(rd, kScratch0, 0);
            else if (insn.op == A32Op::Ldrb) emitLdrbU32Off(rd, kScratch0, 0);
            else if (insn.op == A32Op::Strb) emitStrbU32Off(rd, kScratch0, 0);
            else if (insn.op == A32Op::Ldrh) emitLdrhU32Off(rd, kScratch0, 0);
            else if (insn.op == A32Op::Strh) emitStrhU32Off(rd, kScratch0, 0);
            else if (insn.op == A32Op::Ldrsb) emitLdrsbU32Off(rd, kScratch0, 0);
            else if (insn.op == A32Op::Ldrsh) emitLdrshU32Off(rd, kScratch0, 0);

            if (insn.writeBack && !insn.regOffset && insn.imm != 0 && insn.imm <= 0xFFFu) {
                if (insn.addOffset) emitAddImm32(rn, rn, static_cast<uint16_t>(insn.imm));
                else emitSubImm32(rn, rn, static_cast<uint16_t>(insn.imm));
            }
            break;
        }
        case A32Op::Ldrd:
        case A32Op::Strd: {
            emitComputeGuestAddr(insn.rn, false, 0, 0, insn.addOffset, insn.imm, insn.preIndex);
            uint8_t rt2 = mapReg(insn.rt2);
            if (insn.op == A32Op::Ldrd) {
                emitLdrU32Off(rd, kScratch0, 0);
                emitLdrU32Off(rt2, kScratch0, 4);
            } else {
                emitStrU32Off(rd, kScratch0, 0);
                emitStrU32Off(rt2, kScratch0, 4);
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
                    emitAddImm32(rn, rn, static_cast<uint16_t>(count * 4u));
                }
            }
            if (insn.rn == 13 && (insn.regList & (1u << 15))) {
                emitLdpPost64(29, kHostLr, kHostSp, 16);
                emitRet(kHostLr);
            }
            break;
        }

        // VFP / NEON
        case A32Op::Vmov: emitFmovReg(insn.vd, insn.vm, insn.isDouble); break;
        case A32Op::VmovCoreToSingle: emitFmovCoreToSingle(insn.vn, rd); break;
        case A32Op::VmovSingleToCore: emitFmovSingleToCore(rd, insn.vn); break;
        case A32Op::VaddF32: emitFadd(insn.vd, insn.vn, insn.vm, false); break;
        case A32Op::VsubF32: emitFsub(insn.vd, insn.vn, insn.vm, false); break;
        case A32Op::VmulF32: emitFmul(insn.vd, insn.vn, insn.vm, false); break;
        case A32Op::VdivF32: emitFdiv(insn.vd, insn.vn, insn.vm, false); break;
        case A32Op::VmlaF32: emitFmadd32(insn.vd, insn.vn, insn.vm, insn.vd); break;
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
            emitComputeGuestAddr(insn.rn, false, 0, 0, insn.addOffset, insn.imm, true);
            emitVldr(insn.vd, kScratch0, insn.isDouble);
            break;
        case A32Op::Vstr:
            emitComputeGuestAddr(insn.rn, false, 0, 0, insn.addOffset, insn.imm, true);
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

        // Branches
        case A32Op::B:
        case A32Op::Bl:
        case A32Op::BlxImm: {
            PendingBranch pb{};
            pb.a64ByteOffset = code_.size();
            pb.guestTarget = insn.branchTarget;
            pb.isLink = (insn.op == A32Op::Bl || insn.op == A32Op::BlxImm);
            pb.isCond = (insn.op == A32Op::B && insn.cond < 14);
            pb.condOrReg = insn.cond;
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
            if (insn.rm == 14) emitRet(kHostLr);
            else emitBr(rm);
            break;
        case A32Op::BlxReg:
            emitBlr(rm);
            break;
        case A32Op::Svc:
        case A32Op::Tbb:
        case A32Op::Tbh:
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

    const size_t trampolineBytes = fnExports.size() * 16u;
    code_.resize(trampolineBytes, 0);

    for (const auto& range : image.codeRanges) {
        const uint8_t* ptr = image.ptrAt(range.start, range.end - range.start);
        if (!ptr) continue;

        bool defaultThumb = !thumbFunctions.empty();
        auto insns = Arm32Decoder::decodeRange(ptr, range.start, range.end, defaultThumb);
        result.stats.decodedInsns += static_cast<uint32_t>(insns.size());
        for (const auto& insn : insns) {
            translateInsn(insn, image, result.stats);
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
        uint32_t trampOff = static_cast<uint32_t>(i * 16u);

        auto it = guestToA64Offset_.find(exp.address());
        if (it != guestToA64Offset_.end()) {
            patchU32(trampOff + 0, 0xA9BF7BFDu); // STP X29, X30, [SP, #-16]!
            int32_t blWords = static_cast<int32_t>(it->second - (trampOff + 4)) / 4;
            patchU32(trampOff + 4, 0x94000000u | (static_cast<uint32_t>(blWords) & 0x03FFFFFFu));
            patchU32(trampOff + 8, 0xA8C17BFDu); // LDP X29, X30, [SP], #16
            patchU32(trampOff + 12, 0xD65F03C0u); // RET
        } else {
            patchU32(trampOff + 0, 0x52800000u);
            patchU32(trampOff + 4, 0xD65F03C0u);
            patchU32(trampOff + 8, 0xD503201Fu);
            patchU32(trampOff + 12, 0xD503201Fu);
        }

        RecompiledExport re{};
        re.name = exp.name;
        re.guestVaddr = exp.address();
        re.a64Offset = trampOff;
        re.isFunction = true;
        result.exports.push_back(std::move(re));
    }

    // Build sorted Guest->A64 lookup table for indirect branch / RegisterNatives resolution
    result.lookupTable.reserve(guestToA64Offset_.size());
    for (const auto& kv : guestToA64Offset_) {
        result.lookupTable.push_back({kv.first, kv.second});
    }
    std::sort(result.lookupTable.begin(), result.lookupTable.end(),
              [](const GuestToA64Entry& a, const GuestToA64Entry& b) {
                  return a.guestVaddr < b.guestVaddr;
              });

    result.stats.exportedFunctions = static_cast<uint32_t>(result.exports.size());
    result.textBytes = std::move(code_);
    return result;
}

} // namespace emux::recompiler
