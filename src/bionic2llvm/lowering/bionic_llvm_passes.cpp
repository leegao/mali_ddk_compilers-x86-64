#include "lowering/bionic_llvm_passes.h"
#include "lowering/aarch64_opt_passes.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <llvm-c/Analysis.h>
#include <llvm-c/Error.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>

namespace mali_bionic {

namespace {

LLVMValueRef getOrCreateFunction(LLVMModuleRef M,
                                 const char *name,
                                 LLVMTypeRef retTy,
                                 std::vector<LLVMTypeRef> paramTys,
                                 bool isVarArg = false) {
    LLVMValueRef fn = LLVMGetNamedFunction(M, name);
    if (fn) return fn;
    LLVMTypeRef fnTy = LLVMFunctionType(retTy,
                                        paramTys.empty() ? nullptr : paramTys.data(),
                                        static_cast<unsigned>(paramTys.size()),
                                        isVarArg ? 1 : 0);
    return LLVMAddFunction(M, name, fnTy);
}

} // namespace

void runArm64BionicIdiosyncrasyLoweringPass(LLVMModuleRef M, PassStats &stats) {
    LLVMContextRef C = LLVMGetModuleContext(M);
    LLVMTypeRef i1Ty = LLVMInt1TypeInContext(C);
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(C);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(C);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(C, 0);
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(C);

    LLVMBuilderRef B = LLVMCreateBuilderInContext(C);

    for (LLVMValueRef fn = LLVMGetFirstFunction(M); fn; fn = LLVMGetNextFunction(fn)) {
        for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb)) {
            for (LLVMValueRef inst = LLVMGetFirstInstruction(bb); inst;) {
                LLVMValueRef nextInst = LLVMGetNextInstruction(inst);
                if (!LLVMIsACallInst(inst)) {
                    inst = nextInst;
                    continue;
                }
                LLVMValueRef callee = LLVMGetCalledValue(inst);
                if (!callee) {
                    inst = nextInst;
                    continue;
                }
                size_t nameLen = 0;
                const char *cname = LLVMGetValueName2(callee, &nameLen);
                if (!cname || nameLen == 0) {
                    inst = nextInst;
                    continue;
                }
                std::string name(cname, nameLen);

                if (name == "llvm.mali.arm64.hint") {
                    LLVMInstructionEraseFromParent(inst);
                    stats.pac_bti_stripped++;
                } else if (name == "llvm.mali.arm64.retaa") {
                    LLVMInstructionEraseFromParent(inst);
                    stats.retaa_lowered++;
                } else if (name == "llvm.mali.arm64.mrs") {
                    LLVMPositionBuilderBefore(B, inst);
                    LLVMValueRef cpuArg = LLVMGetArgOperand(inst, 0);
                    LLVMValueRef sysArg = LLVMGetArgOperand(inst, 1);
                    unsigned long long sysreg = LLVMConstIntGetZExtValue(sysArg);
                    LLVMValueRef repl = nullptr;
                    if (sysreg == 0xde82ULL || sysreg == 0xde83ULL) {
                        LLVMValueRef off = LLVMConstInt(i64Ty, 264, 0);
                        LLVMValueRef p = LLVMBuildGEP2(B, i8Ty, cpuArg, &off, 1, "tpidr_ptr");
                        repl = LLVMBuildLoad2(B, i64Ty, p, "tpidr_el0_val");
                    } else if (sysreg == 0xd807ULL) {
                        repl = LLVMConstInt(i64Ty, 4, 0);
                    } else {
                        repl = LLVMConstInt(i64Ty, 0, 0);
                    }
                    LLVMReplaceAllUsesWith(inst, repl);
                    LLVMInstructionEraseFromParent(inst);
                    stats.sysreg_lowered++;
                } else if (name == "llvm.mali.arm64.dc_zva") {
                    LLVMPositionBuilderBefore(B, inst);
                    LLVMValueRef addr = LLVMGetArgOperand(inst, 0);
                    LLVMValueRef mask = LLVMConstInt(i64Ty, ~63ULL, 0);
                    LLVMValueRef aligned = LLVMBuildAnd(B, addr, mask, "dczva_align");
                    LLVMValueRef ptr = LLVMBuildIntToPtr(B, aligned, ptrTy, "dczva_ptr");
                    LLVMValueRef memsetFn = getOrCreateFunction(M, "llvm.memset.p0.i64", voidTy, {ptrTy, i8Ty, i64Ty, i1Ty});
                    LLVMTypeRef msetParams[4] = {ptrTy, i8Ty, i64Ty, i1Ty};
                    LLVMTypeRef memsetTy = LLVMFunctionType(voidTy, msetParams, 4, 0);
                    LLVMValueRef args[4] = {ptr, LLVMConstInt(i8Ty, 0, 0), LLVMConstInt(i64Ty, 64, 0), LLVMConstInt(i1Ty, 0, 0)};
                    LLVMBuildCall2(B, memsetTy, memsetFn, args, 4, "");
                    LLVMInstructionEraseFromParent(inst);
                    stats.dc_zva_lowered++;
                } else if (name == "llvm.mali.bionic.tlsdesc") {
                    LLVMPositionBuilderBefore(B, inst);
                    LLVMValueRef gotSlot = LLVMGetArgOperand(inst, 0);
                    LLVMValueRef slotPlus8 = LLVMBuildAdd(B, gotSlot, LLVMConstInt(i64Ty, 8, 0), "tlsdesc_addend_addr");
                    LLVMValueRef addendPtr = LLVMBuildIntToPtr(B, slotPlus8, ptrTy, "tlsdesc_addend_ptr");
                    LLVMValueRef offsetVal = LLVMBuildLoad2(B, i64Ty, addendPtr, "tlsdesc_off");
                    LLVMReplaceAllUsesWith(inst, offsetVal);
                    LLVMInstructionEraseFromParent(inst);
                    stats.tlsdesc_lowered++;
                }
                inst = nextInst;
            }
        }
    }
    LLVMDisposeBuilder(B);
}

