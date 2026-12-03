#include "driver/lifting_session.hpp"

#include "lifting/aarch64_ir_lifter.hpp"
#include "lowering/bionic_llvm_passes.hpp"

#include <llvm-c/Core.h>
#include <llvm-c/IRReader.h>
#include <llvm-c/Target.h>
#include <cstdio>

namespace mali_bionic::lifter {

LiftingSession::LiftingSession(LifterConfig cfg,
                               AArch64LifterPlugin* plugin,
                               DiagnosticSink& diag)
    : cfg_(std::move(cfg)), plugin_(plugin), diag_(diag) {}

std::unique_ptr<Module> LiftingSession::liftFunctionsToModule(
    const ELF64LoaderAndCallGraphPass& loader,
    const std::vector<uint64_t>& func_rvas,
    const std::set<uint64_t>& visible_func_set,
    const std::map<std::string, size_t>& plt_index_map,
    const std::string& module_name,
    bool instrument_calls,
    int* out_total_instructions) const {
    AArch64ToLLVMIRLiftingPass lifter(loader, cfg_, plt_index_map, instrument_calls);
    lifter.func_set = visible_func_set;

    auto M = std::make_unique<Module>(module_name, "x86_64-pc-linux-gnu");
    std::set<uint64_t> def_set;
    for (uint64_t faddr : func_rvas) {
        def_set.insert(faddr);
        std::string sym = cfg_.prefix + "_sub_" + AArch64ToLLVMIRLiftingPass::hex8(faddr);
        auto* fn = M->create_function(sym, faddr, faddr + 4);
        lifter.liftFunction(faddr, *M, fn);
        for (auto& bb : fn->blocks) {
            bb->llvm_bb = nullptr;
            for (auto& inst : bb->insts) inst.llvm_inst = nullptr;
        }
        fn->release_llvm_body();
    }

    lifter.populateModuleHeader(*M, def_set, false);
    AArch64ToLLVMIRLiftingPass::runLifterLoweringPasses(*M);
    if (out_total_instructions) {
        *out_total_instructions = lifter.stats.total_instructions;
    }
    return M;
}

int LiftingSession::lowerAndEmitModule(
    void* llvm_module_ref,
    const char* out_path,
    bool emit_llvm,
    bool run_o2,
    const char* dump_opt_ll_path,
    bool fast_jit,
    bool emit_bitcode,
    const std::unordered_set<std::string>* external_leaf_safe) const {
    return runLoweringAndCodegenOnModule(
        static_cast<LLVMModuleRef>(llvm_module_ref),
        out_path,
        emit_llvm,
        run_o2,
        dump_opt_ll_path,
        fast_jit,
        emit_bitcode,
        external_leaf_safe,
        plugin_);
}


int LiftingSession::lowerInMemoryModule(
    Module& lifted_mod,
    const char* out_path,
    bool emit_llvm,
    bool run_o2,
    const char* dump_opt_ll_path,
    bool fast_jit,
    bool emit_bitcode,
    const std::unordered_set<std::string>* external_leaf_safe) const {
    static bool targets_inited = []() {
        LLVMInitializeX86TargetInfo();
        LLVMInitializeX86Target();
        LLVMInitializeX86TargetMC();
        LLVMInitializeX86AsmPrinter();
        LLVMInitializeX86AsmParser();
        return true;
    }();
    (void)targets_inited;

    const std::string ir_text = lifted_mod.serialize();
    LLVMContextRef ctx = LLVMContextCreate();
    LLVMMemoryBufferRef mem = LLVMCreateMemoryBufferWithMemoryRangeCopy(ir_text.data(), ir_text.size(), "in_memory_lifted_module");
    LLVMModuleRef mod = nullptr;
    char* err_msg = nullptr;
    if (LLVMParseIRInContext(ctx, mem, &mod, &err_msg) != 0) {
        emitDiagf(diag_, DiagLevel::Error, "LiftingSession",
                  "LiftingSession::lowerInMemoryModule IR parse error: %s",
                  err_msg ? err_msg : "unknown");
        if (err_msg) LLVMDisposeMessage(err_msg);
        LLVMContextDispose(ctx);
        return 1;
    }
    int rc = lowerAndEmitModule(mod, out_path, emit_llvm, run_o2,
                                dump_opt_ll_path, fast_jit, emit_bitcode,
                                external_leaf_safe);
    LLVMDisposeModule(mod);
    LLVMContextDispose(ctx);
    return rc;
}

} // namespace mali_bionic::lifter
