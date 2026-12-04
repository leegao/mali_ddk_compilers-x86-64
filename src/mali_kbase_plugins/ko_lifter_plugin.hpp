#pragma once

#include <cstdint>
#include <map>
#include <ostream>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "mali_kbase_plugins/elf_ko_loader.hpp"
#include "lifting/foreign_function_registry.hpp"
#include "lifting/lifter_plugin.hpp"

namespace mali_bionic {

/// Interns function-name C strings emitted as LLVM IR private constant globals
/// for `@lifted_ko_trace_fn_enter` / `@lifted_ko_trace_fn_exit`.
class KoStringPool {
public:
    std::string intern(const std::string &s);
    void appendGlobalDefs(std::vector<std::string> &global_defs) const;
    void emitGlobals(std::ostream &os) const;

private:
    std::map<std::string, std::string> pool_;
    std::vector<std::pair<std::string, std::string>> ordered_;
};

/// Diagnostic counters collected by `KoLifterPlugin` across lifted functions
/// to aid verification and debugging (printed when `BIONIC2LLVM_KO_VERBOSE=1`).
struct KoLiftStats {
    uint64_t adrp_rodata_relocs = 0;
    uint64_t adrp_global_relocs = 0;
    uint64_t add_lo12_relocs = 0;
    uint64_t mrs_kernel_sysregs = 0;
    uint64_t direct_callee_calls = 0;
    uint64_t foreign_shim_calls = 0;
    uint64_t indirect_blr_calls = 0;
    uint64_t indirect_br_switches = 0;
    uint64_t brk_traps = 0;
};

/// Builds a `ForeignFunctionRegistry` populated with Linux kernel shim IDs
/// (`LiftedKernelShimId` from `emulator/lifted_kbase_cpu.h`) and direct lifted
/// intra-module callees present in `loader`.
ForeignFunctionRegistry buildLinuxKernelForeignRegistry(
    const ELF64KoLoaderPass &loader,
    const std::set<std::string> &direct_callees);

/// Kernel-module lifting plugin plugged into `AArch64ToLLVMIRLiftingPass`.
/// Handles `.ko` ET_REL relocations (`ADRP`, `ADD_ABS_LO12_NC`, `CALL26`/`JUMP26`),
/// kernel `MRS` system registers (`SP_EL0`, `DAIF`, `TTBR0_EL1`, `TTBR1_EL1`),
/// `LiftedKbaseCPU` instruction/call counters, call-frame tracing, and `int64_t`
/// sign-extended `w0` return ABI — all using typed `IRBuilder` calls with zero
/// raw IR string building.
class KoLifterPlugin final : public AArch64LifterPlugin {
public:
    KoLifterPlugin(const ELF64KoLoaderPass &loader,
                   KoStringPool &str_pool,
                   bool full_indirect_dispatch,
                   bool count_insns,
                   bool instrument_calls);

    const KoLiftStats &stats() const { return stats_; }

    mali_bionic::lifter::TypeKind functionReturnType() const override {
        return mali_bionic::lifter::TypeKind::Int64;
    }

    bool cpuParamNoAlias() const override { return false; }

    bool forceFullIndirectDispatch() const override { return full_indirect_dispatch_; }

    bool handlesCallInstrumentation() const override { return true; }

    std::string formatBlockLabel(uint64_t pc) const override;

    uint32_t entryReloadGprMask() const override { return 0x7FFFFFFFU; }

    void onFunctionEntry(LifterEmitContext &ctx, uint64_t faddr, const std::string &fn_name) override;
    void onBasicBlockStart(LifterEmitContext &ctx, uint64_t b_start) override;
    bool tryLiftInstruction(LifterEmitContext &ctx, const DecodedAArch64Insn &inst, bool &terminated) override;
    void onInstructionLifted(LifterEmitContext &ctx, const DecodedAArch64Insn &inst) override;
    void onBeforeBlockTerminator(LifterEmitContext &ctx) override;
    bool tryEmitCall(LifterEmitContext &ctx, const DecodedAArch64Insn &inst, bool is_tail_call) override;
    bool tryEmitIndirectCall(LifterEmitContext &ctx, const DecodedAArch64Insn &inst) override;
    bool tryEmitIndirectBranch(LifterEmitContext &ctx, const DecodedAArch64Insn &inst, bool &terminated) override;
    bool tryEmitFunctionExit(LifterEmitContext &ctx, uint64_t faddr, uint64_t end_addr) override;

private:
    void flushPendingInsnCount(LifterEmitContext &ctx);
    void emitAddCpuI64At(LifterEmitContext &ctx, int64_t byte_off, int64_t delta);
    mali_bionic::lifter::Value emitLoadCpuI64At(LifterEmitContext &ctx, int64_t byte_off, const char *hint);

    const ELF64KoLoaderPass &loader_;
    KoStringPool &str_pool_;
    bool full_indirect_dispatch_ = false;
    bool count_insns_ = true;
    bool instrument_calls_ = true;
    bool verbose_ = false;

    int64_t bb_pending_insns_ = 0;
    std::string cur_fn_str_sym_;
    KoLiftStats stats_;
};

} // namespace mali_bionic
