#include "lifting/aarch64_mc_decoder.hpp"
#include "driver/diagnostic_sink.hpp"
#include "aarch64/abi_aapcs64.hpp"
#include "aarch64/aarch64_isa_common.hpp"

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
#include <cstdio>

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


struct OpcodePropertyRule {
    std::string_view name;
    AArch64InsnGroup group;
    AArch64OpcodeKind kind;
    bool is_64bit = false;
    bool is_sub = false;
    bool sets_flags = false;
    bool is_non_zero_branch = false;
    uint8_t mem_access_bytes = 0;
    bool is_signed_load = false;
    bool uses_vec_or_fp = false;
};

constexpr std::array<OpcodePropertyRule, 83> kExactOpcodeProperties = {{
    // Control-flow & system instructions
    {"B",       AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::BranchUncond},
    {"BL",      AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::BranchLink},
    {"Bcc",     AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::BranchCond},
    {"CBZW",    AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::CompareBranch, false, false, false, false},
    {"CBZX",    AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::CompareBranch, true,  false, false, false},
    {"CBNZW",   AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::CompareBranch, false, false, false, true},
    {"CBNZX",   AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::CompareBranch, true,  false, false, true},
    {"TBZW",    AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::TestBranch,    false, false, false, false},
    {"TBZX",    AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::TestBranch,    true,  false, false, false},
    {"TBNZW",   AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::TestBranch,    false, false, false, true},
    {"TBNZX",   AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::TestBranch,    true,  false, false, true},
    {"BR",      AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::IndirectBranch, true},
    {"BLR",     AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::IndirectCall,   true},
    {"RET",     AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Return,         true},
    {"RETAA",   AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Return,         true},
    {"RETAB",   AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Return,         true},
    {"MRS",     AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Mrs,            true},
    {"MSR",     AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Msr},
    {"HINT",    AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Hint},
    {"NOP",     AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Hint},
    {"DMB",     AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Barrier},
    {"DSB",     AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Barrier},
    {"ISB",     AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Barrier},
    {"CLREX",   AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Barrier},
    {"SVC",     AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Svc},
    {"BRK",     AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Brk},
    {"HLT",     AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Brk},
    // Data processing -- immediate
    {"ADRP",    AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::Adrp,      true},
    {"ADR",     AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::Adr,       true},
    {"ADDXri",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::AddSubImm, true,  false, false},
    {"ADDWri",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::AddSubImm, false, false, false},
    {"ADDSXri", AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::AddSubImm, true,  false, true},
    {"ADDSWri", AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::AddSubImm, false, false, true},
    {"SUBXri",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::AddSubImm, true,  true,  false},
    {"SUBWri",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::AddSubImm, false, true,  false},
    {"SUBSXri", AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::AddSubImm, true,  true,  true},
    {"SUBSWri", AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::AddSubImm, false, true,  true},
    {"ANDXri",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::LogicalImm, true,  false, false},
    {"ANDWri",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::LogicalImm, false, false, false},
    {"ANDSXri", AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::LogicalImm, true,  false, true},
    {"ANDSWri", AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::LogicalImm, false, false, true},
    {"ORRXri",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::LogicalImm, true,  false, false},
    {"ORRWri",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::LogicalImm, false, false, false},
    {"EORXri",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::LogicalImm, true,  false, false},
    {"EORWri",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::LogicalImm, false, false, false},
    {"MOVZXi",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::MoveWide,   true},
    {"MOVZWi",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::MoveWide,   false},
    {"MOVNXi",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::MoveWide,   true},
    {"MOVNWi",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::MoveWide,   false},
    {"MOVKXi",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::MoveWide,   true},
    {"MOVKWi",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::MoveWide,   false},
    {"SBFMXri", AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::Bitfield,   true},
    {"SBFMWri", AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::Bitfield,   false},
    {"BFMXri",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::Bitfield,   true},
    {"BFMWri",  AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::Bitfield,   false},
    {"UBFMXri", AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::Bitfield,   true},
    {"UBFMWri", AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::Bitfield,   false},
    {"EXTRXrri",AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::Extract,    true},
    {"EXTRWrri",AArch64InsnGroup::DataProcImm, AArch64OpcodeKind::Extract,    false},
    // Specific load/store opcodes used by jump-table / PLT / ctx-offset analysis
    {"LDRBBroX",  AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    false, false, false, false, 1, false},
    {"LDRBBroW",  AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    false, false, false, false, 1, false},
    {"LDRSBWroX", AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    false, false, false, false, 1, true},
    {"LDRSBWroW", AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    false, false, false, false, 1, true},
    {"LDRSBXroX", AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    true,  false, false, false, 1, true},
    {"LDRSBXroW", AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    true,  false, false, false, 1, true},
    {"LDRHHroX",  AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    false, false, false, false, 2, false},
    {"LDRHHroW",  AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    false, false, false, false, 2, false},
    {"LDRSHWroX", AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    false, false, false, false, 2, true},
    {"LDRSHWroW", AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    false, false, false, false, 2, true},
    {"LDRSHXroX", AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    true,  false, false, false, 2, true},
    {"LDRSHXroW", AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    true,  false, false, false, 2, true},
    {"LDRWroX",   AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    false, false, false, false, 4, false},
    {"LDRWroW",   AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    false, false, false, false, 4, false},
    {"LDRSWroX",  AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    true,  false, false, false, 4, true},
    {"LDRSWroW",  AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    true,  false, false, false, 4, true},
    {"LDRXroX",   AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    true,  false, false, false, 8, false},
    {"LDRXroW",   AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadRegOffset,    true,  false, false, false, 8, false},
    {"LDRBBui",   AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadImmUnsigned,  false, false, false, false, 1, false},
    {"LDRSBWui",  AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadImmUnsigned,  false, false, false, false, 1, true},
    {"LDRSBXui",  AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadImmUnsigned,  true,  false, false, false, 1, true},
    {"LDRHHui",   AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadImmUnsigned,  false, false, false, false, 2, false},
    {"LDRSHWui",  AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadImmUnsigned,  false, false, false, false, 2, true},
    {"LDRSHXui",  AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadImmUnsigned,  true,  false, false, false, 2, true},
}};

constexpr std::array<OpcodePropertyRule, 13> kExtraExactOpcodeProperties = {{
    {"LDRWui",    AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadImmUnsigned,  false, false, false, false, 4, false},
    {"LDRSWui",   AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadImmUnsigned,  true,  false, false, false, 4, true},
    {"LDRXui",    AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadImmUnsigned,  true,  false, false, false, 8, false},
    {"STRBBui",   AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::StoreImmUnsigned, false, false, false, false, 1, false},
    {"STRHHui",   AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::StoreImmUnsigned, false, false, false, false, 2, false},
    {"STRWui",    AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::StoreImmUnsigned, false, false, false, false, 4, false},
    {"STRXui",    AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::StoreImmUnsigned, true,  false, false, false, 8, false},
    {"LDRWl",     AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadLiteral,      false, false, false, false, 0, false, false},
    {"LDRXl",     AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadLiteral,      false, false, false, false, 0, false, false},
    {"LDRSWl",    AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadLiteral,      false, false, false, false, 0, false, false},
    {"LDRSl",     AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadLiteral,      false, false, false, false, 0, false, true},
    {"LDRDl",     AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadLiteral,      false, false, false, false, 0, false, true},
    {"LDRQl",     AArch64InsnGroup::LoadStoreAtomic, AArch64OpcodeKind::LoadLiteral,      false, false, false, false, 0, false, true},
}};

