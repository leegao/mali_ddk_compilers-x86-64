#include "lowering/lowering_pipeline.hpp"

#include "lowering/bionic_llvm_passes.hpp"

#include <llvm-c/Analysis.h>
#include <llvm-c/BitReader.h>
#include <llvm-c/BitWriter.h>
#include <llvm-c/Core.h>
#include <llvm/IR/Module.h>
#include <llvm-c/IRReader.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>

#include <mutex>

namespace mali_bionic::lifter {

namespace {

struct ScopedLLVMContext {
    LLVMContextRef ref = nullptr;
    explicit ScopedLLVMContext(LLVMContextRef r) : ref(r) {}
    ~ScopedLLVMContext() {
        if (ref) LLVMContextDispose(ref);
    }
    ScopedLLVMContext(const ScopedLLVMContext&) = delete;
    ScopedLLVMContext& operator=(const ScopedLLVMContext&) = delete;
};

struct ScopedLLVMModule {
    LLVMModuleRef ref = nullptr;
    ScopedLLVMModule() = default;
    explicit ScopedLLVMModule(LLVMModuleRef r) : ref(r) {}
    ~ScopedLLVMModule() {
        if (ref) LLVMDisposeModule(ref);
    }
    ScopedLLVMModule(const ScopedLLVMModule&) = delete;
    ScopedLLVMModule& operator=(const ScopedLLVMModule&) = delete;
};

struct ScopedLLVMTargetMachine {
    LLVMTargetMachineRef ref = nullptr;
    ScopedLLVMTargetMachine() = default;
    explicit ScopedLLVMTargetMachine(LLVMTargetMachineRef r) : ref(r) {}
    ~ScopedLLVMTargetMachine() {
        if (ref) LLVMDisposeTargetMachine(ref);
    }
    ScopedLLVMTargetMachine(const ScopedLLVMTargetMachine&) = delete;
    ScopedLLVMTargetMachine& operator=(const ScopedLLVMTargetMachine&) = delete;
};

struct ScopedLLVMPassBuilderOptions {
    LLVMPassBuilderOptionsRef ref = nullptr;
    explicit ScopedLLVMPassBuilderOptions(LLVMPassBuilderOptionsRef r) : ref(r) {}
    ~ScopedLLVMPassBuilderOptions() {
        if (ref) LLVMDisposePassBuilderOptions(ref);
    }
    ScopedLLVMPassBuilderOptions(const ScopedLLVMPassBuilderOptions&) = delete;
    ScopedLLVMPassBuilderOptions& operator=(const ScopedLLVMPassBuilderOptions&) = delete;
};

LoweringResult lowerParsedModuleToOutput(LLVMModuleRef mod_ref,
                                         const std::string& mod_id,
                                         const std::string& out_path,
                                         const LoweringOptions& opts,
                                         DiagnosticSink& diag) {
    LoweringResult res;

    if (opts.mode == LoweringMode::BitcodeOnly) {
        const std::string& bc_path = opts.out_bc_path.empty() ? out_path : opts.out_bc_path;
        if (bc_path.empty()) {
            res.error = "BitcodeOnly mode requires an output bitcode path for " + mod_id;
            emitDiagf(diag, DiagLevel::Error, "LoweringPipeline", "%s", res.error.c_str());
            return res;
        }
        if (LLVMWriteBitcodeToFile(mod_ref, bc_path.c_str()) != 0) {
            res.error = "LLVMWriteBitcodeToFile failed: " + bc_path;
            emitDiagf(diag, DiagLevel::Error, "LoweringPipeline", "%s", res.error.c_str());
            return res;
        }
        res.ok = true;
        return res;
    }

    if (opts.mode == LoweringMode::UserspaceBionicSo) {
        const char* dump_path = opts.dump_opt_ll_path.empty() ? nullptr : opts.dump_opt_ll_path.c_str();
        int rc = runLoweringAndCodegenOnModule(
            *llvm::unwrap(mod_ref),
            out_path.c_str(),
            opts.emit_llvm,
            opts.run_o2,
            dump_path,
            opts.fast_jit,
            opts.emit_bitcode,
            opts.external_leaf_safe,
            opts.plugin);
        if (rc != 0) {
            res.error = "runLoweringAndCodegenOnModule failed with rc=" + std::to_string(rc);
            return res;
        }
        res.ok = true;
        return res;
    }

    // KernelModuleKo / generic LLVM NewPM pipeline (previously LibLLVM::process_ir)
    if (opts.verify_module) {
        char* v_err = nullptr;
        if (LLVMVerifyModule(mod_ref, LLVMReturnStatusAction, &v_err) != 0) {
            res.error = "LLVMVerifyModule failed for " + mod_id + ": " +
                        (v_err ? v_err : "verifyModule failed");
            if (v_err) LLVMDisposeMessage(v_err);
            return res;
        }
        if (v_err) LLVMDisposeMessage(v_err);
    }

    ScopedLLVMTargetMachine tm;
    if (!opts.opt_pipeline.empty() || !out_path.empty()) {
        LLVMTargetRef target = nullptr;
        char* targ_err = nullptr;
        if (LLVMGetTargetFromTriple(opts.target_triple.c_str(), &target, &targ_err) != 0) {
            if (targ_err) LLVMDisposeMessage(targ_err);
        } else {
            std::string arch = opts.cpu_arch;
            if (opts.target_triple.find("aarch64") != std::string::npos ||
                opts.target_triple.find("arm64") != std::string::npos) {
                if (arch == "x86-64-v3") arch = "generic";
            }
            tm.ref = LLVMCreateTargetMachine(
                target, opts.target_triple.c_str(), arch.c_str(), "",
                LLVMCodeGenLevelDefault, LLVMRelocPIC, LLVMCodeModelDefault);
        }
    }

    if (!opts.opt_pipeline.empty()) {
        ScopedLLVMPassBuilderOptions pb_opts(LLVMCreatePassBuilderOptions());
        LLVMErrorRef pass_err = LLVMRunPasses(mod_ref, opts.opt_pipeline.c_str(), tm.ref, pb_opts.ref);
        if (pass_err) {
            char* msg = LLVMGetErrorMessage(pass_err);
            res.error = "LLVMRunPasses(" + opts.opt_pipeline + ") failed: " +
                        (msg ? msg : "unknown error");
            if (msg) LLVMDisposeErrorMessage(msg);
            return res;
        }
    }

    if (opts.capture_optimized_ll) {
        char* s = LLVMPrintModuleToString(mod_ref);
        if (s) {
            res.optimized_ll = s;
            LLVMDisposeMessage(s);
        }
    }

    if (!opts.out_bc_path.empty()) {
        if (LLVMWriteBitcodeToFile(mod_ref, opts.out_bc_path.c_str()) != 0) {
            res.error = "LLVMWriteBitcodeToFile failed: " + opts.out_bc_path;
            return res;
        }
    }

    if (!out_path.empty()) {
        if (!tm.ref) {
            res.error = "No LLVMTargetMachine available for triple: " + opts.target_triple;
            return res;
        }
        char* emit_err = nullptr;
        if (LLVMTargetMachineEmitToFile(tm.ref, mod_ref, const_cast<char*>(out_path.c_str()),
                                        LLVMObjectFile, &emit_err) != 0) {
            res.error = "LLVMTargetMachineEmitToFile failed: " +
                        (emit_err ? std::string(emit_err) : "unknown error");
            if (emit_err) LLVMDisposeMessage(emit_err);
            return res;
        }
    }

    res.ok = true;
    return res;
}

} // namespace

void ensureLlvmTargetsInitialized() {
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        LLVMInitializeX86TargetInfo();
        LLVMInitializeX86Target();
        LLVMInitializeX86TargetMC();
        LLVMInitializeX86AsmPrinter();
        LLVMInitializeX86AsmParser();
        LLVMInitializeX86Disassembler();

        LLVMInitializeAArch64TargetInfo();
        LLVMInitializeAArch64Target();
        LLVMInitializeAArch64TargetMC();
        LLVMInitializeAArch64AsmPrinter();
        LLVMInitializeAArch64AsmParser();
        LLVMInitializeAArch64Disassembler();
    });
}

