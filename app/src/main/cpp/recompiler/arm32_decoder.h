#pragma once

#include <cstdint>
#include <cstddef>
#include <vector>

namespace emux::recompiler {

enum class A32Op {
    Unknown = 0,
    Nop,
    // Integer Data Processing
    Mov,
    Mvn,
    Movw,
    Movt,
    Add,
    Adc,
    Sub,
    Sbc,
    Rsb,
    And,
    Orr,
    Orn,
    Eor,
    Bic,
    Cmp,
    Cmn,
    Tst,
    Teq,
    Mul,
    Mla,
    Mls,
    Umull,
    Smull,
    Udiv,
    Sdiv,
    Clz,
    // Shifts & Bitfield / Byte-swap
    Lsl,
    Lsr,
    Asr,
    Ror,
    Ubfx,
    Sbfx,
    Bfi,
    Bfc,
    Uxtb,
    Uxth,
    Sxtb,
    Sxth,
    Rev,
    Rev16,
    Rbit,
    // Memory
    Ldr,
    Ldrb,
    Ldrh,
    Ldrsb,
    Ldrsh,
    Ldrd,
    Str,
    Strb,
    Strh,
    Strd,
    Ldm,   // Also POP
    Stm,   // Also PUSH
    Ldrex,
    Strex,
    Dmb,
    // Branches & Hints
    B,
    Bl,
    Bx,
    BlxReg,
    BlxImm,
    Cbz,
    Cbnz,
    Tbb,
    Tbh,
    It,    // Thumb-2 IT block
    Svc,
    // VFP / NEON Scalar & Vector
    Vldr,
    Vstr,
    Vmov,
    VmovCoreToSingle,
    VmovSingleToCore,
    VaddF32,
    VsubF32,
    VmulF32,
    VdivF32,
    VmlaF32,
    VmlsF32,
    VabsF32,
    VnegF32,
    VsqrtF32,
    VcmpF32,
    VaddF64,
    VsubF64,
    VmulF64,
    VdivF64,
    VabsF64,
    VnegF64,
    VsqrtF64,
    VcmpF64,
    Vcvt,
    VmrsApsr,
    Vpush,
    Vpop,
    // NEON SIMD Vectors
    Vld1,
    Vst1,
    VaddVec,
    VsubVec,
    VmulVec,
    Vdup,
};

enum class ShiftType : uint8_t {
    Lsl = 0,
    Lsr = 1,
    Asr = 2,
    Ror = 3
};

struct A32Insn {
    uint32_t pc{0};
    uint32_t raw{0};
    uint8_t size{4};
    bool isThumb{false};
    uint8_t cond{14};      // 0..14 (14 = AL, 15 = NV/uncond)

    A32Op op{A32Op::Unknown};
    bool setFlags{false};

    uint8_t rd{0};
    uint8_t rn{0};
    uint8_t rm{0};
    uint8_t ra{0};         // Also RdLo / Rt2 for LDRD/STRD/UMULL
    uint8_t rt2{0};

    bool hasImm{false};
    uint32_t imm{0};

    ShiftType shiftType{ShiftType::Lsl};
    uint8_t shiftAmt{0};

    // Memory addressing
    bool preIndex{true};
    bool addOffset{true};
    bool writeBack{false};
    bool regOffset{false};
    uint16_t regList{0};   // For LDM/STM/PUSH/POP

    // Branch target
    uint32_t branchTarget{0};
    bool targetThumb{false};

    // Bitfield
    uint8_t lsb{0};
    uint8_t width{0};

    // Thumb-2 IT block
    uint8_t itFirstCond{14};
    uint8_t itMask{0};

    // VFP/NEON fields
    bool isDouble{false};  // F64 (D0..D31) vs F32 (S0..S31)
    bool isQuad{false};    // NEON Q-register (128-bit) vs D-register (64-bit)
    bool isVecFloat{false};
    uint8_t vecElemSize{2}; // 0=8-bit, 1=16-bit, 2=32-bit
    uint8_t vd{0};
    uint8_t vn{0};
    uint8_t vm{0};
    uint8_t vfpCount{0};   // For VPUSH/VPOP/VLD1/VST1
    uint8_t vcvtOp{0};     // 0=s32->f32, 1=u32->f32, 2=f32->s32, 3=f32->u32, 4=f32->f64, 5=f64->f32
};

class Arm32Decoder {
public:
    static A32Insn decodeArm(uint32_t pc, uint32_t word);
    static A32Insn decodeThumb(uint32_t pc, const uint8_t* ptr, size_t maxBytes);
    static std::vector<A32Insn> decodeRange(const uint8_t* data, uint32_t startVaddr, uint32_t endVaddr, bool thumbMode);
};

} // namespace emux::recompiler
