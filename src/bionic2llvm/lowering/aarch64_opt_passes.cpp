#include "lowering/aarch64_opt_passes.hpp"
#include "driver/diagnostic_sink.hpp"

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

#include <cstring>
#include <unordered_set>
#include <vector>

#include "lifting/lifter_config.hpp"
#include "../../mali_kbase_abi/aot_cpu_state.h"

namespace mali_bionic {
namespace {

using namespace llvm;
using namespace llvm::PatternMatch;

constexpr int64_t kAotCpuX30Offset = static_cast<int64_t>(offsetof(AOTCPUState, x) + 30 * sizeof(uint64_t));

// Environment toggles are centralized in LifterConfig::fromEnvironment().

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
bool isCpuOffsetPtr(const Value *Ptr, const Argument *CpuArg, int64_t TargetOff) {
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

bool isTraceHookCallee(const Function *Callee) {
    if (!Callee)
        return false;
    StringRef Name = Callee->getName();
    return Name == "aot_so_trace_fn_enter" || Name == "aot_so_trace_fn_exit";
}

/// Returns true when a load from `%cpu + 240` is strictly dead: its only use is
/// storing into a local `alloca` (typically `%reg_x30` in pre-mem2reg lifted IR)
/// that is never loaded or escaped anywhere in the function.
bool isDeadX30EntryLoad(const LoadInst *LI) {
    if (LI->use_empty())
        return true;
    for (const User *LU : LI->users()) {
        const auto *SI = dyn_cast<StoreInst>(LU);
        if (!SI || SI->getValueOperand() != LI)
            return false;
        const auto *AI = dyn_cast<AllocaInst>(SI->getPointerOperand());
        if (!AI)
            return false;
        for (const User *AU : AI->users()) {
            const auto *ASI = dyn_cast<StoreInst>(AU);
            if (!ASI || ASI->getPointerOperand() != AI)
                return false;
        }
    }
    return true;
}

/// Checks whether a lifted function is provably leaf-safe with respect to
/// incoming `AOTCPUState::x[30]` (byte offset 240): it never meaningfully reads
/// `%cpu + 240` (ignoring dead pre-mem2reg entry loads into an unread `%reg_x30`
/// alloca) and never passes `%cpu` to any non-trace callee or escapes it.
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
                    if (touchesX30 && !isDeadX30EntryLoad(LI))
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
        } else if (const auto *Call = dyn_cast<CallInst>(U)) {
            if (!isTraceHookCallee(Call->getCalledFunction()))
                return false;
        } else {
            // Any non-trace call taking %cpu, cast, or escape disqualifies leaf-safety.
            return false;
        }
    }
    return true;
}

/// Returns true if `SI` stores a known constant into `%cpu + 240` either directly
/// (`store i64 C, ptr (%cpu + 240)`) or via a pre-mem2reg `%reg_x30` alloca flush
/// (`store i64 C, ptr %reg_x30` -> `%v = load i64, ptr %reg_x30` -> `store i64 %v, ptr (%cpu + 240)`).
bool isConstantX30FlushStore(const StoreInst *SI, const Argument *CpuArg) {
    if (!isCpuOffsetPtr(SI->getPointerOperand(), CpuArg, kAotCpuX30Offset))
        return false;
    if (isa<ConstantInt>(SI->getValueOperand()))
        return true;
    const auto *LI = dyn_cast<LoadInst>(SI->getValueOperand());
    if (!LI)
        return false;
    const auto *AI = dyn_cast<AllocaInst>(LI->getPointerOperand());
    if (!AI)
        return false;
    // Scan backwards in the same basic block for the most recent store to AI.
    for (const Instruction *Prev = LI->getPrevNode(); Prev; Prev = Prev->getPrevNode()) {
        if (const auto *PSI = dyn_cast<StoreInst>(Prev)) {
            if (PSI->getPointerOperand() == AI)
                return isa<ConstantInt>(PSI->getValueOperand());
        } else if (isa<CallInst>(Prev)) {
            return false;
        }
    }
    return false;
}

