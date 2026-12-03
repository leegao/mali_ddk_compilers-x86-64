#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <map>
#include <vector>

#include "aarch64/abi_aapcs64.hpp"
#include "lifting/aarch64_mc_decoder.hpp"
#include "lifting/foreign_function_registry.hpp"
#include "lifting/lifter_config.hpp"
#include "ir/lifted_ir.hpp"
#include "llvm/IR/IRBuilder.h"

namespace mali_bionic {

/// Typed emission handle passed to AArch64LifterPlugin hooks so plugins emit
/// SSA LLVM IR through the core lifter's IRBuilder and register file without
/// touching private lifter fields or writing raw IR text lines.
struct LifterEmitContext {
    using IRValue = mali_bionic::lifter::Value;
    using IRType = mali_bionic::lifter::TypeKind;
    using IRBuilder = mali_bionic::lifter::IRBuilder;
    using IRFunction = mali_bionic::lifter::Function;
    using IRBasicBlock = mali_bionic::lifter::BasicBlock;

    IRBuilder *builder = nullptr;
    IRFunction *fn = nullptr;
    const LifterConfig *cfg = nullptr;
    const ForeignFunctionRegistry *foreign_reg = nullptr;

    uint64_t faddr = 0;
    uint64_t end_addr = 0;
    uint64_t b_stop = 0;
    uint32_t used_gpr_mask = 0;
    bool cur_uses_vec = false;
    bool instrument_calls = true;
    const std::map<uint64_t, std::vector<uint64_t>> *jtables = nullptr;
    const std::set<uint64_t> *valid_pcs = nullptr;

    std::function<IRValue(unsigned, bool)> load_gpr;
    std::function<IRValue(unsigned, bool)> load_gpr_or_sp;
    std::function<void(unsigned, const IRValue &, bool)> store_gpr;
    std::function<void(unsigned, const IRValue &, bool)> store_gpr_or_sp;
    std::function<void(uint32_t, bool, unsigned)> flush_state;
    std::function<void(uint32_t, bool, unsigned)> reload_state;
    std::function<std::string(uint64_t)> bb_label_for_pc;
};

/// Extension interface decoupling target-environment lifting policies (userspace
/// Bionic `.so` vs Linux kernel `.ko`) from the shared AArch64 ISA lifting core.
///
/// Default implementations preserve the standard userspace `.so` behavior; a
/// concrete plugin (such as `KoLifterPlugin`) overrides only the hooks where
/// its target environment legitimately differs.
class ELF64LoaderAndCallGraphPass;

class AArch64LifterPlugin {
public:
    virtual ~AArch64LifterPlugin() = default;

    // Optional domain metadata hooks queried by the generic AOT/JIT drivers
    // through LifterPluginRegistry without including concrete plugin headers.
    virtual bool domainIncludeDispatchTableRoots() const { return true; }
    virtual std::vector<std::string> domainExtraSeedSymbols() const { return {}; }
    virtual std::string domainCtxMallocProbeSymbol() const { return {}; }
    virtual std::map<std::string, std::string> domainPltOverrides() const { return {}; }

    // Optional domain-specific entry point discovery (e.g. Vulkan HMI/dispatch tables).
    virtual void discoverDomainEntries(ELF64LoaderAndCallGraphPass& /*loader*/) const {}

    /// LLVM IR return type of lifted functions (`Void` for `.so`, `Int64` for `.ko`).
    virtual mali_bionic::lifter::TypeKind functionReturnType() const {
        return mali_bionic::lifter::TypeKind::Void;
    }

    /// Whether the `%c` CPU state pointer may carry `noalias` (`true` for `.so`,
    /// `false` for `.ko` because kernel stack/heap/globals live inside `LiftedKbaseCPU`).
    virtual bool cpuParamNoAlias() const { return true; }

    /// When true, every instruction PC in a function is treated as a basic-block
    /// leader so indirect branches can dispatch to arbitrary PCs.
    virtual bool forceFullIndirectDispatch() const { return false; }

    /// Formats the basic-block label for guest address `pc`.
    virtual std::string formatBlockLabel(uint64_t pc) const {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "bb_%08llx", static_cast<unsigned long long>(pc));
        return buf;
    }

    /// Returns true if the plugin emits its own function-entry/exit/BB tracing
    /// hooks (e.g. `KoLifterPlugin`'s `lifted_ko_trace_*`) so the core lifter
    /// should not emit default `aot_so_trace_*` calls when `instrument_calls`
    /// is enabled.
    virtual bool handlesCallInstrumentation() const { return false; }

