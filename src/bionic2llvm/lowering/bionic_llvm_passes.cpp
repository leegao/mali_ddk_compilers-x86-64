#include "lowering/bionic_llvm_passes.hpp"
#include "lifting/lifter_plugin.hpp"
#include "../../mali_kbase_abi/aot_cpu_state.h"
#include "lowering/aarch64_opt_passes.hpp"
#include "driver/diagnostic_sink.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <llvm-c/Error.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/PassManager.h>
#include <llvm/Passes/PassBuilder.h>
#include <numeric>

namespace mali_bionic {

namespace {

llvm::FunctionCallee getOrCreateFunction(llvm::Module &M,
                                         llvm::StringRef name,
                                         llvm::Type *retTy,
                                         llvm::ArrayRef<llvm::Type *> paramTys,
                                         bool isVarArg = false) {
    auto *fnTy = llvm::FunctionType::get(retTy, paramTys, isVarArg);
    return M.getOrInsertFunction(name, fnTy);
}

} // namespace

static bool runArm64BionicIdiosyncrasyLoweringImpl(llvm::Module &M_obj, PassStats &stats) {
    llvm::Module *M = &M_obj;
    llvm::LLVMContext &C = M->getContext();
    llvm::Type *i1Ty = llvm::Type::getInt1Ty(C);
    llvm::Type *i8Ty = llvm::Type::getInt8Ty(C);
    llvm::Type *i64Ty = llvm::Type::getInt64Ty(C);
    llvm::Type *ptrTy = llvm::PointerType::get(C, 0);
    llvm::Type *voidTy = llvm::Type::getVoidTy(C);

    llvm::IRBuilder<> B(C);

    for (llvm::Function &fn : *M) {
        for (llvm::BasicBlock &bb : fn) {
            for (auto it = bb.begin(), end = bb.end(); it != end;) {
                llvm::Instruction &inst = *it++;
                auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
                if (!call) continue;
                llvm::Value *callee = call->getCalledOperand();
                if (!callee || !callee->hasName()) continue;
                llvm::StringRef name = callee->getName();

                if (name == "llvm.mali.arm64.hint") {
                    call->eraseFromParent();
                    stats.pac_bti_stripped++;
                } else if (name == "llvm.mali.arm64.retaa") {
                    call->eraseFromParent();
                    stats.retaa_lowered++;
                } else if (name == "llvm.mali.arm64.mrs") {
                    B.SetInsertPoint(call);
                    llvm::Value *cpuArg = call->getArgOperand(0);
                    auto *sysArg = llvm::cast<llvm::ConstantInt>(call->getArgOperand(1));
                    uint64_t sysreg = sysArg->getZExtValue();
                    llvm::Value *repl = nullptr;
                    if (sysreg == 0xde82ULL || sysreg == 0xde83ULL) {
                        llvm::Value *off = llvm::ConstantInt::get(i64Ty, offsetof(AOTCPUState, tpidr_el0));
                        llvm::Value *p = B.CreateGEP(i8Ty, cpuArg, off, "tpidr_ptr");
                        repl = B.CreateLoad(i64Ty, p, "tpidr_el0_val");
                    } else if (sysreg == 0xd807ULL) {
                        repl = llvm::ConstantInt::get(i64Ty, 4);
                    } else {
                        repl = llvm::ConstantInt::get(i64Ty, 0);
                    }
                    call->replaceAllUsesWith(repl);
                    call->eraseFromParent();
                    stats.sysreg_lowered++;
                } else if (name == "llvm.mali.arm64.dc_zva") {
                    B.SetInsertPoint(call);
                    llvm::Value *addr = call->getArgOperand(0);
                    llvm::Value *aligned = B.CreateAnd(addr, llvm::ConstantInt::get(i64Ty, ~63ULL), "dczva_align");
                    llvm::Value *ptr = B.CreateIntToPtr(aligned, ptrTy, "dczva_ptr");
                    auto memsetFn = getOrCreateFunction(*M, "llvm.memset.p0.i64", voidTy, {ptrTy, i8Ty, i64Ty, i1Ty});
                    B.CreateCall(memsetFn, {ptr, llvm::ConstantInt::get(i8Ty, 0), llvm::ConstantInt::get(i64Ty, 64), llvm::ConstantInt::get(i1Ty, 0)});
                    call->eraseFromParent();
                    stats.dc_zva_lowered++;
                } else if (name == "llvm.mali.bionic.tlsdesc") {
                    B.SetInsertPoint(call);
                    llvm::Value *gotSlot = call->getArgOperand(0);
                    llvm::Value *slotPlus8 = B.CreateAdd(gotSlot, llvm::ConstantInt::get(i64Ty, 8), "tlsdesc_addend_addr");
                    llvm::Value *addendPtr = B.CreateIntToPtr(slotPlus8, ptrTy, "tlsdesc_addend_ptr");
                    llvm::Value *offsetVal = B.CreateLoad(i64Ty, addendPtr, "tlsdesc_off");
                    call->replaceAllUsesWith(offsetVal);
                    call->eraseFromParent();
                    stats.tlsdesc_lowered++;
                }
            }
        }
    }
    return true;
}


static bool runBionicToGlibcLibcLoweringImpl(llvm::Module &M_obj, PassStats &stats, AArch64LifterPlugin *plugin) {
    llvm::Module *M = &M_obj;
    llvm::LLVMContext &C = M->getContext();
    llvm::Type *i1Ty = llvm::Type::getInt1Ty(C);
    llvm::Type *i8Ty = llvm::Type::getInt8Ty(C);
    llvm::Type *i32Ty = llvm::Type::getInt32Ty(C);
    llvm::Type *i64Ty = llvm::Type::getInt64Ty(C);
    llvm::Type *ptrTy = llvm::PointerType::get(C, 0);
    llvm::Type *voidTy = llvm::Type::getVoidTy(C);

    llvm::IRBuilder<> B(C);

    auto loadReg64 = [&](llvm::Value *cpu, unsigned idx) -> llvm::Value * {
        llvm::Value *off = llvm::ConstantInt::get(i64Ty, offsetof(AOTCPUState, x) + static_cast<uint64_t>(idx) * sizeof(uint64_t));
        llvm::Value *p = B.CreateGEP(i8Ty, cpu, off);
        return B.CreateLoad(i64Ty, p);
    };
    auto storeReg64 = [&](llvm::Value *cpu, unsigned idx, llvm::Value *val) {
        llvm::Value *off = llvm::ConstantInt::get(i64Ty, offsetof(AOTCPUState, x) + static_cast<uint64_t>(idx) * sizeof(uint64_t));
        llvm::Value *p = B.CreateGEP(i8Ty, cpu, off);
        B.CreateStore(val, p);
    };

    for (llvm::Function &fn : *M) {
        for (llvm::BasicBlock &bb : fn) {
            for (auto it = bb.begin(), end = bb.end(); it != end;) {
                llvm::Instruction &inst = *it++;
                auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
                if (!call) continue;
                llvm::Value *callee = call->getCalledOperand();
                if (!callee || !callee->hasName()) continue;
                llvm::StringRef name = callee->getName();

                const llvm::StringRef p_direct = "llvm.bionic2llvm.direct_host.";
                if (name.starts_with(p_direct)) {
                    std::string host_sym = name.drop_front(p_direct.size()).str();
                    B.SetInsertPoint(call);
                    llvm::Value *cpu = call->getArgOperand(0);

                    auto call6_i64 = [&](const char *sym_name, int nargs, bool is_vararg) {
                        std::vector<llvm::Type *> ptys(static_cast<size_t>(nargs), i64Ty);
                        auto fn_ref = getOrCreateFunction(*M, sym_name, i64Ty, ptys, is_vararg);
                        std::vector<llvm::Value *> args;
                        args.reserve(static_cast<size_t>(nargs));
                        for (int a = 0; a < nargs; ++a) args.push_back(loadReg64(cpu, static_cast<unsigned>(a)));
                        llvm::Value *res = B.CreateCall(fn_ref, args);
                        storeReg64(cpu, 0, res);
                    };

                    bool lowered_by_plugin = false;
                    if (plugin) {
                        auto pres = plugin->tryLowerForeignPltCall(B, *M, host_sym, cpu);
                        lowered_by_plugin = pres.handled;
                    }
                    if (!lowered_by_plugin) {
                        if (host_sym == "open") {
                            llvm::Value *x0 = B.CreateIntToPtr(loadReg64(cpu, 0), ptrTy);
                            llvm::Value *x1 = B.CreateTrunc(loadReg64(cpu, 1), i32Ty);
                            llvm::Value *x2 = B.CreateTrunc(loadReg64(cpu, 2), i32Ty);
                            auto fn_ref = getOrCreateFunction(*M, "open", i32Ty, {ptrTy, i32Ty}, true);
                            llvm::Value *res = B.CreateCall(fn_ref, {x0, x1, x2});
                            storeReg64(cpu, 0, B.CreateSExt(res, i64Ty));
                        } else if (host_sym == "openat") {
                            llvm::Value *x0 = B.CreateTrunc(loadReg64(cpu, 0), i32Ty);
                            llvm::Value *x1 = B.CreateIntToPtr(loadReg64(cpu, 1), ptrTy);
                            llvm::Value *x2 = B.CreateTrunc(loadReg64(cpu, 2), i32Ty);
                            llvm::Value *x3 = B.CreateTrunc(loadReg64(cpu, 3), i32Ty);
                            auto fn_ref = getOrCreateFunction(*M, "openat", i32Ty, {i32Ty, ptrTy, i32Ty}, true);
                            llvm::Value *res = B.CreateCall(fn_ref, {x0, x1, x2, x3});
                            storeReg64(cpu, 0, B.CreateSExt(res, i64Ty));
                        } else if (host_sym == "close") {
                            llvm::Value *x0 = B.CreateTrunc(loadReg64(cpu, 0), i32Ty);
                            auto fn_ref = getOrCreateFunction(*M, "close", i32Ty, {i32Ty});
                            llvm::Value *res = B.CreateCall(fn_ref, {x0});
                            storeReg64(cpu, 0, B.CreateSExt(res, i64Ty));
                        } else if (host_sym == "ioctl") {
                            llvm::Value *x0 = B.CreateTrunc(loadReg64(cpu, 0), i32Ty);
                            llvm::Value *x1 = loadReg64(cpu, 1);
                            llvm::Value *x2 = B.CreateIntToPtr(loadReg64(cpu, 2), ptrTy);
                            auto fn_ref = getOrCreateFunction(*M, "ioctl", i32Ty, {i32Ty, i64Ty}, true);
                            llvm::Value *res = B.CreateCall(fn_ref, {x0, x1, x2});
                            storeReg64(cpu, 0, B.CreateSExt(res, i64Ty));
                        } else if (host_sym == "mmap") {
                            auto fn_ref = getOrCreateFunction(*M, "mmap", ptrTy, {ptrTy, i64Ty, i32Ty, i32Ty, i32Ty, i64Ty});
                            llvm::Value *res = B.CreateCall(fn_ref, {
                                B.CreateIntToPtr(loadReg64(cpu, 0), ptrTy),
                                loadReg64(cpu, 1),
                                B.CreateTrunc(loadReg64(cpu, 2), i32Ty),
                                B.CreateTrunc(loadReg64(cpu, 3), i32Ty),
                                B.CreateTrunc(loadReg64(cpu, 4), i32Ty),
                                loadReg64(cpu, 5),
                            });
                            storeReg64(cpu, 0, B.CreatePtrToInt(res, i64Ty));
                        } else if (host_sym == "munmap") {
                            auto fn_ref = getOrCreateFunction(*M, "munmap", i32Ty, {ptrTy, i64Ty});
                            llvm::Value *res = B.CreateCall(fn_ref, {
                                B.CreateIntToPtr(loadReg64(cpu, 0), ptrTy),
                                loadReg64(cpu, 1),
                            });
                            storeReg64(cpu, 0, B.CreateSExt(res, i64Ty));
                        } else if (host_sym == "poll") {
                            auto fn_ref = getOrCreateFunction(*M, "poll", i32Ty, {ptrTy, i64Ty, i32Ty});
                            llvm::Value *res = B.CreateCall(fn_ref, {
                                B.CreateIntToPtr(loadReg64(cpu, 0), ptrTy),
                                loadReg64(cpu, 1),
                                B.CreateTrunc(loadReg64(cpu, 2), i32Ty),
                            });
                            storeReg64(cpu, 0, B.CreateSExt(res, i64Ty));
                        } else if (host_sym == "read") {
                            auto fn_ref = getOrCreateFunction(*M, "read", i64Ty, {i32Ty, ptrTy, i64Ty});
                            llvm::Value *res = B.CreateCall(fn_ref, {
                                B.CreateTrunc(loadReg64(cpu, 0), i32Ty),
                                B.CreateIntToPtr(loadReg64(cpu, 1), ptrTy),
                                loadReg64(cpu, 2),
                            });
                            storeReg64(cpu, 0, res);
                        } else {
                            call6_i64(host_sym.c_str(), 6, false);
                        }
                    }
                    call->eraseFromParent();
                    stats.kbase_uapi_lowered++;
                    stats.bionic_plt_lowered++;
                    continue;
                }

                const llvm::StringRef p64 = "llvm.mali.bionic.plt64.";
                if (name.starts_with(p64)) {
                    llvm::StringRef sym = name.drop_front(p64.size());
                    B.SetInsertPoint(call);
                    llvm::Value *cpu = call->getArgOperand(0);

                    if (sym == "memcpy" || sym == "__memcpy_chk") {
                        llvm::Value *x0 = loadReg64(cpu, 0);
                        llvm::Value *dst = B.CreateIntToPtr(x0, ptrTy);
                        llvm::Value *src = B.CreateIntToPtr(loadReg64(cpu, 1), ptrTy);
                        auto fnIntr = getOrCreateFunction(*M, "llvm.memcpy.p0.p0.i64", voidTy, {ptrTy, ptrTy, i64Ty, i1Ty});
                        B.CreateCall(fnIntr, {dst, src, loadReg64(cpu, 2), llvm::ConstantInt::get(i1Ty, 0)});
                        storeReg64(cpu, 0, x0);
                    } else if (sym == "memmove" || sym == "__memmove_chk") {
                        llvm::Value *x0 = loadReg64(cpu, 0);
                        llvm::Value *dst = B.CreateIntToPtr(x0, ptrTy);
                        llvm::Value *src = B.CreateIntToPtr(loadReg64(cpu, 1), ptrTy);
                        auto fnIntr = getOrCreateFunction(*M, "llvm.memmove.p0.p0.i64", voidTy, {ptrTy, ptrTy, i64Ty, i1Ty});
                        B.CreateCall(fnIntr, {dst, src, loadReg64(cpu, 2), llvm::ConstantInt::get(i1Ty, 0)});
                        storeReg64(cpu, 0, x0);
                    } else if (sym == "memset" || sym == "__memset_chk") {
                        llvm::Value *x0 = loadReg64(cpu, 0);
                        llvm::Value *dst = B.CreateIntToPtr(x0, ptrTy);
                        llvm::Value *val8 = B.CreateTrunc(loadReg64(cpu, 1), i8Ty);
                        auto fnIntr = getOrCreateFunction(*M, "llvm.memset.p0.i64", voidTy, {ptrTy, i8Ty, i64Ty, i1Ty});
                        B.CreateCall(fnIntr, {dst, val8, loadReg64(cpu, 2), llvm::ConstantInt::get(i1Ty, 0)});
                        storeReg64(cpu, 0, x0);
                    } else if (sym == "malloc" || sym == "_Znwm" || sym == "_ZnwmRKSt9nothrow_t" ||
                               sym == "_Znam" || sym == "_ZnamRKSt9nothrow_t") {
                        auto fnAlloc = getOrCreateFunction(*M, "__mali_guest_malloc", ptrTy, {i64Ty});
                        llvm::Value *resPtr = B.CreateCall(fnAlloc, {loadReg64(cpu, 0)});
                        storeReg64(cpu, 0, B.CreatePtrToInt(resPtr, i64Ty));
                    } else if (sym == "_ZnwmSt11align_val_t" || sym == "_ZnamSt11align_val_t") {
                        auto fnAlloc = getOrCreateFunction(*M, "__mali_guest_aligned_alloc", ptrTy, {i64Ty, i64Ty});
                        llvm::Value *resPtr = B.CreateCall(fnAlloc, {loadReg64(cpu, 0), loadReg64(cpu, 1)});
                        storeReg64(cpu, 0, B.CreatePtrToInt(resPtr, i64Ty));
                    } else if (sym == "calloc") {
                        auto fnAlloc = getOrCreateFunction(*M, "__mali_guest_calloc", ptrTy, {i64Ty, i64Ty});
                        llvm::Value *resPtr = B.CreateCall(fnAlloc, {loadReg64(cpu, 0), loadReg64(cpu, 1)});
                        storeReg64(cpu, 0, B.CreatePtrToInt(resPtr, i64Ty));
                    } else if (sym == "realloc") {
                        llvm::Value *p0 = B.CreateIntToPtr(loadReg64(cpu, 0), ptrTy);
                        auto fnAlloc = getOrCreateFunction(*M, "__mali_guest_realloc", ptrTy, {ptrTy, i64Ty});
                        llvm::Value *resPtr = B.CreateCall(fnAlloc, {p0, loadReg64(cpu, 1)});
                        storeReg64(cpu, 0, B.CreatePtrToInt(resPtr, i64Ty));
                    } else if (sym == "free" || sym == "_ZdlPv" || sym == "_ZdlPvm" ||
                               sym == "_ZdaPv" || sym == "_ZdaPvm" ||
                               sym == "_ZdlPvSt11align_val_t" || sym == "_ZdlPvmSt11align_val_t" ||
                               sym == "_ZdaPvSt11align_val_t" || sym == "_ZdaPvmSt11align_val_t") {
                        auto fnFree = getOrCreateFunction(*M, "__mali_guest_free", voidTy, {i64Ty});
                        B.CreateCall(fnFree, {loadReg64(cpu, 0)});
                    } else if (sym == "strlen" || sym == "__strlen_chk") {
                        llvm::Value *ptr = B.CreateIntToPtr(loadReg64(cpu, 0), ptrTy);
                        auto strlenFn = getOrCreateFunction(*M, "strlen", i64Ty, {ptrTy});
                        llvm::Value *res = B.CreateCall(strlenFn, {ptr});
                        storeReg64(cpu, 0, res);
                    } else if (sym == "__cxa_guard_acquire") {
                        auto fnGuard = getOrCreateFunction(*M, "__mali_cxa_guard_acquire", i64Ty, {i64Ty});
                        llvm::Value *res = B.CreateCall(fnGuard, {loadReg64(cpu, 0)});
                        storeReg64(cpu, 0, res);
                    } else if (sym == "__cxa_guard_release") {
                        auto fnGuard = getOrCreateFunction(*M, "__mali_cxa_guard_release", voidTy, {i64Ty});
                        B.CreateCall(fnGuard, {loadReg64(cpu, 0)});
                        storeReg64(cpu, 0, llvm::ConstantInt::get(i64Ty, 0));
                    } else if (sym == "__cxa_guard_abort") {
                        storeReg64(cpu, 0, llvm::ConstantInt::get(i64Ty, 0));
                    } else {
                        auto stubFn = getOrCreateFunction(*M, "__mali_unhandled_plt_stub", i64Ty, {ptrTy});
                        llvm::Value *res = B.CreateCall(stubFn, {cpu});
                        storeReg64(cpu, 0, res);
                        stats.external_stubs_lowered++;
                    }
                    call->eraseFromParent();
                    stats.bionic_plt_lowered++;
                }
            }
        }
    }
    return true;
}

namespace {

/// Native LLVM 21 NewPM PassInfoMixin wrapper for ARM64 Bionic idiosyncrasy lowering.
class Arm64BionicIdiosyncrasyLoweringPass
    : public llvm::PassInfoMixin<Arm64BionicIdiosyncrasyLoweringPass> {
public:
    explicit Arm64BionicIdiosyncrasyLoweringPass(PassStats &stats) : stats_(stats) {}
    llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &) {
        runArm64BionicIdiosyncrasyLoweringImpl(M, stats_);
        return llvm::PreservedAnalyses::none();
    }
private:
    PassStats &stats_;
};

/// Native LLVM 21 NewPM PassInfoMixin wrapper for Bionic PLT64 -> glibc/host lowering.
class BionicToGlibcLibcLoweringPass
    : public llvm::PassInfoMixin<BionicToGlibcLibcLoweringPass> {
public:
    BionicToGlibcLibcLoweringPass(PassStats &stats, AArch64LifterPlugin *plugin)
        : stats_(stats), plugin_(plugin) {}
    llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &) {
        runBionicToGlibcLibcLoweringImpl(M, stats_, plugin_);
        return llvm::PreservedAnalyses::none();
    }
private:
    PassStats &stats_;
    AArch64LifterPlugin *plugin_;
};

