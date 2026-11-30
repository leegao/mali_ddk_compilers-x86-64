#include "lowering/aarch64_opt_passes.h"

#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/PatternMatch.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Transforms/Scalar/DCE.h>

#include <cstdlib>
#include <cstring>
#include <unordered_set>
#include <vector>

namespace mali_bionic {
namespace {

using namespace llvm;
using namespace llvm::PatternMatch;

constexpr int64_t kAotCpuX30Offset = 30 * 8;

bool envFlagEnabled(const char *name) {
    const char *v = std::getenv(name);
    return v && std::strcmp(v, "1") == 0;
}

/// Checks if `V` is the exact two's-complement signed subtraction overflow bit
/// for `R = sub A, B`:
///   icmp slt (and (xor A, B), (xor A, R)), 0
/// (accepting commutative operand orders on `xor` and `and`).

bool matchSpecificICmp(Value *V, ICmpInst::Predicate Expected, Value *&L, Value *&R) {
    auto *IC = dyn_cast<ICmpInst>(V);
    if (!IC || IC->getPredicate() != Expected)
        return false;
    L = IC->getOperand(0);
    R = IC->getOperand(1);
    return true;
}

bool matchCommutativeSpecificICmp(Value *V, ICmpInst::Predicate Expected, Value *A, Value *B) {
    auto *IC = dyn_cast<ICmpInst>(V);
    if (!IC || IC->getPredicate() != Expected)
        return false;
    Value *L = IC->getOperand(0);
    Value *R = IC->getOperand(1);
    return (L == A && R == B) || (L == B && R == A);
}

bool matchSubOverflowFlag(Value *V, Value *A, Value *B, Value *R) {
    Value *AndVal = nullptr;
    CmpPredicate P_ov;
    if (!match(V, m_ICmp(P_ov, m_Value(AndVal), m_Zero())) || P_ov != ICmpInst::ICMP_SLT)
        return false;

    Value *Lhs = nullptr;
    Value *Rhs = nullptr;
    if (!match(AndVal, m_And(m_Value(Lhs), m_Value(Rhs))))
        return false;

    auto isXorPair = [](Value *X, Value *P, Value *Q) {
        return match(X, m_c_Xor(m_Specific(P), m_Specific(Q)));
    };
    auto isNotOf = [](Value *V, Value *Orig) {
        if (match(V, m_Not(m_Specific(Orig))))
            return true;
        auto *CV = dyn_cast<ConstantInt>(V);
        auto *CO = dyn_cast<ConstantInt>(Orig);
        return CV && CO && CV->getValue() == ~CO->getValue();
    };
    // Matches either `A ^ B` or the un-simplified lifter idiom `~(A ^ ~B)` (and
    // `~(A ^ -1)` when `B == 0`), which is algebraically identical to `A ^ B`.
    auto isXorAB = [&](Value *X) {
        if (isXorPair(X, A, B))
            return true;
        Value *Inner = nullptr;
        if (!match(X, m_Not(m_Value(Inner))))
            return false;
        Value *X0 = nullptr, *X1 = nullptr;
        if (!match(Inner, m_Xor(m_Value(X0), m_Value(X1))))
            return false;
        return (X0 == A && isNotOf(X1, B)) || (X1 == A && isNotOf(X0, B));
    };
    return (isXorAB(Lhs) && isXorPair(Rhs, A, R)) ||
           (isXorAB(Rhs) && isXorPair(Lhs, A, R));
}

/// Checks if `V` is the AArch64 `SUBS` negative flag `N = icmp slt (sub A, B), 0`,
/// returning `A`, `B`, and `R = sub A, B`.
bool matchSubNegativeFlag(Value *V, Value *&A, Value *&B, Value *&R) {
    Value *SubVal = nullptr;
    CmpPredicate P_neg;
    if (!match(V, m_ICmp(P_neg, m_Value(SubVal), m_Zero())) || P_neg != ICmpInst::ICMP_SLT)
        return false;
    if (!match(SubVal, m_Sub(m_Value(A), m_Value(B))))
        return false;
    R = SubVal;
    return true;
}

/// Checks if `V` is the AArch64 `SUBS` zero flag `Z` for `(A, B)`:
/// either `icmp eq (sub A, B), 0` or `icmp eq A, B` (after InstCombine).
bool matchSubZeroFlag(Value *V, Value *A, Value *B, Value *R) {
    CmpPredicate P_z;
    if (R && match(V, m_ICmp(P_z, m_Specific(R), m_Zero())) && P_z == ICmpInst::ICMP_EQ)
        return true;
    if (matchCommutativeSpecificICmp(V, ICmpInst::ICMP_EQ, A, B))
        return true;
    return false;
}

/// Checks if `V` is `!Z` for `(A, B)`:
/// `xor Z, true` or `icmp ne (sub A, B), 0` or `icmp ne A, B`.
bool matchSubNotZeroFlag(Value *V, Value *A, Value *B, Value *R) {
    Value *Inner = nullptr;
    if (match(V, m_Not(m_Value(Inner))) && matchSubZeroFlag(Inner, A, B, R))
        return true;
    CmpPredicate P_nz;
    if (R && match(V, m_ICmp(P_nz, m_Specific(R), m_Zero())) && P_nz == ICmpInst::ICMP_NE)
        return true;
    if (matchCommutativeSpecificICmp(V, ICmpInst::ICMP_NE, A, B))
        return true;
    return false;
}

/// Matches `N == V` (GE) or `N != V` (LT) produced by AArch64 `SUBS A, B`,
/// returning the signed predicate (`ICMP_SGE` or `ICMP_SLT`) and `(A, B, R)`.
bool matchSignedGeLt(Value *Cond, ICmpInst::Predicate &OutPred,
                     Value *&A, Value *&B, Value *&R) {
    CmpPredicate P;
    Value *L = nullptr;
    Value *Rv = nullptr;
    if (!match(Cond, m_ICmp(P, m_Value(L), m_Value(Rv))))
        return false;
    if (P != ICmpInst::ICMP_EQ && P != ICmpInst::ICMP_NE)
        return false;

    if (matchSubNegativeFlag(L, A, B, R) && matchSubOverflowFlag(Rv, A, B, R)) {
        OutPred = (P == ICmpInst::ICMP_EQ) ? ICmpInst::ICMP_SGE : ICmpInst::ICMP_SLT;
        return true;
    }
    if (matchSubNegativeFlag(Rv, A, B, R) && matchSubOverflowFlag(L, A, B, R)) {
        OutPred = (P == ICmpInst::ICMP_EQ) ? ICmpInst::ICMP_SGE : ICmpInst::ICMP_SLT;
        return true;
    }
    return false;
}

/// Fuses SSA AArch64 NZCV `SUBS`/`CMP` condition idioms (`GE`, `LT`, `GT`, `LE`,
/// `HI`, `LS`) directly into single native LLVM `icmp` instructions.
class NZCVPredicateFusionPass : public PassInfoMixin<NZCVPredicateFusionPass> {
public:
    explicit NZCVPredicateFusionPass(int &counter) : fused_count_(counter) {}

