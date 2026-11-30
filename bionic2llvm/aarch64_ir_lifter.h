#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "aarch64/abi_aapcs64.hpp"
#include "aarch64_mc_decoder.h"
#include "elf_callgraph.h"
#include "lifter_config.h"
#include "llvm_ir.hpp"

namespace mali_bionic {

/// Lifts AArch64 functions discovered by ELF64LoaderAndCallGraphPass into Horizon
/// LLVM IR using LLVM's AArch64 MCDisassembler frontend for CFG recovery, PIC jump
/// table analysis, register-usage tracking, and instruction decoding.
///
/// Instruction lifting is structured as a decoupled per-category visitor
/// (`lift_*` methods consuming `const DecodedAArch64Insn &`) so the IR lifter
/// never inspects raw instruction bitfields, and all calling-convention register
/// masks come from `bionic2llvm/aarch64/abi_aapcs64.hpp`.
class AArch64ToLLVMIRLiftingPass {
public:
    using IRValue = ultrs::llvm_ir::Value;
    using IRType = ultrs::llvm_ir::TypeKind;
    using IROpTag = ultrs::llvm_ir::OpTag;
    using IRBuilder = ultrs::llvm_ir::IRBuilder;
    using IRModule = ultrs::llvm_ir::Module;
    using IRFunction = ultrs::llvm_ir::Function;
    using IRBasicBlock = ultrs::llvm_ir::BasicBlock;

    struct LiftStats {
        int total_functions = 0;
        int total_instructions = 0;
        int jump_tables_lowered = 0;
        int simd_ops_lifted = 0;
        int crypto_sha1_lifted = 0;
        int atomic_ops_lifted = 0;
    };

    struct JtVerifyFinding {
        uint64_t fn_rva = 0;
        uint64_t br_rva = 0;
        bool resolved = false;
        bool looks_like_pic_jt = false;
        size_t target_count = 0;
    };

    /// Per-function lifting state passed to control-flow visitor methods.
    struct FunctionLiftContext {
        IRFunction *fn = nullptr;
        uint64_t faddr = 0;
        uint64_t end_addr = 0;
        uint64_t b_stop = 0;
        uint32_t used_gpr_mask = 0;
        const std::map<uint64_t, std::vector<uint64_t>> *jtables = nullptr;
    };

    const ELF64LoaderAndCallGraphPass &loader;
    const LifterConfig &cfg;
    const std::map<std::string, size_t> &plt_index_map;
    std::set<uint64_t> func_set;
    std::set<uint64_t> called_guest_fns;
    uint64_t tmp_id = 0;
    std::unique_ptr<IRBuilder> B;
    IRValue reg_x_alloca[31];
    IRValue reg_sp_alloca;
    IRValue reg_v_alloca[32];
    IRValue flag_n_alloca;
    IRValue flag_z_alloca;
    IRValue flag_c_alloca;
    IRValue flag_v_alloca;
    LiftStats stats;
    bool instrument_calls = true;
    bool cur_uses_vec = false;

    AArch64ToLLVMIRLiftingPass(const ELF64LoaderAndCallGraphPass &ld,
                               const LifterConfig &config,
                               const std::map<std::string, size_t> &plt_idx,
                               bool inst_calls = true);

    static std::string escapeIrString(const std::string &str);
    static std::string hex8(uint64_t v);
    static IRType intType(bool is64);
    static std::string intTyStr(bool is64);
    static IRType intTypeForBytes(unsigned bytes);
    static IRType vecIntTypeFor(unsigned lanes, unsigned esz_bits);
    static IRType vecFloatTypeFor(unsigned lanes, bool fp64);
    static IRType vecBoolTypeFor(unsigned lanes);
    static IRValue splatIntVec(IRType vt, unsigned lanes, unsigned bits, int64_t val);
    static IRValue splatUIntVec(IRType vt, unsigned lanes, unsigned bits, uint64_t val);
    static bool isFullVecType(IRType t);

    /// Returns true if instruction word w writes GPR reg (0..30), via MCDisassembler.
    static bool insnWritesGpr(uint32_t w, unsigned reg);

