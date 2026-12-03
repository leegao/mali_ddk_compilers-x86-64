// Unified LLVM 21 IR-parse, optimization, and object-emission pipeline with RAII
// handle management shared across AOT, JIT, and kernel-module (.ko) lowering.
#pragma once

#include "driver/diagnostic_sink.hpp"
#include "lifting/lifter_plugin.hpp"

#include <string>
#include <string_view>
#include <unordered_set>

namespace mali_bionic::lifter {

enum class LoweringMode {
    UserspaceBionicSo,
    KernelModuleKo,
    BitcodeOnly,
};

struct LoweringOptions {
    LoweringMode mode = LoweringMode::UserspaceBionicSo;
    std::string target_triple = "x86_64-pc-linux-gnu";
    std::string cpu_arch = "x86-64-v3";
    std::string opt_pipeline = "default<O2>";
    bool verify_module = false;
    bool run_o2 = true;
    bool fast_jit = false;
    bool emit_llvm = false;
    bool emit_bitcode = false;
    std::string out_bc_path;
    std::string dump_opt_ll_path;
    bool capture_optimized_ll = false;
    const std::unordered_set<std::string>* external_leaf_safe = nullptr;
    AArch64LifterPlugin* plugin = nullptr;
};

struct LoweringResult {
    bool ok = false;
    std::string error;
    std::string optimized_ll;
};

// Thread-safe one-time initialization of X86 and AArch64 LLVM target backends.
void ensureLlvmTargetsInitialized();

// Parses textual LLVM IR into a fresh RAII LLVMContext/LLVMModule, executes the
// configured UserspaceBionicSo, KernelModuleKo, or BitcodeOnly pipeline, and
// disposes all LLVM C-API resources deterministically on every exit path.
LoweringResult lowerIrTextToOutput(std::string_view ir_text,
                                   std::string_view module_name,
                                   const std::string& out_path,
                                   const LoweringOptions& opts,
                                   DiagnosticSink& diag = defaultStderrSink());

// Reads an on-disk `.ll` (textual IR) or `.bc` (LLVM bitcode) file into a fresh
// RAII LLVMContext/LLVMModule and runs the configured lowering pipeline.
LoweringResult lowerIrFileToOutput(const std::string& in_path,
                                   const std::string& out_path,
                                   const LoweringOptions& opts,
                                   DiagnosticSink& diag = defaultStderrSink());

} // namespace mali_bionic::lifter