void runBionicToGlibcLibcLoweringPass(LLVMModuleRef M, PassStats &stats) {
    LLVMContextRef C = LLVMGetModuleContext(M);
    LLVMTypeRef i1Ty = LLVMInt1TypeInContext(C);
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(C);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(C);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(C, 0);
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(C);

    LLVMBuilderRef B = LLVMCreateBuilderInContext(C);

    auto loadReg64 = [&](LLVMValueRef cpu, unsigned idx) -> LLVMValueRef {
        LLVMValueRef off = LLVMConstInt(i64Ty, idx * 8ULL, 0);
        LLVMValueRef p = LLVMBuildGEP2(B, i8Ty, cpu, &off, 1, "");
        return LLVMBuildLoad2(B, i64Ty, p, "");
    };
    auto storeReg64 = [&](LLVMValueRef cpu, unsigned idx, LLVMValueRef val) {
        LLVMValueRef off = LLVMConstInt(i64Ty, idx * 8ULL, 0);
        LLVMValueRef p = LLVMBuildGEP2(B, i8Ty, cpu, &off, 1, "");
        LLVMBuildStore(B, val, p);
    };

    LLVMTypeRef memcpySig[4] = {ptrTy, ptrTy, i64Ty, i1Ty};
    LLVMTypeRef memcpyFnTy = LLVMFunctionType(voidTy, memcpySig, 4, 0);
    LLVMTypeRef memsetSig[4] = {ptrTy, i8Ty, i64Ty, i1Ty};
    LLVMTypeRef memsetFnTy = LLVMFunctionType(voidTy, memsetSig, 4, 0);

    for (LLVMValueRef fn = LLVMGetFirstFunction(M); fn; fn = LLVMGetNextFunction(fn)) {
        for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb)) {
            for (LLVMValueRef inst = LLVMGetFirstInstruction(bb); inst;) {
                LLVMValueRef nextInst = LLVMGetNextInstruction(inst);
                if (!LLVMIsACallInst(inst)) {
                    inst = nextInst;
                    continue;
                }
                LLVMValueRef callee = LLVMGetCalledValue(inst);
                if (!callee) {
                    inst = nextInst;
                    continue;
                }
                size_t nameLen = 0;
                const char *cname = LLVMGetValueName2(callee, &nameLen);
                if (!cname || nameLen == 0) {
                    inst = nextInst;
                    continue;
                }
                std::string name(cname, nameLen);

                const std::string p_direct = "llvm.bionic2llvm.direct_host.";
                if (name.rfind(p_direct, 0) == 0) {
                    std::string host_sym = name.substr(p_direct.size());
                    LLVMPositionBuilderBefore(B, inst);
                    LLVMValueRef cpu = LLVMGetArgOperand(inst, 0);
                    LLVMTypeRef i32Ty = LLVMInt32TypeInContext(C);

                    auto call6_i64 = [&](const char *sym_name, int nargs, bool is_vararg) {
                        std::vector<LLVMTypeRef> ptys(nargs, i64Ty);
                        LLVMValueRef fn_ref = getOrCreateFunction(M, sym_name, i64Ty, ptys, is_vararg);
                        LLVMTypeRef fty = LLVMFunctionType(i64Ty, ptys.empty() ? nullptr : ptys.data(),
                                                           static_cast<unsigned>(ptys.size()), is_vararg ? 1 : 0);
                        std::vector<LLVMValueRef> args;
                        args.reserve(nargs);
                        for (int a = 0; a < nargs; ++a) args.push_back(loadReg64(cpu, static_cast<unsigned>(a)));
                        LLVMValueRef res = LLVMBuildCall2(B, fty, fn_ref, args.empty() ? nullptr : args.data(),
                                                          static_cast<unsigned>(args.size()), "");
                        storeReg64(cpu, 0, res);
                    };

                    if (host_sym == "mali_kbase_backend_open" || host_sym == "open") {
                        LLVMValueRef x0 = LLVMBuildIntToPtr(B, loadReg64(cpu, 0), ptrTy, "");
                        LLVMValueRef x1 = LLVMBuildTrunc(B, loadReg64(cpu, 1), i32Ty, "");
                        LLVMValueRef x2 = LLVMBuildTrunc(B, loadReg64(cpu, 2), i32Ty, "");
                        bool is_va = (host_sym == "open");
                        LLVMValueRef fn_ref = getOrCreateFunction(M, host_sym.c_str(), i32Ty,
                                                                  is_va ? std::vector<LLVMTypeRef>{ptrTy, i32Ty}
                                                                        : std::vector<LLVMTypeRef>{ptrTy, i32Ty, i32Ty},
                                                                  is_va);
                        LLVMTypeRef p_fixed[3] = {ptrTy, i32Ty, i32Ty};
                        LLVMTypeRef fty = LLVMFunctionType(i32Ty, p_fixed, is_va ? 2 : 3, is_va ? 1 : 0);
                        LLVMValueRef args[3] = {x0, x1, x2};
                        LLVMValueRef res = LLVMBuildCall2(B, fty, fn_ref, args, 3, "");
                        storeReg64(cpu, 0, LLVMBuildSExt(B, res, i64Ty, ""));
                    } else if (host_sym == "openat") {
                        LLVMValueRef x0 = LLVMBuildTrunc(B, loadReg64(cpu, 0), i32Ty, "");
                        LLVMValueRef x1 = LLVMBuildIntToPtr(B, loadReg64(cpu, 1), ptrTy, "");
                        LLVMValueRef x2 = LLVMBuildTrunc(B, loadReg64(cpu, 2), i32Ty, "");
                        LLVMValueRef x3 = LLVMBuildTrunc(B, loadReg64(cpu, 3), i32Ty, "");
                        LLVMValueRef fn_ref = getOrCreateFunction(M, "openat", i32Ty, {i32Ty, ptrTy, i32Ty}, true);
                        LLVMTypeRef p_fixed[3] = {i32Ty, ptrTy, i32Ty};
                        LLVMTypeRef fty = LLVMFunctionType(i32Ty, p_fixed, 3, 1);
                        LLVMValueRef args[4] = {x0, x1, x2, x3};
                        LLVMValueRef res = LLVMBuildCall2(B, fty, fn_ref, args, 4, "");
                        storeReg64(cpu, 0, LLVMBuildSExt(B, res, i64Ty, ""));
                    } else if (host_sym == "mali_kbase_backend_close" || host_sym == "close") {
                        LLVMValueRef x0 = LLVMBuildTrunc(B, loadReg64(cpu, 0), i32Ty, "");
                        LLVMValueRef fn_ref = getOrCreateFunction(M, host_sym.c_str(), i32Ty, {i32Ty});
                        LLVMTypeRef fty = LLVMFunctionType(i32Ty, &i32Ty, 1, 0);
                        LLVMValueRef res = LLVMBuildCall2(B, fty, fn_ref, &x0, 1, "");
                        storeReg64(cpu, 0, LLVMBuildSExt(B, res, i64Ty, ""));
                    } else if (host_sym == "mali_kbase_backend_ioctl" || host_sym == "ioctl") {
                        LLVMValueRef x0 = LLVMBuildTrunc(B, loadReg64(cpu, 0), i32Ty, "");
                        LLVMValueRef x1 = loadReg64(cpu, 1);
                        LLVMValueRef x2 = LLVMBuildIntToPtr(B, loadReg64(cpu, 2), ptrTy, "");
                        bool is_va = (host_sym == "ioctl");
                        LLVMValueRef fn_ref = getOrCreateFunction(M, host_sym.c_str(), i32Ty,
                                                                  is_va ? std::vector<LLVMTypeRef>{i32Ty, i64Ty}
                                                                        : std::vector<LLVMTypeRef>{i32Ty, i64Ty, ptrTy},
                                                                  is_va);
                        LLVMTypeRef p_fixed[3] = {i32Ty, i64Ty, ptrTy};
                        LLVMTypeRef fty = LLVMFunctionType(i32Ty, p_fixed, is_va ? 2 : 3, is_va ? 1 : 0);
                        LLVMValueRef args[3] = {x0, x1, x2};
                        LLVMValueRef res = LLVMBuildCall2(B, fty, fn_ref, args, 3, "");
                        storeReg64(cpu, 0, LLVMBuildSExt(B, res, i64Ty, ""));
                    } else if (host_sym == "mali_kbase_backend_mmap" || host_sym == "mmap") {
                        LLVMValueRef args[6] = {
                            LLVMBuildIntToPtr(B, loadReg64(cpu, 0), ptrTy, ""),
                            loadReg64(cpu, 1),
                            LLVMBuildTrunc(B, loadReg64(cpu, 2), i32Ty, ""),
                            LLVMBuildTrunc(B, loadReg64(cpu, 3), i32Ty, ""),
                            LLVMBuildTrunc(B, loadReg64(cpu, 4), i32Ty, ""),
                            loadReg64(cpu, 5),
                        };
                        LLVMTypeRef ptys[6] = {ptrTy, i64Ty, i32Ty, i32Ty, i32Ty, i64Ty};
                        LLVMValueRef fn_ref = getOrCreateFunction(M, host_sym.c_str(), ptrTy,
                                                                  {ptrTy, i64Ty, i32Ty, i32Ty, i32Ty, i64Ty});
                        LLVMTypeRef fty = LLVMFunctionType(ptrTy, ptys, 6, 0);
                        LLVMValueRef res = LLVMBuildCall2(B, fty, fn_ref, args, 6, "");
                        storeReg64(cpu, 0, LLVMBuildPtrToInt(B, res, i64Ty, ""));
                    } else if (host_sym == "mali_kbase_backend_munmap" || host_sym == "munmap") {
                        LLVMValueRef args[2] = {
                            LLVMBuildIntToPtr(B, loadReg64(cpu, 0), ptrTy, ""),
                            loadReg64(cpu, 1),
                        };
                        LLVMTypeRef ptys[2] = {ptrTy, i64Ty};
                        LLVMValueRef fn_ref = getOrCreateFunction(M, host_sym.c_str(), i32Ty, {ptrTy, i64Ty});
                        LLVMTypeRef fty = LLVMFunctionType(i32Ty, ptys, 2, 0);
                        LLVMValueRef res = LLVMBuildCall2(B, fty, fn_ref, args, 2, "");
                        storeReg64(cpu, 0, LLVMBuildSExt(B, res, i64Ty, ""));
                    } else if (host_sym == "mali_kbase_backend_poll" || host_sym == "poll") {
                        LLVMValueRef args[3] = {
                            LLVMBuildIntToPtr(B, loadReg64(cpu, 0), ptrTy, ""),
                            loadReg64(cpu, 1),
                            LLVMBuildTrunc(B, loadReg64(cpu, 2), i32Ty, ""),
                        };
                        LLVMTypeRef ptys[3] = {ptrTy, i64Ty, i32Ty};
                        LLVMValueRef fn_ref = getOrCreateFunction(M, host_sym.c_str(), i32Ty, {ptrTy, i64Ty, i32Ty});
                        LLVMTypeRef fty = LLVMFunctionType(i32Ty, ptys, 3, 0);
                        LLVMValueRef res = LLVMBuildCall2(B, fty, fn_ref, args, 3, "");
                        storeReg64(cpu, 0, LLVMBuildSExt(B, res, i64Ty, ""));
                    } else if (host_sym == "mali_kbase_backend_read" || host_sym == "read") {
                        LLVMValueRef args[3] = {
                            LLVMBuildTrunc(B, loadReg64(cpu, 0), i32Ty, ""),
                            LLVMBuildIntToPtr(B, loadReg64(cpu, 1), ptrTy, ""),
                            loadReg64(cpu, 2),
                        };
                        LLVMTypeRef ptys[3] = {i32Ty, ptrTy, i64Ty};
                        LLVMValueRef fn_ref = getOrCreateFunction(M, host_sym.c_str(), i64Ty, {i32Ty, ptrTy, i64Ty});
                        LLVMTypeRef fty = LLVMFunctionType(i64Ty, ptys, 3, 0);
                        LLVMValueRef res = LLVMBuildCall2(B, fty, fn_ref, args, 3, "");
                        storeReg64(cpu, 0, res);
                    } else if (host_sym == "mali_kbase_backend_dmabuf_create" ||
                               host_sym == "mali_kbase_uapi_hook_CreateDmabufHeapAllocator") {
                        call6_i64(host_sym.c_str(), 0, false);
                    } else if (host_sym == "mali_kbase_backend_dmabuf_alloc" ||
                               host_sym == "mali_kbase_uapi_hook_DmabufHeapAlloc2") {
                        call6_i64(host_sym.c_str(), 5, false);
                    } else if (host_sym == "mali_kbase_backend_sync_wait" ||
                               host_sym == "mali_kbase_uapi_hook_sync_wait") {
                        call6_i64(host_sym.c_str(), 2, false);
                    } else if (host_sym == "mali_kbase_backend_sync_merge" ||
                               host_sym == "mali_kbase_uapi_hook_sync_merge") {
                        call6_i64(host_sym.c_str(), 3, false);
                    } else {
                        call6_i64(host_sym.c_str(), 6, false);
                    }
                    LLVMInstructionEraseFromParent(inst);
                    stats.kbase_uapi_lowered++;
                    stats.bionic_plt_lowered++;
                    inst = nextInst;
                    continue;
                }

                const std::string p64 = "llvm.mali.bionic.plt64.";
                if (name.rfind(p64, 0) == 0) {
                    std::string sym = name.substr(p64.size());
                    LLVMPositionBuilderBefore(B, inst);
                    LLVMValueRef cpu = LLVMGetArgOperand(inst, 0);

                    if (sym == "memcpy" || sym == "__memcpy_chk") {
                        LLVMValueRef x0 = loadReg64(cpu, 0);
                        LLVMValueRef x1 = loadReg64(cpu, 1);
                        LLVMValueRef x2 = loadReg64(cpu, 2);
                        LLVMValueRef dst = LLVMBuildIntToPtr(B, x0, ptrTy, "");
                        LLVMValueRef src = LLVMBuildIntToPtr(B, x1, ptrTy, "");
                        LLVMValueRef fnIntr = getOrCreateFunction(M, "llvm.memcpy.p0.p0.i64", voidTy, {ptrTy, ptrTy, i64Ty, i1Ty});
                        LLVMValueRef args[4] = {dst, src, x2, LLVMConstInt(i1Ty, 0, 0)};
                        LLVMBuildCall2(B, memcpyFnTy, fnIntr, args, 4, "");
                        storeReg64(cpu, 0, x0);
                    } else if (sym == "memmove" || sym == "__memmove_chk") {
                        LLVMValueRef x0 = loadReg64(cpu, 0);
                        LLVMValueRef x1 = loadReg64(cpu, 1);
                        LLVMValueRef x2 = loadReg64(cpu, 2);
                        LLVMValueRef dst = LLVMBuildIntToPtr(B, x0, ptrTy, "");
                        LLVMValueRef src = LLVMBuildIntToPtr(B, x1, ptrTy, "");
                        LLVMValueRef fnIntr = getOrCreateFunction(M, "llvm.memmove.p0.p0.i64", voidTy, {ptrTy, ptrTy, i64Ty, i1Ty});
                        LLVMValueRef args[4] = {dst, src, x2, LLVMConstInt(i1Ty, 0, 0)};
                        LLVMBuildCall2(B, memcpyFnTy, fnIntr, args, 4, "");
                        storeReg64(cpu, 0, x0);
                    } else if (sym == "memset" || sym == "__memset_chk") {
                        LLVMValueRef x0 = loadReg64(cpu, 0);
                        LLVMValueRef x1 = loadReg64(cpu, 1);
                        LLVMValueRef x2 = loadReg64(cpu, 2);
                        LLVMValueRef dst = LLVMBuildIntToPtr(B, x0, ptrTy, "");
                        LLVMValueRef val8 = LLVMBuildTrunc(B, x1, i8Ty, "");
                        LLVMValueRef fnIntr = getOrCreateFunction(M, "llvm.memset.p0.i64", voidTy, {ptrTy, i8Ty, i64Ty, i1Ty});
                        LLVMValueRef args[4] = {dst, val8, x2, LLVMConstInt(i1Ty, 0, 0)};
                        LLVMBuildCall2(B, memsetFnTy, fnIntr, args, 4, "");
                        storeReg64(cpu, 0, x0);
                    } else if (sym == "malloc" || sym == "_Znwm" || sym == "_ZnwmRKSt9nothrow_t" ||
                               sym == "_Znam" || sym == "_ZnamRKSt9nothrow_t") {
                        LLVMValueRef x0 = loadReg64(cpu, 0);
                        LLVMValueRef guestMallocFn = getOrCreateFunction(M, "__mali_guest_malloc", ptrTy, {i64Ty});
                        LLVMTypeRef gmParams[1] = {i64Ty};
                        LLVMTypeRef gmTy = LLVMFunctionType(ptrTy, gmParams, 1, 0);
                        LLVMValueRef args[1] = {x0};
                        LLVMValueRef resPtr = LLVMBuildCall2(B, gmTy, guestMallocFn, args, 1, "");
                        storeReg64(cpu, 0, LLVMBuildPtrToInt(B, resPtr, i64Ty, ""));
                    } else if (sym == "_ZnwmSt11align_val_t" || sym == "_ZnamSt11align_val_t") {
                        LLVMValueRef x0 = loadReg64(cpu, 0);
                        LLVMValueRef x1 = loadReg64(cpu, 1);
                        LLVMValueRef fnAlloc = getOrCreateFunction(M, "__mali_guest_aligned_alloc", ptrTy, {i64Ty, i64Ty});
                        LLVMTypeRef params[2] = {i64Ty, i64Ty};
                        LLVMTypeRef fTy = LLVMFunctionType(ptrTy, params, 2, 0);
                        LLVMValueRef args[2] = {x0, x1};
                        LLVMValueRef resPtr = LLVMBuildCall2(B, fTy, fnAlloc, args, 2, "");
                        storeReg64(cpu, 0, LLVMBuildPtrToInt(B, resPtr, i64Ty, ""));
                    } else if (sym == "calloc") {
                        LLVMValueRef x0 = loadReg64(cpu, 0);
                        LLVMValueRef x1 = loadReg64(cpu, 1);
                        LLVMValueRef guestCallocFn = getOrCreateFunction(M, "__mali_guest_calloc", ptrTy, {i64Ty, i64Ty});
                        LLVMTypeRef gcParams[2] = {i64Ty, i64Ty};
                        LLVMTypeRef gcTy = LLVMFunctionType(ptrTy, gcParams, 2, 0);
                        LLVMValueRef args[2] = {x0, x1};
                        LLVMValueRef resPtr = LLVMBuildCall2(B, gcTy, guestCallocFn, args, 2, "");
                        storeReg64(cpu, 0, LLVMBuildPtrToInt(B, resPtr, i64Ty, ""));
                    } else if (sym == "realloc") {
                        LLVMValueRef p0 = LLVMBuildIntToPtr(B, loadReg64(cpu, 0), ptrTy, "");
                        LLVMValueRef x1 = loadReg64(cpu, 1);
                        LLVMValueRef guestReallocFn = getOrCreateFunction(M, "__mali_guest_realloc", ptrTy, {ptrTy, i64Ty});
                        LLVMTypeRef grParams[2] = {ptrTy, i64Ty};
                        LLVMTypeRef grTy = LLVMFunctionType(ptrTy, grParams, 2, 0);
                        LLVMValueRef args[2] = {p0, x1};
                        LLVMValueRef resPtr = LLVMBuildCall2(B, grTy, guestReallocFn, args, 2, "");
                        storeReg64(cpu, 0, LLVMBuildPtrToInt(B, resPtr, i64Ty, ""));
                    } else if (sym == "free" || sym == "_ZdlPv" || sym == "_ZdlPvm" ||
                               sym == "_ZdaPv" || sym == "_ZdaPvm" ||
                               sym == "_ZdlPvSt11align_val_t" || sym == "_ZdlPvmSt11align_val_t" ||
                               sym == "_ZdaPvSt11align_val_t" || sym == "_ZdaPvmSt11align_val_t") {
                        LLVMValueRef x0 = loadReg64(cpu, 0);
                        LLVMValueRef guestFreeFn = getOrCreateFunction(M, "__mali_guest_free", voidTy, {i64Ty});
                        LLVMTypeRef gfParams[1] = {i64Ty};
                        LLVMTypeRef gfTy = LLVMFunctionType(voidTy, gfParams, 1, 0);
                        LLVMValueRef args[1] = {x0};
                        LLVMBuildCall2(B, gfTy, guestFreeFn, args, 1, "");
                    } else if (sym == "strlen" || sym == "__strlen_chk") {
                        LLVMValueRef x0 = loadReg64(cpu, 0);
                        LLVMValueRef ptr = LLVMBuildIntToPtr(B, x0, ptrTy, "");
                        LLVMValueRef strlenFn = getOrCreateFunction(M, "strlen", i64Ty, {ptrTy});
                        LLVMTypeRef strlenTy = LLVMFunctionType(i64Ty, &ptrTy, 1, 0);
                        LLVMValueRef res = LLVMBuildCall2(B, strlenTy, strlenFn, &ptr, 1, "");
                        storeReg64(cpu, 0, res);
                    } else if (sym == "__cxa_guard_acquire") {
                        LLVMValueRef x0 = loadReg64(cpu, 0);
                        LLVMValueRef fnGuard = getOrCreateFunction(M, "__mali_cxa_guard_acquire", i64Ty, {i64Ty});
                        LLVMTypeRef fTy = LLVMFunctionType(i64Ty, &i64Ty, 1, 0);
                        LLVMValueRef res = LLVMBuildCall2(B, fTy, fnGuard, &x0, 1, "");
                        storeReg64(cpu, 0, res);
                    } else if (sym == "__cxa_guard_release") {
                        LLVMValueRef x0 = loadReg64(cpu, 0);
                        LLVMValueRef fnGuard = getOrCreateFunction(M, "__mali_cxa_guard_release", voidTy, {i64Ty});
                        LLVMTypeRef fTy = LLVMFunctionType(voidTy, &i64Ty, 1, 0);
                        LLVMBuildCall2(B, fTy, fnGuard, &x0, 1, "");
                        storeReg64(cpu, 0, LLVMConstInt(i64Ty, 0, 0));
                    } else if (sym == "__cxa_guard_abort") {
                        storeReg64(cpu, 0, LLVMConstInt(i64Ty, 0, 0));
                    } else {
                        LLVMValueRef stubFn = getOrCreateFunction(M, "__mali_unhandled_plt_stub", i64Ty, {ptrTy});
                        LLVMTypeRef sTy = LLVMFunctionType(i64Ty, &ptrTy, 1, 0);
                        LLVMValueRef res = LLVMBuildCall2(B, sTy, stubFn, &cpu, 1, "");
                        storeReg64(cpu, 0, res);
                        stats.external_stubs_lowered++;
                    }
                    LLVMInstructionEraseFromParent(inst);
                    stats.bionic_plt_lowered++;
                }
                inst = nextInst;
            }
        }
    }
    LLVMDisposeBuilder(B);
}

