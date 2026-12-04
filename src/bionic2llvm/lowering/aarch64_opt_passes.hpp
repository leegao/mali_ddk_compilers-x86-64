#pragma once

#include <string>
#include <unordered_set>

namespace llvm {
class Module;
} // namespace llvm

namespace mali_bionic {

/// Aggregate transformation counters reported by the idiomatic LLVM 21
/// AArch64 optimization passes in `aarch64_opt_passes.cpp`.
struct AArch64OptPassStats {
    int nzcv_predicates_fused = 0;
    int link_register_stores_elided = 0;
    int tail_calls_promoted = 0;
};

/// Configuration flags controlling which idiomatic LLVM 21 AArch64
/// optimization passes execute on a lowered module.
struct AArch64OptPassConfig {
    bool enable_nzcv_fusion = true;
    bool enable_lr_elision = true;
    bool enable_tail_call_devirt = true;
    /// Optional whole-program set of external lifted function symbol names
    /// (e.g. `aot_sub_00123456`) proven leaf-safe across chunk boundaries.
    const std::unordered_set<std::string> *external_leaf_safe_funcs = nullptr;
    const std::unordered_set<std::string> *external_musttail_safe_funcs = nullptr;
};

/// Runs the idiomatic LLVM 21 C++ AArch64 optimization passes
/// (`NZCVPredicateFusionPass`, `LinkRegisterElisionPass`,
/// `TailCallDevirtualizationPass`) on an SSA-promoted `LLVMModuleRef`.
///
/// Returns 0 on success, non-zero if module verification fails.
int runAArch64OptimizationPasses(llvm::Module &M,
                                 const AArch64OptPassConfig &cfg,
                                 AArch64OptPassStats &stats);

} // namespace mali_bionic
