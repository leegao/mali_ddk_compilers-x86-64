// Unified AOT/JIT lifting and lowering session.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "driver/diagnostic_sink.hpp"
#include "ir/lifted_ir.hpp"
#include "lifting/elf_callgraph.hpp"
#include "lifting/lifter_config.hpp"
#include "lifting/lifter_plugin.hpp"

namespace llvm {
class Module;
} // namespace llvm

namespace mali_bionic::lifter {

// Single source of truth for lifting AArch64 functions into lowered LLVM IR
// shared by both the AOT chunk compiler and the runtime dlopen JIT API.
class LiftingSession {
public:
    LiftingSession(LifterConfig cfg,
                   AArch64LifterPlugin* plugin = nullptr,
                   DiagnosticSink& diag = defaultStderrSink());

    const LifterConfig& config() const { return cfg_; }
    AArch64LifterPlugin* plugin() const { return plugin_; }
    DiagnosticSink& diagnostics() const { return diag_; }

    // Lifts func_rvas from a loaded guest ELF into a lifted IR Module, emits
    // module headers, and runs the canonical pre-serialization lifter passes
    // (including pass_guest_stack_alignment).
    std::unique_ptr<Module> liftFunctionsToModule(
        const ELF64LoaderAndCallGraphPass& loader,
        const std::vector<uint64_t>& func_rvas,
        const std::set<uint64_t>& visible_func_set,
        const std::map<std::string, size_t>& plt_index_map,
        const std::string& module_name,
        bool instrument_calls,
        int* out_total_instructions = nullptr,
        bool retain_llvm_body = false) const;

    // Runs the canonical LLVM NewPM lowering and x86-64 object codegen
    // pipeline on an llvm::Module (forward-declared to keep this header LLVM-free).
    int lowerAndEmitModule(llvm::Module& llvm_module,
                           const char* out_path,
                           bool emit_llvm,
                           bool run_o2,
                           const char* dump_opt_ll_path = nullptr,
                           bool fast_jit = false,
                           bool emit_bitcode = false,
                           const std::unordered_set<std::string>* external_leaf_safe = nullptr) const;

    // Feature-flagged direct in-memory lowering path (Phase H5): lowers a lifted
    // Module directly from an in-memory buffer into LLVM 21 NewPM passes and
    // x86-64 codegen without writing or re-reading an intermediate `.ll` file.
    int lowerInMemoryModule(Module& lifted_mod,
                            const char* out_path,
                            bool emit_llvm,
                            bool run_o2,
                            const char* dump_opt_ll_path = nullptr,
                            bool fast_jit = false,
                            bool emit_bitcode = false,
                            const std::unordered_set<std::string>* external_leaf_safe = nullptr) const;

    // Number of in-memory lowerings completed via the zero-serialization live
    // llvm::Module fast path (process-wide monotonic counter for observability/tests).
    static uint64_t directModuleLoweringsCount();

private:
    LifterConfig cfg_;
    AArch64LifterPlugin* plugin_;
    DiagnosticSink& diag_;
};

} // namespace mali_bionic::lifter
