// Phase H5 unit & equivalence test:
// 1. Verifies native LLVM 21 NewPM GuestStackAlignmentNewPMPass upgrades
//    under-aligned %reg_sp-derived guest stack loads/stores directly on LLVM IR.
// 2. Verifies LiftingSession::lowerInMemoryModule() produces byte-identical
//    lowered LLVM IR and byte-identical x86-64 ELF .o files compared to the
//    traditional on-disk `.ll` serialize/re-parse round-trip.

#include "driver/diagnostic_sink.hpp"
#include "driver/lifting_session.hpp"
#include "ir/lifted_ir.hpp"
#include "lifting/aarch64_ir_lifter.hpp"
#include "lowering/bionic_llvm_passes.hpp"

#include <llvm-c/Core.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm-c/IRReader.h>
#include <llvm-c/Target.h>

#include <cstdlib>
#define H5_CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "H5_CHECK failed at line %d: %s\n", __LINE__, #cond); std::abort(); } } while (0)
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::string readFileBytes(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    H5_CHECK(ifs.good());
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void testGuestStackAlignmentNewPM() {
    const char* ir = R"(
define void @test_sp_align(ptr %c) {
entry:
  %reg_sp = alloca i64, align 8
  store i64 4096, ptr %reg_sp, align 8
  %sp0 = load i64, ptr %reg_sp, align 8
  %a0 = add i64 %sp0, 16
  %p0 = inttoptr i64 %a0 to ptr
  store i64 42, ptr %p0, align 1
  %sp1 = load i64, ptr %reg_sp, align 8
  %a1 = add i64 %sp1, 24
  %p1 = inttoptr i64 %a1 to ptr
  %v1 = load i64, ptr %p1, align 1
  ret void
}
)";
    LLVMContextRef ctx = LLVMContextCreate();
    LLVMMemoryBufferRef mem = LLVMCreateMemoryBufferWithMemoryRangeCopy(ir, std::char_traits<char>::length(ir), "sp_test");
    LLVMModuleRef mod = nullptr;
    char* err = nullptr;
    H5_CHECK(LLVMParseIRInContext(ctx, mem, &mod, &err) == 0);
    int upgraded = mali_bionic::runGuestStackAlignmentNewPMPass(*llvm::unwrap(mod));
    H5_CHECK(upgraded == 2);

    char* printed = LLVMPrintModuleToString(mod);
    std::string out(printed);
    LLVMDisposeMessage(printed);
    H5_CHECK(out.find("store i64 42, ptr %p0, align 16") != std::string::npos);
    H5_CHECK(out.find("load i64, ptr %p1, align 8") != std::string::npos);

    LLVMDisposeModule(mod);
    LLVMContextDispose(ctx);
    std::printf("[PASS] testGuestStackAlignmentNewPM (upgraded=%d)\n", upgraded);
}