    /// Returns the GPR mask to reload from `%c` on function entry.
    virtual uint32_t entryReloadGprMask() const {
        return mali_bionic::lifter::abi::kTailCallFlushGprMask;
    }

    /// Invoked once at the end of the function entry block before branching to the
    /// first guest basic block (e.g. for function-entry tracing hooks).
    virtual void onFunctionEntry(LifterEmitContext &ctx, uint64_t faddr, const std::string &fn_name) {
        (void)ctx;
        (void)faddr;
        (void)fn_name;
    }

    /// Invoked at the start of each guest basic block before lifting its instructions.
    virtual void onBasicBlockStart(LifterEmitContext &ctx, uint64_t b_start) {
        (void)ctx;
        (void)b_start;
    }

    /// Pre-instruction hook invoked before the core AArch64 visitor.
    /// Returns true if the plugin completely lifted `inst` (e.g. relocated `ADRP`
    /// or `ADD_LO12`, kernel `MRS`, or `BRK`). Sets `terminated = true` if the
    /// plugin emitted a block terminator.
    virtual bool tryLiftInstruction(LifterEmitContext &ctx, const DecodedAArch64Insn &inst, bool &terminated) {
        (void)ctx;
        (void)inst;
        (void)terminated;
        return false;
    }

    /// Invoked immediately after an instruction is decoded/lifted (e.g. per-BB insn counters).
    virtual void onInstructionLifted(LifterEmitContext &ctx, const DecodedAArch64Insn &inst) {
        (void)ctx;
        (void)inst;
    }

    /// Invoked immediately before emitting a block terminator (branch, switch, or return)
    /// so plugins can flush per-BB counters or state.
    virtual void onBeforeBlockTerminator(LifterEmitContext &ctx) {
        (void)ctx;
    }

    /// Overrides lowering of direct calls (`BL`) and out-of-function tail calls (`B`).
    /// Returns true if handled by the plugin.
    virtual bool tryEmitCall(LifterEmitContext &ctx, const DecodedAArch64Insn &inst, bool is_tail_call) {
        (void)ctx;
        (void)inst;
        (void)is_tail_call;
        return false;
    }

    /// Overrides lowering of indirect calls (`BLR`). Returns true if handled.
    virtual bool tryEmitIndirectCall(LifterEmitContext &ctx, const DecodedAArch64Insn &inst) {
        (void)ctx;
        (void)inst;
        return false;
    }

    /// Overrides lowering of indirect branches (`BR`). Returns true if handled.
    virtual bool tryEmitIndirectBranch(LifterEmitContext &ctx, const DecodedAArch64Insn &inst, bool &terminated) {
        (void)ctx;
        (void)inst;
        (void)terminated;
        return false;
    }

    /// Result of plugin-driven foreign PLT/host call lowering.
    struct ForeignCallLoweringResult {
        bool handled = false;
        llvm::Value *return_val = nullptr;
    };

    /// Optional hook invoked by `runBionicToGlibcLibcLoweringPass` for target-specific
    /// `@llvm.bionic2llvm.direct_host.<host_sym>(ptr %cpu)` intrinsics (e.g. Mali kbase
    /// UAPI/backend calls). When `handled == true`, the plugin has emitted the host call
    /// and stored any return value into `AOTCPUState::x[0]`.
    virtual ForeignCallLoweringResult tryLowerForeignPltCall(
        llvm::IRBuilder<> &irb,
        llvm::Module &mod,
        llvm::StringRef host_sym,
        llvm::Value *cpu_ptr) {
        (void)irb;
        (void)mod;
        (void)host_sym;
        (void)cpu_ptr;
        return {};
    }

    /// Optional hook invoked when lifting an ARMv8 `ISB` instruction after emitting
    /// `fence acq_rel` (e.g. for JIT code-cache synchronization).
    virtual void onIsb(LifterEmitContext &ctx, const DecodedAArch64Insn &inst) {
        (void)ctx;
        (void)inst;
    }

    /// Overrides emission of the `exit_ret` epilogue block. Returns true if handled.
    virtual bool tryEmitFunctionExit(LifterEmitContext &ctx, uint64_t faddr, uint64_t end_addr) {
        (void)ctx;
        (void)faddr;
        (void)end_addr;
        return false;
    }
};

} // namespace mali_bionic
