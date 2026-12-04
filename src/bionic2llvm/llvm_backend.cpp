// Unified bionic2llvm Static LLVM-21 Backend Bridge Implementation (src/bionic2llvm/llvm_backend.cpp)
//
// Directly calls LLVM-21 C APIs (statically linked from third_party/prebuilts/llvm-21).

#include "llvm_backend.hpp"
#include "lowering/lowering_pipeline.hpp"

#include <llvm-c/Analysis.h>
#include <llvm-c/BitWriter.h>
#include <llvm-c/Core.h>
#include <llvm-c/Disassembler.h>
#include <llvm-c/Error.h>
#include <llvm-c/IRReader.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>


#if defined(__GLIBC__) && (__GLIBC__ == 2 && __GLIBC_MINOR__ < 38)
extern "C" {
__attribute__((weak)) long __isoc23_strtol(const char* nptr, char** endptr, int base) {
    return std::strtol(nptr, endptr, base);
}
__attribute__((weak)) long long __isoc23_strtoll(const char* nptr, char** endptr, int base) {
    return std::strtoll(nptr, endptr, base);
}
__attribute__((weak)) unsigned long __isoc23_strtoul(const char* nptr, char** endptr, int base) {
    return std::strtoul(nptr, endptr, base);
}
__attribute__((weak)) unsigned long long __isoc23_strtoull(const char* nptr, char** endptr, int base) {
    return std::strtoull(nptr, endptr, base);
}
}
#endif

namespace mali_bionic::lifter {

std::string default_host_triple() {
#if defined(__aarch64__)
    return "aarch64-unknown-linux-gnu";
#else
    return "x86_64-pc-linux-gnu";
#endif
}

LibLLVM& LibLLVM::instance() {
    static LibLLVM inst;
    return inst;
}

LibLLVM::LibLLVM() {
    mali_bionic::lifter::ensureLlvmTargetsInitialized();
}

bool LibLLVM::process_ir(const std::string& ir_text, const std::string& module_id,
                         bool verify, const std::string& opt_pipeline,
                         std::string* out_optimized_ll,
                         const std::string& out_bc_path,
                         const std::string& out_obj_path,
                         const std::string& target_triple,
                         const std::string& cpu_arch,
                         std::string* out_error) const {
    mali_bionic::lifter::LoweringOptions opts;
    opts.mode = mali_bionic::lifter::LoweringMode::KernelModuleKo;
    opts.target_triple = target_triple;
    opts.cpu_arch = cpu_arch;
    opts.opt_pipeline = opt_pipeline;
    opts.verify_module = verify;
    opts.out_bc_path = out_bc_path;
    opts.capture_optimized_ll = (out_optimized_ll != nullptr);

    auto res = mali_bionic::lifter::lowerIrTextToOutput(
        ir_text, module_id, out_obj_path, opts, mali_bionic::lifter::nullDiagnosticSink());
    if (!res.ok) {
        if (out_error) *out_error = res.error;
        mali_bionic::lifter::emitDiagf(mali_bionic::lifter::defaultStderrSink(), mali_bionic::lifter::DiagLevel::Error, "LibLLVM::process_ir", "%s", res.error.c_str());
        return false;
    }
    if (out_optimized_ll) {
        *out_optimized_ll = std::move(res.optimized_ll);
    }
    return true;
}


BackendResult process_module(
    const std::string& ir_text,
    const std::string& target_triple,
    bool verify,
    const std::string& opt_pipeline,
    const std::string& out_ll_path,
    const std::string& out_bc_path,
    const std::string& out_obj_path) {
    BackendResult res;
    mali_bionic::lifter::LoweringOptions opts;
    opts.mode = mali_bionic::lifter::LoweringMode::KernelModuleKo;
    opts.target_triple = target_triple;
    opts.opt_pipeline = opt_pipeline;
    opts.verify_module = verify;
    opts.out_bc_path = out_bc_path;
    opts.capture_optimized_ll = !out_ll_path.empty();

    auto lr = mali_bionic::lifter::lowerIrTextToOutput(
        ir_text, "bionic2llvm_module", out_obj_path, opts,
        mali_bionic::lifter::nullDiagnosticSink());
    if (!lr.ok) {
        res.ok = false;
        res.error_message = lr.error;
        return res;
    }
    if (!out_ll_path.empty()) {
        std::ofstream ofs(out_ll_path);
        if (!ofs) {
            res.ok = false;
            res.error_message = "Failed to open output .ll path: " + out_ll_path;
            return res;
        }
        ofs << lr.optimized_ll;
    }
    res.optimized_ir = std::move(lr.optimized_ll);
    res.ok = true;
    return res;
}

std::string LibLLVM::disassemble_aarch64_inst(uint64_t pc, uint32_t word) const {
    static std::mutex mtx;
    std::lock_guard<std::mutex> lk(mtx);
    static LLVMDisasmContextRef dcr = LLVMCreateDisasm(
        "aarch64-unknown-linux-gnu", nullptr, 0, nullptr, nullptr);
    if (!dcr) {
        char fallback[32];
        std::snprintf(fallback, sizeof(fallback), ".word 0x%08x", word);
        return fallback;
    }
    char buf[160] = {0};
    uint8_t bytes[4] = {
        static_cast<uint8_t>(word & 0xFFu),
        static_cast<uint8_t>((word >> 8) & 0xFFu),
        static_cast<uint8_t>((word >> 16) & 0xFFu),
        static_cast<uint8_t>((word >> 24) & 0xFFu),
    };
    size_t sz = LLVMDisasmInstruction(dcr, bytes, 4, pc, buf, sizeof(buf));
    if (sz == 0) {
        std::snprintf(buf, sizeof(buf), "\t.word\t0x%08x", word);
    }
    std::string s = buf;
    while (!s.empty() && (s.front() == '\t' || s.front() == ' ')) {
        s.erase(s.begin());
    }
    for (char& c : s) {
        if (c == '\t') c = ' ';
    }
    return s;
}

std::string LibLLVM::disassemble_aarch64_function(const std::string& fn_name,
                                                  uint64_t entry_pc, uint64_t end_pc,
                                                  const std::vector<uint32_t>& words,
                                                  uint64_t text_base) const {
    std::ostringstream os;
    char hdr[160];
    std::snprintf(hdr, sizeof(hdr), "; Function %s [0x%09" PRIx64 "..0x%09" PRIx64 ")\n%s:\n",
                  fn_name.c_str(), entry_pc, end_pc, fn_name.c_str());
    os << hdr;
    for (uint64_t pc = entry_pc; pc < end_pc; pc += 4) {
        uint32_t w = words[(pc - text_base) / 4];
        std::string asm_str = disassemble_aarch64_inst(pc, w);
        char line[256];
        std::snprintf(line, sizeof(line), "  0x%09" PRIx64 ":  %08x    %s\n", pc, w, asm_str.c_str());
        os << line;
    }
    os << "\n";
    return os.str();
}

} // namespace mali_bionic::lifter