void testDirectVsTextLoweringEquivalence() {
    using namespace mali_bionic;
    using namespace mali_bionic::lifter;

    // Tiny AArch64 function:
    //   0x00: sub sp, sp, #32       (0xd10083ff)
    //   0x04: str x0, [sp, #16]     (0xf9000be0)
    //   0x08: ldr x1, [sp, #16]     (0xf9400be1)
    //   0x0c: add x0, x1, #7        (0x91001c20)
    //   0x10: add sp, sp, #32       (0x910083ff)
    //   0x14: ret                   (0xd65f03c0)
    const std::vector<uint32_t> code = {
        0xd10083ffU, 0xf9000be0U, 0xf9400be1U,
        0x91001c20U, 0x910083ffU, 0xd65f03c0U,
    };

    class MemView final : public AArch64GuestImageView {
    public:
        explicit MemView(const std::vector<uint32_t>& insns) : insns_(insns) {}
        uint32_t readInsn(uint64_t pc) const override {
            size_t idx = static_cast<size_t>(pc / 4);
            return idx < insns_.size() ? insns_[idx] : 0xd503201fU;
        }
        uint64_t getFuncExtent(uint64_t) const override { return insns_.size() * 4ULL; }
        uint64_t findFuncStart(uint64_t) const override { return 0; }
        std::string getFuncName(uint64_t) const override { return "direct_vs_text_fn"; }
        std::vector<uint64_t> detectJumpTable(
            uint64_t, uint64_t, uint64_t,
            const std::vector<uint64_t>&,
            const std::map<uint64_t, std::vector<uint64_t>>&) const override { return {}; }
    private:
        const std::vector<uint32_t>& insns_;
    };

    MemView view(code);
    ForeignFunctionRegistry freg;
    LifterConfig cfg;
    cfg.prefix = "h5test";
    cfg.direct_llvm_lowering = true;

    AArch64ToLLVMIRLiftingPass lifter(view, cfg, freg, nullptr, false);
    lifter.func_set.insert(0ULL);
    Module mod("h5_direct_vs_text", "x86_64-pc-linux-gnu");
    auto* fn = mod.create_function("h5test_sub_00000000", 0ULL, code.size() * 4ULL);
    lifter.liftFunction(0ULL, mod, fn);
    // llvm::Module is the single canonical IR (Wave v58-B).
    lifter.populateModuleHeader(mod, {0ULL}, false);
    AArch64ToLLVMIRLiftingPass::runLifterLoweringPasses(mod);

    const auto tmp = std::filesystem::temp_directory_path() / "bionic2llvm_h5_direct_vs_text";
    std::filesystem::create_directories(tmp);
    const auto disk_ll = tmp / "disk_in.ll";
    const auto text_out_ll = tmp / "text_out.ll";
    const auto direct_out_ll = tmp / "direct_out.ll";
    const auto text_out_o = tmp / "text_out.o";
    const auto direct_out_o = tmp / "direct_out.o";

    LiftingSession session(cfg, nullptr, nullDiagnosticSink());

    // Path 1: Traditional on-disk .ll serialize -> read -> parse -> lower
    H5_CHECK(mod.serialize_to_file(disk_ll.string()));
    auto runFromDisk = [&](const std::filesystem::path& out_p, bool emit_ll) {
        LLVMInitializeX86TargetInfo();
        LLVMInitializeX86Target();
        LLVMInitializeX86TargetMC();
        LLVMInitializeX86AsmPrinter();
        LLVMInitializeX86AsmParser();
        LLVMContextRef ctx = LLVMContextCreate();
        LLVMMemoryBufferRef mb = nullptr;
        char* err = nullptr;
        H5_CHECK(LLVMCreateMemoryBufferWithContentsOfFile(disk_ll.c_str(), &mb, &err) == 0);
        LLVMModuleRef lmod = nullptr;
        H5_CHECK(LLVMParseIRInContext(ctx, mb, &lmod, &err) == 0);
        H5_CHECK(session.lowerAndEmitModule(*llvm::unwrap(lmod), out_p.c_str(), emit_ll, true, nullptr, true) == 0);
        LLVMDisposeModule(lmod);
        LLVMContextDispose(ctx);
    };
    runFromDisk(text_out_ll, true);
    runFromDisk(text_out_o, false);

    // Path 2: Direct in-memory LiftingSession::lowerInMemoryModule()
    H5_CHECK(session.lowerInMemoryModule(mod, direct_out_ll.c_str(), true, true, nullptr, true) == 0);
    H5_CHECK(session.lowerInMemoryModule(mod, direct_out_o.c_str(), false, true, nullptr, true) == 0);

    auto stripModuleIdLine = [](const std::string& ir) {
        size_t nl = ir.find('\n');
        return (nl != std::string::npos && ir.rfind("; ModuleID =", 0) == 0) ? ir.substr(nl + 1) : ir;
    };
    const std::string ll_text = stripModuleIdLine(readFileBytes(text_out_ll));
    const std::string ll_direct = stripModuleIdLine(readFileBytes(direct_out_ll));
    H5_CHECK(!ll_text.empty());
    H5_CHECK(ll_text == ll_direct);

    const std::string obj_text = readFileBytes(text_out_o);
    const std::string obj_direct = readFileBytes(direct_out_o);
    H5_CHECK(obj_text.size() > 64);
    H5_CHECK(obj_text == obj_direct);

    std::filesystem::remove_all(tmp);
    std::printf("[PASS] testDirectVsTextLoweringEquivalence (IR=%zu B, ELF=%zu B, byte-identical)\n",
                ll_direct.size(), obj_direct.size());
}

} // namespace

