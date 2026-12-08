#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <llvm/MC/MCInst.h>

namespace llvm {
class MCAsmInfo;
class MCContext;
class MCDisassembler;
class MCInstrAnalysis;
class MCInstrDesc;
class MCInstrInfo;
class MCRegisterInfo;
class MCSubtargetInfo;
} // namespace llvm

namespace mali_bionic {

/// Coarse ISA family derived from LLVM's AArch64 MCInstrInfo metadata.
enum class AArch64InsnGroup : uint8_t {
    Unknown = 0,
    DataProcImm,
    BranchSystem,
    LoadStoreAtomic,
    DataProcReg,
    FpSimd,
};

/// Specific instruction kind used by frontend analysis passes and the IR lifter
/// so lifting never has to re-parse raw instruction bits.
enum class AArch64OpcodeKind : uint8_t {
    Other = 0,
    // Control flow
    BranchUncond,     // B
    BranchLink,       // BL
    BranchCond,       // Bcc
    CompareBranch,    // CBZ / CBNZ
    TestBranch,       // TBZ / TBNZ
    IndirectBranch,   // BR / BRAA / BRAB
    IndirectCall,     // BLR / BLRAA / BLRAB
    Return,           // RET / RETAA / RETAB
    // PC-relative & immediate arithmetic
    Adr,              // ADR
    Adrp,             // ADRP
    AddSubImm,        // ADD / ADDS / SUB / SUBS (immediate)
    LogicalImm,       // AND / ANDS / ORR / EOR (immediate)
    MoveWide,         // MOVZ / MOVN / MOVK
    Bitfield,         // SBFM / BFM / UBFM
    Extract,          // EXTR
    // Data processing -- register
    LogicalShift,     // AND / BIC / ORR / ORN / EOR / EON / ANDS / BICS (shifted reg)
    AddSubShift,      // ADD / ADDS / SUB / SUBS (shifted reg)
    AddSubExt,        // ADD / ADDS / SUB / SUBS (extended reg)
    AddSubCarry,      // ADC / ADCS / SBC / SBCS
    CondCompare,      // CCMP / CCMN (reg & imm)
    CondSelect,       // CSEL / CSINC / CSINV / CSNEG
    Dp2Src,           // UDIV / SDIV / LSLV / LSRV / ASRV / RORV
    Dp1Src,           // RBIT / REV16 / REV32 / REV / CLZ / CLS
    Dp3Src,           // MADD / MSUB / SMADDL / SMSUBL / UMADDL / UMSUBL / SMULH / UMULH
    // Loads, stores & atomics
    LoadRegOffset,    // LDR{B,H,W,X,SB,SH,SW} (register offset)
    LoadImmUnsigned,  // LDR{B,H,W,X,SB,SH,SW} (unsigned offset)
    StoreImmUnsigned, // STR{B,H,W,X} (unsigned offset)
    LoadLiteral,      // LDR / LDRSW (PC-relative literal)
    LoadStorePair,    // LDP / STP / LDNP / STNP (GPR & FP/SIMD)
    LoadStoreReg,     // Pre/post/unscaled/reg-offset scalar & FP/SIMD loads/stores
    AtomicCas,        // CAS / CASA / CASL / CASAL
    AtomicLse,        // LDADD / LDCLR / LDEOR / LDSET / LDSMAX / LDSMIN / LDUMAX / LDUMIN / SWP
    AtomicRcpc,       // LDAPUR / STLUR
    AtomicExcl,       // LDAR / STLR / LDAXR / STLXR / LDXR / STXR / LDAPR
    SimdLoadStoreSingle, // LD1/ST1 single-structure lane load/store
    SimdLoadStoreMulti,  // LD1..4 / ST1..4 multi-structure load/store
    // System & hints
    Mrs,
    Msr,
    Hint,
    Barrier,
    DcZva,
    Svc,
    Brk,
    // FP, AdvSIMD & Crypto
    FpCvtInt,         // SCVTF / UCVTF / FCVTZS / FCVTZU / FMOV GP<->FP
    FpData1,          // FMOV / FABS / FNEG / FSQRT / FCVT / FRINT*
    FpCmp,            // FCMP / FCMPE (reg & zero)
    FpCcmp,           // FCCMP / FCCMPE
    FpMovImm,         // FMOV (immediate)
    FpCsel,           // FCSEL
    FpData2,          // FADD / FSUB / FMUL / FDIV / FMAX / FMIN / FMAXNM / FMINNM
    FpData3,          // FMADD / FMSUB / FNMADD / FNMSUB
    CryptoSha1H,      // SHA1H
    CryptoSha1Su1,    // SHA1SU1
    CryptoSha1Op,     // SHA1C / SHA1P / SHA1M / SHA1SU0
    CryptoSha3,       // EOR3 / BCAX / RAX1 / XAR
    SimdScalarDup,    // DUP sD/dD, vN.s/d[idx]
    SimdRev32,        // REV32 vD.16b, vN.16b
    SimdExt,          // EXT vD, vN, vM, #imm4
    SimdModImm,       // MOVI / MVNI / ORR imm / BIC imm / FMOV imm
    SimdCopy,         // UMOV / DUP / INS
    SimdShiftImm,     // SSHR / USHR / SHL (imm)
    SimdLogical,      // AND / BIC / ORR / ORN / EOR / BSL / BIT / BIF
    SimdThreeSame,    // ADD / SUB / CM* / SHL / SMAX / UMAX / SMIN / UMIN / MUL
    SimdThreeSameSat, // SQADD / UQADD / SQSUB / UQSUB
    SimdShiftLong,    // SSHLL / USHLL
    SimdIndexed,      // MUL / MLA / MLS / FMUL / FMLA / FMLS (by element)
    SimdPermute,      // UZP1 / TRN1 / ZIP1 / UZP2 / TRN2 / ZIP2
    SimdMisc2,        // CNT / MVN / CM* #0 / ABS / NEG / FCVT* / etc.
    SimdAcross,       // ADDV / SMAXV / UMAXV / SMINV / UMINV
    SimdTbl,          // TBL / TBX
    SimdDot,          // SDOT / UDOT (ARMv8.2-DotProd)
    SimdScalarAddp,   // Scalar ADDP dD, vN.2d
    SimdThreeDiff,    // SADDL/UADDL/SADDW/UADDW/SSUBL/USUBL/SSUBW/USUBW
    FpFixedCvt,       // Scalar fixed-point SCVTF/UCVTF (GP -> FP)
    SimdScalarCvtInt, // Scalar-SIMD SCVTF/UCVTF (sN/dN -> sD/dD)
};

/// Register classification resolved from LLVM's AArch64 MCRegisterInfo.
enum class AArch64RegKind : uint8_t {
    Other = 0,
    Gpr32,  // W0..W30
    Gpr64,  // X0..X30
    Sp,     // SP / WSP
    Zero,   // XZR / WZR
    Vec,    // B/H/S/D/Q/V 0..31 (and multi-register tuples)
    Nzcv,   // NZCV
};

/// Memory addressing mode for LoadStoreReg / LoadStorePair instructions.
enum class AArch64MemAddrMode : uint8_t {
    None = 0,
    UnsignedOffset,
    Unscaled,
    PreIndex,
    PostIndex,
    RegOffset,
    Literal,
};

struct AArch64RegInfo {
    AArch64RegKind kind = AArch64RegKind::Other;
    uint8_t index = 0; // 0..30 for GPR, 31 for SP/ZR, 0..31 for Vec
};

/// Decoded AArch64 instruction produced by LLVM's MCDisassembler.
/// All instruction fields are decoded once here so downstream CFG/IR passes
/// never inspect raw instruction bitfields.
struct DecodedAArch64Insn {
    bool valid = false;
    uint64_t pc = 0;
    uint32_t raw_word = 0;
    unsigned mc_opcode = 0;
    std::string_view opcode_name;
    llvm::MCInst mc_inst;
    const llvm::MCInstrDesc *desc = nullptr;

