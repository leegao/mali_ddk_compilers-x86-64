// Scoped AArch64 -> LLVM IR Lowering Passes Header
//
// Declares the active lowering passes invoked after AArch64ToLLVMIRLiftingPass:
//   - AArch64SysBarrierLoweringPass (passes.cpp): ARMv8 MRS/MSR/DMB/DSB/ISB/DC ZVA
//     and guest memory alias metadata lowering.
//   - GuestStackAndAlignmentPass (lowering/pass_guest_stack_alignment.cpp):
//     guest stack-pointer alignment annotations.
#pragma once

#include "ir/lifted_ir.hpp"

namespace mali_bionic::lifter {


enum class LoweringMode {
    UserspaceBionicSo = 0,
    KernelModuleKo = 1,
    RawBinary = 2,
};

// Lowers ARMv8 system register accesses, barriers, traps, and guest memory alias metadata.
class AArch64SysBarrierLoweringPass final : public ModulePass, public PassInfoMixin<AArch64SysBarrierLoweringPass> {
public:
    explicit AArch64SysBarrierLoweringPass(LoweringMode mode = LoweringMode::UserspaceBionicSo)
        : mode_(mode) {}
    static const char* static_name() { return "aarch64-sys-barrier-lowering-pass"; }
    const char* pass_name() const override { return "aarch64-sys-barrier-lowering-pass"; }
    bool run(Module& M) override;
private:
    LoweringMode mode_;
};

// Annotates guest stack-relative loads and stores with alignment metadata.
class GuestStackAndAlignmentPass final : public ModulePass, public PassInfoMixin<GuestStackAndAlignmentPass> {
public:
    explicit GuestStackAndAlignmentPass(bool enabled = true) : enabled_(enabled) {}
    static const char* static_name() { return "guest-stack-alignment-pass"; }
    const char* pass_name() const override { return "guest-stack-alignment-pass"; }
    bool run(Module& M) override;
private:
    bool enabled_;
};

} // namespace mali_bionic::lifter

namespace ultrs {
namespace passes = ::mali_bionic::lifter;
} // namespace ultrs