void testRetainedLlvmModuleZeroParseFastPath() {
    using namespace mali_bionic;
    using namespace mali_bionic::lifter;

    const std::vector<uint32_t> code = {
        0xd10083ffU, 0xf9000be0U, 0xf9400be1U,
        0x91001c20U, 0x910083ffU, 0xd65f03c0U,
    };

    class MemView final : public AArch64GuestImageView {
    public:
        explicit MemView(const std::vector<uint32_t>& insns) : insns_(insns) {}
        uint32_t readInsn(uint64_t pc) const override {
            size_t idx = static_cast<size_t>(pc / 4);
            return idx < insns_.size() ? insns_[idx] : 0xd503201fU;
        }
        uint64_t getFuncExtent(uint64_t) const override { return insns_.size() * 4ULL; }
        uint64_t findFuncStart(uint64_t) const override { return 0; }
        std::string getFuncName(uint64_t) const override { return "retained_direct_fn"; }
        std::vector<uint64_t> detectJumpTable(
            uint64_t, uint64_t, uint64_t,
            const std::vector<uint64_t>&,
            const std::map<uint64_t, std::vector<uint64_t>>&) const override { return {}; }
    private:
        const std::vector<uint32_t>& insns_;
    };

    MemView view(code);
    ForeignFunctionRegistry freg;
    LifterConfig cfg;
    cfg.prefix = "h5direct";
    cfg.emit_debug_info = false;

    AArch64ToLLVMIRLiftingPass lifter(view, cfg, freg, nullptr, false);
    lifter.func_set.insert(0ULL);
    Module mod("h5_retained_direct", "x86_64-pc-linux-gnu");
    auto* fn = mod.create_function("h5direct_sub_00000000", 0ULL, code.size() * 4ULL);
    lifter.liftFunction(0ULL, mod, fn);
    lifter.populateModuleHeader(mod, {0ULL}, false);
    AArch64ToLLVMIRLiftingPass::runLifterLoweringPasses(mod);
    H5_CHECK(mod.has_complete_llvm_module());

    const auto tmp = std::filesystem::temp_directory_path() / "bionic2llvm_v51_retained_direct";
    std::filesystem::create_directories(tmp);
    const auto direct_o = tmp / "direct.o";
    const auto text_o = tmp / "text.o";

    LiftingSession session(cfg, nullptr, nullDiagnosticSink());
    const uint64_t before = LiftingSession::directModuleLoweringsCount();
    H5_CHECK(session.lowerInMemoryModule(mod, direct_o.c_str(), false, true, nullptr, true) == 0);
    const uint64_t after = LiftingSession::directModuleLoweringsCount();
    H5_CHECK(after == before + 1);
    H5_CHECK(!mod.has_complete_llvm_module()); // consumed; second call falls back cleanly

    // Second call uses text fallback and produces byte-identical ELF object.
    H5_CHECK(session.lowerInMemoryModule(mod, text_o.c_str(), false, true, nullptr, true) == 0);
    H5_CHECK(LiftingSession::directModuleLoweringsCount() == after);

    const std::string obj_direct = readFileBytes(direct_o);
    const std::string obj_text = readFileBytes(text_o);
    H5_CHECK(obj_direct.size() > 64);
    H5_CHECK(obj_direct == obj_text);

    std::filesystem::remove_all(tmp);
    std::printf("[PASS] testRetainedLlvmModuleZeroParseFastPath (direct_hits=%llu, ELF=%zu B, byte-identical)\n",
                static_cast<unsigned long long>(after), obj_direct.size());
}


void testNativeLlvmEmittersKeepCompleteModule() {
    using namespace mali_bionic;
    using namespace mali_bionic::lifter;

    Module mod("v57_native_emitters", "x86_64-pc-linux-gnu");
    mod.emit_debug_info = false;
    auto* fn = mod.create_function("v57_test_all_6", 0ULL, 16ULL);
    auto* entry = fn->create_block("entry", 0ULL);
    auto* case0 = fn->create_block("case0", 4ULL);
    auto* case1 = fn->create_block("case1", 8ULL);
    auto* merge = fn->create_block("merge", 12ULL);

    IRBuilder b(fn, entry);
    Value cpu = Value::cpu_ptr();
    Value x0_ptr = b.CreateGEP_i8(cpu, 0, "x0p");
    Value x0 = b.CreateLoad(TypeKind::Int64, x0_ptr, 8, OpTag::RawIR, "x0");
    Value f0 = b.bitcast(x0, TypeKind::Double);
    Value fneg_v = b.CreateFNeg(TypeKind::Double, f0, "fneg");
    Value fcmp_v = b.fcmp("olt", TypeKind::Double, fneg_v, f0, "fcmp");
    Value v_ptr = b.CreateGEP_i8(cpu, 512, "vp");
    Value v0 = b.CreateLoad(TypeKind::Vec2xI64, v_ptr, 16, OpTag::RawIR, "v0");
    Value lane = b.CreateExtractElementDyn(TypeKind::Vec2xI64, TypeKind::Int64, v0, Value::imm_i32(1), "lane");
    (void)fcmp_v;
    b.CreateSwitch(x0, "case1", {{0ULL, "case0"}});

    b.set_insert_point(case0);
    b.CreateBr("merge", 12ULL);

    b.set_insert_point(case1);
    Value fn_ptr = b.CreateIntToPtr(lane, "fp");
    b.CreateVoidCallPtr(fn_ptr, {cpu});
    b.CreateBr("merge", 12ULL);

    b.set_insert_point(merge);
    Value phi_v = b.CreatePhi(TypeKind::Int64, {{Value::imm_u64(1), "case0"}, {Value::imm_u64(2), "case1"}}, "phi");
    b.CreateStore(phi_v, x0_ptr, 8);
    b.CreateRetVoid();

    H5_CHECK(mod.has_complete_llvm_module());
    H5_CHECK(!llvm::verifyModule(mod.raw_module()));

    const auto tmp = std::filesystem::temp_directory_path() / "bionic2llvm_v57_native_emitters";
    std::filesystem::create_directories(tmp);
    const auto out_o = tmp / "native6.o";
    LifterConfig cfg;
    cfg.emit_debug_info = false;
    LiftingSession session(cfg, nullptr, nullDiagnosticSink());
    const uint64_t before = LiftingSession::directModuleLoweringsCount();
    H5_CHECK(session.lowerInMemoryModule(mod, out_o.c_str(), false, true, nullptr, true) == 0);
    H5_CHECK(LiftingSession::directModuleLoweringsCount() == before + 1);
    H5_CHECK(readFileBytes(out_o).size() > 64);
    std::filesystem::remove_all(tmp);
    std::printf("[PASS] testNativeLlvmEmittersKeepCompleteModule (FNeg, FCmp, ExtractElementDyn, Switch, CallPtr, Phi -> direct llvm::Module)\n");
}


