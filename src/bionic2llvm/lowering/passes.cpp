// Scoped AArch64 -> LLVM IR Lowering Pass Implementation

#include "lowering/passes.hpp"

namespace mali_bionic::lifter {

bool AArch64SysBarrierLoweringPass::run(Module& M) {
    if (mode_ == LoweringMode::KernelModuleKo || !M.needs_noalias_md) {
        return false;
    }
    bool changed = false;
    for (auto& fn : M.functions) {
        for (auto& bb : fn->blocks) {
            for (auto& inst : bb->insts) {
                if (inst.dead) continue;
                if ((inst.tag == OpTag::GuestMemLoad || inst.tag == OpTag::GuestMemStore) &&
                    inst.text.find("!noalias") == std::string::npos) {
                    inst.text += ", !alias.scope !4, !noalias !3";
                    changed = true;
                }
            }
        }
    }
    return changed;
}

} // namespace mali_bionic::lifter