constexpr std::array<OpcodePropertyRule, 8> kPrefixOpcodeProperties = {{
    {"BRAA",      AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::IndirectBranch, true},
    {"BRAB",      AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::IndirectBranch, true},
    {"BLRAA",     AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::IndirectCall,   true},
    {"BLRAB",     AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::IndirectCall,   true},
    {"MSRpstate", AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Msr},
    {"PAC",       AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Hint},
    {"AUT",       AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Hint},
    {"XPAC",      AArch64InsnGroup::BranchSystem, AArch64OpcodeKind::Hint},
}};

const OpcodePropertyRule *lookupOpcodeProperty(std::string_view name) {
    for (const auto &r : kExactOpcodeProperties) {
        if (r.name == name) return &r;
    }
    for (const auto &r : kExtraExactOpcodeProperties) {
        if (r.name == name) return &r;
    }
    for (const auto &r : kPrefixOpcodeProperties) {
        if (startsWith(name, r.name)) return &r;
    }
    return nullptr;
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
        init_error_ = "AArch64MCDecoder: lookupTarget failed: " + err;
        mali_bionic::lifter::emitDiagf(mali_bionic::lifter::defaultStderrSink(), mali_bionic::lifter::DiagLevel::Error, "AArch64MCDecoder", "%s", init_error_.c_str());
        return;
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
        init_error_ = "AArch64MCDecoder: failed to initialize LLVM MCDisassembler stack";
        mali_bionic::lifter::emitDiagf(mali_bionic::lifter::defaultStderrSink(), mali_bionic::lifter::DiagLevel::Error, "AArch64MCDecoder", "%s", init_error_.c_str());
        return;
    }

    buildRegisterTable();
    buildOpcodeTable();
    valid_ = true;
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

        if (const OpcodePropertyRule *rule = lookupOpcodeProperty(name)) {
            meta.group = rule->group;
            meta.kind = rule->kind;
            meta.is_64bit = rule->is_64bit;
            meta.is_sub = rule->is_sub;
            meta.sets_flags = rule->sets_flags;
            meta.is_non_zero_branch = rule->is_non_zero_branch;
            meta.mem_access_bytes = rule->mem_access_bytes;
            meta.is_signed_load = rule->is_signed_load;
            meta.uses_vec_or_fp = rule->uses_vec_or_fp;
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
    if (!valid_ || !disasm_) {
        out.pc = pc;
        out.raw_word = word;
        return out;
    }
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
        out.gpr_def_mask |= mali_bionic::lifter::abi::kCallerSavedAllGprMask;
    }

    // Refine FP/SIMD group when a non-memory, non-branch instruction touches vector/FP registers.
    if (out.group == AArch64InsnGroup::DataProcReg && out.uses_vec_or_fp) {
        out.group = AArch64InsnGroup::FpSimd;
    }

    populateDetailedFields(out, word);
    return out;
}

namespace {

int64_t sextField(uint64_t v, unsigned bits) {
    const uint64_t m = 1ULL << (bits - 1);
    return static_cast<int64_t>((v ^ m) - m);
}

uint64_t expandAdvSimdImmLocal(unsigned op, unsigned cmode, unsigned imm8) {
    uint64_t r = 0;
    if ((cmode & 0x9U) == 0x0U) {
        const unsigned shift = ((cmode >> 1) & 3U) * 8U;
        const uint32_t w = static_cast<uint32_t>(imm8) << shift;
        r = static_cast<uint64_t>(w) | (static_cast<uint64_t>(w) << 32);
    } else if ((cmode & 0x9U) == 0x1U) {
        const unsigned shift = ((cmode >> 1) & 3U) * 8U;
        const uint32_t w = static_cast<uint32_t>(imm8) << shift;
        r = static_cast<uint64_t>(w) | (static_cast<uint64_t>(w) << 32);
    } else if ((cmode & 0xDU) == 0x8U) {
        const unsigned shift = ((cmode >> 1) & 1U) * 8U;
        const uint16_t h = static_cast<uint16_t>(imm8 << shift);
        r = static_cast<uint64_t>(h) | (static_cast<uint64_t>(h) << 16) |
            (static_cast<uint64_t>(h) << 32) | (static_cast<uint64_t>(h) << 48);
    } else if ((cmode & 0xDU) == 0x9U) {
        const unsigned shift = ((cmode >> 1) & 1U) * 8U;
        const uint16_t h = static_cast<uint16_t>(imm8 << shift);
        r = static_cast<uint64_t>(h) | (static_cast<uint64_t>(h) << 16) |
            (static_cast<uint64_t>(h) << 32) | (static_cast<uint64_t>(h) << 48);
    } else if ((cmode & 0xEU) == 0xCU) {
        const unsigned ones_bits = ((cmode & 1U) ? 16U : 8U);
        const uint32_t w = (static_cast<uint32_t>(imm8) << ones_bits) | ((1U << ones_bits) - 1U);
        r = static_cast<uint64_t>(w) | (static_cast<uint64_t>(w) << 32);
    } else if (cmode == 0xEU) {
        if (op == 0) {
            r = static_cast<uint64_t>(imm8) * 0x0101010101010101ULL;
        } else {
            for (unsigned b = 0; b < 8; ++b) {
                if ((imm8 >> b) & 1U) r |= (0xFFULL << (b * 8));
            }
        }
    } else if (cmode == 0xFU) {
        const uint64_t sign = (imm8 >> 7) & 1U;
        const uint64_t exp_b = (imm8 >> 6) & 1U;
        const uint64_t exp_rest = (imm8 >> 4) & 3U;
        const uint64_t mant = imm8 & 0xFU;
        if (op == 0) {
            const uint32_t exp8 = static_cast<uint32_t>((exp_b ? 0x80U : 0x7CU) | exp_rest);
            const uint32_t f32 = (static_cast<uint32_t>(sign) << 31) | (exp8 << 23) | (static_cast<uint32_t>(mant) << 19);
            r = static_cast<uint64_t>(f32) | (static_cast<uint64_t>(f32) << 32);
        } else {
            const uint64_t exp11 = (exp_b ? 0x400ULL : 0x3FCULL) | exp_rest;
            r = (sign << 63) | (exp11 << 52) | (mant << 48);
        }
    }
    return r;
}

uint64_t expandVfpImm8(unsigned imm8, bool is64) {
    const uint64_t sign = (imm8 >> 7) & 1U;
    const uint64_t exp_b = (imm8 >> 6) & 1U;
    const uint64_t exp_rest = (imm8 >> 4) & 3U;
    const uint64_t mant = imm8 & 0xFU;
    if (is64) {
        const uint64_t exp11 = (exp_b ? 0x400ULL : 0x3FCULL) | exp_rest;
        return (sign << 63) | (exp11 << 52) | (mant << 48);
    }
    const uint32_t exp8 = static_cast<uint32_t>((exp_b ? 0x80U : 0x7CU) | exp_rest);
    return (static_cast<uint32_t>(sign) << 31) | (exp8 << 23) | (static_cast<uint32_t>(mant) << 19);
}

// Parse vector arrangement suffix from LLVM opcode names like "SQADDv4i32", "MULv8i16_indexed", "FMLAv2f64_indexed".
bool parseVecShapeFromOpcode(std::string_view name, uint8_t &esize, uint8_t &lanes, bool &is_q, bool &is_fp) {
    struct Shape { std::string_view tag; uint8_t esz; uint8_t ln; bool q; bool fp; };
    static constexpr Shape kShapes[] = {
        {"v16i8", 1, 16, true,  false},
        {"v8i8",  1, 8,  false, false},
        {"v8i16", 2, 8,  true,  false},
        {"v4i16", 2, 4,  false, false},
        {"v4i32", 4, 4,  true,  false},
        {"v2i32", 4, 2,  false, false},
        {"v2i64", 8, 2,  true,  false},
        {"v1i64", 8, 1,  false, false},
        {"v4f32", 4, 4,  true,  true},
        {"v2f32", 4, 2,  false, true},
        {"v2f64", 8, 2,  true,  true},
        {"v4f16", 2, 4,  false, true},
        {"v8f16", 2, 8,  true,  true},
    };
    for (const auto &sh : kShapes) {
        if (name.find(sh.tag) != std::string_view::npos) {
            esize = sh.esz;
            lanes = sh.ln;
            is_q = sh.q;
            is_fp = sh.fp;
            return true;
        }
    }
    return false;
}

} // namespace