    AArch64InsnGroup group = AArch64InsnGroup::Unknown;
    AArch64OpcodeKind kind = AArch64OpcodeKind::Other;

    bool is_branch = false;
    bool is_conditional_branch = false;
    bool is_unconditional_branch = false;
    bool is_indirect_branch = false;
    bool is_call = false;
    bool is_return = false;
    bool may_load = false;
    bool may_store = false;
    bool uses_vec_or_fp = false;

    bool is_64bit = false;
    bool is_sub = false;
    bool sets_flags = false;
    bool is_non_zero_branch = false; // CBNZ / TBNZ
    bool is_signed_load = false;
    bool is_load = false;
    bool is_store = false;
    bool is_vec_mem = false;
    bool is_writeback = false;
    bool is_post_index = false;
    bool is_imm_rhs = false;
    bool invert_rhs = false;
    bool is_pac_bti_hint = false;
    bool is_retaa = false;
    bool atomic_acquire = false;
    bool atomic_release = false;

    uint8_t mem_access_bytes = 0; // 1, 2, 4, 8, 16
    uint8_t barrier_opt = 0;      // 4-bit CRm barrier option field for DMB/DSB/ISB
    AArch64MemAddrMode addr_mode = AArch64MemAddrMode::None;

    // Architectural register operands (0..30 for GPR, 31 for SP/ZR, 0..31 for Vec).
    uint8_t rd = 31;
    uint8_t rn = 31;
    uint8_t rm = 31;
    uint8_t ra = 31;
    uint8_t rt2 = 31;

