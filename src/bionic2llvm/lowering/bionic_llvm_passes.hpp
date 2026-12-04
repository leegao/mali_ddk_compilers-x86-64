#pragma once

#include <string>
#include <unordered_set>

#include "lifting/lifter_config.hpp"

namespace llvm {
class Module;
} // namespace llvm

namespace mali_bionic {

class AArch64LifterPlugin;

/// Lowers ARM64 Bionic intrinsic markers (@llvm.mali.arm64.hint, retaa, mrs,
/// dc_zva, and @llvm.mali.bionic.tlsdesc) into host-compatible LLVM IR.
void runArm64BionicIdiosyncrasyLoweringPass(llvm::Module &M, PassStats &stats);

/// Rewrites @llvm.mali.bionic.plt64.<sym> and @llvm.bionic2llvm.direct_host.<sym>
/// calls into LLVM intrinsics, guest heap allocator calls, glibc/POSIX calls, or
/// plugin-provided target-specific host calls.
void runBionicToGlibcLibcLoweringPass(
    llvm::Module &M,
    PassStats &stats,
    AArch64LifterPlugin *plugin = nullptr);

/// Runs Bionic lowering passes, verifies the module, optionally executes the LLVM
/// optimization pipeline, and emits either textual LLVM IR or an x86-64 ELF object.
int runLoweringAndCodegenOnModule(
    llvm::Module &M,
    const char *outPath,
    bool emitLlvm,
    bool runO2,
    const char *optIrOut = nullptr,
    bool quiet = false,
    bool fastJitMode = false,
    const std::unordered_set<std::string> *externalLeafSafeFuncs = nullptr,
    AArch64LifterPlugin *plugin = nullptr);

/// Runs the native LLVM 21 NewPM `GuestStackAlignmentNewPMPass` directly on an
/// `llvm::Module`, upgrading proven guest-stack loads/stores (`%reg_sp + imm`)
/// via `llvm::LoadInst::setAlignment` / `llvm::StoreInst::setAlignment`.
/// Returns the number of instructions whose alignment was upgraded.
int runGuestStackAlignmentNewPMPass(llvm::Module &M);

} // namespace mali_bionic