/// Native LLVM 21 NewPM PassInfoMixin pass upgrading alignment on guest stack
/// loads and stores derived from `%reg_sp` (`inttoptr(add(load(%reg_sp), imm))`).
class GuestStackAlignmentNewPMPass
    : public llvm::PassInfoMixin<GuestStackAlignmentNewPMPass> {
public:
    explicit GuestStackAlignmentNewPMPass(int &upgraded_count) : upgraded_(upgraded_count) {}

    llvm::PreservedAnalyses run(llvm::Function &F, llvm::FunctionAnalysisManager &) {
        if (F.isDeclaration()) return llvm::PreservedAnalyses::all();
        llvm::AllocaInst *sp_alloca = nullptr;
        for (llvm::Instruction &I : F.getEntryBlock()) {
            if (auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
                if (AI->getName() == "reg_sp") {
                    sp_alloca = AI;
                    break;
                }
            }
        }
        if (!sp_alloca) return llvm::PreservedAnalyses::all();

        auto provenSpAlign = [&](llvm::Value *ptr_val) -> uint64_t {
            auto *ITP = llvm::dyn_cast<llvm::IntToPtrInst>(ptr_val);
            if (!ITP) return 0;
            llvm::Value *addr = ITP->getOperand(0);
            int64_t off = 0;
            if (auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(addr)) {
                if (BO->getOpcode() == llvm::Instruction::Add) {
                    if (auto *CI = llvm::dyn_cast<llvm::ConstantInt>(BO->getOperand(1))) {
                        off = CI->getSExtValue();
                        addr = BO->getOperand(0);
                    }
                }
            }
            auto *LI = llvm::dyn_cast<llvm::LoadInst>(addr);
            if (!LI || LI->getPointerOperand() != sp_alloca) return 0;
            uint64_t uoff = static_cast<uint64_t>(off);
            if (uoff == 0) return 16;
            uint64_t lsb = uoff & (~uoff + 1ULL);
            return std::min<uint64_t>(16, lsb);
        };

        bool changed = false;
        for (llvm::BasicBlock &BB : F) {
            for (llvm::Instruction &I : BB) {
                if (auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
                    uint64_t a = provenSpAlign(LI->getPointerOperand());
                    if (a > LI->getAlign().value()) {
                        LI->setAlignment(llvm::Align(a));
                        ++upgraded_;
                        changed = true;
                    }
                } else if (auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
                    uint64_t a = provenSpAlign(SI->getPointerOperand());
                    if (a > SI->getAlign().value()) {
                        SI->setAlignment(llvm::Align(a));
                        ++upgraded_;
                        changed = true;
                    }
                }
            }
        }
        return changed ? llvm::PreservedAnalyses::allInSet<llvm::CFGAnalyses>()
                       : llvm::PreservedAnalyses::all();
    }

private:
    int &upgraded_;
};

} // namespace