    PreservedAnalyses run(Function &F, FunctionAnalysisManager &) {
        bool changed = false;
        std::vector<Instruction *> worklist;
        for (BasicBlock &BB : F) {
            for (Instruction &I : BB) {
                if (isa<BinaryOperator>(&I) || isa<ICmpInst>(&I))
                    worklist.push_back(&I);
            }
        }

        for (auto it = worklist.rbegin(); it != worklist.rend(); ++it) {
            Instruction *I = *it;
            if (I->use_empty())
                continue;

            Value *A = nullptr;
            Value *B = nullptr;
            Value *R = nullptr;
            ICmpInst::Predicate NewPred = ICmpInst::BAD_ICMP_PREDICATE;

            // Compound predicates first so GT/LE/HI/LS fold in one step.
            if (auto *BO = dyn_cast<BinaryOperator>(I)) {
                Value *Op0 = BO->getOperand(0);
                Value *Op1 = BO->getOperand(1);
                if (BO->getOpcode() == Instruction::And) {
                    // GT: !Z && (N == V)
                    ICmpInst::Predicate SubP;
                    if (matchSignedGeLt(Op0, SubP, A, B, R) && SubP == ICmpInst::ICMP_SGE &&
                        matchSubNotZeroFlag(Op1, A, B, R)) {
                        NewPred = ICmpInst::ICMP_SGT;
                    } else if (matchSignedGeLt(Op1, SubP, A, B, R) && SubP == ICmpInst::ICMP_SGE &&
                               matchSubNotZeroFlag(Op0, A, B, R)) {
                        NewPred = ICmpInst::ICMP_SGT;
                    } else if (matchSpecificICmp(Op0, ICmpInst::ICMP_UGE, A, B) &&
                               matchSubNotZeroFlag(Op1, A, B, nullptr)) {
                        // HI: C && !Z  =>  icmp ugt A, B
                        NewPred = ICmpInst::ICMP_UGT;
                    } else if (matchSpecificICmp(Op1, ICmpInst::ICMP_UGE, A, B) &&
                               matchSubNotZeroFlag(Op0, A, B, nullptr)) {
                        NewPred = ICmpInst::ICMP_UGT;
                    }
                } else if (BO->getOpcode() == Instruction::Or) {
                    // LE: Z || (N != V)
                    ICmpInst::Predicate SubP;
                    if (matchSignedGeLt(Op0, SubP, A, B, R) && SubP == ICmpInst::ICMP_SLT &&
                        matchSubZeroFlag(Op1, A, B, R)) {
                        NewPred = ICmpInst::ICMP_SLE;
                    } else if (matchSignedGeLt(Op1, SubP, A, B, R) && SubP == ICmpInst::ICMP_SLT &&
                               matchSubZeroFlag(Op0, A, B, R)) {
                        NewPred = ICmpInst::ICMP_SLE;
                    } else if (matchSpecificICmp(Op0, ICmpInst::ICMP_ULT, A, B) &&
                               matchCommutativeSpecificICmp(Op1, ICmpInst::ICMP_EQ, A, B)) {
                        // LS: !C || Z  =>  icmp ule A, B
                        NewPred = ICmpInst::ICMP_ULE;
                    } else if (matchSpecificICmp(Op1, ICmpInst::ICMP_ULT, A, B) &&
                               matchCommutativeSpecificICmp(Op0, ICmpInst::ICMP_EQ, A, B)) {
                        NewPred = ICmpInst::ICMP_ULE;
                    }
                }
            }

            // Simple signed GE / LT: (N == V) or (N != V).
            if (NewPred == ICmpInst::BAD_ICMP_PREDICATE) {
                ICmpInst::Predicate SubP;
                if (matchSignedGeLt(I, SubP, A, B, R)) {
                    NewPred = SubP;
                }
            }

            if (NewPred != ICmpInst::BAD_ICMP_PREDICATE && A && B) {
                IRBuilder<> Builder(I);
                Value *Fused = Builder.CreateICmp(NewPred, A, B, "nzcv.fused");
                I->replaceAllUsesWith(Fused);
                fused_count_++;
                changed = true;
            }
        }

        return changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
    }

private:
    int &fused_count_;
};

/// Returns true if `Ptr` is a byte GEP from `CpuArg` at exact constant offset `TargetOff`.
bool isCpuOffsetPtr(Value *Ptr, const Argument *CpuArg, int64_t TargetOff) {
    if (TargetOff == 0 && Ptr == CpuArg)
        return true;
    auto *GEP = dyn_cast<GetElementPtrInst>(Ptr);
    if (!GEP || GEP->getPointerOperand() != CpuArg || GEP->getNumIndices() != 1)
        return false;
    if (!GEP->getSourceElementType()->isIntegerTy(8))
        return false;
    auto *CI = dyn_cast<ConstantInt>(GEP->getOperand(1));
    return CI && CI->getSExtValue() == TargetOff;
}

/// Checks whether a lifted function is provably leaf-safe with respect to
/// incoming `AOTCPUState::x[30]` (byte offset 240): it never loads from
/// `%cpu + 240` and never passes `%cpu` to any callee or escapes it.
bool isLeafSafeForLinkRegister(const Function &F) {
    if (F.isDeclaration() || F.arg_size() != 1)
        return false;
    const Argument *CpuArg = F.getArg(0);
    if (!CpuArg->getType()->isPointerTy())
        return false;

    for (const User *U : CpuArg->users()) {
        if (const auto *GEP = dyn_cast<GetElementPtrInst>(U)) {
            if (!GEP->getSourceElementType()->isIntegerTy(8) || GEP->getNumIndices() != 1)
                return false;
            const auto *CI = dyn_cast<ConstantInt>(GEP->getOperand(1));
            if (!CI)
                return false;
            const int64_t off = CI->getSExtValue();
            const bool touchesX30 = (off <= kAotCpuX30Offset && off + 8 > kAotCpuX30Offset) ||
                                    (off >= kAotCpuX30Offset && off < kAotCpuX30Offset + 8);
            for (const User *GU : GEP->users()) {
                if (const auto *LI = dyn_cast<LoadInst>(GU)) {
                    (void)LI;
                    if (touchesX30)
                        return false;
                } else if (const auto *SI = dyn_cast<StoreInst>(GU)) {
                    if (SI->getPointerOperand() != GEP)
                        return false;
                } else {
                    // Pointer escapes or is used in an atomic/call/cast.
                    return false;
                }
            }
        } else if (const auto *LI = dyn_cast<LoadInst>(U)) {
            (void)LI;
            // Offset 0 load (X0) does not touch X30.
        } else if (const auto *SI = dyn_cast<StoreInst>(U)) {
            if (SI->getPointerOperand() != CpuArg)
                return false;
        } else {
            // Any call taking %cpu, cast, or escape disqualifies leaf-safety.
            return false;
        }
    }
    return true;
}

/// Elides dead `AOTCPUState::x[30]` (return address) stores immediately before
/// direct calls to leaf-safe lifted functions that never read incoming `X30`.
/// Must remain disabled for kernel modules (`.ko`) to preserve Shadow Call Stack.
class LinkRegisterElisionPass : public PassInfoMixin<LinkRegisterElisionPass> {
public:
    explicit LinkRegisterElisionPass(int &counter) : elided_count_(counter) {}