    // Decoded sub-operation selectors and immediates.
    uint8_t sub_op = 0;
    uint8_t sub_op2 = 0;
    uint8_t cond = 0;
    uint8_t shift_type = 0;   // 0=LSL, 1=LSR, 2=ASR, 3=ROR
    uint8_t shift_amount = 0; // 0..63
    uint8_t extend_type = 0;  // 0=UXTB..7=SXTX
    uint8_t bitfield_r = 0;
    uint8_t bitfield_s = 0;

    int64_t imm = 0;
    uint64_t imm2 = 0;
    uint64_t bitmask = 0;
    uint64_t wmask = 0;
    uint64_t tmask = 0;
    uint32_t sys_reg = 0;

    // Vector / FP geometry fields.
    bool vec_q = false;
    bool vec_u = false;
    uint8_t fp_bits = 0;       // 16, 32, 64
    uint8_t vec_esize = 0;     // element width in bytes (1, 2, 4, 8)
    uint8_t vec_lanes = 0;     // lane count (1, 2, 4, 8, 16)
    uint8_t vec_lane_idx = 0;
    uint8_t vec_lane_idx2 = 0;
    uint8_t vec_nregs = 0;     // 1..4 for LD1..4/ST1..4/TBL
    uint64_t vec_imm64 = 0;    // pre-expanded AdvSIMD / VFP immediate

    bool has_branch_target = false;
    uint64_t branch_target = 0;

    // Bitmasks computed authoritatively from MCInstrDesc + MCRegisterInfo + abi_aapcs64.hpp:
    // bits 0..30 = X0..X30, bit 31 = SP.
    uint32_t gpr_def_mask = 0;
    uint32_t gpr_use_mask = 0;
    uint32_t vec_def_mask = 0;
    uint32_t vec_use_mask = 0;
    bool writes_nzcv = false;
    bool reads_nzcv = false;

    /// Returns true if this instruction writes GPR reg (0..30), including implicit
    /// caller-saved clobbers on BL/BLR and base-register writeback on pre/post-index ops.
    bool writesGpr(unsigned reg) const {
        return reg < 31U && ((gpr_def_mask >> reg) & 1U) != 0U;
    }

    /// Returns true if this instruction reads or writes GPR reg (0..30).
    bool touchesGpr(unsigned reg) const {
        return reg < 31U && (((gpr_def_mask | gpr_use_mask) >> reg) & 1U) != 0U;
    }