void runArm64BionicIdiosyncrasyLoweringPass(llvm::Module &M, PassStats &stats) {
    llvm::ModuleAnalysisManager MAM;
    llvm::PassBuilder PB;
    PB.registerModuleAnalyses(MAM);
    llvm::ModulePassManager MPM;
    MPM.addPass(Arm64BionicIdiosyncrasyLoweringPass(stats));
    MPM.run(M, MAM);
}

void runBionicToGlibcLibcLoweringPass(
    llvm::Module &M,
    PassStats &stats,
    AArch64LifterPlugin *plugin) {
    llvm::ModuleAnalysisManager MAM;
    llvm::PassBuilder PB;
    PB.registerModuleAnalyses(MAM);
    llvm::ModulePassManager MPM;
    MPM.addPass(BionicToGlibcLibcLoweringPass(stats, plugin));
    MPM.run(M, MAM);
}

int runGuestStackAlignmentNewPMPass(llvm::Module &M) {
    int upgraded = 0;
    llvm::LoopAnalysisManager LAM;
    llvm::FunctionAnalysisManager FAM;
    llvm::CGSCCAnalysisManager CGAM;
    llvm::ModuleAnalysisManager MAM;
    llvm::PassBuilder PB;
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
    llvm::ModulePassManager MPM;
    llvm::FunctionPassManager FPM;
    FPM.addPass(GuestStackAlignmentNewPMPass(upgraded));
    MPM.addPass(llvm::createModuleToFunctionPassAdaptor(std::move(FPM)));
    MPM.run(M, MAM);
    return upgraded;
}


