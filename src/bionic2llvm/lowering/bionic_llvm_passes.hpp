#pragma once

#include <string>
#include <unordered_set>

#include <llvm-c/Core.h>

#include "lifting/lifter_config.hpp"

namespace mali_bionic {

class AArch64LifterPlugin;

/// Lowers ARM64 Bionic intrinsic markers (@llvm.mali.arm64.hint, retaa, mrs,
/// dc_zva, and @llvm.mali.bionic.tlsdesc) into host-compatible LLVM IR.
void runArm64BionicIdiosyncrasyLoweringPass(LLVMModuleRef M, PassStats &stats);

/// Rewrites @llvm.mali.bionic.plt64.<sym> and @llvm.bionic2llvm.direct_host.<sym>
/// calls into LLVM intrinsics, guest heap allocator calls, glibc/POSIX calls, or
/// plugin-provided target-specific host calls.
void runBionicToGlibcLibcLoweringPass(
    LLVMModuleRef M,
    PassStats &stats,
    AArch64LifterPlugin *plugin = nullptr);

/// Runs Bionic lowering passes, verifies the module, optionally executes the LLVM
/// optimization pipeline, and emits either textual LLVM IR or an x86-64 ELF object.
int runLoweringAndCodegenOnModule(
    LLVMModuleRef M,
    const char *outPath,
    bool emitLlvm,
    bool runO2,
    const char *optIrOut = nullptr,
    bool quiet = false,
    bool fastJitMode = false,
    const std::unordered_set<std::string> *externalLeafSafeFuncs = nullptr,
    AArch64LifterPlugin *plugin = nullptr);

/// Runs the native LLVM 21 NewPM `GuestStackAlignmentNewPMPass` directly on an
/// `LLVMModuleRef`, upgrading proven guest-stack loads/stores (`%reg_sp + imm`)
/// via `llvm::LoadInst::setAlignment` / `llvm::StoreInst::setAlignment`.
/// Returns the number of instructions whose alignment was upgraded.
int runGuestStackAlignmentNewPMPass(LLVMModuleRef M);

} // namespace mali_bionic