namespace {

void populateDataProcImm(DecodedAArch64Insn &out, uint32_t insn, bool sf) {
    (void)insn;
    const std::string_view name = out.opcode_name;
    out.group = AArch64InsnGroup::DataProcImm;
    switch (out.kind) {
        case AArch64OpcodeKind::Adrp:
        case AArch64OpcodeKind::Adr:
            out.rd = static_cast<uint8_t>(out.operandRegIndex(0));
            out.is_64bit = true;
            out.imm = static_cast<int64_t>(out.kind == AArch64OpcodeKind::Adrp ? out.adrpTargetRva() : out.adrTargetRva());
            return;
        case AArch64OpcodeKind::AddSubImm:
            out.rd = static_cast<uint8_t>(out.operandRegIndex(0));
            out.rn = static_cast<uint8_t>(out.operandRegIndex(1));
            out.imm = static_cast<int64_t>(out.addSubImmValue());
            return;
        case AArch64OpcodeKind::MoveWide: {
            out.rd = static_cast<uint8_t>(out.operandRegIndex(0));
            out.is_64bit = sf;
            // MOVZ/MOVN: [Rd, imm16, shift]; MOVK: [Rd, Rd_tied, imm16, shift]
            const bool is_movk = startsWith(name, "MOVK");
            out.sub_op = is_movk ? 3U : (startsWith(name, "MOVZ") ? 2U : 0U);
            out.imm = out.operandImm(is_movk ? 2U : 1U) & 0xFFFFLL;
            out.shift_amount = static_cast<uint8_t>(out.operandImm(is_movk ? 3U : 2U));
            return;
        }
        case AArch64OpcodeKind::LogicalImm: {
            out.rd = static_cast<uint8_t>(out.operandRegIndex(0));
            out.rn = static_cast<uint8_t>(out.operandRegIndex(1));
            out.is_64bit = sf;
            out.sub_op = startsWith(name, "ANDS") ? 3U : (startsWith(name, "EOR") ? 2U : (startsWith(name, "ORR") ? 1U : 0U));
            out.sets_flags = (out.sub_op == 3U);
            const uint32_t enc = static_cast<uint32_t>(out.operandImm(2));
            const unsigned N = (enc >> 12) & 1U;
            const unsigned immr = (enc >> 6) & 0x3FU;
            const unsigned imms = enc & 0x3FU;
            out.bitfield_r = static_cast<uint8_t>(immr);
            out.bitfield_s = static_cast<uint8_t>(imms);
            uint64_t wmask = 0, tmask = 0;
            mali_bionic::lifter::isa::decode_bit_masks(N, imms, immr, sf ? 64U : 32U, true, wmask, tmask);
            out.bitmask = wmask;
            out.wmask = wmask;
            out.tmask = tmask;
            return;
        }
        case AArch64OpcodeKind::Bitfield: {
            out.rd = static_cast<uint8_t>(out.operandRegIndex(0));
            const bool is_bfm = startsWith(name, "BFM");
            out.rn = static_cast<uint8_t>(out.operandRegIndex(is_bfm ? 2U : 1U));
            out.is_64bit = sf;
            out.sub_op = startsWith(name, "SBFM") ? 0U : (is_bfm ? 1U : 2U);
            const unsigned immr = static_cast<unsigned>(out.operandImm(is_bfm ? 3U : 2U));
            const unsigned imms = static_cast<unsigned>(out.operandImm(is_bfm ? 4U : 3U));
            const unsigned N = sf ? 1U : 0U;
            out.bitfield_r = static_cast<uint8_t>(immr);
            out.bitfield_s = static_cast<uint8_t>(imms);
            uint64_t wmask = 0, tmask = 0;
            mali_bionic::lifter::isa::decode_bit_masks(N, imms, immr, sf ? 64U : 32U, false, wmask, tmask);
            out.wmask = wmask;
            out.tmask = tmask;
            return;
        }
        case AArch64OpcodeKind::Extract:
            out.rd = static_cast<uint8_t>(out.operandRegIndex(0));
            out.rn = static_cast<uint8_t>(out.operandRegIndex(1));
            out.rm = static_cast<uint8_t>(out.operandRegIndex(2));
            out.is_64bit = sf;
            out.shift_amount = static_cast<uint8_t>(out.operandImm(3));
            return;
        default:
            return;
    }
}

void populateBranchSystem(DecodedAArch64Insn &out, uint32_t insn) {
    const std::string_view name = out.opcode_name;
    out.group = AArch64InsnGroup::BranchSystem;
    switch (out.kind) {
        case AArch64OpcodeKind::BranchCond:
            out.cond = static_cast<uint8_t>(out.branchCondCode());
            return;
        case AArch64OpcodeKind::CompareBranch:
            out.rd = static_cast<uint8_t>(out.operandRegIndex(0));
            return;
        case AArch64OpcodeKind::TestBranch:
            out.rd = static_cast<uint8_t>(out.operandRegIndex(0));
            out.shift_amount = static_cast<uint8_t>(out.testBranchBit());
            return;
        case AArch64OpcodeKind::IndirectBranch:
        case AArch64OpcodeKind::IndirectCall:
            out.rn = static_cast<uint8_t>(out.operandRegIndex(0));
            return;
        case AArch64OpcodeKind::Return:
            out.is_retaa = (name == "RETAA" || name == "RETAB");
            return;
        case AArch64OpcodeKind::Mrs:
            out.rd = static_cast<uint8_t>(out.operandRegIndex(0));
            out.sys_reg = static_cast<uint32_t>(out.operandImm(1));
            return;
        case AArch64OpcodeKind::Msr:
            out.sys_reg = static_cast<uint32_t>(out.operandImm(0));
            out.rd = static_cast<uint8_t>(out.operandRegIndex(1));
            return;
        default:
            break;
    }
    if (insn == 0xD50B7420U || (insn & 0xFFFFFFE0U) == 0xD50B7420U) {
        out.kind = AArch64OpcodeKind::DcZva;
        out.rd = static_cast<uint8_t>(insn & 0x1FU);
        return;
    }
    if (out.kind == AArch64OpcodeKind::Hint || name == "PACIASP" || name == "AUTIASP" ||
        name == "PACIBSP" || name == "AUTIBSP" || name == "BTI" ||
        (insn & 0xFFFFF01FU) == 0xD503201FU) {
        out.kind = AArch64OpcodeKind::Hint;
        const unsigned imm7 = (insn >> 5) & 0x7FU;
        out.imm = static_cast<int64_t>(imm7);
        out.is_pac_bti_hint = (imm7 == 0x19U || imm7 == 0x1BU || imm7 == 0x1DU || imm7 == 0x1FU ||
                               imm7 == 0x20U || imm7 == 0x22U || imm7 == 0x24U || imm7 == 0x26U);
        return;
    }
    if (out.kind == AArch64OpcodeKind::Barrier || name == "CLREX") {
        out.kind = AArch64OpcodeKind::Barrier;
        out.barrier_opt = static_cast<uint8_t>((out.raw_word >> 8) & 0xFU);
        out.sub_op = (name == "CLREX") ? 2U : (name == "ISB") ? 1U : (name == "DSB") ? 3U : 0U;
        return;
    }
}

void populateLoadStoreAtomic(DecodedAArch64Insn &out, uint32_t insn, bool sf) {
    (void)sf;
    const std::string_view name = out.opcode_name;
    (void)name;

        out.group = AArch64InsnGroup::LoadStoreAtomic;
        const unsigned size = (insn >> 30) & 3U;
        const unsigned vr = (insn >> 26) & 1U;
        const unsigned opc = (insn >> 22) & 3U;

        // ARMv8.1 LSE CAS
        mali_bionic::lifter::isa::CasInsn cas_info;
        if (vr == 0 && mali_bionic::lifter::isa::decode_cas(insn, cas_info)) {
            out.kind = AArch64OpcodeKind::AtomicCas;
            out.rd = static_cast<uint8_t>(cas_info.rt);
            out.rm = static_cast<uint8_t>(cas_info.rs);
            out.rn = static_cast<uint8_t>(cas_info.rn);
            out.mem_access_bytes = static_cast<uint8_t>(1U << cas_info.size);
            out.is_64bit = (cas_info.size == 3);
            out.atomic_acquire = cas_info.L;
            out.atomic_release = cas_info.o0;
            return;
        }
        // ARMv8.1 LSE Atomics (LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP)
        mali_bionic::lifter::isa::LseAtomicInsn lse_info;
        if (vr == 0 && mali_bionic::lifter::isa::decode_lse_atomic(insn, lse_info)) {
            out.kind = AArch64OpcodeKind::AtomicLse;
            out.rd = static_cast<uint8_t>(lse_info.rt);
            out.rm = static_cast<uint8_t>(lse_info.rs);
            out.rn = static_cast<uint8_t>(lse_info.rn);
            out.mem_access_bytes = static_cast<uint8_t>(1U << lse_info.size);
            out.is_64bit = (lse_info.size == 3);
            out.sub_op = static_cast<uint8_t>(lse_info.opc);
            out.invert_rhs = lse_info.invert_src;
            out.atomic_acquire = lse_info.A;
            out.atomic_release = lse_info.R;
            return;
        }
        // ARMv8.4 RCPC2 LDAPUR / STLUR
        mali_bionic::lifter::isa::RcpcUnscaledInsn rcpc_info;
        if (vr == 0 && mali_bionic::lifter::isa::decode_rcpc_unscaled(insn, rcpc_info)) {
            out.kind = AArch64OpcodeKind::AtomicRcpc;
            out.rd = static_cast<uint8_t>(rcpc_info.rt);
            out.rn = static_cast<uint8_t>(rcpc_info.rn);
            out.mem_access_bytes = static_cast<uint8_t>(1U << rcpc_info.size);
            out.sub_op = static_cast<uint8_t>(rcpc_info.opc);
            out.imm = rcpc_info.imm9;
            return;
        }
        // Load-Acquire / Store-Release / Exclusive / LDAPR
        if ((((insn >> 24) & 0x3FU) == 0x08U && ((insn >> 21) & 1U) == 0U) ||
            (insn & 0x3FFFFC00U) == 0x38BFC000U) {
            out.kind = AArch64OpcodeKind::AtomicExcl;
            const bool is_ldapr = (insn & 0x3FFFFC00U) == 0x38BFC000U;
            out.is_load = is_ldapr || (((insn >> 22) & 1U) != 0U);
            out.is_store = !out.is_load;
            out.sub_op = is_ldapr ? 1U : static_cast<uint8_t>((insn >> 23) & 1U); // o2 (0=exclusive, 1=ordered)
            out.mem_access_bytes = static_cast<uint8_t>(1U << size);
            out.is_64bit = (size == 3U);
            return;
        }
        // LDP / STP / LDNP / STNP (GPR & FP/SIMD)
        if (((insn >> 27) & 7U) == 5U) {
            out.kind = AArch64OpcodeKind::LoadStorePair;
            const unsigned mode = (insn >> 23) & 3U;
            const bool is_load = ((insn >> 22) & 1U) != 0U;
            const int64_t imm7 = sextField((insn >> 15) & 0x7FU, 7);
            const unsigned scale = vr ? (2U + size) : (2U + (size >> 1));
            out.is_load = is_load;
            out.is_store = !is_load;
            out.is_vec_mem = (vr != 0U);
            out.uses_vec_or_fp = out.uses_vec_or_fp || (vr != 0U);
            out.is_64bit = (!vr && size != 0U);
            out.is_signed_load = (!vr && is_load && size == 1U);
            out.mem_access_bytes = static_cast<uint8_t>(1U << scale);
            out.imm = imm7 << scale;
            out.is_post_index = (mode == 1U);
            out.is_writeback = (mode == 1U || mode == 3U);
            out.addr_mode = (mode == 1U) ? AArch64MemAddrMode::PostIndex
                          : (mode == 3U) ? AArch64MemAddrMode::PreIndex
                                         : AArch64MemAddrMode::UnsignedOffset;
            return;
        }
        // PC-relative literal loads: LDR Wt/Xt/SW/St/Dt/Qt, label
        if (out.kind == AArch64OpcodeKind::LoadLiteral) {
            const unsigned l_opc = (insn >> 30) & 3U;
            const unsigned l_vr = (insn >> 26) & 1U;
            const int64_t imm19 = sextField((insn >> 5) & 0x7FFFFU, 19);
            out.rd = insn & 31U;
            out.imm = imm19 * 4;
            out.is_load = true;
            out.is_store = false;
            out.is_vec_mem = (l_vr != 0U);
            out.uses_vec_or_fp = (l_vr != 0U);
            out.is_signed_load = (l_vr == 0U && l_opc == 2U);
            out.is_64bit = (l_vr == 0U && (l_opc == 1U || l_opc == 2U));
            if (l_vr == 0U) {
                out.mem_access_bytes = (l_opc == 1U) ? 8U : 4U;
            } else {
                out.mem_access_bytes = (l_opc == 0U) ? 4U : (l_opc == 1U) ? 8U : 16U;
            }
            return;
        }
        // Single-register loads/stores (unsigned imm, unscaled, pre/post-index, reg-offset)
        if (((insn >> 27) & 7U) == 7U) {
            const unsigned p1_bit = (insn >> 24) & 1U;
            const unsigned scale = (vr == 1U && (opc & 2U) != 0U && size == 0U) ? 4U : size;
            out.is_vec_mem = (vr != 0U);
            out.uses_vec_or_fp = out.uses_vec_or_fp || (vr != 0U);
            out.mem_access_bytes = static_cast<uint8_t>(1U << scale);
            out.sub_op = static_cast<uint8_t>(opc);
            out.is_load = (vr == 0U) ? (opc != 0U) : ((opc & 1U) != 0U);
            out.is_store = !out.is_load;
            out.is_signed_load = (vr == 0U && (opc == 2U || opc == 3U));
            out.is_64bit = (vr == 0U) && ((size == 3U) || (opc == 2U));
            if (p1_bit == 1U) {
                out.addr_mode = AArch64MemAddrMode::UnsignedOffset;
                out.imm = static_cast<int64_t>(((insn >> 10) & 0xFFFU) << scale);
            } else if (((insn >> 21) & 1U) == 1U && ((insn >> 10) & 3U) == 2U) {
                out.addr_mode = AArch64MemAddrMode::RegOffset;
                out.extend_type = static_cast<uint8_t>((insn >> 13) & 7U);
                out.shift_amount = static_cast<uint8_t>((((insn >> 12) & 1U) != 0U) ? scale : 0U);
            } else {
                const unsigned mode = (insn >> 10) & 3U;
                out.imm = sextField((insn >> 12) & 0x1FFU, 9);
                out.is_post_index = (mode == 1U);
                out.is_writeback = (mode == 1U || mode == 3U);
                out.addr_mode = (mode == 1U) ? AArch64MemAddrMode::PostIndex
                              : (mode == 3U) ? AArch64MemAddrMode::PreIndex
                                             : AArch64MemAddrMode::Unscaled;
            }
            if (out.kind != AArch64OpcodeKind::LoadRegOffset &&
                out.kind != AArch64OpcodeKind::LoadImmUnsigned &&
                out.kind != AArch64OpcodeKind::StoreImmUnsigned) {
                out.kind = AArch64OpcodeKind::LoadStoreReg;
            }
            return;
        }
        // AdvSIMD single-structure lane load/store & replicate (LD1..4 / LD1R..LD4R)
        if (((insn >> 24) & 0xBFU) == 0x0DU) {
            out.kind = AArch64OpcodeKind::SimdLoadStoreSingle;
            out.uses_vec_or_fp = true;
            out.is_vec_mem = true;
            out.vec_q = (((insn >> 30) & 1U) != 0U);
            out.is_post_index = (((insn >> 23) & 1U) != 0U);
            out.is_load = (((insn >> 22) & 1U) != 0U);
            out.is_store = !out.is_load;
            const unsigned R = (insn >> 21) & 1U;
            const unsigned opcode = (insn >> 13) & 7U;
            const unsigned S = (insn >> 12) & 1U;
            const unsigned sz_bits = (insn >> 10) & 3U;
            if (out.is_load && opcode == 6U) {
                out.sub_op = 1U; // replicate (LD1R..LD4R)
                out.vec_esize = static_cast<uint8_t>(1U << sz_bits);
                out.vec_nregs = static_cast<uint8_t>(((S << 1) | R) + 1U);
                out.vec_lanes = static_cast<uint8_t>((out.vec_q ? 16U : 8U) / out.vec_esize);
            } else {
                out.sub_op = 0U; // single-lane load
                const unsigned esz = (opcode == 4U || opcode == 5U) ? ((sz_bits & 1U) ? 8U : 4U) : (1U << (opcode >> 1));
                const unsigned lane = (esz == 8U) ? (out.vec_q ? 1U : 0U)
                                    : ((esz == 4U) ? ((out.vec_q ? 2U : 0U) | S)
                                                   : ((out.vec_q ? 4U : 0U) | (S << 1) | (sz_bits >> 1)));
                out.vec_esize = static_cast<uint8_t>(esz);
                out.vec_lane_idx = static_cast<uint8_t>(lane);
                out.vec_nregs = 1U;
            }
            return;
        }
        // AdvSIMD multi-structure load/store (LD1..4 / ST1..4)
        if (((insn >> 23) & 0x1FU) == 0x18U || ((insn >> 23) & 0x1FU) == 0x19U) {
            out.kind = AArch64OpcodeKind::SimdLoadStoreMulti;
            out.uses_vec_or_fp = true;
            out.is_vec_mem = true;
            out.is_post_index = (((insn >> 23) & 1U) != 0U);
            out.is_load = (((insn >> 22) & 1U) != 0U);
            out.is_store = !out.is_load;
            out.vec_q = (((insn >> 30) & 1U) != 0U);
            out.sub_op = static_cast<uint8_t>((insn >> 12) & 0xFU); // opcode (7=1reg, A=2reg, 6=3reg, 2=4reg, 8=LD2, 4=LD3, 0=LD4)
            out.vec_esize = static_cast<uint8_t>(1U << ((insn >> 10) & 3U));
            return;
        }
        return;
    
}

void populateDataProcReg(DecodedAArch64Insn &out, uint32_t insn, bool sf) {
    out.group = AArch64InsnGroup::DataProcReg;
    out.is_64bit = sf;
    const unsigned op1 = (insn >> 28) & 1U;
    const unsigned op2 = (insn >> 21) & 0xFU;
    if (op1 == 0U) {
        if ((op2 & 8U) == 0U) {
            out.kind = AArch64OpcodeKind::LogicalShift;
            out.sub_op = static_cast<uint8_t>((insn >> 29) & 3U); // 0=AND, 1=ORR, 2=EOR, 3=ANDS
            out.sets_flags = (out.sub_op == 3U);
            out.invert_rhs = (((insn >> 21) & 1U) != 0U);
            out.shift_type = static_cast<uint8_t>((insn >> 22) & 3U);
            out.shift_amount = static_cast<uint8_t>((insn >> 10) & 0x3FU);
        } else {
            out.is_sub = (((insn >> 30) & 1U) != 0U);
            out.sets_flags = (((insn >> 29) & 1U) != 0U);
            if (((insn >> 21) & 1U) == 0U) {
                out.kind = AArch64OpcodeKind::AddSubShift;
                out.shift_type = static_cast<uint8_t>((insn >> 22) & 3U);
                out.shift_amount = static_cast<uint8_t>((insn >> 10) & 0x3FU);
            } else {
                out.kind = AArch64OpcodeKind::AddSubExt;
                out.extend_type = static_cast<uint8_t>((insn >> 13) & 7U);
                out.shift_amount = static_cast<uint8_t>((insn >> 10) & 7U);
            }
        }
        return;
    }
    if ((op2 & 8U) == 8U) {
        out.kind = AArch64OpcodeKind::Dp3Src;
        out.sub_op = static_cast<uint8_t>((insn >> 21) & 7U);  // op31
        out.sub_op2 = static_cast<uint8_t>((insn >> 29) & 3U); // op54
        out.is_sub = (((insn >> 15) & 1U) != 0U);              // o0
        return;
    }
    switch (op2) {
        case 0U:
            out.kind = AArch64OpcodeKind::AddSubCarry;
            out.is_sub = (((insn >> 30) & 1U) != 0U);
            out.sets_flags = (((insn >> 29) & 1U) != 0U);
            return;
        case 2U:
            out.kind = AArch64OpcodeKind::CondCompare;
            out.is_sub = (((insn >> 30) & 1U) != 0U);
            out.cond = static_cast<uint8_t>((insn >> 12) & 0xFU);
            out.is_imm_rhs = (((insn >> 11) & 1U) != 0U);
            out.imm = out.rm;       // imm5 shares rm slot when is_imm_rhs
            out.imm2 = insn & 0xFU; // nzcv
            return;
        case 4U:
            out.kind = AArch64OpcodeKind::CondSelect;
            out.invert_rhs = (((insn >> 30) & 1U) != 0U);
            out.sub_op = static_cast<uint8_t>((insn >> 10) & 1U); // o2 (inc)
            out.cond = static_cast<uint8_t>((insn >> 12) & 0xFU);
            return;
        case 6U: {
            const bool is_1src = (((insn >> 30) & 1U) != 0U);
            out.sub_op = static_cast<uint8_t>((insn >> 10) & 0x3FU);
            out.kind = is_1src ? AArch64OpcodeKind::Dp1Src : AArch64OpcodeKind::Dp2Src;
            return;
        }
        default:
            return;
    }
}

void populateFpSimd(DecodedAArch64Insn &out, uint32_t insn, bool sf) {
    const std::string_view name = out.opcode_name;
    (void)sf;

        out.group = AArch64InsnGroup::FpSimd;
        out.uses_vec_or_fp = true;
        out.vec_q = (((insn >> 30) & 1U) != 0U);
        out.vec_u = (((insn >> 29) & 1U) != 0U);
        const unsigned ftype = (insn >> 22) & 3U;
        out.fp_bits = (ftype == 0U) ? 32U : ((ftype == 1U) ? 64U : ((ftype == 3U) ? 16U : 0U));

        // ARMv8.2-SHA3 pure-bitwise ops (EOR3, BCAX, RAX1, XAR) decoded via LLVM opcode_name
        if (name == "EOR3" || name == "BCAX" || name == "RAX1" || name == "XAR") {
            out.kind = AArch64OpcodeKind::CryptoSha3;
            out.rd = static_cast<uint8_t>(out.operandRegIndex(0));
            out.rn = static_cast<uint8_t>(out.operandRegIndex(1));
            out.rm = static_cast<uint8_t>(out.operandRegIndex(2));
            if (name == "EOR3" || name == "BCAX") {
                out.ra = static_cast<uint8_t>(out.operandRegIndex(3));
                out.sub_op = (name == "EOR3") ? 0U : 1U;
            } else if (name == "RAX1") {
                out.sub_op = 2U;
            } else {
                out.sub_op = 3U;
                out.shift_amount = static_cast<uint8_t>(out.operandImm(3));
            }
            return;
        }

        // AdvSIMD Saturating Three-Same (SQADD, UQADD, SQSUB, UQSUB) decoded via LLVM opcode_name
        if (startsWith(name, "SQADDv") || startsWith(name, "UQADDv") ||
            startsWith(name, "SQSUBv") || startsWith(name, "UQSUBv")) {
            bool is_fp = false;
            if (parseVecShapeFromOpcode(name, out.vec_esize, out.vec_lanes, out.vec_q, is_fp)) {
                out.kind = AArch64OpcodeKind::SimdThreeSameSat;
                out.rd = static_cast<uint8_t>(out.operandRegIndex(0));
                out.rn = static_cast<uint8_t>(out.operandRegIndex(1));
                out.rm = static_cast<uint8_t>(out.operandRegIndex(2));
                out.vec_u = (name[0] == 'U');
                out.is_sub = (name[2] == 'S');
                return;
            }
        }

        // AdvSIMD Indexed element ops (MUL/MLA/MLS/FMUL/FMLA/FMLS by lane) decoded via LLVM opcode_name
        if (name.find("_indexed") != std::string_view::npos &&
            (startsWith(name, "MULv") || startsWith(name, "MLAv") || startsWith(name, "MLSv") ||
             startsWith(name, "FMULv") || startsWith(name, "FMLAv") || startsWith(name, "FMLSv"))) {
            bool is_fp = false;
            if (parseVecShapeFromOpcode(name, out.vec_esize, out.vec_lanes, out.vec_q, is_fp)) {
                out.kind = AArch64OpcodeKind::SimdIndexed;
                const bool is_accum = (startsWith(name, "MLA") || startsWith(name, "MLS") ||
                                       startsWith(name, "FMLA") || startsWith(name, "FMLS"));
                out.is_sub = (startsWith(name, "MLS") || startsWith(name, "FMLS"));
                out.sub_op = static_cast<uint8_t>((is_fp ? 4U : 0U) | (is_accum ? (out.is_sub ? 2U : 1U) : 0U));
                out.rd = static_cast<uint8_t>(out.operandRegIndex(0));
                if (is_accum) {
                    // Tied dst: [Vd, Vd_in, Vn, Vm, lane_idx]
                    out.rn = static_cast<uint8_t>(out.operandRegIndex(2));
                    out.rm = static_cast<uint8_t>(out.operandRegIndex(3));
                    out.vec_lane_idx = static_cast<uint8_t>(out.operandImm(4));
                } else {
                    out.rn = static_cast<uint8_t>(out.operandRegIndex(1));
                    out.rm = static_cast<uint8_t>(out.operandRegIndex(2));
                    out.vec_lane_idx = static_cast<uint8_t>(out.operandImm(3));
                }
                return;
            }
        }

        // Scalar FP <-> Integer conversions & FMOV GP <-> FP
        if ((insn & 0x7F20FC00U) == 0x1E200000U) {
            out.kind = AArch64OpcodeKind::FpCvtInt;
            out.is_64bit = sf;
            out.sub_op = static_cast<uint8_t>((insn >> 16) & 7U);  // opcode
            out.sub_op2 = static_cast<uint8_t>((insn >> 19) & 3U); // rmode
            return;
        }
        // Scalar FP Data Processing (1-src, FCMP, FMOV imm, FCSEL, FCCMP, 2-src)
        if (((insn >> 24) & 0x7FU) == 0x1EU && ((insn >> 21) & 1U) == 1U) {
            if (((insn >> 10) & 0x1FU) == 0x10U) {
                out.kind = AArch64OpcodeKind::FpData1;
                out.sub_op = static_cast<uint8_t>((insn >> 15) & 0x3FU);
            } else if (((insn >> 10) & 0x3FU) == 0x08U) {
                out.kind = AArch64OpcodeKind::FpCmp;
                out.sub_op = static_cast<uint8_t>(insn & 0x1FU); // opc (bit 3 = compare with 0.0)
            } else if (((insn >> 10) & 0x7U) == 0x4U && ((insn >> 12) & 1U) == 0U && ((insn >> 10) & 3U) == 0U) {
                out.kind = AArch64OpcodeKind::FpCcmp;
                out.cond = static_cast<uint8_t>((insn >> 12) & 0xFU);
                out.imm2 = insn & 0xFU; // nzcv
            } else if (((insn >> 5) & 0xFFU) == 0x80U) {
                out.kind = AArch64OpcodeKind::FpMovImm;
                const unsigned imm8 = (insn >> 13) & 0xFFU;
                out.vec_imm64 = expandVfpImm8(imm8, ftype == 1U);
            } else if (((insn >> 10) & 3U) == 3U) {
                out.kind = AArch64OpcodeKind::FpCsel;
                out.cond = static_cast<uint8_t>((insn >> 12) & 0xFU);
            } else if (((insn >> 10) & 3U) == 2U) {
                out.kind = AArch64OpcodeKind::FpData2;
                out.sub_op = static_cast<uint8_t>((insn >> 12) & 0xFU);
            } else if (((insn >> 10) & 3U) == 1U) {
                // FCCMP / FCCMPE: bits[11:10] == 01
                out.kind = AArch64OpcodeKind::FpCcmp;
                out.cond = static_cast<uint8_t>((insn >> 12) & 0xFU);
                out.imm2 = insn & 0xFU; // nzcv
            }
            return;
        }
        // Scalar FP 3-Source (FMADD, FMSUB, FNMADD, FNMSUB)
        if (((insn >> 24) & 0x7FU) == 0x1FU) {
            out.kind = AArch64OpcodeKind::FpData3;
            out.sub_op = static_cast<uint8_t>((insn >> 21) & 1U);  // o1
            out.sub_op2 = static_cast<uint8_t>((insn >> 15) & 1U); // o0
            return;
        }
        // AdvSIMD Scalar DUP sD/dD, vN.s/d[idx]
        if ((insn & 0xFFE0FC00U) == 0x5E000400U) {
            out.kind = AArch64OpcodeKind::SimdScalarDup;
            const unsigned imm5 = (insn >> 16) & 0x1FU;
            const unsigned tz = imm5 ? static_cast<unsigned>(__builtin_ctz(imm5)) : 4U;
            out.vec_esize = static_cast<uint8_t>(1U << tz);
            out.vec_lane_idx = static_cast<uint8_t>(imm5 >> (tz + 1U));
            return;
        }
        // ARMv8 Crypto SHA1H / SHA1SU1 / SHA1C / SHA1P / SHA1M / SHA1SU0
        if ((insn & 0xFFFFFC00U) == 0x5E280800U) {
            out.kind = AArch64OpcodeKind::CryptoSha1H;
            return;
        }
        if ((insn & 0xFFFFFC00U) == 0x5E281800U) {
            out.kind = AArch64OpcodeKind::CryptoSha1Su1;
            return;
        }
        if ((insn & 0xFFE08C00U) == 0x5E000000U) {
            out.kind = AArch64OpcodeKind::CryptoSha1Op;
            out.sub_op = static_cast<uint8_t>((insn >> 12) & 7U); // 0=SHA1C, 1=SHA1P, 2=SHA1M, 3=SHA1SU0
            return;
        }
        // AdvSIMD REV32 vD.16b, vN.16b
        if ((insn & 0xBF3FFC00U) == 0x2E200800U) {
            out.kind = AArch64OpcodeKind::SimdRev32;
            return;
        }
        // AdvSIMD EXT vD, vN, vM, #imm4
        if (((insn >> 24) & 0x3FU) == 0x2EU && ((insn >> 21) & 7U) == 0U && ((insn >> 10) & 1U) == 0U) {
            out.kind = AArch64OpcodeKind::SimdExt;
            out.vec_lane_idx = static_cast<uint8_t>((insn >> 11) & 0xFU);
            out.vec_lanes = out.vec_q ? 16U : 8U;
            return;
        }
        // AdvSIMD Modified Immediate (MOVI / MVNI / ORR imm / BIC imm / FMOV imm)
        if (((insn >> 19) & 0x1FFU) == 0x1E0U && ((insn >> 10) & 3U) == 1U) {
            out.kind = AArch64OpcodeKind::SimdModImm;
            const unsigned cmode = (insn >> 12) & 0xFU;
            const unsigned imm8 = (((insn >> 16) & 7U) << 5) | ((insn >> 5) & 0x1FU);
            out.sub_op = static_cast<uint8_t>(cmode);
            out.vec_imm64 = expandAdvSimdImmLocal(out.vec_u ? 1U : 0U, cmode, imm8);
            return;
        }
        // AdvSIMD Copy (UMOV, DUP, INS)
        if (((insn >> 21) & 0xFFU) == 0x70U && ((insn >> 31) & 1U) == 0U && ((insn >> 10) & 1U) == 1U) {
            out.kind = AArch64OpcodeKind::SimdCopy;
            const unsigned imm5 = (insn >> 16) & 0x1FU;
            const unsigned imm4 = (insn >> 11) & 0xFU;
            const unsigned tz = imm5 ? static_cast<unsigned>(__builtin_ctz(imm5)) : 4U;
            out.vec_esize = static_cast<uint8_t>(1U << tz);
            out.vec_lanes = static_cast<uint8_t>((out.vec_q ? 16U : 8U) / out.vec_esize);
            out.vec_lane_idx = static_cast<uint8_t>(imm5 >> (tz + 1U));
            out.vec_lane_idx2 = static_cast<uint8_t>(imm4 >> tz);
            out.sub_op = static_cast<uint8_t>(imm4);
            return;
        }
        // AdvSIMD SSHLL / USHLL (must check before general Shift-by-Immediate!)
        if (((insn >> 23) & 0x3FU) == 0x1EU && ((insn >> 10) & 0x3FU) == 0x29U && ((insn >> 19) & 0xFU) != 0U) {
            out.kind = AArch64OpcodeKind::SimdShiftLong;
            const unsigned immh = (insn >> 19) & 0xFU;
            const unsigned immb = (insn >> 16) & 7U;
            const unsigned l = 31U - static_cast<unsigned>(__builtin_clz(immh));
            out.vec_esize = static_cast<uint8_t>(1U << l);
            out.vec_lanes = static_cast<uint8_t>(8U / out.vec_esize);
            out.shift_amount = static_cast<uint8_t>(((immh << 3) | immb) - (8U << l));
            return;
        }
        // AdvSIMD Shift-by-Immediate (SSHR / USHR / SHL)
        if (((insn >> 23) & 0x3FU) == 0x1EU && ((insn >> 10) & 1U) == 1U && ((insn >> 19) & 0xFU) != 0U) {
            out.kind = AArch64OpcodeKind::SimdShiftImm;
            const unsigned immh = (insn >> 19) & 0xFU;
            const unsigned immb = (insn >> 16) & 7U;
            const unsigned msb = 31U - static_cast<unsigned>(__builtin_clz(immh));
            out.vec_esize = static_cast<uint8_t>(1U << msb);
            out.vec_lanes = static_cast<uint8_t>((out.vec_q ? 16U : 8U) / out.vec_esize);
            out.sub_op = static_cast<uint8_t>((insn >> 11) & 0x1FU);
            out.imm = static_cast<int64_t>((immh << 3) | immb);
            return;
        }
        // AdvSIMD Vector Logical (AND, BIC, ORR, ORN, EOR, BSL, BIT, BIF)
        if (((insn >> 24) & 0x1FU) == 0x0EU && ((insn >> 21) & 1U) == 1U && ((insn >> 10) & 0x3FU) == 0x07U) {
            out.kind = AArch64OpcodeKind::SimdLogical;
            out.sub_op = static_cast<uint8_t>((insn >> 22) & 3U); // sz
            return;
        }
        // AdvSIMD Three-Same (ADD / SUB / CM* / SHL / SMAX / UMAX / SMIN / UMIN / MUL)
        if (((insn >> 24) & 0x1FU) == 0x0EU && ((insn >> 21) & 1U) == 1U && ((insn >> 10) & 1U) == 1U) {
            out.kind = AArch64OpcodeKind::SimdThreeSame;
            const unsigned sz = (insn >> 22) & 3U;
            out.vec_esize = static_cast<uint8_t>(1U << sz);
            out.vec_lanes = static_cast<uint8_t>((out.vec_q ? 16U : 8U) / out.vec_esize);
            out.sub_op = static_cast<uint8_t>((insn >> 11) & 0x1FU);
            return;
        }
        // AdvSIMD Permute (UZP1, TRN1, ZIP1, UZP2, TRN2, ZIP2)
        if (((insn >> 24) & 0x3FU) == 0x0EU && ((insn >> 21) & 1U) == 0U && ((insn >> 10) & 3U) == 2U && !out.vec_u) {
            out.kind = AArch64OpcodeKind::SimdPermute;
            const unsigned sz = (insn >> 22) & 3U;
            out.vec_esize = static_cast<uint8_t>(1U << sz);
            out.vec_lanes = static_cast<uint8_t>((out.vec_q ? 16U : 8U) / out.vec_esize);
            out.sub_op = static_cast<uint8_t>((insn >> 12) & 7U);
            return;
        }
        // AdvSIMD Two-Register Misc (CNT, MVN, CM* #0, ABS, NEG, FCVT*, etc.)
        if (((insn >> 24) & 0x1FU) == 0x0EU && ((insn >> 17) & 0x1FU) == 0x10U && ((insn >> 10) & 3U) == 2U) {
            out.kind = AArch64OpcodeKind::SimdMisc2;
            const unsigned sz = (insn >> 22) & 3U;
            out.vec_esize = static_cast<uint8_t>(1U << sz);
            out.vec_lanes = static_cast<uint8_t>((out.vec_q ? 16U : 8U) / out.vec_esize);
            out.sub_op = static_cast<uint8_t>((insn >> 12) & 0x1FU);
            out.sub_op2 = static_cast<uint8_t>(sz);
            return;
        }
        // AdvSIMD Across Lanes (ADDV / SMAXV / UMAXV / SMINV / UMINV)
        if (((insn >> 24) & 0x1FU) == 0x0EU && ((insn >> 17) & 0x1FU) == 0x18U && ((insn >> 10) & 3U) == 2U) {
            out.kind = AArch64OpcodeKind::SimdAcross;
            const unsigned sz = (insn >> 22) & 3U;
            out.vec_esize = static_cast<uint8_t>(1U << sz);
            out.vec_lanes = static_cast<uint8_t>((out.vec_q ? 16U : 8U) / out.vec_esize);
            out.sub_op = static_cast<uint8_t>((insn >> 12) & 0x1FU);
            return;
        }
        // AdvSIMD TBL / TBX
        if (((insn >> 24) & 0x3FU) == 0x0EU && ((insn >> 21) & 7U) == 0U && ((insn >> 15) & 1U) == 0U && ((insn >> 10) & 3U) == 0U) {
            out.kind = AArch64OpcodeKind::SimdTbl;
            out.vec_nregs = static_cast<uint8_t>(((insn >> 13) & 3U) + 1U);
            out.sub_op = static_cast<uint8_t>((insn >> 12) & 1U); // 0=TBL, 1=TBX
            out.vec_lanes = out.vec_q ? 16U : 8U;
            return;
        }
    
}

AArch64InsnGroup resolveEffectiveGroup(AArch64InsnGroup group, unsigned op0) {
    if (group == AArch64InsnGroup::DataProcImm || (op0 & 0xEU) == 0x8U) return AArch64InsnGroup::DataProcImm;
    if (group == AArch64InsnGroup::BranchSystem || (op0 & 0xEU) == 0xAU) return AArch64InsnGroup::BranchSystem;
    if (group == AArch64InsnGroup::LoadStoreAtomic || (op0 & 0x5U) == 0x4U) return AArch64InsnGroup::LoadStoreAtomic;
    if (group == AArch64InsnGroup::DataProcReg || (op0 & 0x7U) == 0x5U) return AArch64InsnGroup::DataProcReg;
    if (group == AArch64InsnGroup::FpSimd || (op0 & 0x7U) == 0x7U) return AArch64InsnGroup::FpSimd;
    return group;
}

} // namespace

