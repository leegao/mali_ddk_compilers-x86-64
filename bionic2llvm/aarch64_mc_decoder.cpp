#include "aarch64_mc_decoder.h"

#include <llvm-c/Target.h>
#include <llvm/ADT/ArrayRef.h>
#include <llvm/MC/MCAsmInfo.h>
#include <llvm/MC/MCContext.h>
#include <llvm/MC/MCDisassembler/MCDisassembler.h>
#include <llvm/MC/MCInstrAnalysis.h>
#include <llvm/MC/MCInstrDesc.h>
#include <llvm/MC/MCInstrInfo.h>
#include <llvm/MC/MCRegisterInfo.h>
#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/MC/MCTargetOptions.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Triple.h>

#include <cctype>
#include <cstring>
#include <stdexcept>

namespace mali_bionic {

namespace {

bool startsWith(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

bool endsWith(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

bool parseTrailingRegNumber(std::string_view s, size_t prefix_len, unsigned max_val, uint8_t &out_idx) {
    if (s.size() <= prefix_len) return false;
    unsigned val = 0;
    for (size_t i = prefix_len; i < s.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) return false;
        val = val * 10U + static_cast<unsigned>(s[i] - '0');
        if (val > max_val) return false;
    }
    out_idx = static_cast<uint8_t>(val);
    return true;
}

} // namespace

unsigned DecodedAArch64Insn::operandRegIndex(unsigned op_idx) const {
    if (!valid || op_idx >= mc_inst.getNumOperands()) return 31U;
    const llvm::MCOperand &op = mc_inst.getOperand(op_idx);
    if (!op.isReg()) return 31U;
    const AArch64RegInfo ri = AArch64MCDecoder::instance().classifyReg(op.getReg());
    return ri.index;
}

int64_t DecodedAArch64Insn::operandImm(unsigned op_idx) const {
    if (!valid || op_idx >= mc_inst.getNumOperands()) return 0;
    const llvm::MCOperand &op = mc_inst.getOperand(op_idx);
    return op.isImm() ? op.getImm() : 0;
}

uint64_t DecodedAArch64Insn::adrpTargetRva() const {
    const int64_t imm_pages = operandImm(1);
    return (pc & ~0xFFFULL) + (static_cast<uint64_t>(imm_pages) << 12);
}

uint64_t DecodedAArch64Insn::adrTargetRva() const {
    const int64_t imm_bytes = operandImm(1);
    return static_cast<uint64_t>(static_cast<int64_t>(pc) + imm_bytes);
}

uint64_t DecodedAArch64Insn::addSubImmValue() const {
    const uint64_t imm12 = static_cast<uint64_t>(operandImm(2)) & 0xFFFULL;
    const uint64_t shift = static_cast<uint64_t>(operandImm(3)) & 0x3FULL;
    return imm12 << shift;
}

uint64_t DecodedAArch64Insn::memImmOffsetBytes() const {
    const uint64_t scaled = static_cast<uint64_t>(operandImm(2));
    return scaled * static_cast<uint64_t>(mem_access_bytes ? mem_access_bytes : 1U);
}

unsigned DecodedAArch64Insn::branchCondCode() const {
    return static_cast<unsigned>(operandImm(0)) & 0xFU;
}

unsigned DecodedAArch64Insn::testBranchBit() const {
    return static_cast<unsigned>(operandImm(1)) & 0x3FU;
}

const AArch64MCDecoder &AArch64MCDecoder::instance() {
    static AArch64MCDecoder inst;
    return inst;
}

AArch64MCDecoder::AArch64MCDecoder() {
    LLVMInitializeAArch64TargetInfo();
    LLVMInitializeAArch64TargetMC();
    LLVMInitializeAArch64Disassembler();

    const std::string triple_str = "aarch64-unknown-linux-gnu";
    llvm::Triple triple(triple_str);
    std::string err;
    const llvm::Target *target = llvm::TargetRegistry::lookupTarget(triple, err);
    if (!target) {
        throw std::runtime_error("AArch64MCDecoder: lookupTarget failed: " + err);
    }

    mri_.reset(target->createMCRegInfo(triple_str));
    llvm::MCTargetOptions mc_opts;
    mai_.reset(target->createMCAsmInfo(*mri_, triple_str, mc_opts));
    // Enable ARMv8.5-A + LSE + Crypto + FP16 + DotProd + PAuth + BTI so all Mali DDK
    // instructions decode without failing on subtarget feature predicates.
    sti_.reset(target->createMCSubtargetInfo(
        triple_str, "generic", "+v8.5a,+lse,+crypto,+sha2,+sha3,+fullfp16,+dotprod,+rcpc,+pauth,+bti"));
    mii_.reset(target->createMCInstrInfo());
    ctx_ = std::make_unique<llvm::MCContext>(triple, mai_.get(), mri_.get(), sti_.get());
    disasm_.reset(target->createMCDisassembler(*sti_, *ctx_));
    mia_.reset(target->createMCInstrAnalysis(mii_.get()));

    if (!mri_ || !mai_ || !sti_ || !mii_ || !ctx_ || !disasm_ || !mia_) {
        throw std::runtime_error("AArch64MCDecoder: failed to initialize LLVM MCDisassembler stack");
    }

    buildRegisterTable();
    buildOpcodeTable();
}

AArch64MCDecoder::~AArch64MCDecoder() = default;

void AArch64MCDecoder::buildRegisterTable() {
    const unsigned num_regs = mri_->getNumRegs();
    reg_table_.assign(num_regs, AArch64RegInfo{});

    for (unsigned r = 1; r < num_regs; ++r) {
        const char *cname = mri_->getName(r);
        if (!cname || !cname[0]) continue;
        std::string_view name(cname);
        AArch64RegInfo info{};

        if (name == "SP" || name == "WSP") {
            info.kind = AArch64RegKind::Sp;
            info.index = 31;
        } else if (name == "XZR" || name == "WZR") {
            info.kind = AArch64RegKind::Zero;
            info.index = 31;
        } else if (name == "FP") {
            info.kind = AArch64RegKind::Gpr64;
            info.index = 29;
        } else if (name == "LR") {
            info.kind = AArch64RegKind::Gpr64;
            info.index = 30;
        } else if (name == "NZCV") {
            info.kind = AArch64RegKind::Nzcv;
            info.index = 0;
        } else {
            // Strip tuple suffix (e.g. Q0_Q1, D0_D1_D2_D3, X0_X1) so LLVM super-register
            // tuples used by LD2/LD3/LD4/ST2/ST3/ST4/TBL/CASP classify cleanly.
            const size_t us = name.find('_');
            const std::string_view head = (us == std::string_view::npos) ? name : name.substr(0, us);
            uint8_t idx = 0;
            if (head[0] == 'X' && parseTrailingRegNumber(head, 1, 30, idx)) {
                info.kind = AArch64RegKind::Gpr64;
                info.index = idx;
            } else if (head[0] == 'W' && parseTrailingRegNumber(head, 1, 30, idx)) {
                info.kind = AArch64RegKind::Gpr32;
                info.index = idx;
            } else if ((head[0] == 'B' || head[0] == 'H' || head[0] == 'S' ||
                        head[0] == 'D' || head[0] == 'Q' || head[0] == 'V') &&
                       parseTrailingRegNumber(head, 1, 31, idx)) {
                info.kind = AArch64RegKind::Vec;
                info.index = idx;
            }
        }
        reg_table_[r] = info;
    }
}

void AArch64MCDecoder::buildOpcodeTable() {
    const unsigned num_opcodes = mii_->getNumOpcodes();
    opcode_table_.assign(num_opcodes, OpcodeMeta{});
    opcode_names_.assign(num_opcodes, std::string_view{});

    for (unsigned opc = 0; opc < num_opcodes; ++opc) {
        std::string_view name = mii_->getName(opc);
        opcode_names_[opc] = name;
        const llvm::MCInstrDesc &desc = mii_->get(opc);
        OpcodeMeta meta{};

        // Control-flow & system instructions
        if (name == "B") {
            meta.group = AArch64InsnGroup::BranchSystem;
            meta.kind = AArch64OpcodeKind::BranchUncond;
        } else if (name == "BL") {
            meta.group = AArch64InsnGroup::BranchSystem;
            meta.kind = AArch64OpcodeKind::BranchLink;
        } else if (name == "Bcc") {
            meta.group = AArch64InsnGroup::BranchSystem;
            meta.kind = AArch64OpcodeKind::BranchCond;
        } else if (name == "CBZW" || name == "CBZX" || name == "CBNZW" || name == "CBNZX") {
            meta.group = AArch64InsnGroup::BranchSystem;
            meta.kind = AArch64OpcodeKind::CompareBranch;
            meta.is_64bit = endsWith(name, "X");
            meta.is_non_zero_branch = startsWith(name, "CBNZ");
        } else if (name == "TBZW" || name == "TBZX" || name == "TBNZW" || name == "TBNZX") {
            meta.group = AArch64InsnGroup::BranchSystem;
            meta.kind = AArch64OpcodeKind::TestBranch;
            meta.is_64bit = endsWith(name, "X");
            meta.is_non_zero_branch = startsWith(name, "TBNZ");
        } else if (name == "BR" || startsWith(name, "BRAA") || startsWith(name, "BRAB")) {
            meta.group = AArch64InsnGroup::BranchSystem;
            meta.kind = AArch64OpcodeKind::IndirectBranch;
            meta.is_64bit = true;
        } else if (name == "BLR" || startsWith(name, "BLRAA") || startsWith(name, "BLRAB")) {
            meta.group = AArch64InsnGroup::BranchSystem;
            meta.kind = AArch64OpcodeKind::IndirectCall;
            meta.is_64bit = true;
        } else if (name == "RET" || name == "RETAA" || name == "RETAB") {
            meta.group = AArch64InsnGroup::BranchSystem;
            meta.kind = AArch64OpcodeKind::Return;
            meta.is_64bit = true;
        } else if (name == "MRS") {
            meta.group = AArch64InsnGroup::BranchSystem;
            meta.kind = AArch64OpcodeKind::Mrs;
            meta.is_64bit = true;
        } else if (name == "MSR" || startsWith(name, "MSRpstate")) {
            meta.group = AArch64InsnGroup::BranchSystem;
            meta.kind = AArch64OpcodeKind::Msr;
        } else if (name == "HINT" || name == "NOP" || startsWith(name, "PAC") ||
                   startsWith(name, "AUT") || startsWith(name, "XPAC")) {
            meta.group = AArch64InsnGroup::BranchSystem;
            meta.kind = AArch64OpcodeKind::Hint;
        } else if (name == "DMB" || name == "DSB" || name == "ISB" || name == "CLREX") {
            meta.group = AArch64InsnGroup::BranchSystem;
            meta.kind = AArch64OpcodeKind::Barrier;
        } else if (name == "SVC") {
            meta.group = AArch64InsnGroup::BranchSystem;
            meta.kind = AArch64OpcodeKind::Svc;
        } else if (name == "BRK" || name == "HLT") {
            meta.group = AArch64InsnGroup::BranchSystem;
            meta.kind = AArch64OpcodeKind::Brk;
        }
        // Data processing — immediate
        else if (name == "ADRP") {
            meta.group = AArch64InsnGroup::DataProcImm;
            meta.kind = AArch64OpcodeKind::Adrp;
            meta.is_64bit = true;
        } else if (name == "ADR") {
            meta.group = AArch64InsnGroup::DataProcImm;
            meta.kind = AArch64OpcodeKind::Adr;
            meta.is_64bit = true;
        } else if (name == "ADDXri" || name == "ADDWri" || name == "ADDSXri" || name == "ADDSWri" ||
                   name == "SUBXri" || name == "SUBWri" || name == "SUBSXri" || name == "SUBSWri") {
            meta.group = AArch64InsnGroup::DataProcImm;
            meta.kind = AArch64OpcodeKind::AddSubImm;
            meta.is_64bit = (name.find('X') != std::string_view::npos);
            meta.is_sub = startsWith(name, "SUB");
            meta.sets_flags = (name.find("S") != std::string_view::npos && (startsWith(name, "ADDS") || startsWith(name, "SUBS")));
        } else if (name == "ANDXri" || name == "ANDWri" || name == "ANDSXri" || name == "ANDSWri" ||
                   name == "ORRXri" || name == "ORRWri" || name == "EORXri" || name == "EORWri") {
            meta.group = AArch64InsnGroup::DataProcImm;
            meta.kind = AArch64OpcodeKind::LogicalImm;
            meta.is_64bit = (name.find('X') != std::string_view::npos);
            meta.sets_flags = startsWith(name, "ANDS");
        } else if (name == "MOVZXi" || name == "MOVZWi" || name == "MOVNXi" || name == "MOVNWi" ||
                   name == "MOVKXi" || name == "MOVKWi") {
            meta.group = AArch64InsnGroup::DataProcImm;
            meta.kind = AArch64OpcodeKind::MoveWide;
            meta.is_64bit = (name.find('X') != std::string_view::npos);
        } else if (name == "SBFMXri" || name == "SBFMWri" || name == "BFMXri" || name == "BFMWri" ||
                   name == "UBFMXri" || name == "UBFMWri") {
            meta.group = AArch64InsnGroup::DataProcImm;
            meta.kind = AArch64OpcodeKind::Bitfield;
            meta.is_64bit = (name.find('X') != std::string_view::npos);
        } else if (name == "EXTRXrri" || name == "EXTRWrri") {
            meta.group = AArch64InsnGroup::DataProcImm;
            meta.kind = AArch64OpcodeKind::Extract;
            meta.is_64bit = (name.find('X') != std::string_view::npos);
        }
        // Specific load/store opcodes used by jump-table / PLT / ctx-offset analysis
        else if (name == "LDRBBroX" || name == "LDRBBroW") {
            meta.group = AArch64InsnGroup::LoadStoreAtomic;
            meta.kind = AArch64OpcodeKind::LoadRegOffset;
            meta.mem_access_bytes = 1;
        } else if (name == "LDRSBWroX" || name == "LDRSBWroW" || name == "LDRSBXroX" || name == "LDRSBXroW") {
            meta.group = AArch64InsnGroup::LoadStoreAtomic;
            meta.kind = AArch64OpcodeKind::LoadRegOffset;
            meta.mem_access_bytes = 1;
            meta.is_signed_load = true;
            meta.is_64bit = (name.find("SBX") != std::string_view::npos);
        } else if (name == "LDRHHroX" || name == "LDRHHroW") {
            meta.group = AArch64InsnGroup::LoadStoreAtomic;
            meta.kind = AArch64OpcodeKind::LoadRegOffset;
            meta.mem_access_bytes = 2;
        } else if (name == "LDRSHWroX" || name == "LDRSHWroW" || name == "LDRSHXroX" || name == "LDRSHXroW") {
            meta.group = AArch64InsnGroup::LoadStoreAtomic;
            meta.kind = AArch64OpcodeKind::LoadRegOffset;
            meta.mem_access_bytes = 2;
            meta.is_signed_load = true;
            meta.is_64bit = (name.find("SHX") != std::string_view::npos);
        } else if (name == "LDRWroX" || name == "LDRWroW") {
            meta.group = AArch64InsnGroup::LoadStoreAtomic;
            meta.kind = AArch64OpcodeKind::LoadRegOffset;
            meta.mem_access_bytes = 4;
        } else if (name == "LDRSWroX" || name == "LDRSWroW") {
            meta.group = AArch64InsnGroup::LoadStoreAtomic;
            meta.kind = AArch64OpcodeKind::LoadRegOffset;
            meta.mem_access_bytes = 4;
            meta.is_signed_load = true;
            meta.is_64bit = true;
        } else if (name == "LDRXroX" || name == "LDRXroW") {
            meta.group = AArch64InsnGroup::LoadStoreAtomic;
            meta.kind = AArch64OpcodeKind::LoadRegOffset;
            meta.mem_access_bytes = 8;
            meta.is_64bit = true;
        } else if (name == "LDRBBui" || name == "LDRSBWui" || name == "LDRSBXui") {
            meta.group = AArch64InsnGroup::LoadStoreAtomic;
            meta.kind = AArch64OpcodeKind::LoadImmUnsigned;
            meta.mem_access_bytes = 1;
            meta.is_signed_load = startsWith(name, "LDRSB");
            meta.is_64bit = endsWith(name, "Xui");
        } else if (name == "LDRHHui" || name == "LDRSHWui" || name == "LDRSHXui") {
            meta.group = AArch64InsnGroup::LoadStoreAtomic;
            meta.kind = AArch64OpcodeKind::LoadImmUnsigned;
            meta.mem_access_bytes = 2;
            meta.is_signed_load = startsWith(name, "LDRSH");
            meta.is_64bit = endsWith(name, "Xui");
        } else if (name == "LDRWui" || name == "LDRSWui") {
            meta.group = AArch64InsnGroup::LoadStoreAtomic;
            meta.kind = AArch64OpcodeKind::LoadImmUnsigned;
            meta.mem_access_bytes = 4;
            meta.is_signed_load = (name == "LDRSWui");
            meta.is_64bit = (name == "LDRSWui");
        } else if (name == "LDRXui") {
            meta.group = AArch64InsnGroup::LoadStoreAtomic;
            meta.kind = AArch64OpcodeKind::LoadImmUnsigned;
            meta.mem_access_bytes = 8;
            meta.is_64bit = true;
        } else if (name == "STRBBui" || name == "STRHHui" || name == "STRWui" || name == "STRXui") {
            meta.group = AArch64InsnGroup::LoadStoreAtomic;
            meta.kind = AArch64OpcodeKind::StoreImmUnsigned;
            meta.mem_access_bytes = (name == "STRBBui") ? 1 : (name == "STRHHui") ? 2 : (name == "STRWui") ? 4 : 8;
            meta.is_64bit = (name == "STRXui");
        } else if (name == "LDRWl" || name == "LDRXl" || name == "LDRSWl" ||
                   name == "LDRSl" || name == "LDRDl" || name == "LDRQl") {
            meta.group = AArch64InsnGroup::LoadStoreAtomic;
            meta.kind = AArch64OpcodeKind::LoadLiteral;
            meta.uses_vec_or_fp = (name == "LDRSl" || name == "LDRDl" || name == "LDRQl");
        }
        // Fallback group classification from MCInstrDesc properties
        else if (desc.mayLoad() || desc.mayStore() ||
                 startsWith(name, "PRFM") || startsWith(name, "CAS") ||
                 startsWith(name, "LD") || startsWith(name, "ST") || startsWith(name, "SWP")) {
            meta.group = AArch64InsnGroup::LoadStoreAtomic;
        } else if (desc.isBranch() || desc.isCall() || desc.isReturn() || desc.isBarrier()) {
            meta.group = AArch64InsnGroup::BranchSystem;
        } else {
            // Distinguish FP/SIMD from integer DataProcReg via operand register classes or mnemonic prefix.
            if (startsWith(name, "F") || startsWith(name, "SHA") || startsWith(name, "AES") ||
                startsWith(name, "PMULL") || startsWith(name, "CRC") == false) {
                // Refined dynamically in decode() using actual decoded MCInst operands as well.
            }
            meta.group = AArch64InsnGroup::DataProcReg;
        }

        opcode_table_[opc] = meta;
    }
}

AArch64RegInfo AArch64MCDecoder::classifyReg(unsigned mc_reg) const {
    if (mc_reg < reg_table_.size()) {
        return reg_table_[mc_reg];
    }
    return AArch64RegInfo{};
}

std::string_view AArch64MCDecoder::opcodeName(unsigned mc_opcode) const {
    if (mc_opcode < opcode_names_.size()) {
        return opcode_names_[mc_opcode];
    }
    return {};
}

DecodedAArch64Insn AArch64MCDecoder::decode(uint64_t pc, uint32_t word) const {
    DecodedAArch64Insn out;
    out.pc = pc;
    out.raw_word = word;

    const uint8_t bytes[4] = {
        static_cast<uint8_t>(word & 0xFFU),
        static_cast<uint8_t>((word >> 8) & 0xFFU),
        static_cast<uint8_t>((word >> 16) & 0xFFU),
        static_cast<uint8_t>((word >> 24) & 0xFFU),
    };

    uint64_t inst_size = 0;
    const auto status = disasm_->getInstruction(
        out.mc_inst, inst_size, llvm::ArrayRef<uint8_t>(bytes, 4), pc, llvm::nulls());
    if (status != llvm::MCDisassembler::Success || inst_size != 4) {
        return out;
    }

    const unsigned opc = out.mc_inst.getOpcode();
    out.valid = true;
    out.mc_opcode = opc;
    out.opcode_name = opcodeName(opc);
    out.desc = &mii_->get(opc);

    const OpcodeMeta &meta = (opc < opcode_table_.size()) ? opcode_table_[opc] : OpcodeMeta{};
    out.group = meta.group;
    out.kind = meta.kind;
    out.is_64bit = meta.is_64bit;
    out.is_sub = meta.is_sub;
    out.sets_flags = meta.sets_flags;
    out.is_non_zero_branch = meta.is_non_zero_branch;
    out.is_signed_load = meta.is_signed_load;
    out.mem_access_bytes = meta.mem_access_bytes;
    out.uses_vec_or_fp = meta.uses_vec_or_fp;

    out.is_branch = out.desc->isBranch();
    out.is_conditional_branch = out.desc->isConditionalBranch();
    out.is_unconditional_branch = out.desc->isUnconditionalBranch();
    out.is_indirect_branch = out.desc->isIndirectBranch();
    out.is_call = out.desc->isCall();
    out.is_return = out.desc->isReturn();
    out.may_load = out.desc->mayLoad();
    out.may_store = out.desc->mayStore();

    // Resolve PC-relative branch/call targets via LLVM's MCInstrAnalysis.
    uint64_t target = 0;
    if (mia_->evaluateBranch(out.mc_inst, pc, 4, target)) {
        out.has_branch_target = true;
        out.branch_target = target;
    }

    // Compute exact GPR/Vec def & use masks from explicit MCInst operands.
    const unsigned num_defs = out.desc->getNumDefs();
    const unsigned num_ops = out.mc_inst.getNumOperands();
    for (unsigned i = 0; i < num_ops; ++i) {
        const llvm::MCOperand &op = out.mc_inst.getOperand(i);
        if (!op.isReg()) continue;
        const AArch64RegInfo ri = classifyReg(op.getReg());
        const bool is_def = (i < num_defs);
        if (ri.kind == AArch64RegKind::Gpr32 || ri.kind == AArch64RegKind::Gpr64) {
            if (ri.index < 31) {
                if (is_def) out.gpr_def_mask |= (1U << ri.index);
                else out.gpr_use_mask |= (1U << ri.index);
            }
        } else if (ri.kind == AArch64RegKind::Sp) {
            if (is_def) out.gpr_def_mask |= (1U << 31);
            else out.gpr_use_mask |= (1U << 31);
        } else if (ri.kind == AArch64RegKind::Vec) {
            out.uses_vec_or_fp = true;
            if (ri.index < 32) {
                if (is_def) out.vec_def_mask |= (1U << ri.index);
                else out.vec_use_mask |= (1U << ri.index);
            }
        } else if (ri.kind == AArch64RegKind::Nzcv) {
            if (is_def) out.writes_nzcv = true;
            else out.reads_nzcv = true;
        }
    }

    // Include implicit register defs/uses declared by MCInstrDesc (e.g., NZCV, LR).
    for (llvm::MCPhysReg imp_def : out.desc->implicit_defs()) {
        const AArch64RegInfo ri = classifyReg(imp_def);
        if (ri.kind == AArch64RegKind::Gpr64 && ri.index < 31) {
            out.gpr_def_mask |= (1U << ri.index);
        } else if (ri.kind == AArch64RegKind::Nzcv) {
            out.writes_nzcv = true;
        }
    }
    for (llvm::MCPhysReg imp_use : out.desc->implicit_uses()) {
        const AArch64RegInfo ri = classifyReg(imp_use);
        if (ri.kind == AArch64RegKind::Gpr64 && ri.index < 31) {
            out.gpr_use_mask |= (1U << ri.index);
        } else if (ri.kind == AArch64RegKind::Nzcv) {
            out.reads_nzcv = true;
        }
    }

    // AAPCS64 call instructions (BL / BLR) clobber caller-saved GPRs X0..X18 and LR (X30).
    if (out.is_call) {
        out.gpr_def_mask |= 0x4007FFFFU;
    }

    // Refine FP/SIMD group when a non-memory, non-branch instruction touches vector/FP registers.
    if (out.group == AArch64InsnGroup::DataProcReg && out.uses_vec_or_fp) {
        out.group = AArch64InsnGroup::FpSimd;
    }

    return out;
}

} // namespace mali_bionic
