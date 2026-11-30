#pragma once

#include <llvm-c/Core.h>

#include "lifting/lifter_config.h"

namespace mali_bionic {

/// Lowers ARM64 Bionic intrinsic markers (@llvm.mali.arm64.hint, retaa, mrs,
/// dc_zva, and @llvm.mali.bionic.tlsdesc) into host-compatible LLVM IR.
void runArm64BionicIdiosyncrasyLoweringPass(LLVMModuleRef M, PassStats &stats);

/// Rewrites @llvm.mali.bionic.plt64.<sym> calls into LLVM intrinsics, guest heap
/// allocator calls, glibc calls, or opaque unhandled-PLT stubs.
void runBionicToGlibcLibcLoweringPass(LLVMModuleRef M, PassStats &stats);

/// Runs Bionic lowering passes, verifies the module, optionally executes the LLVM
/// optimization pipeline, and emits either textual LLVM IR or an x86-64 ELF object.
int runLoweringAndCodegenOnModule(LLVMModuleRef M,
                                  const char *outPath,
                                  bool emitLlvm,
                                  bool runO2,
                                  const char *optIrOut = nullptr,
                                  bool quiet = false,
                                  bool fastJitMode = false);

} // namespace mali_bionic