void AArch64MCDecoder::populateDetailedFields(DecodedAArch64Insn &out, uint32_t insn) const {
    // Baseline register indices decoded from standard AArch64 bit slots, refined
    // by each group decoder wherever LLVM MCInst provides authoritative operands.
    out.rd = static_cast<uint8_t>(insn & 0x1FU);
    out.rn = static_cast<uint8_t>((insn >> 5) & 0x1FU);
    out.rm = static_cast<uint8_t>((insn >> 16) & 0x1FU);
    out.ra = static_cast<uint8_t>((insn >> 10) & 0x1FU);
    out.rt2 = static_cast<uint8_t>((insn >> 10) & 0x1FU);
    const bool sf = ((insn >> 31) & 1U) != 0U;
    if (out.kind == AArch64OpcodeKind::Other) {
        out.is_64bit = sf;
    }

    const unsigned op0 = (insn >> 25) & 0xFU;
    switch (resolveEffectiveGroup(out.group, op0)) {
        case AArch64InsnGroup::DataProcImm:
            populateDataProcImm(out, insn, sf);
            return;
        case AArch64InsnGroup::BranchSystem:
            populateBranchSystem(out, insn);
            return;
        case AArch64InsnGroup::LoadStoreAtomic:
            populateLoadStoreAtomic(out, insn, sf);
            return;
        case AArch64InsnGroup::DataProcReg:
            populateDataProcReg(out, insn, sf);
            return;
        case AArch64InsnGroup::FpSimd:
            populateFpSimd(out, insn, sf);
            return;
        default:
            return;
    }
}

} // namespace mali_bionic