LoweringResult lowerIrTextToOutput(std::string_view ir_text,
                                   std::string_view module_name,
                                   const std::string& out_path,
                                   const LoweringOptions& opts,
                                   DiagnosticSink& diag) {
    LoweringResult res;
    ensureLlvmTargetsInitialized();

    ScopedLLVMContext ctx(LLVMContextCreate());
    std::string mod_id(module_name.empty() ? "lifted_module" : module_name);
    LLVMMemoryBufferRef mem_buf = LLVMCreateMemoryBufferWithMemoryRangeCopy(
        ir_text.data(), ir_text.size(), mod_id.c_str());

    ScopedLLVMModule mod;
    char* err_msg = nullptr;
    if (LLVMParseIRInContext(ctx.ref, mem_buf, &mod.ref, &err_msg) != 0) {
        res.error = "LLVMParseIRInContext failed for " + mod_id + ": " +
                    (err_msg ? err_msg : "unknown LLVM IR parse error");
        if (err_msg) LLVMDisposeMessage(err_msg);
        emitDiagf(diag, DiagLevel::Error, "LoweringPipeline", "%s", res.error.c_str());
        return res;
    }

    return lowerParsedModuleToOutput(mod.ref, mod_id, out_path, opts, diag);
}

LoweringResult lowerIrFileToOutput(const std::string& in_path,
                                   const std::string& out_path,
                                   const LoweringOptions& opts,
                                   DiagnosticSink& diag) {
    LoweringResult res;
    ensureLlvmTargetsInitialized();

    LLVMMemoryBufferRef mem_buf = nullptr;
    char* err_msg = nullptr;
    if (LLVMCreateMemoryBufferWithContentsOfFile(in_path.c_str(), &mem_buf, &err_msg) != 0) {
        res.error = "Error reading " + in_path + ": " + (err_msg ? err_msg : "unknown");
        if (err_msg) LLVMDisposeMessage(err_msg);
        emitDiagf(diag, DiagLevel::Error, "LoweringPipeline", "%s", res.error.c_str());
        return res;
    }

    ScopedLLVMContext ctx(LLVMContextCreate());
    ScopedLLVMModule mod;
    const bool is_bitcode = (in_path.size() >= 3 && in_path.compare(in_path.size() - 3, 3, ".bc") == 0);
    if (is_bitcode) {
        int brc = LLVMParseBitcodeInContext2(ctx.ref, mem_buf, &mod.ref);
        LLVMDisposeMemoryBuffer(mem_buf);
        if (brc != 0) {
            res.error = "LLVMParseBitcodeInContext2 failed for " + in_path;
            emitDiagf(diag, DiagLevel::Error, "LoweringPipeline", "%s", res.error.c_str());
            return res;
        }
    } else {
        const char* buf_start = LLVMGetBufferStart(mem_buf);
        const size_t buf_size = LLVMGetBufferSize(mem_buf);
        if (buf_size >= 4 &&
            static_cast<unsigned char>(buf_start[0]) == 0x7f &&
            buf_start[1] == 'E' && buf_start[2] == 'L' && buf_start[3] == 'F') {
            LLVMDisposeMemoryBuffer(mem_buf);
            res.error = "Input '" + in_path +
                        "' is an ELF binary, not LLVM IR (.ll/.bc). "
                        "Pass '--lift-so <guest.so> <out_dir>' to lift a shared library.";
            emitDiagf(diag, DiagLevel::Error, "LoweringPipeline", "%s", res.error.c_str());
            return res;
        }
        if (LLVMParseIRInContext(ctx.ref, mem_buf, &mod.ref, &err_msg) != 0) {
            res.error = "LLVMParseIRInContext failed for " + in_path + ": " +
                        (err_msg ? err_msg : "unknown LLVM IR parse error");
            if (err_msg) LLVMDisposeMessage(err_msg);
            emitDiagf(diag, DiagLevel::Error, "LoweringPipeline", "%s", res.error.c_str());
            return res;
        }
    }

    return lowerParsedModuleToOutput(mod.ref, in_path, out_path, opts, diag);
}

} // namespace mali_bionic::lifter
