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

/// Specific instruction kind used by frontend analysis passes (call-graph closure,
/// PLT parsing, jump-table recovery, veneer resolution, and IR lifting).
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
    // Loads & stores used by CFG / jump-table / PLT / ctx-offset passes
    LoadRegOffset,    // LDR{B,H,W,X,SB,SH,SW} (register offset)
    LoadImmUnsigned,  // LDR{B,H,W,X,SB,SH,SW} (unsigned offset)
    StoreImmUnsigned, // STR{B,H,W,X} (unsigned offset)
    LoadLiteral,      // LDR / LDRSW (PC-relative literal)
    // System & hints
    Mrs,
    Msr,
    Hint,
    Barrier,
    Svc,
    Brk,
};

/// Register classification resolved from LLVM's AArch64 MCRegisterInfo.
enum class AArch64RegKind : uint8_t {
    Other = 0,
    Gpr32,  // W0..W30
    Gpr64,  // X0..X30
    Sp,     // SP / WSP
    Zero,   // XZR / WZR
    Vec,    // B/H/S/D/Q/V 0..31
    Nzcv,   // NZCV
};

struct AArch64RegInfo {
    AArch64RegKind kind = AArch64RegKind::Other;
    uint8_t index = 0; // 0..30 for GPR, 31 for SP/ZR, 0..31 for Vec
};

/// Decoded AArch64 instruction produced by LLVM's MCDisassembler.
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
    uint8_t mem_access_bytes = 0;    // 1, 2, 4, 8, 16 for scalar/vec loads/stores

    bool has_branch_target = false;
    uint64_t branch_target = 0;

    // Bitmasks computed authoritatively from MCInstrDesc + MCRegisterInfo:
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

    std::unique_ptr<llvm::MCRegisterInfo> mri_;
    std::unique_ptr<llvm::MCAsmInfo> mai_;
    std::unique_ptr<llvm::MCSubtargetInfo> sti_;
    std::unique_ptr<llvm::MCInstrInfo> mii_;
    std::unique_ptr<llvm::MCContext> ctx_;
    std::unique_ptr<llvm::MCDisassembler> disasm_;
    std::unique_ptr<llvm::MCInstrAnalysis> mia_;

    std::vector<AArch64RegInfo> reg_table_;
    std::vector<OpcodeMeta> opcode_table_;
    std::vector<std::string_view> opcode_names_;
};

} // namespace mali_bionic