int runLoweringAndCodegenOnModule(LLVMModuleRef M,
                                  const char *outPath,
                                  bool emitLlvm,
                                  bool runO2,
                                  const char *optIrOut,
                                  bool quiet,
                                  bool fastJitMode) {
    char *errMsg = nullptr;
    PassStats stats{};
    runArm64BionicIdiosyncrasyLoweringPass(M, stats);
    runBionicToGlibcLibcLoweringPass(M, stats);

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

    if (LLVMVerifyModule(M, LLVMReturnStatusAction, &errMsg) != 0) {
        std::fprintf(stderr, "Module Verification Failed after lowering passes:\n%s\n", errMsg ? errMsg : "");
        return 1;
    }
    if (errMsg) {
        LLVMDisposeMessage(errMsg);
        errMsg = nullptr;
    }

    const char *triple = "x86_64-pc-linux-gnu";
    LLVMTargetRef target = nullptr;
    if (LLVMGetTargetFromTriple(triple, &target, &errMsg) != 0) {
        std::fprintf(stderr, "Target error: %s\n", errMsg ? errMsg : "");
        return 1;
    }
    const char *env_o2 = std::getenv("MALI_AOT_FULL_O2");
    bool full_o2 = (env_o2 && std::strcmp(env_o2, "1") == 0);
    const char *env_jit_o1 = std::getenv("MALI_AOT_JIT_O1");
    bool jit_o1 = (env_jit_o1 && std::strcmp(env_jit_o1, "1") == 0);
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
                std::fprintf(stderr, "LLVMRunPasses(function(sroa,mem2reg)) failed: %s\n", emsg);
                LLVMDisposeErrorMessage(emsg);
                LLVMDisposePassBuilderOptions(opts);
                LLVMDisposeTargetMachine(tm);
                return 1;
            }
            AArch64OptPassConfig nzcvCfg{};
            nzcvCfg.enable_nzcv_fusion = true;
            nzcvCfg.enable_lr_elision = false;
            nzcvCfg.enable_tail_call_devirt = false;
            if (runAArch64OptimizationPasses(M, nzcvCfg, optStats) != 0) {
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
            std::fprintf(stderr, "LLVMRunPasses(%s) failed: %s\n", pass_pipeline, emsg);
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
            if (runAArch64OptimizationPasses(M, postCfg, optStats) != 0) {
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
            std::fprintf(stderr, "PrintModule error: %s\n", errMsg ? errMsg : "");
            return 1;
        }
        if (!quiet) std::printf("[LLVM Passes] Emitted optimized LLVM IR to %s\n", optIrOut);
    }

    if (emitLlvm) {
        if (LLVMPrintModuleToFile(M, outPath, &errMsg) != 0) {
            std::fprintf(stderr, "PrintModule error: %s\n", errMsg ? errMsg : "");
            return 1;
        }
        if (!quiet) std::printf("[LLVM Passes] Emitted lowered LLVM IR to %s\n", outPath);
    } else {
        if (LLVMTargetMachineEmitToFile(tm, M, const_cast<char *>(outPath), LLVMObjectFile, &errMsg) != 0) {
            std::fprintf(stderr, "EmitToFile error: %s\n", errMsg ? errMsg : "");
            return 1;
        }
        if (!quiet) std::printf("[LLVM Passes] Emitted native x86-64 object file to %s\n", outPath);
    }

    LLVMDisposeTargetMachine(tm);
    return 0;
}

} // namespace mali_bionic