    PreservedAnalyses run(Module &M, ModuleAnalysisManager &) {
        std::unordered_set<const Function *> leaf_safe;
        for (const Function &F : M) {
            if (isLeafSafeForLinkRegister(F))
                leaf_safe.insert(&F);
        }
        if (leaf_safe.empty())
            return PreservedAnalyses::all();

        bool changed = false;
        std::vector<StoreInst *> to_erase;

        for (Function &F : M) {
            if (F.isDeclaration() || F.arg_size() != 1)
                continue;
            const Argument *CpuArg = F.getArg(0);
            if (!CpuArg->getType()->isPointerTy())
                continue;

            for (BasicBlock &BB : F) {
                StoreInst *pending_x30_store = nullptr;
                for (Instruction &I : BB) {
                    if (auto *SI = dyn_cast<StoreInst>(&I)) {
                        if (isCpuOffsetPtr(SI->getPointerOperand(), CpuArg, kAotCpuX30Offset) &&
                            isa<ConstantInt>(SI->getValueOperand())) {
                            // Overwriting an earlier unread constant store to X30 in the same BB
                            // is also dead; track the latest one for the upcoming call.
                            pending_x30_store = SI;
                            continue;
                        }
                    }

                    if (auto *LI = dyn_cast<LoadInst>(&I)) {
                        if (isCpuOffsetPtr(LI->getPointerOperand(), CpuArg, kAotCpuX30Offset)) {
                            pending_x30_store = nullptr;
                        }
                        continue;
                    }

                    if (auto *CI = dyn_cast<CallInst>(&I)) {
                        const Function *Callee = CI->getCalledFunction();
                        if (pending_x30_store && Callee && leaf_safe.count(Callee)) {
                            // Safe to elide only if X30 is dead after the call (overwritten before
                            // any read in this block, or block immediately returns without reading X30).
                            bool x30_dead_after = false;
                            for (Instruction *Next = CI->getNextNode(); Next; Next = Next->getNextNode()) {
                                if (auto *NSI = dyn_cast<StoreInst>(Next)) {
                                    if (isCpuOffsetPtr(NSI->getPointerOperand(), CpuArg, kAotCpuX30Offset)) {
                                        x30_dead_after = true;
                                        break;
                                    }
                                } else if (auto *NLI = dyn_cast<LoadInst>(Next)) {
                                    if (isCpuOffsetPtr(NLI->getPointerOperand(), CpuArg, kAotCpuX30Offset)) {
                                        x30_dead_after = false;
                                        break;
                                    }
                                } else if (isa<CallInst>(Next)) {
                                    x30_dead_after = false;
                                    break;
                                }
                            }
                            if (x30_dead_after) {
                                to_erase.push_back(pending_x30_store);
                                elided_count_++;
                                changed = true;
                            }
                        }
                        pending_x30_store = nullptr;
                    }
                }
            }
        }

        for (StoreInst *SI : to_erase) {
            SI->eraseFromParent();
        }
        return changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
    }

private:
    int &elided_count_;
};

/// Promotes eligible lifted `void (ptr %cpu)` tail calls immediately followed
/// by `ret void` into `musttail` calls to prevent host stack growth on deep
/// recursive Valhall compiler passes.
class TailCallDevirtualizationPass : public PassInfoMixin<TailCallDevirtualizationPass> {
public:
    explicit TailCallDevirtualizationPass(int &counter) : promoted_count_(counter) {}