    /// Decodes an MCInst register operand at op_idx into an architectural register index
    /// (0..30 for GPR, 31 for SP/XZR/WZR, 0..31 for V0..V31). Returns 31 if not a reg.
    unsigned operandRegIndex(unsigned op_idx) const;

    /// Returns the immediate value of MCInst operand op_idx (or 0 if not an imm).
    int64_t operandImm(unsigned op_idx) const;

    /// For ADRP: returns the resolved 4KB-aligned page RVA relative to pc.
    uint64_t adrpTargetRva() const;

    /// For ADR: returns the resolved PC-relative RVA.
    uint64_t adrTargetRva() const;

    /// For ADD/SUB immediate (ADDXri, SUBXri, etc.): returns the shifted 12-bit immediate.
    uint64_t addSubImmValue() const;

    /// For LDR/STR unsigned immediate (LDRXui, LDRWui, etc.): returns byte offset.
    uint64_t memImmOffsetBytes() const;

    /// For Bcc: returns the 4-bit AArch64 condition code (0..15).
    unsigned branchCondCode() const;

    /// For TBZ/TBNZ: returns the tested bit index (0..63).
    unsigned testBranchBit() const;
};

/// Thread-safe singleton wrapper around LLVM 21's AArch64 MCDisassembler, MCInstrInfo,
/// MCRegisterInfo, and MCInstrAnalysis. Precomputes O(1) opcode and register metadata
/// tables at startup so hot-path decoding avoids string comparisons.
class AArch64MCDecoder {
public:
    static const AArch64MCDecoder &instance();

    /// Decodes a single 32-bit little-endian AArch64 instruction at guest RVA pc.
    DecodedAArch64Insn decode(uint64_t pc, uint32_t word) const;

    /// Returns register metadata for an LLVM MCRegister ID in O(1).
    AArch64RegInfo classifyReg(unsigned mc_reg) const;

    /// Returns the LLVM opcode name for mc_opcode (empty if out of range).
    std::string_view opcodeName(unsigned mc_opcode) const;

    /// Returns true if the LLVM AArch64 MCDisassembler stack initialized cleanly.
    bool isValid() const { return valid_; }

    /// Non-empty diagnostic string when isValid() is false.
    const std::string &initError() const { return init_error_; }

private:
    struct OpcodeMeta {
        AArch64InsnGroup group = AArch64InsnGroup::Unknown;
        AArch64OpcodeKind kind = AArch64OpcodeKind::Other;
        bool is_64bit = false;
        bool is_sub = false;
        bool sets_flags = false;
        bool is_non_zero_branch = false;
        bool is_signed_load = false;
        bool uses_vec_or_fp = false;
        uint8_t mem_access_bytes = 0;
    };

    AArch64MCDecoder();
    ~AArch64MCDecoder();
    AArch64MCDecoder(const AArch64MCDecoder &) = delete;
    AArch64MCDecoder &operator=(const AArch64MCDecoder &) = delete;

    void buildRegisterTable();
    void buildOpcodeTable();
    void populateDetailedFields(DecodedAArch64Insn &out, uint32_t word) const;

    std::unique_ptr<llvm::MCRegisterInfo> mri_;
    std::unique_ptr<llvm::MCAsmInfo> mai_;
    std::unique_ptr<llvm::MCSubtargetInfo> sti_;
    std::unique_ptr<llvm::MCInstrInfo> mii_;
    bool valid_ = false;
    std::string init_error_;
    std::unique_ptr<llvm::MCContext> ctx_;
    std::unique_ptr<llvm::MCDisassembler> disasm_;
    std::unique_ptr<llvm::MCInstrAnalysis> mia_;

    std::vector<AArch64RegInfo> reg_table_;
    std::vector<OpcodeMeta> opcode_table_;
    std::vector<std::string_view> opcode_names_;
};

} // namespace mali_bionic