/// Checks if `AOTCPUState::x[30]` is provably dead starting at `Start` within `BB`
/// (either overwritten before any read, or reaches `ret void` without reading X30,
/// following at most one unconditional branch such as `br label %exit_ret`).
bool isX30DeadFrom(Instruction *Start, const Argument *CpuArg, int depth = 0) {
    for (Instruction *Cur = Start; Cur; Cur = Cur->getNextNode()) {
        if (auto *NSI = dyn_cast<StoreInst>(Cur)) {
            if (isCpuOffsetPtr(NSI->getPointerOperand(), CpuArg, kAotCpuX30Offset))
                return true;
        } else if (auto *NLI = dyn_cast<LoadInst>(Cur)) {
            if (isCpuOffsetPtr(NLI->getPointerOperand(), CpuArg, kAotCpuX30Offset))
                return false;
        } else if (auto *NCI = dyn_cast<CallInst>(Cur)) {
            if (isTraceHookCallee(NCI->getCalledFunction()))
                continue;
            return false;
        } else if (isa<ReturnInst>(Cur)) {
            return true;
        } else if (auto *BI = dyn_cast<BranchInst>(Cur)) {
            if (BI->isUnconditional() && depth < 1) {
                BasicBlock *Succ = BI->getSuccessor(0);
                if (Succ && !Succ->empty())
                    return isX30DeadFrom(&Succ->front(), CpuArg, depth + 1);
            }
            return false;
        }
    }
    return false;
}

/// Elides dead `AOTCPUState::x[30]` (return address) stores immediately before
/// direct calls to leaf-safe lifted functions that never read incoming `X30`.
/// Must remain disabled for kernel modules (`.ko`) to preserve Shadow Call Stack.
class LinkRegisterElisionPass : public PassInfoMixin<LinkRegisterElisionPass> {
public:
    explicit LinkRegisterElisionPass(
        int &counter,
        const std::unordered_set<std::string> *external_leaf_safe = nullptr)
        : elided_count_(counter), external_leaf_safe_(external_leaf_safe) {}

    PreservedAnalyses run(Module &M, ModuleAnalysisManager &) {
        std::unordered_set<const Function *> leaf_safe;
        for (const Function &F : M) {
            if (isLeafSafeForLinkRegister(F)) {
                leaf_safe.insert(&F);
            } else if (F.isDeclaration() && external_leaf_safe_ &&
                       external_leaf_safe_->count(F.getName().str()) != 0) {
                leaf_safe.insert(&F);
            }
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
                        if (isConstantX30FlushStore(SI, CpuArg)) {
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
                        if (isTraceHookCallee(Callee))
                            continue;
                        if (pending_x30_store && Callee && leaf_safe.count(Callee)) {
                            if (isX30DeadFrom(CI->getNextNode(), CpuArg, 0)) {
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
    const std::unordered_set<std::string> *external_leaf_safe_ = nullptr;
};

/// Promotes eligible lifted `void (ptr %cpu)` tail calls immediately followed
/// by `ret void` into `musttail` calls to prevent host stack growth on deep
/// recursive Valhall compiler passes.
class TailCallDevirtualizationPass : public PassInfoMixin<TailCallDevirtualizationPass> {
public:
    explicit TailCallDevirtualizationPass(int &counter,
                                          const std::unordered_set<std::string> *external_musttail_safe = nullptr)
        : promoted_count_(counter), external_musttail_safe_(external_musttail_safe) {}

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
            if (Callee->isDeclaration() && external_musttail_safe_ && !external_musttail_safe_->empty() &&
                !external_musttail_safe_->count(Callee->getName().str())) {
                continue;
            }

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
    const std::unordered_set<std::string> *external_musttail_safe_ = nullptr;
};

} // namespace

int runAArch64OptimizationPasses(llvm::Module &M_obj,
                                 const AArch64OptPassConfig &cfg,
                                 AArch64OptPassStats &stats) {
    const LifterConfig env_cfg = LifterConfig::fromEnvironment();
    if (env_cfg.disable_opt_passes)
        return 0;

    Module *M = &M_obj;
    const bool run_nzcv = cfg.enable_nzcv_fusion && !env_cfg.disable_nzcv_fusion;
    const bool run_lr = cfg.enable_lr_elision && !env_cfg.disable_lr_elision;
    const bool run_tail = cfg.enable_tail_call_devirt && !env_cfg.disable_tail_call;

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
            FPM.addPass(TailCallDevirtualizationPass(stats.tail_calls_promoted, cfg.external_musttail_safe_funcs));
        }
        MPM.addPass(createModuleToFunctionPassAdaptor(std::move(FPM)));
    }
    if (run_lr) {
        MPM.addPass(LinkRegisterElisionPass(stats.link_register_stores_elided,
                                            cfg.external_leaf_safe_funcs));
    }

    MPM.run(*M, MAM);

    std::string verify_err;
    raw_string_ostream os(verify_err);
    if (verifyModule(*M, &os)) {
        mali_bionic::lifter::emitDiagf(mali_bionic::lifter::defaultStderrSink(), mali_bionic::lifter::DiagLevel::Error, "AArch64OptPasses", "Module verification failed:\n%s", os.str().c_str());
        return 1;
    }
    return 0;
}

} // namespace mali_bionic
