#include "arm32_decoder.h"

#include <cstring>

namespace emux::recompiler {

namespace {

inline uint32_t ror32(uint32_t val, uint32_t rot) {
    rot &= 31u;
    if (rot == 0) return val;
    return (val >> rot) | (val << (32u - rot));
}

inline int32_t signExtend(uint32_t val, int bits) {
    uint32_t shift = 32 - bits;
    return static_cast<int32_t>(val << shift) >> shift;
}

inline uint32_t thumbExpandImm(uint32_t imm12) {
    uint32_t top = (imm12 >> 10) & 3u;
    if (top == 0) {
        uint32_t op = (imm12 >> 8) & 3u;
        uint32_t byte = imm12 & 0xFFu;
        switch (op) {
            case 0: return byte;
            case 1: return (byte << 16) | byte;
            case 2: return (byte << 24) | (byte << 8);
            case 3: return (byte << 24) | (byte << 16) | (byte << 8) | byte;
        }
    }
    uint32_t val = 0x80u | (imm12 & 0x7Fu);
    uint32_t rot = (imm12 >> 7) & 0x1Fu;
    return ror32(val, rot);
}

A32Op mapDpOpcode(uint32_t opc) {
    switch (opc) {
        case 0:  return A32Op::And;
        case 1:  return A32Op::Eor;
        case 2:  return A32Op::Sub;
        case 3:  return A32Op::Rsb;
        case 4:  return A32Op::Add;
        case 5:  return A32Op::Adc;
        case 6:  return A32Op::Sbc;
        case 8:  return A32Op::Tst;
        case 9:  return A32Op::Teq;
        case 10: return A32Op::Cmp;
        case 11: return A32Op::Cmn;
        case 12: return A32Op::Orr;
        case 13: return A32Op::Mov;
        case 14: return A32Op::Bic;
        case 15: return A32Op::Mvn;
        default: return A32Op::Unknown;
    }
}

inline uint8_t decodeVfpReg(uint32_t base4, uint32_t bit1, bool isDouble) {
    return isDouble ? static_cast<uint8_t>((bit1 << 4) | base4)
                    : static_cast<uint8_t>((base4 << 1) | bit1);
}

// Decode common 32-bit VFP/Coprocessor instructions (shared between ARM and Thumb-2)
bool tryDecodeVfp32(uint32_t word, A32Insn& insn) {
    uint32_t cp = (word >> 8) & 0xFu;
    if (cp != 10 && cp != 11) return false;
    bool isDouble = (cp == 11);
    insn.isDouble = isDouble;

    // VMRS APSR_nzcv, FPSCR: 0xEEF1FA10
    if ((word & 0x0FFFFFFFu) == 0x0EF1FA10u) {
        insn.op = A32Op::VmrsApsr;
        return true;
    }

    // VDUP.{8,16,32} Qd/Dd, Rt: 0x0E800B10 (mask 0x0F900F50)
    if (isDouble && (word & 0x0F900F50u) == 0x0E800B10u) {
        insn.op = A32Op::Vdup;
        insn.isQuad = ((word >> 21) & 1u) != 0;
        uint32_t b = (word >> 22) & 1u;
        uint32_t e = (word >> 5) & 1u;
        insn.vecElemSize = b ? 0 : (e ? 1 : 2);
        insn.vd = decodeVfpReg((word >> 16) & 0xFu, (word >> 7) & 1u, true);
        insn.rn = static_cast<uint8_t>((word >> 12) & 0xFu);
        return true;
    }

    // VMOV Rt, Sn / VMOV Sn, Rt: 0x0E000A10 / 0x0E100A10
    if (!isDouble && (word & 0x0FE00F7Fu) == 0x0E000A10u) {
        bool toCore = ((word >> 20) & 1u) != 0;
        insn.op = toCore ? A32Op::VmovSingleToCore : A32Op::VmovCoreToSingle;
        insn.rd = static_cast<uint8_t>((word >> 12) & 0xFu);
        insn.vn = decodeVfpReg((word >> 16) & 0xFu, (word >> 7) & 1u, false);
        return true;
    }

    // VLDR / VSTR: (word & 0x0F300E00) == 0x0D100A00 / 0x0D000A00
    if ((word & 0x0F300E00u) == 0x0D100A00u || (word & 0x0F300E00u) == 0x0D000A00u) {
        bool load = ((word >> 20) & 1u) != 0;
        insn.op = load ? A32Op::Vldr : A32Op::Vstr;
        insn.rn = static_cast<uint8_t>((word >> 16) & 0xFu);
        insn.vd = decodeVfpReg((word >> 12) & 0xFu, (word >> 22) & 1u, isDouble);
        insn.addOffset = ((word >> 23) & 1u) != 0;
        insn.hasImm = true;
        insn.imm = (word & 0xFFu) * 4u;
        return true;
    }

    // VPUSH / VPOP
    if ((word & 0x0FBF0E00u) == 0x0D2D0A00u) {
        insn.op = A32Op::Vpush;
        insn.vd = decodeVfpReg((word >> 12) & 0xFu, (word >> 22) & 1u, isDouble);
        uint32_t imm8 = word & 0xFFu;
        insn.vfpCount = static_cast<uint8_t>(isDouble ? (imm8 / 2u) : imm8);
        return true;
    }
    if ((word & 0x0FBF0E00u) == 0x0CBD0A00u) {
        insn.op = A32Op::Vpop;
        insn.vd = decodeVfpReg((word >> 12) & 0xFu, (word >> 22) & 1u, isDouble);
        uint32_t imm8 = word & 0xFFu;
        insn.vfpCount = static_cast<uint8_t>(isDouble ? (imm8 / 2u) : imm8);
        return true;
    }

    // VFP Data-processing (bit 27..24 == 0xE, bit 4 == 0)
    if ((word & 0x0F000E10u) == 0x0E000A00u) {
        uint32_t opc1 = (word >> 20) & 0xFu;
        uint32_t opc2 = (word >> 16) & 0xFu;
        uint32_t opc3 = (word >> 6) & 3u;
        insn.vd = decodeVfpReg((word >> 12) & 0xFu, (word >> 22) & 1u, isDouble);
        insn.vn = decodeVfpReg((word >> 16) & 0xFu, (word >> 7) & 1u, isDouble);
        insn.vm = decodeVfpReg(word & 0xFu, (word >> 5) & 1u, isDouble);

        if ((opc1 & 0xBu) == 0x0u) {
            // VMLA / VMLS
            insn.op = (opc3 & 1u) ? A32Op::VmlsF32 : A32Op::VmlaF32;
            return !isDouble;
        }
        if ((opc1 & 0xBu) == 0x2u) {
            insn.op = (opc3 & 1u) ? (isDouble ? A32Op::VmulF64 : A32Op::VmulF32)
                                  : (isDouble ? A32Op::VmulF64 : A32Op::VmulF32);
            return true;
        }
        if ((opc1 & 0xBu) == 0x3u) {
            if (opc3 & 1u) insn.op = isDouble ? A32Op::VsubF64 : A32Op::VsubF32;
            else insn.op = isDouble ? A32Op::VaddF64 : A32Op::VaddF32;
            return true;
        }
        if ((opc1 & 0xBu) == 0x8u && (opc3 & 1u) == 0) {
            insn.op = isDouble ? A32Op::VdivF64 : A32Op::VdivF32;
            return true;
        }
        if ((opc1 & 0xBu) == 0xBu) {
            if (opc2 == 0 && (opc3 & 1u) == 1) {
                insn.op = A32Op::Vmov;
                return true;
            }
            if (opc2 == 0 && (opc3 & 3u) == 3) {
                insn.op = isDouble ? A32Op::VabsF64 : A32Op::VabsF32;
                return true;
            }
            if (opc2 == 1 && (opc3 & 3u) == 1) {
                insn.op = isDouble ? A32Op::VnegF64 : A32Op::VnegF32;
                return true;
            }
            if (opc2 == 1 && (opc3 & 3u) == 3) {
                insn.op = isDouble ? A32Op::VsqrtF64 : A32Op::VsqrtF32;
                return true;
            }
            if ((opc2 == 4 || opc2 == 5) && (opc3 & 1u) == 1) {
                insn.op = isDouble ? A32Op::VcmpF64 : A32Op::VcmpF32;
                insn.hasImm = (opc2 == 5); // Compare with 0.0
                return true;
            }
            if (opc2 == 7 && (opc3 & 3u) == 3) {
                insn.op = A32Op::Vcvt;
                insn.vcvtOp = isDouble ? 5 : 4; // f64->f32 or f32->f64
                return true;
            }
            if (opc2 == 8 && (opc3 & 1u) == 1) {
                insn.op = A32Op::Vcvt;
                insn.vcvtOp = ((word >> 7) & 1u) ? 0 : 1; // s32/u32 -> float
                return true;
            }
            if ((opc2 == 12 || opc2 == 13) && (opc3 & 1u) == 1) {
                insn.op = A32Op::Vcvt;
                insn.vcvtOp = (opc2 == 13) ? 2 : 3; // float -> s32/u32
                return true;
            }
        }
    }

    return false;
}

bool tryDecodeNeon32(uint32_t word, A32Insn& insn) {
    // NEON Data Processing: 0xF2000000..0xF3FFFFFF (ARM) or 0xEF000000..0xEFFFFFFF (Thumb-2)
    uint32_t top8 = word >> 24;
    if (top8 == 0xF2u || top8 == 0xF3u || top8 == 0xEFu || top8 == 0xFFu) {
        uint32_t u = (word >> 24) & 1u;
        uint32_t size = (word >> 20) & 3u;
        uint32_t opc = (word >> 8) & 0xFu;
        uint32_t bit4 = (word >> 4) & 1u;
        bool q = ((word >> 6) & 1u) != 0;

        uint8_t vd = decodeVfpReg((word >> 12) & 0xFu, (word >> 22) & 1u, true);
        uint8_t vn = decodeVfpReg((word >> 16) & 0xFu, (word >> 7) & 1u, true);
        uint8_t vm = decodeVfpReg(word & 0xFu, (word >> 5) & 1u, true);

        insn.isQuad = q;
        insn.vd = q ? static_cast<uint8_t>(vd >> 1) : vd;
        insn.vn = q ? static_cast<uint8_t>(vn >> 1) : vn;
        insn.vm = q ? static_cast<uint8_t>(vm >> 1) : vm;
        insn.vecElemSize = static_cast<uint8_t>(size);

        if (opc == 8 && bit4 == 0 && size < 3) {
            insn.op = u ? A32Op::VsubVec : A32Op::VaddVec;
            insn.isVecFloat = false;
            return true;
        }
        if (opc == 9 && bit4 == 1 && u == 0 && size < 3) {
            insn.op = A32Op::VmulVec;
            insn.isVecFloat = false;
            return true;
        }
        if (opc == 13 && bit4 == 0 && u == 0 && (size == 0 || size == 2)) {
            insn.op = (size == 2) ? A32Op::VsubVec : A32Op::VaddVec;
            insn.isVecFloat = true;
            insn.vecElemSize = 2;
            return true;
        }
        if (opc == 13 && bit4 == 1 && u == 1 && size == 0) {
            insn.op = A32Op::VmulVec;
            insn.isVecFloat = true;
            insn.vecElemSize = 2;
            return true;
        }
    }

    // NEON VLD1 / VST1 (ARM 0xF4xx / Thumb-2 0xF9xx), covering both D=0 (d0..d15) and D=1 (d16..d31)
    if ((word & 0xFF900000u) == 0xF4000000u || (word & 0xFF900000u) == 0xF9000000u ||
        (word & 0xFF900000u) == 0xF4200000u || (word & 0xFF900000u) == 0xF9200000u) {
        bool load = ((word >> 21) & 1u) != 0;
        uint32_t type = (word >> 8) & 0xFu;
        if (type == 7 || type == 10 || type == 6 || type == 2) {
            insn.op = load ? A32Op::Vld1 : A32Op::Vst1;
            insn.rn = static_cast<uint8_t>((word >> 16) & 0xFu);
            insn.rm = static_cast<uint8_t>(word & 0xFu);
            insn.vd = decodeVfpReg((word >> 12) & 0xFu, (word >> 22) & 1u, true);
            insn.vecElemSize = static_cast<uint8_t>((word >> 6) & 3u);
            insn.vfpCount = (type == 7) ? 1 : (type == 10 ? 2 : (type == 6 ? 3 : 4));
            insn.writeBack = (insn.rm != 15);
            return true;
        }
    }
    return false;
}

} // namespace

A32Insn Arm32Decoder::decodeArm(uint32_t pc, uint32_t word) {
    A32Insn insn{};
    insn.pc = pc;
    insn.raw = word;
    insn.size = 4;
    insn.isThumb = false;
    insn.cond = static_cast<uint8_t>((word >> 28) & 0xFu);

    if (word == 0xE320F000u || word == 0xE1A00000u) {
        insn.op = A32Op::Nop;
        return insn;
    }

    if (insn.cond == 0xF) {
        if (tryDecodeNeon32(word, insn)) {
            insn.cond = 14;
            return insn;
        }
        if ((word & 0x0E000000u) == 0x0A000000u) {
            insn.op = A32Op::BlxImm;
            int32_t imm24 = signExtend(word & 0x00FFFFFFu, 24);
            uint32_t h = (word >> 24) & 1u;
            insn.branchTarget = pc + 8 + static_cast<uint32_t>((imm24 << 2) | (h << 1));
            insn.targetThumb = true;
            return insn;
        }
        return insn;
    }

    if (tryDecodeVfp32(word, insn)) {
        return insn;
    }

    uint32_t op1 = (word >> 25) & 7u;

    if ((word & 0x0F000000u) == 0x0F000000u) {
        insn.op = A32Op::Svc;
        insn.hasImm = true;
        insn.imm = word & 0x00FFFFFFu;
        return insn;
    }

    if ((word & 0x0FFFFFF0u) == 0x012FFF10u) {
        insn.op = A32Op::Bx;
        insn.rm = static_cast<uint8_t>(word & 0xFu);
        return insn;
    }
    if ((word & 0x0FFFFFF0u) == 0x012FFF30u) {
        insn.op = A32Op::BlxReg;
        insn.rm = static_cast<uint8_t>(word & 0xFu);
        return insn;
    }

    if (op1 == 5) {
        bool link = ((word >> 24) & 1u) != 0;
        insn.op = link ? A32Op::Bl : A32Op::B;
        int32_t imm24 = signExtend(word & 0x00FFFFFFu, 24);
        insn.branchTarget = pc + 8 + static_cast<uint32_t>(imm24 << 2);
        insn.targetThumb = false;
        return insn;
    }

    if (op1 == 4) {
        bool load = ((word >> 20) & 1u) != 0;
        insn.op = load ? A32Op::Ldm : A32Op::Stm;
        insn.rn = static_cast<uint8_t>((word >> 16) & 0xFu);
        insn.regList = static_cast<uint16_t>(word & 0xFFFFu);
        insn.preIndex = ((word >> 24) & 1u) != 0;
        insn.addOffset = ((word >> 23) & 1u) != 0;
        insn.writeBack = !insn.preIndex || (((word >> 21) & 1u) != 0);
        return insn;
    }

    // UBFX / SBFX / BFI / BFC
    if ((word & 0x0FE00070u) == 0x07E00050u || (word & 0x0FE00070u) == 0x07A00050u) {
        insn.op = ((word >> 22) & 1u) ? A32Op::Ubfx : A32Op::Sbfx;
        insn.rd = static_cast<uint8_t>((word >> 12) & 0xFu);
        insn.rn = static_cast<uint8_t>(word & 0xFu);
        insn.lsb = static_cast<uint8_t>((word >> 7) & 0x1Fu);
        insn.width = static_cast<uint8_t>(((word >> 16) & 0x1Fu) + 1u);
        return insn;
    }
    if ((word & 0x0FE00070u) == 0x07C00010u) {
        insn.rd = static_cast<uint8_t>((word >> 12) & 0xFu);
        insn.rn = static_cast<uint8_t>(word & 0xFu);
        insn.op = (insn.rn == 15) ? A32Op::Bfc : A32Op::Bfi;
        insn.lsb = static_cast<uint8_t>((word >> 7) & 0x1Fu);
        uint8_t msb = static_cast<uint8_t>((word >> 16) & 0x1Fu);
        insn.width = (msb >= insn.lsb) ? static_cast<uint8_t>(msb - insn.lsb + 1u) : 1u;
        return insn;
    }

    // UXTB / UXTH / SXTB / SXTH
    if ((word & 0x0FF00070u) == 0x06E00070u) { insn.op = A32Op::Uxtb; insn.rd = (word >> 12) & 0xF; insn.rm = word & 0xF; return insn; }
    if ((word & 0x0FF00070u) == 0x06F00070u) { insn.op = A32Op::Uxth; insn.rd = (word >> 12) & 0xF; insn.rm = word & 0xF; return insn; }
    if ((word & 0x0FF00070u) == 0x06A00070u) { insn.op = A32Op::Sxtb; insn.rd = (word >> 12) & 0xF; insn.rm = word & 0xF; return insn; }
    if ((word & 0x0FF00070u) == 0x06B00070u) { insn.op = A32Op::Sxth; insn.rd = (word >> 12) & 0xF; insn.rm = word & 0xF; return insn; }

    // REV / REV16 / RBIT
    if ((word & 0x0FFF0FF0u) == 0x06BF0F30u) { insn.op = A32Op::Rev; insn.rd = (word >> 12) & 0xF; insn.rm = word & 0xF; return insn; }
    if ((word & 0x0FFF0FF0u) == 0x06BF0FB0u) { insn.op = A32Op::Rev16; insn.rd = (word >> 12) & 0xF; insn.rm = word & 0xF; return insn; }
    if ((word & 0x0FFF0FF0u) == 0x06FF0F30u) { insn.op = A32Op::Rbit; insn.rd = (word >> 12) & 0xF; insn.rm = word & 0xF; return insn; }

    // UDIV / SDIV
    if ((word & 0x0FD0F0F0u) == 0x0710F010u) {
        insn.op = ((word >> 21) & 1u) ? A32Op::Udiv : A32Op::Sdiv;
        insn.rd = static_cast<uint8_t>((word >> 16) & 0xFu);
        insn.rm = static_cast<uint8_t>((word >> 8) & 0xFu);
        insn.rn = static_cast<uint8_t>(word & 0xFu);
        return insn;
    }

    // Single Data Transfer (LDR / STR / LDRB / STRB)
    if (op1 == 2 || (op1 == 3 && ((word >> 4) & 1u) == 0)) {
        bool load = ((word >> 20) & 1u) != 0;
        bool byte = ((word >> 22) & 1u) != 0;
        insn.op = load ? (byte ? A32Op::Ldrb : A32Op::Ldr) : (byte ? A32Op::Strb : A32Op::Str);
        insn.rn = static_cast<uint8_t>((word >> 16) & 0xFu);
        insn.rd = static_cast<uint8_t>((word >> 12) & 0xFu);
        insn.preIndex = ((word >> 24) & 1u) != 0;
        insn.addOffset = ((word >> 23) & 1u) != 0;
        insn.writeBack = !insn.preIndex || (((word >> 21) & 1u) != 0);
        if (op1 == 2) {
            insn.hasImm = true;
            insn.imm = word & 0xFFFu;
        } else {
            insn.regOffset = true;
            insn.rm = static_cast<uint8_t>(word & 0xFu);
            insn.shiftType = static_cast<ShiftType>((word >> 5) & 3u);
            insn.shiftAmt = static_cast<uint8_t>((word >> 7) & 0x1Fu);
        }
        return insn;
    }

    // MOVW / MOVT
    if ((word & 0x0FF00000u) == 0x03000000u) {
        insn.op = A32Op::Movw;
        insn.rd = static_cast<uint8_t>((word >> 12) & 0xFu);
        insn.hasImm = true;
        insn.imm = ((word >> 4) & 0xF000u) | (word & 0xFFFu);
        return insn;
    }
    if ((word & 0x0FF00000u) == 0x03400000u) {
        insn.op = A32Op::Movt;
        insn.rd = static_cast<uint8_t>((word >> 12) & 0xFu);
        insn.hasImm = true;
        insn.imm = ((word >> 4) & 0xF000u) | (word & 0xFFFu);
        return insn;
    }

    // MUL / MLA / MLS
    if ((word & 0x0FC000F0u) == 0x00000090u) {
        bool acc = ((word >> 21) & 1u) != 0;
        insn.op = acc ? A32Op::Mla : A32Op::Mul;
        insn.rd = static_cast<uint8_t>((word >> 16) & 0xFu);
        insn.ra = static_cast<uint8_t>((word >> 12) & 0xFu);
        insn.rm = static_cast<uint8_t>((word >> 8) & 0xFu);
        insn.rn = static_cast<uint8_t>(word & 0xFu);
        insn.setFlags = ((word >> 20) & 1u) != 0;
        return insn;
    }
    if ((word & 0x0FF000F0u) == 0x00600090u) {
        insn.op = A32Op::Mls;
        insn.rd = static_cast<uint8_t>((word >> 16) & 0xFu);
        insn.ra = static_cast<uint8_t>((word >> 12) & 0xFu);
        insn.rm = static_cast<uint8_t>((word >> 8) & 0xFu);
        insn.rn = static_cast<uint8_t>(word & 0xFu);
        return insn;
    }

    // DMB / DSB / ISB memory barriers (0xF57FF040..0xF57FF06F)
    if ((word & 0xFFFFFF00u) == 0xF57FF000u) {
        insn.op = A32Op::Dmb;
        insn.cond = 14;
        return insn;
    }

    // LDREX Rt, [Rn] (0x01900F9F) & STREX Rd, Rt, [Rn] (0x01800FF0)
    if ((word & 0x0FF00FFFu) == 0x01900F9Fu) {
        insn.op = A32Op::Ldrex;
        insn.rn = static_cast<uint8_t>((word >> 16) & 0xFu);
        insn.rd = static_cast<uint8_t>((word >> 12) & 0xFu);
        return insn;
    }
    if ((word & 0x0FF00FF0u) == 0x01800F90u) {
        insn.op = A32Op::Strex;
        insn.rn = static_cast<uint8_t>((word >> 16) & 0xFu);
        insn.rd = static_cast<uint8_t>((word >> 12) & 0xFu); // status result
        insn.rm = static_cast<uint8_t>(word & 0xFu);         // Rt value to store
        return insn;
    }

    // UMULL / SMULL
    if ((word & 0x0FA000F0u) == 0x00800090u) {
        insn.op = ((word >> 22) & 1u) ? A32Op::Smull : A32Op::Umull;
        insn.rd = static_cast<uint8_t>((word >> 16) & 0xFu); // RdHi
        insn.ra = static_cast<uint8_t>((word >> 12) & 0xFu); // RdLo
        insn.rm = static_cast<uint8_t>((word >> 8) & 0xFu);
        insn.rn = static_cast<uint8_t>(word & 0xFu);
        return insn;
    }

    // Halfword / Signed / Doubleword transfer
    if (op1 == 0 && (word & 0x90u) == 0x90u && ((word >> 5) & 3u) != 0) {
        bool load = ((word >> 20) & 1u) != 0;
        uint32_t sh = (word >> 5) & 3u;
        if (load && sh == 1) insn.op = A32Op::Ldrh;
        else if (!load && sh == 1) insn.op = A32Op::Strh;
        else if (load && sh == 2) insn.op = A32Op::Ldrsb;
        else if (load && sh == 3) insn.op = A32Op::Ldrsh;
        else if (!load && sh == 2) insn.op = A32Op::Ldrd;
        else if (!load && sh == 3) insn.op = A32Op::Strd;
        insn.rn = static_cast<uint8_t>((word >> 16) & 0xFu);
        insn.rd = static_cast<uint8_t>((word >> 12) & 0xFu);
        insn.rt2 = static_cast<uint8_t>(insn.rd + 1u);
        insn.preIndex = ((word >> 24) & 1u) != 0;
        insn.addOffset = ((word >> 23) & 1u) != 0;
        insn.writeBack = !insn.preIndex || (((word >> 21) & 1u) != 0);
        if ((word >> 22) & 1u) {
            insn.hasImm = true;
            insn.imm = ((word >> 4) & 0xF0u) | (word & 0xFu);
        } else {
            insn.regOffset = true;
            insn.rm = static_cast<uint8_t>(word & 0xFu);
        }
        return insn;
    }

    // CLZ
    if ((word & 0x0FFF0FF0u) == 0x016F0F10u) {
        insn.op = A32Op::Clz;
        insn.rd = static_cast<uint8_t>((word >> 12) & 0xFu);
        insn.rm = static_cast<uint8_t>(word & 0xFu);
        return insn;
    }

    // Data Processing (imm or reg)
    if (op1 == 0 || op1 == 1) {
        uint32_t opc = (word >> 21) & 0xFu;
        insn.op = mapDpOpcode(opc);
        insn.setFlags = ((word >> 20) & 1u) != 0;
        insn.rn = static_cast<uint8_t>((word >> 16) & 0xFu);
        insn.rd = static_cast<uint8_t>((word >> 12) & 0xFu);
        if (op1 == 1) {
            insn.hasImm = true;
            uint32_t rot = ((word >> 8) & 0xFu) * 2u;
            insn.imm = ror32(word & 0xFFu, rot);
        } else if (((word >> 4) & 1u) == 0) {
            insn.rm = static_cast<uint8_t>(word & 0xFu);
            insn.shiftType = static_cast<ShiftType>((word >> 5) & 3u);
            insn.shiftAmt = static_cast<uint8_t>((word >> 7) & 0x1Fu);
        }
        return insn;
    }

    return insn;
}

A32Insn Arm32Decoder::decodeThumb(uint32_t pc, const uint8_t* ptr, size_t maxBytes) {
    A32Insn insn{};
    insn.pc = pc;
    insn.isThumb = true;
    insn.cond = 14;

    if (maxBytes < 2) {
        insn.size = 2;
        return insn;
    }

    uint16_t hw1 = 0;
    std::memcpy(&hw1, ptr, 2);

    bool is32Bit = ((hw1 >> 11) >= 0x1Du);
    if (is32Bit && maxBytes >= 4) {
        uint16_t hw2 = 0;
        std::memcpy(&hw2, ptr + 2, 2);
        insn.size = 4;
        uint32_t word32 = (static_cast<uint32_t>(hw1) << 16) | hw2;
        insn.raw = word32;

        // VFP / NEON in Thumb-2
        if ((hw1 & 0xEC00u) == 0xEC00u && tryDecodeVfp32(word32, insn)) {
            return insn;
        }
        if ((hw1 & 0xEF00u) == 0xEF00u || (hw1 & 0xFF00u) == 0xF900u) {
            if (tryDecodeNeon32(word32, insn)) {
                return insn;
            }
        }

        // Thumb-2 BL / BLX / B.W
        if ((hw1 & 0xF800u) == 0xF000u && (hw2 & 0x8000u) == 0x8000u) {
            uint32_t s = (hw1 >> 10) & 1u;
            uint32_t j1 = (hw2 >> 13) & 1u;
            uint32_t j2 = (hw2 >> 11) & 1u;
            if ((hw2 & 0xD000u) == 0xD000u || (hw2 & 0xD000u) == 0xC000u) {
                bool isBlx = (hw2 & 0x1000u) == 0;
                insn.op = isBlx ? A32Op::BlxImm : A32Op::Bl;
                uint32_t i1 = (~(j1 ^ s)) & 1u;
                uint32_t i2 = (~(j2 ^ s)) & 1u;
                uint32_t imm25 = (s << 24) | (i1 << 23) | (i2 << 22) | ((hw1 & 0x3FFu) << 12) | ((hw2 & 0x7FFu) << 1);
                int32_t off = signExtend(imm25, 25);
                uint32_t base = pc + 4;
                if (isBlx) base &= ~3u;
                insn.branchTarget = base + static_cast<uint32_t>(off);
                insn.targetThumb = !isBlx;
                return insn;
            }
            if ((hw2 & 0xD000u) == 0x9000u) {
                insn.op = A32Op::B;
                uint32_t i1 = (~(j1 ^ s)) & 1u;
                uint32_t i2 = (~(j2 ^ s)) & 1u;
                uint32_t imm25 = (s << 24) | (i1 << 23) | (i2 << 22) | ((hw1 & 0x3FFu) << 12) | ((hw2 & 0x7FFu) << 1);
                insn.branchTarget = pc + 4 + static_cast<uint32_t>(signExtend(imm25, 25));
                insn.targetThumb = true;
                return insn;
            }
            if ((hw2 & 0xD000u) == 0x8000u) {
                insn.op = A32Op::B;
                insn.cond = static_cast<uint8_t>((hw1 >> 6) & 0xFu);
                uint32_t imm21 = (s << 20) | (j2 << 19) | (j1 << 18) | ((hw1 & 0x3Fu) << 12) | ((hw2 & 0x7FFu) << 1);
                insn.branchTarget = pc + 4 + static_cast<uint32_t>(signExtend(imm21, 21));
                insn.targetThumb = true;
                return insn;
            }
        }

        // TBB / TBH: 0xE8D0F000 / 0xE8D0F010
        if ((hw1 & 0xFFF0u) == 0xE8D0u && (hw2 & 0xFFE0u) == 0xF000u) {
            bool isHalf = (hw2 & 0x0010u) != 0;
            insn.op = isHalf ? A32Op::Tbh : A32Op::Tbb;
            insn.rn = static_cast<uint8_t>(hw1 & 0xFu);
            insn.rm = static_cast<uint8_t>(hw2 & 0xFu);
            return insn;
        }

        // Thumb-2 MOVW / MOVT
        if ((hw1 & 0xFBF0u) == 0xF240u && (hw2 & 0x8000u) == 0) {
            insn.op = A32Op::Movw;
            insn.rd = static_cast<uint8_t>((hw2 >> 8) & 0xFu);
            insn.hasImm = true;
            uint32_t i = (hw1 >> 10) & 1u;
            uint32_t imm4 = hw1 & 0xFu;
            uint32_t imm3 = (hw2 >> 12) & 7u;
            uint32_t imm8 = hw2 & 0xFFu;
            insn.imm = (imm4 << 12) | (i << 11) | (imm3 << 8) | imm8;
            return insn;
        }
        if ((hw1 & 0xFBF0u) == 0xF2C0u && (hw2 & 0x8000u) == 0) {
            insn.op = A32Op::Movt;
            insn.rd = static_cast<uint8_t>((hw2 >> 8) & 0xFu);
            insn.hasImm = true;
            uint32_t i = (hw1 >> 10) & 1u;
            uint32_t imm4 = hw1 & 0xFu;
            uint32_t imm3 = (hw2 >> 12) & 7u;
            uint32_t imm8 = hw2 & 0xFFu;
            insn.imm = (imm4 << 12) | (i << 11) | (imm3 << 8) | imm8;
            return insn;
        }

        // Thumb-2 ADDW / SUBW / ADR.W (12-bit immediate)
        if (((hw1 & 0xFBF0u) == 0xF200u || (hw1 & 0xFBF0u) == 0xF2A0u) && (hw2 & 0x8000u) == 0) {
            bool isSub = (hw1 & 0x00A0u) == 0x00A0u;
            insn.op = isSub ? A32Op::Sub : A32Op::Add;
            insn.rn = static_cast<uint8_t>(hw1 & 0xFu);
            insn.rd = static_cast<uint8_t>((hw2 >> 8) & 0xFu);
            insn.hasImm = true;
            uint32_t i = (hw1 >> 10) & 1u;
            uint32_t imm3 = (hw2 >> 12) & 7u;
            uint32_t imm8 = hw2 & 0xFFu;
            insn.imm = (i << 11) | (imm3 << 8) | imm8;
            return insn;
        }

        // Thumb-2 UBFX / SBFX
        if ((hw1 & 0xFBF0u) == 0xF340u || (hw1 & 0xFBF0u) == 0xF3C0u) {
            insn.op = ((hw1 & 0x0080u) != 0) ? A32Op::Ubfx : A32Op::Sbfx;
            insn.rn = static_cast<uint8_t>(hw1 & 0xFu);
            insn.rd = static_cast<uint8_t>((hw2 >> 8) & 0xFu);
            insn.lsb = static_cast<uint8_t>(((hw2 >> 10) & 0x1Cu) | ((hw2 >> 6) & 3u));
            insn.width = static_cast<uint8_t>((hw2 & 0x1Fu) + 1u);
            return insn;
        }

        // Thumb-2 PUSH.W / POP.W / LDM.W / STM.W (IA: bits[8:7]=01, DB: bits[8:7]=10)
        if ((hw1 & 0xFE40u) == 0xE800u && (((hw1 >> 7) & 3u) == 1 || ((hw1 >> 7) & 3u) == 2)) {
            bool load = ((hw1 >> 4) & 1u) != 0;
            bool isDb = ((hw1 >> 7) & 3u) == 2;
            insn.op = load ? A32Op::Ldm : A32Op::Stm;
            insn.rn = static_cast<uint8_t>(hw1 & 0xFu);
            insn.writeBack = ((hw1 >> 5) & 1u) != 0;
            insn.preIndex = isDb;
            insn.addOffset = !isDb;
            insn.regList = hw2;
            return insn;
        }

        // Thumb-2 LDRD / STRD
        if ((hw1 & 0xFE50u) == 0xE840u || (hw1 & 0xFE50u) == 0xE940u) {
            bool load = ((hw1 >> 4) & 1u) != 0;
            insn.op = load ? A32Op::Ldrd : A32Op::Strd;
            insn.rn = static_cast<uint8_t>(hw1 & 0xFu);
            insn.rd = static_cast<uint8_t>((hw2 >> 12) & 0xFu);
            insn.rt2 = static_cast<uint8_t>((hw2 >> 8) & 0xFu);
            insn.preIndex = ((hw1 >> 8) & 1u) != 0;
            insn.addOffset = ((hw1 >> 7) & 1u) != 0;
            insn.writeBack = ((hw1 >> 5) & 1u) != 0;
            insn.hasImm = true;
            insn.imm = (hw2 & 0xFFu) * 4u;
            return insn;
        }

        // Thumb-2 Data Processing (modified immediate)
        if ((hw1 & 0xFA00u) == 0xF000u && (hw2 & 0x8000u) == 0) {
            uint32_t op = (hw1 >> 5) & 0xFu;
            uint32_t i = (hw1 >> 10) & 1u;
            uint32_t imm3 = (hw2 >> 12) & 7u;
            uint32_t imm8 = hw2 & 0xFFu;
            insn.hasImm = true;
            insn.imm = thumbExpandImm((i << 11) | (imm3 << 8) | imm8);
            insn.rn = static_cast<uint8_t>(hw1 & 0xFu);
            insn.rd = static_cast<uint8_t>((hw2 >> 8) & 0xFu);
            insn.setFlags = ((hw1 >> 4) & 1u) != 0;
            switch (op) {
                case 0: insn.op = (insn.rd == 15 && insn.setFlags) ? A32Op::Tst : A32Op::And; break;
                case 1: insn.op = A32Op::Bic; break;
                case 2: insn.op = (insn.rn == 15) ? A32Op::Mov : A32Op::Orr; break;
                case 3: insn.op = (insn.rn == 15) ? A32Op::Mvn : A32Op::Orn; break;
                case 4: insn.op = (insn.rd == 15 && insn.setFlags) ? A32Op::Teq : A32Op::Eor; break;
                case 8: insn.op = (insn.rd == 15 && insn.setFlags) ? A32Op::Cmn : A32Op::Add; break;
                case 10: insn.op = A32Op::Adc; break;
                case 11: insn.op = A32Op::Sbc; break;
                case 13: insn.op = (insn.rd == 15 && insn.setFlags) ? A32Op::Cmp : A32Op::Sub; break;
                case 14: insn.op = A32Op::Rsb; break;
                default: break;
            }
            return insn;
        }

        // Thumb-2 Data Processing (shifted register)
        if ((hw1 & 0xFE00u) == 0xEA00u && (hw2 & 0x8000u) == 0) {
            uint32_t op = (hw1 >> 5) & 0xFu;
            insn.rn = static_cast<uint8_t>(hw1 & 0xFu);
            insn.rd = static_cast<uint8_t>((hw2 >> 8) & 0xFu);
            insn.rm = static_cast<uint8_t>(hw2 & 0xFu);
            insn.setFlags = ((hw1 >> 4) & 1u) != 0;
            insn.shiftType = static_cast<ShiftType>((hw2 >> 4) & 3u);
            insn.shiftAmt = static_cast<uint8_t>(((hw2 >> 10) & 0x1Cu) | ((hw2 >> 6) & 3u));
            switch (op) {
                case 0: insn.op = (insn.rd == 15 && insn.setFlags) ? A32Op::Tst : A32Op::And; break;
                case 1: insn.op = A32Op::Bic; break;
                case 2: insn.op = (insn.rn == 15) ? A32Op::Mov : A32Op::Orr; break;
                case 3: insn.op = (insn.rn == 15) ? A32Op::Mvn : A32Op::Orn; break;
                case 4: insn.op = (insn.rd == 15 && insn.setFlags) ? A32Op::Teq : A32Op::Eor; break;
                case 8: insn.op = (insn.rd == 15 && insn.setFlags) ? A32Op::Cmn : A32Op::Add; break;
                case 10: insn.op = A32Op::Adc; break;
                case 11: insn.op = A32Op::Sbc; break;
                case 13: insn.op = (insn.rd == 15 && insn.setFlags) ? A32Op::Cmp : A32Op::Sub; break;
                case 14: insn.op = A32Op::Rsb; break;
                default: break;
            }
            return insn;
        }

        // Thumb-2 MUL / MLA / MLS / UDIV / SDIV
        if ((hw1 & 0xFFF0u) == 0xFB00u && (hw2 & 0x00F0u) == 0x0000u) {
            insn.rn = static_cast<uint8_t>(hw1 & 0xFu);
            insn.ra = static_cast<uint8_t>((hw2 >> 12) & 0xFu);
            insn.rd = static_cast<uint8_t>((hw2 >> 8) & 0xFu);
            insn.rm = static_cast<uint8_t>(hw2 & 0xFu);
            insn.op = (insn.ra == 15) ? A32Op::Mul : A32Op::Mla;
            return insn;
        }
        if ((hw1 & 0xFFF0u) == 0xFBB0u || (hw1 & 0xFFF0u) == 0xFB90u) {
            insn.op = ((hw1 & 0x0020u) != 0) ? A32Op::Udiv : A32Op::Sdiv;
            insn.rn = static_cast<uint8_t>(hw1 & 0xFu);
            insn.rd = static_cast<uint8_t>((hw2 >> 8) & 0xFu);
            insn.rm = static_cast<uint8_t>(hw2 & 0xFu);
            return insn;
        }

        // Thumb-2 BFI / BFC / UBFX / SBFX
        if ((hw1 & 0xFFF0u) == 0xF360u && (hw2 & 0x8020u) == 0x0000u) {
            insn.rn = static_cast<uint8_t>(hw1 & 0xFu);
            insn.rd = static_cast<uint8_t>((hw2 >> 8) & 0xFu);
            insn.op = (insn.rn == 15) ? A32Op::Bfc : A32Op::Bfi;
            insn.lsb = static_cast<uint8_t>(((hw2 >> 10) & 0x1Cu) | ((hw2 >> 6) & 3u));
            uint8_t msb = static_cast<uint8_t>(hw2 & 0x1Fu);
            insn.width = (msb >= insn.lsb) ? static_cast<uint8_t>(msb - insn.lsb + 1u) : 1u;
            return insn;
        }
        if (((hw1 & 0xFFF0u) == 0xF3C0u || (hw1 & 0xFFF0u) == 0xF340u) && (hw2 & 0x8020u) == 0x0000u) {
            insn.op = ((hw1 & 0x0080u) != 0) ? A32Op::Ubfx : A32Op::Sbfx;
            insn.rn = static_cast<uint8_t>(hw1 & 0xFu);
            insn.rd = static_cast<uint8_t>((hw2 >> 8) & 0xFu);
            insn.lsb = static_cast<uint8_t>(((hw2 >> 10) & 0x1Cu) | ((hw2 >> 6) & 3u));
            insn.width = static_cast<uint8_t>((hw2 & 0x1Fu) + 1u);
            return insn;
        }

        // Thumb-2 LDR/STR/LDRB/STRB/LDRH/STRH (imm12)
        if ((hw1 & 0xFE00u) == 0xF800u) {
            bool load = ((hw1 >> 4) & 1u) != 0;
            uint32_t sizeBits = (hw1 >> 5) & 3u;
            bool isSigned = ((hw1 >> 8) & 1u) != 0;
            insn.rn = static_cast<uint8_t>(hw1 & 0xFu);
            insn.rd = static_cast<uint8_t>((hw2 >> 12) & 0xFu);
            if (load && insn.rd == 15 && sizeBits != 2) {
                // PLD / PLDW / PLI preload hints (Rt == 15 on byte/halfword) -> NOP
                insn.op = A32Op::Nop;
                return insn;
            }
            if (sizeBits == 0) insn.op = load ? (isSigned ? A32Op::Ldrsb : A32Op::Ldrb) : A32Op::Strb;
            else if (sizeBits == 1) insn.op = load ? (isSigned ? A32Op::Ldrsh : A32Op::Ldrh) : A32Op::Strh;
            else insn.op = load ? A32Op::Ldr : A32Op::Str;

            if (insn.rn == 15) {
                insn.hasImm = true;
                insn.imm = hw2 & 0xFFFu;
                insn.addOffset = ((hw1 >> 7) & 1u) != 0;
            } else if ((hw1 >> 7) & 1u) {
                insn.hasImm = true;
                insn.imm = hw2 & 0xFFFu;
            } else if ((hw2 & 0x0FC0u) == 0x0000u) {
                insn.regOffset = true;
                insn.rm = static_cast<uint8_t>(hw2 & 0xFu);
                insn.shiftAmt = static_cast<uint8_t>((hw2 >> 4) & 3u);
            } else if ((hw2 & 0x0800u) != 0) {
                insn.hasImm = true;
                insn.imm = hw2 & 0xFFu;
                insn.preIndex = ((hw2 >> 10) & 1u) != 0;
                insn.addOffset = ((hw2 >> 9) & 1u) != 0;
                insn.writeBack = ((hw2 >> 8) & 1u) != 0;
            }
            return insn;
        }

        return insn;
    }

    // 16-bit Thumb
    insn.size = 2;
    insn.raw = hw1;

    if (hw1 == 0xBF00u) {
        insn.op = A32Op::Nop;
        return insn;
    }

    // IT block: 0xBFxx (where low nibble != 0)
    if ((hw1 & 0xFF00u) == 0xBF00u && (hw1 & 0x000Fu) != 0) {
        insn.op = A32Op::It;
        insn.itFirstCond = static_cast<uint8_t>((hw1 >> 4) & 0xFu);
        insn.itMask = static_cast<uint8_t>(hw1 & 0xFu);
        return insn;
    }

    if ((hw1 & 0xFF00u) == 0xDF00u) {
        insn.op = A32Op::Svc;
        insn.hasImm = true;
        insn.imm = hw1 & 0xFFu;
        return insn;
    }

    if ((hw1 & 0xFF80u) == 0x4700u) {
        bool link = (hw1 & 0x0080u) != 0;
        insn.op = link ? A32Op::BlxReg : A32Op::Bx;
        insn.rm = static_cast<uint8_t>((hw1 >> 3) & 0xFu);
        return insn;
    }

    if ((hw1 & 0xF500u) == 0xB100u) {
        bool nz = (hw1 & 0x0800u) != 0;
        insn.op = nz ? A32Op::Cbnz : A32Op::Cbz;
        insn.rn = static_cast<uint8_t>(hw1 & 7u);
        uint32_t i = (hw1 >> 9) & 1u;
        uint32_t imm5 = (hw1 >> 3) & 0x1Fu;
        insn.branchTarget = pc + 4 + ((i << 6) | (imm5 << 1));
        insn.targetThumb = true;
        return insn;
    }

    // SXTH / SXTB / UXTH / UXTB
    if ((hw1 & 0xFFC0u) == 0xB200u) { insn.op = A32Op::Sxth; insn.rd = hw1 & 7; insn.rm = (hw1 >> 3) & 7; return insn; }
    if ((hw1 & 0xFFC0u) == 0xB240u) { insn.op = A32Op::Sxtb; insn.rd = hw1 & 7; insn.rm = (hw1 >> 3) & 7; return insn; }
    if ((hw1 & 0xFFC0u) == 0xB280u) { insn.op = A32Op::Uxth; insn.rd = hw1 & 7; insn.rm = (hw1 >> 3) & 7; return insn; }
    if ((hw1 & 0xFFC0u) == 0xB2C0u) { insn.op = A32Op::Uxtb; insn.rd = hw1 & 7; insn.rm = (hw1 >> 3) & 7; return insn; }

    // REV / REV16
    if ((hw1 & 0xFFC0u) == 0xBA00u) { insn.op = A32Op::Rev; insn.rd = hw1 & 7; insn.rm = (hw1 >> 3) & 7; return insn; }
    if ((hw1 & 0xFFC0u) == 0xBA40u) { insn.op = A32Op::Rev16; insn.rd = hw1 & 7; insn.rm = (hw1 >> 3) & 7; return insn; }

    // ADD SP, #imm7*4 / SUB SP, #imm7*4 (0xB000..0xB0FF)
    if ((hw1 & 0xFF00u) == 0xB000u) {
        bool isSub = ((hw1 >> 7) & 1u) != 0;
        insn.op = isSub ? A32Op::Sub : A32Op::Add;
        insn.rd = 13;
        insn.rn = 13;
        insn.hasImm = true;
        insn.imm = (hw1 & 0x7Fu) * 4u;
        return insn;
    }

    // PUSH / POP
    if ((hw1 & 0xFE00u) == 0xB400u) {
        insn.op = A32Op::Stm;
        insn.rn = 13;
        insn.writeBack = true;
        insn.preIndex = true;
        insn.addOffset = false;
        insn.regList = (hw1 & 0xFFu) | (((hw1 >> 8) & 1u) << 14);
        return insn;
    }
    if ((hw1 & 0xFE00u) == 0xBC00u) {
        insn.op = A32Op::Ldm;
        insn.rn = 13;
        insn.writeBack = true;
        insn.preIndex = false;
        insn.addOffset = true;
        insn.regList = (hw1 & 0xFFu) | (((hw1 >> 8) & 1u) << 15);
        return insn;
    }

    // LDMIA / STMIA
    if ((hw1 & 0xF000u) == 0xC000u) {
        bool load = ((hw1 >> 11) & 1u) != 0;
        insn.op = load ? A32Op::Ldm : A32Op::Stm;
        insn.rn = static_cast<uint8_t>((hw1 >> 8) & 7u);
        insn.writeBack = true;
        insn.preIndex = false;
        insn.addOffset = true;
        insn.regList = hw1 & 0xFFu;
        return insn;
    }

    if ((hw1 & 0xF000u) == 0xD000u && (hw1 & 0x0E00u) != 0x0E00u) {
        insn.op = A32Op::B;
        insn.cond = static_cast<uint8_t>((hw1 >> 8) & 0xFu);
        insn.branchTarget = pc + 4 + static_cast<uint32_t>(signExtend(hw1 & 0xFFu, 8) << 1);
        insn.targetThumb = true;
        return insn;
    }

    if ((hw1 & 0xF800u) == 0xE000u) {
        insn.op = A32Op::B;
        insn.branchTarget = pc + 4 + static_cast<uint32_t>(signExtend(hw1 & 0x7FFu, 11) << 1);
        insn.targetThumb = true;
        return insn;
    }

    // ADR / ADD Rd, SP, #imm8*4
    if ((hw1 & 0xF000u) == 0xA000u) {
        insn.op = A32Op::Add;
        insn.rd = static_cast<uint8_t>((hw1 >> 8) & 7u);
        insn.rn = ((hw1 >> 11) & 1u) ? 13 : 15;
        insn.hasImm = true;
        insn.imm = (hw1 & 0xFFu) * 4u;
        return insn;
    }

    if ((hw1 & 0xF800u) == 0x4800u) {
        insn.op = A32Op::Ldr;
        insn.rd = static_cast<uint8_t>((hw1 >> 8) & 7u);
        insn.rn = 15;
        insn.hasImm = true;
        insn.imm = (hw1 & 0xFFu) * 4u;
        return insn;
    }

    // LDR/STR/LDRB/STRB/LDRH/STRH [Rn, Rm]
    if ((hw1 & 0xF000u) == 0x5000u) {
        uint32_t opc = (hw1 >> 9) & 7u;
        insn.rd = static_cast<uint8_t>(hw1 & 7u);
        insn.rn = static_cast<uint8_t>((hw1 >> 3) & 7u);
        insn.rm = static_cast<uint8_t>((hw1 >> 6) & 7u);
        insn.regOffset = true;
        switch (opc) {
            case 0: insn.op = A32Op::Str; break;
            case 1: insn.op = A32Op::Strh; break;
            case 2: insn.op = A32Op::Strb; break;
            case 3: insn.op = A32Op::Ldrsb; break;
            case 4: insn.op = A32Op::Ldr; break;
            case 5: insn.op = A32Op::Ldrh; break;
            case 6: insn.op = A32Op::Ldrb; break;
            case 7: insn.op = A32Op::Ldrsh; break;
        }
        return insn;
    }

    if ((hw1 & 0xE000u) == 0x6000u) {
        bool load = ((hw1 >> 11) & 1u) != 0;
        bool byte = ((hw1 >> 12) & 1u) != 0;
        insn.op = load ? (byte ? A32Op::Ldrb : A32Op::Ldr) : (byte ? A32Op::Strb : A32Op::Str);
        insn.rd = static_cast<uint8_t>(hw1 & 7u);
        insn.rn = static_cast<uint8_t>((hw1 >> 3) & 7u);
        insn.hasImm = true;
        insn.imm = ((hw1 >> 6) & 0x1Fu) * (byte ? 1u : 4u);
        return insn;
    }

    if ((hw1 & 0xF000u) == 0x8000u) {
        bool load = ((hw1 >> 11) & 1u) != 0;
        insn.op = load ? A32Op::Ldrh : A32Op::Strh;
        insn.rd = static_cast<uint8_t>(hw1 & 7u);
        insn.rn = static_cast<uint8_t>((hw1 >> 3) & 7u);
        insn.hasImm = true;
        insn.imm = ((hw1 >> 6) & 0x1Fu) * 2u;
        return insn;
    }

    if ((hw1 & 0xF000u) == 0x9000u) {
        bool load = ((hw1 >> 11) & 1u) != 0;
        insn.op = load ? A32Op::Ldr : A32Op::Str;
        insn.rd = static_cast<uint8_t>((hw1 >> 8) & 7u);
        insn.rn = 13;
        insn.hasImm = true;
        insn.imm = (hw1 & 0xFFu) * 4u;
        return insn;
    }

    // 16-bit Thumb ALU (0x4000..0x43FF)
    if ((hw1 & 0xFC00u) == 0x4000u) {
        uint32_t op = (hw1 >> 6) & 0xFu;
        insn.rd = static_cast<uint8_t>(hw1 & 7u);
        insn.rn = insn.rd;
        insn.rm = static_cast<uint8_t>((hw1 >> 3) & 7u);
        insn.setFlags = true;
        switch (op) {
            case 0: insn.op = A32Op::And; break;
            case 1: insn.op = A32Op::Eor; break;
            case 2: insn.op = A32Op::Lsl; break;
            case 3: insn.op = A32Op::Lsr; break;
            case 4: insn.op = A32Op::Asr; break;
            case 5: insn.op = A32Op::Adc; break;
            case 6: insn.op = A32Op::Sbc; break;
            case 7: insn.op = A32Op::Ror; break;
            case 8: insn.op = A32Op::Tst; break;
            case 9: insn.op = A32Op::Rsb; insn.rn = insn.rm; insn.hasImm = true; insn.imm = 0; break;
            case 10: insn.op = A32Op::Cmp; break;
            case 11: insn.op = A32Op::Cmn; break;
            case 12: insn.op = A32Op::Orr; break;
            case 13: insn.op = A32Op::Mul; break;
            case 14: insn.op = A32Op::Bic; break;
            case 15: insn.op = A32Op::Mvn; break;
            default: break;
        }
        return insn;
    }

    if ((hw1 & 0xFC00u) == 0x4400u) {
        uint32_t op = (hw1 >> 8) & 3u;
        uint8_t dn = static_cast<uint8_t>((hw1 >> 7) & 1u);
        insn.rd = static_cast<uint8_t>((hw1 & 7u) | (dn << 3));
        insn.rn = insn.rd;
        insn.rm = static_cast<uint8_t>((hw1 >> 3) & 0xFu);
        if (op == 0) insn.op = A32Op::Add;
        else if (op == 1) insn.op = A32Op::Cmp;
        else if (op == 2) insn.op = A32Op::Mov;
        return insn;
    }

    if ((hw1 & 0xE000u) == 0x2000u) {
        uint32_t op = (hw1 >> 11) & 3u;
        insn.rd = static_cast<uint8_t>((hw1 >> 8) & 7u);
        insn.rn = insn.rd;
        insn.hasImm = true;
        insn.imm = hw1 & 0xFFu;
        insn.setFlags = true;
        switch (op) {
            case 0: insn.op = A32Op::Mov; break;
            case 1: insn.op = A32Op::Cmp; break;
            case 2: insn.op = A32Op::Add; break;
            case 3: insn.op = A32Op::Sub; break;
        }
        return insn;
    }

    if ((hw1 & 0xE000u) == 0x0000u) {
        uint32_t op = (hw1 >> 11) & 3u;
        if (op < 3) {
            insn.op = (op == 0) ? A32Op::Lsl : (op == 1 ? A32Op::Lsr : A32Op::Asr);
            insn.rd = static_cast<uint8_t>(hw1 & 7u);
            insn.rm = static_cast<uint8_t>((hw1 >> 3) & 7u);
            insn.hasImm = true;
            insn.imm = (hw1 >> 6) & 0x1Fu;
            insn.setFlags = true;
        } else {
            uint32_t subop = (hw1 >> 9) & 3u;
            insn.op = (subop & 1u) ? A32Op::Sub : A32Op::Add;
            insn.rd = static_cast<uint8_t>(hw1 & 7u);
            insn.rn = static_cast<uint8_t>((hw1 >> 3) & 7u);
            insn.setFlags = true;
            if (subop & 2u) {
                insn.hasImm = true;
                insn.imm = (hw1 >> 6) & 7u;
            } else {
                insn.rm = static_cast<uint8_t>((hw1 >> 6) & 7u);
            }
        }
        return insn;
    }

    return insn;
}

std::vector<A32Insn> Arm32Decoder::decodeRange(const uint8_t* data, uint32_t startVaddr, uint32_t endVaddr, bool thumbMode) {
    std::vector<A32Insn> out;
    if (!data || endVaddr <= startVaddr) return out;
    uint32_t cursor = startVaddr;

    // Track active Thumb-2 IT block condition state
    uint8_t itTotal = 0;
    uint8_t itIndex = 0;
    uint8_t itBaseCond = 14;
    uint8_t itMask = 0;

    while (cursor < endVaddr) {
        size_t off = cursor - startVaddr;
        size_t rem = endVaddr - cursor;
        if (thumbMode) {
            A32Insn insn = decodeThumb(cursor, data + off, rem);
            if (insn.op == A32Op::It) {
                itBaseCond = insn.itFirstCond;
                itMask = insn.itMask;
                if (itMask & 1u) itTotal = 4;
                else if (itMask & 2u) itTotal = 3;
                else if (itMask & 4u) itTotal = 2;
                else if (itMask & 8u) itTotal = 1;
                else itTotal = 0;
                itIndex = 0;
                insn.cond = 14;
            } else if (itIndex < itTotal) {
                if (itIndex == 0) {
                    insn.cond = itBaseCond;
                } else {
                    uint8_t bit = static_cast<uint8_t>((itMask >> (4u - itIndex)) & 1u);
                    insn.cond = static_cast<uint8_t>((itBaseCond & 0xEu) | bit);
                }
                itIndex++;
            }
            cursor += insn.size;
            out.push_back(insn);
        } else {
            if (rem < 4) break;
            uint32_t word = 0;
            std::memcpy(&word, data + off, 4);
            out.push_back(decodeArm(cursor, word));
            cursor += 4;
        }
    }
    return out;
}

} // namespace emux::recompiler
