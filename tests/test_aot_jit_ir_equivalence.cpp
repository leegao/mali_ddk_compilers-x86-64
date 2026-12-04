// Verifies that LiftingSession produces byte-identical lowered IR across AOT and JIT
// session configurations when lifting the same AArch64 function.
#include "driver/diagnostic_sink.hpp"
#include "driver/lifting_session.hpp"
#include "lifting/elf_callgraph.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace mali_bionic;
using namespace mali_bionic::lifter;

int main() {
    // Build a minimal in-memory synthetic guest ELF image in ELF64LoaderAndCallGraphPass
    // containing a 3-instruction AArch64 leaf function:
    //   0x1000: add x0, x0, x1   (0x8b010000)
    //   0x1004: sub x0, x0, #7   (0xd1001c00)
    //   0x1008: ret              (0xd65f03c0)
    ELF64LoaderAndCallGraphPass loader;
    loader.image_base = 0x400000000ULL;
    loader.elf.assign(0x2000, 0);
    const uint32_t insns[3] = {0x8b010000U, 0xd1001c00U, 0xd65f03c0U};
    std::memcpy(&loader.elf[0x1000], insns, sizeof(insns));
    loader.text_ranges.push_back({0x1000ULL, 0x100cULL});
    loader.func_by_addr[0x1000ULL] = {"test_add_sub", 12U};
    loader.sorted_fstarts.push_back(0x1000ULL);
    loader.closure_funcs.push_back(0x1000ULL);
    loader.leaf_safe_funcs.insert(0x1000ULL);

    LifterConfig aot_cfg;
    aot_cfg.prefix = "aot";
    aot_cfg.image_base = loader.image_base;
    aot_cfg.is_jit_module = false;

    LifterConfig jit_cfg = aot_cfg;
    jit_cfg.is_jit_module = true;

    LiftingSession aot_session(aot_cfg, nullptr, nullDiagnosticSink());
    LiftingSession jit_session(jit_cfg, nullptr, nullDiagnosticSink());

    std::map<std::string, size_t> empty_plt;
    auto aot_mod = aot_session.liftFunctionsToModule(
        loader, {0x1000ULL}, {0x1000ULL}, empty_plt, "equiv_probe", false);
    auto jit_mod = jit_session.liftFunctionsToModule(
        loader, {0x1000ULL}, {0x1000ULL}, empty_plt, "equiv_probe", false);

    std::string aot_ir = aot_mod->serialize();
    std::string jit_ir = jit_mod->serialize();

    assert(!aot_ir.empty());
    assert(!jit_ir.empty());
    assert(aot_ir.find("define dso_local void @aot_sub_00001000(") != std::string::npos);
    // JIT mode emits a single entry hook call (`mali_jit_on_enter`); everything else
    // (headers, lifted instructions, and lowering pass output) must be byte-identical.
    assert(aot_ir.find("call void @mali_jit_on_enter") == std::string::npos);
    size_t hook_pos = jit_ir.find("call void @mali_jit_on_enter(");
    assert(hook_pos != std::string::npos);
    size_t line_start = jit_ir.rfind('\n', hook_pos);
    size_t line_end = jit_ir.find('\n', hook_pos);
    assert(line_start != std::string::npos && line_end != std::string::npos);
    std::string jit_ir_norm = jit_ir;
    jit_ir_norm.erase(line_start + 1, line_end - line_start);
    // Strip `declare void @mali_jit_on_enter(...)` from both IR strings (its position
    // differs depending on whether llvm::Module materialized it for a call or extra_decls emitted it).
    auto stripJitEnterDecl = [](std::string& ir) {
        size_t decl_pos = ir.find("declare void @mali_jit_on_enter(");
        if (decl_pos != std::string::npos) {
            size_t ds = ir.rfind('\n', decl_pos);
            size_t de = ir.find('\n', decl_pos);
            if (ds != std::string::npos && de != std::string::npos) {
                ir.erase(ds + 1, de - ds);
                while (ir.find("\n\n\n") != std::string::npos) {
                    ir.replace(ir.find("\n\n\n"), 3, "\n\n");
                }
            }
        }
    };
    std::string aot_ir_norm = aot_ir;
    stripJitEnterDecl(aot_ir_norm);
    stripJitEnterDecl(jit_ir_norm);
    assert(aot_ir_norm == jit_ir_norm);

    std::printf("[PASS] test_aot_jit_ir_equivalence (AOT and JIT LiftingSession IR byte-identical, %zu bytes)\n",
                aot_ir.size());
    return 0;
}