    PreservedAnalyses run(Function &F, FunctionAnalysisManager &) {
        if (F.isDeclaration() || F.isVarArg() || !F.getReturnType()->isVoidTy() || F.arg_size() != 1)
            return PreservedAnalyses::all();
        Argument *CpuArg = F.getArg(0);
        if (!CpuArg->getType()->isPointerTy())
            return PreservedAnalyses::all();

        bool changed = false;
        for (BasicBlock &BB : F) {
            auto *RI = dyn_cast<ReturnInst>(BB.getTerminator());
            if (!RI || RI->getReturnValue() != nullptr)
                continue;
            Instruction *Prev = RI->getPrevNode();
            auto *CI = dyn_cast_or_null<CallInst>(Prev);
            if (!CI || CI->isMustTailCall() || CI->isInlineAsm())
                continue;

            Function *Callee = CI->getCalledFunction();
            if (!Callee || Callee->isIntrinsic() || Callee->isVarArg())
                continue;

            FunctionType *FTy = CI->getFunctionType();
            if (!FTy->getReturnType()->isVoidTy() || FTy->getNumParams() != 1)
                continue;
            if (!FTy->getParamType(0)->isPointerTy())
                continue;
            if (CI->getArgOperand(0) != CpuArg)
                continue;
            if (CI->getCallingConv() != F.getCallingConv())
                continue;
            if (CI->hasOperandBundles() || CI->paramHasAttr(0, Attribute::ByVal) ||
                CI->paramHasAttr(0, Attribute::InAlloca) || CI->paramHasAttr(0, Attribute::Preallocated))
                continue;

            CI->setTailCallKind(CallInst::TCK_MustTail);
            promoted_count_++;
            changed = true;
        }

        return changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
    }

private:
    int &promoted_count_;
};

} // namespace

int runAArch64OptimizationPasses(LLVMModuleRef MRef,
                                 const AArch64OptPassConfig &cfg,
                                 AArch64OptPassStats &stats) {
    if (!MRef || envFlagEnabled("MALI_AOT_DISABLE_OPT_PASSES"))
        return 0;

    Module *M = unwrap(MRef);
    const bool run_nzcv = cfg.enable_nzcv_fusion && !envFlagEnabled("MALI_AOT_DISABLE_NZCV_FUSION");
    const bool run_lr = cfg.enable_lr_elision && !envFlagEnabled("MALI_AOT_DISABLE_LR_ELISION");
    const bool run_tail = cfg.enable_tail_call_devirt && !envFlagEnabled("MALI_AOT_DISABLE_TAIL_CALL");

    if (!run_nzcv && !run_lr && !run_tail)
        return 0;

    LoopAnalysisManager LAM;
    FunctionAnalysisManager FAM;
    CGSCCAnalysisManager CGAM;
    ModuleAnalysisManager MAM;

    PassBuilder PB;
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

    ModulePassManager MPM;
    if (run_nzcv || run_tail) {
        FunctionPassManager FPM;
        if (run_nzcv) {
            FPM.addPass(NZCVPredicateFusionPass(stats.nzcv_predicates_fused));
            FPM.addPass(DCEPass());
        }
        if (run_tail) {
            FPM.addPass(TailCallDevirtualizationPass(stats.tail_calls_promoted));
        }
        MPM.addPass(createModuleToFunctionPassAdaptor(std::move(FPM)));
    }
    if (run_lr) {
        MPM.addPass(LinkRegisterElisionPass(stats.link_register_stores_elided));
    }

    MPM.run(*M, MAM);

    std::string verify_err;
    raw_string_ostream os(verify_err);
    if (verifyModule(*M, &os)) {
        std::fprintf(stderr, "[AArch64OptPasses] Module verification failed:\n%s\n", os.str().c_str());
        return 1;
    }
    return 0;
}

} // namespace mali_bionic