int runLoweringAndCodegenOnModule(
    llvm::Module &M_ref_cpp,
    const char *outPath,
    bool emitLlvm,
    bool runO2,
    const char *optIrOut,
    bool quiet,
    bool fastJitMode,
    const std::unordered_set<std::string> *externalLeafSafeFuncs,
    AArch64LifterPlugin *plugin) {
    LLVMModuleRef M = llvm::wrap(&M_ref_cpp);
    char *errMsg = nullptr;
    PassStats stats{};
    int sp_align_upgraded = 0;
    {
        llvm::Module *M_cpp = &M_ref_cpp;
        llvm::LoopAnalysisManager LAM;
        llvm::FunctionAnalysisManager FAM;
        llvm::CGSCCAnalysisManager CGAM;
        llvm::ModuleAnalysisManager MAM;
        llvm::PassBuilder PB;
        PB.registerModuleAnalyses(MAM);
        PB.registerCGSCCAnalyses(CGAM);
        PB.registerFunctionAnalyses(FAM);
        PB.registerLoopAnalyses(LAM);
        PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
        llvm::ModulePassManager MPM;
        llvm::FunctionPassManager FPM;
        FPM.addPass(GuestStackAlignmentNewPMPass(sp_align_upgraded));
        MPM.addPass(llvm::createModuleToFunctionPassAdaptor(std::move(FPM)));
        MPM.addPass(Arm64BionicIdiosyncrasyLoweringPass(stats));
        MPM.addPass(BionicToGlibcLibcLoweringPass(stats, plugin));
        MPM.run(*M_cpp, MAM);
    }

    if (!quiet) {
        std::printf("[LLVM Passes] Arm64BionicIdiosyncrasyLoweringPass:\n");
        std::printf("  PAC/BTI hints stripped : %d\n", stats.pac_bti_stripped);
        std::printf("  RETAA lowered          : %d\n", stats.retaa_lowered);
        std::printf("  MRS sysregs lowered    : %d\n", stats.sysreg_lowered);
        std::printf("  DC ZVA lowered         : %d\n", stats.dc_zva_lowered);
        std::printf("  TLSDESC lowered        : %d\n", stats.tlsdesc_lowered);
        std::printf("[LLVM Passes] BionicToGlibcLibcLoweringPass:\n");
        std::printf("  Bionic PLT64 calls     : %d (External/Vendor stubs: %d, /dev/mali0 kbase UAPI: %d)\n",
                    stats.bionic_plt_lowered, stats.external_stubs_lowered, stats.kbase_uapi_lowered);
    }

    auto &diag = mali_bionic::lifter::defaultStderrSink();
    if (LLVMVerifyModule(M, LLVMReturnStatusAction, &errMsg) != 0) {
        mali_bionic::lifter::emitDiagf(
            diag, mali_bionic::lifter::DiagLevel::Error, "bionic_llvm_passes",
            "Module Verification Failed after lowering passes:\n%s", errMsg ? errMsg : "");
        if (errMsg) LLVMDisposeMessage(errMsg);
        return 1;
    }
    if (errMsg) {
        LLVMDisposeMessage(errMsg);
        errMsg = nullptr;
    }

    const char *triple = "x86_64-pc-linux-gnu";
    LLVMTargetRef target = nullptr;
    if (LLVMGetTargetFromTriple(triple, &target, &errMsg) != 0) {
        mali_bionic::lifter::emitDiagf(
            diag, mali_bionic::lifter::DiagLevel::Error, "bionic_llvm_passes",
            "Target error: %s", errMsg ? errMsg : "");
        if (errMsg) LLVMDisposeMessage(errMsg);
        return 1;
    }
    const LifterConfig env_cfg = LifterConfig::fromEnvironment();
    bool full_o2 = env_cfg.full_o2;
    bool jit_o1 = env_cfg.jit_o1;
    LLVMCodeGenOptLevel cg_lvl = (fastJitMode && !jit_o1)
                                     ? LLVMCodeGenLevelNone
                                     : (full_o2 ? LLVMCodeGenLevelAggressive : LLVMCodeGenLevelLess);
    LLVMTargetMachineRef tm = LLVMCreateTargetMachine(
        target, triple, "x86-64-v3", "", cg_lvl, LLVMRelocPIC, LLVMCodeModelDefault);

    if (runO2) {
        AArch64OptPassStats optStats{};
        LLVMPassBuilderOptionsRef opts = LLVMCreatePassBuilderOptions();

        if (!fastJitMode) {
            LLVMErrorRef pre_err = LLVMRunPasses(M, "function(sroa,mem2reg)", tm, opts);
            if (pre_err) {
                char *emsg = LLVMGetErrorMessage(pre_err);
                mali_bionic::lifter::emitDiagf(
                    diag, mali_bionic::lifter::DiagLevel::Error, "bionic_llvm_passes",
                    "LLVMRunPasses(function(sroa,mem2reg)) failed: %s", emsg);
                LLVMDisposeErrorMessage(emsg);
                LLVMDisposePassBuilderOptions(opts);
                LLVMDisposeTargetMachine(tm);
                return 1;
            }
            AArch64OptPassConfig nzcvCfg{};
            nzcvCfg.enable_nzcv_fusion = true;
            nzcvCfg.enable_lr_elision = false;
            nzcvCfg.enable_tail_call_devirt = false;
            if (runAArch64OptimizationPasses(M_ref_cpp, nzcvCfg, optStats) != 0) {
                LLVMDisposePassBuilderOptions(opts);
                LLVMDisposeTargetMachine(tm);
                return 1;
            }
        }

        const char *pass_pipeline = (fastJitMode && !jit_o1)
                                        ? "sroa,dce"
                                        : (full_o2 ? "default<O2>" : "default<O1>");
        LLVMErrorRef err = LLVMRunPasses(M, pass_pipeline, tm, opts);
        if (err) {
            char *emsg = LLVMGetErrorMessage(err);
            mali_bionic::lifter::emitDiagf(
                diag, mali_bionic::lifter::DiagLevel::Error, "bionic_llvm_passes",
                "LLVMRunPasses(%s) failed: %s", pass_pipeline, emsg);
            LLVMDisposeErrorMessage(emsg);
            LLVMDisposePassBuilderOptions(opts);
            LLVMDisposeTargetMachine(tm);
            return 1;
        }
        LLVMDisposePassBuilderOptions(opts);
        if (!quiet) {
            std::printf("[LLVM Passes] Offloaded SROA, mem2reg, InstCombine, GVN, SimplifyCFG, ADCE, DSE via LLVMRunPasses(%s)\n",
                        pass_pipeline);
        }
        if (!fastJitMode) {
            AArch64OptPassConfig postCfg{};
            postCfg.enable_nzcv_fusion = false;
            postCfg.enable_lr_elision = true;
            postCfg.enable_tail_call_devirt = true;
            postCfg.external_leaf_safe_funcs = externalLeafSafeFuncs;
            if (runAArch64OptimizationPasses(M_ref_cpp, postCfg, optStats) != 0) {
                LLVMDisposeTargetMachine(tm);
                return 1;
            }
            if (!quiet) {
                std::printf("[LLVM Passes] AArch64OptPasses: NZCV fused=%d, LR stores elided=%d, musttail promoted=%d\n",
                            optStats.nzcv_predicates_fused,
                            optStats.link_register_stores_elided,
                            optStats.tail_calls_promoted);
            }
        }
    }

    if (optIrOut) {
        if (LLVMPrintModuleToFile(M, optIrOut, &errMsg) != 0) {
            mali_bionic::lifter::emitDiagf(
                diag, mali_bionic::lifter::DiagLevel::Error, "bionic_llvm_passes",
                "PrintModule error: %s", errMsg ? errMsg : "");
            if (errMsg) LLVMDisposeMessage(errMsg);
            LLVMDisposeTargetMachine(tm);
            return 1;
        }
        if (!quiet) std::printf("[LLVM Passes] Emitted optimized LLVM IR to %s\n", optIrOut);
    }

    if (emitLlvm) {
        if (LLVMPrintModuleToFile(M, outPath, &errMsg) != 0) {
            mali_bionic::lifter::emitDiagf(
                diag, mali_bionic::lifter::DiagLevel::Error, "bionic_llvm_passes",
                "PrintModule error: %s", errMsg ? errMsg : "");
            if (errMsg) LLVMDisposeMessage(errMsg);
            LLVMDisposeTargetMachine(tm);
            return 1;
        }
        if (!quiet) std::printf("[LLVM Passes] Emitted lowered LLVM IR to %s\n", outPath);
    } else {
        if (LLVMTargetMachineEmitToFile(tm, M, const_cast<char *>(outPath), LLVMObjectFile, &errMsg) != 0) {
            mali_bionic::lifter::emitDiagf(
                diag, mali_bionic::lifter::DiagLevel::Error, "bionic_llvm_passes",
                "EmitToFile error: %s", errMsg ? errMsg : "");
            if (errMsg) LLVMDisposeMessage(errMsg);
            LLVMDisposeTargetMachine(tm);
            return 1;
        }
        if (!quiet) std::printf("[LLVM Passes] Emitted native x86-64 object file to %s\n", outPath);
    }

    LLVMDisposeTargetMachine(tm);
    return 0;
}

} // namespace mali_bionic