static void testNativeDebugInfoDirectLowering() {
    using namespace mali_bionic::lifter;
    Module mod("v58b_di_test", "x86_64-unknown-linux-gnu");
    mod.emit_debug_info = true;
    mod.debug_default_file = "test_guest.c";
    mod.debug_line_map[0x1000] = {"test_guest.c", 42, 1};
    mod.debug_line_map[0x1004] = {"test_guest.c", 43, 1};

    auto* fn = mod.create_function("test_di_fn", 0x1000, 0x1008);
    auto* entry = fn->create_block("entry", 0x1000);
    IRBuilder b(fn, entry);
    b.emit_guest_marker(0x1000, 0xD503201FU);
    auto x0 = b.read_arch_reg(0, TypeKind::Int64);
    b.emit_guest_marker(0x1004, 0xD65F03C0U);
    b.write_arch_reg(0, b.CreateAdd(TypeKind::Int64, x0, Value::imm_u64(1)));
    b.CreateRetVoid();

    H5_CHECK(mod.has_complete_llvm_module());
    std::string ir = mod.serialize();
    H5_CHECK(ir.find("!DISubprogram") != std::string::npos);
    H5_CHECK(ir.find("!DILocation(line: 42") != std::string::npos);
    H5_CHECK(!llvm::verifyModule(mod.raw_module()));

    const auto tmp = std::filesystem::temp_directory_path() / "bionic2llvm_v58b_di_direct";
    std::filesystem::create_directories(tmp);
    const auto out_o = tmp / "di_direct.o";
    mali_bionic::LifterConfig cfg;
    cfg.emit_debug_info = true;
    LiftingSession session(cfg, nullptr, nullDiagnosticSink());
    const uint64_t before = LiftingSession::directModuleLoweringsCount();
    H5_CHECK(session.lowerInMemoryModule(mod, out_o.c_str(), false, true, nullptr, true) == 0);
    H5_CHECK(LiftingSession::directModuleLoweringsCount() == before + 1);
    H5_CHECK(readFileBytes(out_o).size() > 64);
    std::filesystem::remove_all(tmp);
    std::printf("[PASS] testNativeDebugInfoDirectLowering (DIBuilder + in-memory lowering verified)\n");
}

int main() {
    testNativeDebugInfoDirectLowering();
    testGuestStackAlignmentNewPM();
    testDirectVsTextLoweringEquivalence();
    testRetainedLlvmModuleZeroParseFastPath();
    testNativeLlvmEmittersKeepCompleteModule();
    {
        using namespace mali_bionic::lifter;
        Module mod("excl_tls_direct", "x86_64-pc-linux-gnu");
        mod.uses_excl_monitor = true;
        Function* fn = mod.create_function("aot_excl_test", 0x5000, 0x5010);
        BasicBlock* bb = fn->create_block("entry");
        IRBuilder B(fn, bb);
        B.CreateRetVoid();
        mod.finalize_for_lowering();
        llvm::Module& raw = mod.raw_module();
        for (const char* sym : {"__aot_excl_valid", "__aot_excl_addr", "__aot_excl_val"}) {
            llvm::GlobalVariable* gv = raw.getNamedGlobal(sym);
            H5_CHECK(gv != nullptr);
            H5_CHECK(!gv->isDeclaration());
            H5_CHECK(gv->isThreadLocal());
            H5_CHECK(gv->getLinkage() == llvm::GlobalValue::LinkOnceODRLinkage);
        }
        std::printf("[PASS] testExclMonitorTlsMaterializedInMemory (all 3 LinkOnceODR TLS globals defined)\n");
    }
    return 0;
}