    std::vector<uint64_t> detectPicJumpTable(
        uint64_t faddr, uint64_t end_addr, uint64_t pc,
        const std::vector<uint64_t> &sorted_leaders,
        const std::map<uint64_t, std::vector<uint64_t>> &preds);

    std::vector<JtVerifyFinding> verifyJumpTablesInFunction(uint64_t faddr);
    uint32_t readInsnResolveVeneer(uint64_t pc) const;

    void liftFunction(uint64_t faddr, IRModule &M, IRFunction *fn);
    void populateModuleHeader(IRModule &M, const std::set<uint64_t> &defined_funcs, bool is_runtime_chunk);
    void buildWrappersAndRuntime(IRModule &M);
    static void runHorizonLoweringPasses(IRModule &M);

    using ChunkCallback = std::function<void(const std::string &, IRModule &, size_t, size_t)>;

    void generateChunkedModulesRange(const std::vector<uint64_t> &funcs,
                                     size_t chunk_limit_bytes,
                                     const std::string &tag_prefix,
                                     bool emit_wrappers,
                                     const ChunkCallback &on_chunk);

    void generateChunkedModules(size_t chunk_limit_bytes, const ChunkCallback &on_chunk);

private:
    // Register-file & AAPCS64 state-sync helpers
    void flushState(IRBuilder &builder, uint32_t gpr_mask, bool include_sp,
                    unsigned vec_count, uint32_t used_gpr_mask);
    void reloadState(IRBuilder &builder, uint32_t gpr_mask, bool include_sp,
                     unsigned vec_count, uint32_t used_gpr_mask);
    IRValue loadGpr(unsigned r, bool is64 = true);
    IRValue loadGprOrSp(unsigned r, bool is64 = true);
    void storeGpr(unsigned r, const IRValue &val, bool is64 = true);
    void storeGprOrSp(unsigned r, const IRValue &val, bool is64 = true);
    IRValue loadVec(unsigned vr, IRType vt);
    void storeVec(unsigned vr, const IRValue &val, bool zero_full = true);
    IRValue emitGuestLoad(IRType ty, const IRValue &addr_i64, uint64_t pc, unsigned align = 1);
    void emitGuestStore(const IRValue &val, const IRValue &addr_i64, uint64_t pc, unsigned align = 1);
    void emitFlagsLogic(const IRValue &res, bool is64);
    void emitFlagsAdd(const IRValue &a, const IRValue &b, const IRValue &cin, const IRValue &res, bool is64);
    IRValue evalCond(unsigned cond);
    IRValue emitShiftReg(const IRValue &val, unsigned stype, unsigned amt, bool is64);
    IRValue emitExtendReg(unsigned rm, unsigned option, unsigned shift);
    void emitBionicPltCall(const std::string &sym);
    void emitCallToTarget(uint64_t target_rva, uint64_t pc = 0);

    // Targeted instruction-category visitor methods (zero raw bit-twiddling)
    bool lift_instruction(IRBuilder &builder, const DecodedAArch64Insn &inst,
                          const FunctionLiftContext &ctx, bool &terminated);
    bool lift_dp_imm(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_branch_sys(IRBuilder &builder, const DecodedAArch64Insn &inst,
                         const FunctionLiftContext &ctx, bool &terminated);
    bool lift_system(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_ldst(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_ldst_atomic(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_ldst_pair(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_ldst_reg(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_ldst_simd(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_dp_reg(IRBuilder &builder, const DecodedAArch64Insn &inst);

    // Scalar FP, AdvSIMD & Crypto visitors (implemented in aarch64_ir_lifter_simd.cpp)
    bool lift_fp_simd(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_fp_scalar(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_crypto_sha1(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_crypto_sha3(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_simd_modimm(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_simd_copy(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_simd_shift_imm(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_simd_logical(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_simd_three_same(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_simd_three_same_sat(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_simd_indexed(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_simd_permute(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_simd_misc2(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_simd_across(IRBuilder &builder, const DecodedAArch64Insn &inst);
    bool lift_simd_tbl(IRBuilder &builder, const DecodedAArch64Insn &inst);
};

} // namespace mali_bionic
