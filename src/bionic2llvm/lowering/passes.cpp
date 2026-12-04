// Scoped AArch64 -> LLVM IR Lowering Pass Implementation
#include "lowering/passes.hpp"

#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"

namespace mali_bionic::lifter {

bool AArch64SysBarrierLoweringPass::run(Module& M) {
    if (mode_ == LoweringMode::KernelModuleKo || !M.needs_noalias_md) {
        return false;
    }
    bool changed = false;
    for (auto& fn : M.functions) {
        if (!fn->llvm_fn) continue;
        for (llvm::BasicBlock& bb : *fn->llvm_fn) {
            for (llvm::Instruction& inst : bb) {
                if ((llvm::isa<llvm::LoadInst>(&inst) || llvm::isa<llvm::StoreInst>(&inst)) &&
                    !inst.getMetadata(llvm::LLVMContext::MD_alias_scope)) {
                    M.attach_guest_alias_md(&inst);
                    changed = true;
                }
            }
        }
    }
    return changed;
}

} // namespace mali_bionic::lifter
