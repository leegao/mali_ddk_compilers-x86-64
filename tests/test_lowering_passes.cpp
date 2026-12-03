#include "lowering/aarch64_opt_passes.hpp"

#include <llvm-c/Core.h>
#include <llvm/AsmParser/Parser.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/SourceMgr.h>

#include <cassert>
#include <cstdio>
#include <memory>
#include <string>

static std::unique_ptr<llvm::Module> parseIR(llvm::LLVMContext &Ctx, const char *IR) {
    llvm::SMDiagnostic Err;
    auto M = llvm::parseAssemblyString(IR, Err, Ctx);
    if (!M) {
        Err.print("test_lowering_passes", llvm::errs());
        assert(false && "Failed to parse test LLVM IR");
    }
    return M;
}

static std::string printIR(llvm::Module &M) {
    std::string s;
    llvm::raw_string_ostream os(s);
    M.print(os, nullptr);
    return os.str();
}

static void testNzcvPredicateFusion() {
    const char *kIR = R"IR(
define i1 @test_signed_ge(i64 %a, i64 %b) {
entry:
  %r = sub i64 %a, %b
  %n = icmp slt i64 %r, 0
  %x1 = xor i64 %a, %b
  %x2 = xor i64 %a, %r
  %va = and i64 %x1, %x2
  %v = icmp slt i64 %va, 0
  %ge = icmp eq i1 %n, %v
  ret i1 %ge
}

define i1 @test_signed_gt(i64 %a, i64 %b) {
entry:
  %r = sub i64 %a, %b
  %n = icmp slt i64 %r, 0
  %z = icmp eq i64 %r, 0
  %nz = xor i1 %z, true
  %x1 = xor i64 %a, %b
  %x2 = xor i64 %a, %r
  %va = and i64 %x1, %x2
  %v = icmp slt i64 %va, 0
  %ge = icmp eq i1 %n, %v
  %gt = and i1 %nz, %ge
  ret i1 %gt
}

define i1 @test_unsigned_hi(i64 %a, i64 %b) {
entry:
  %c = icmp uge i64 %a, %b
  %ne = icmp ne i64 %a, %b
  %hi = and i1 %c, %ne
  ret i1 %hi
}

define i1 @test_nzcv_ge_unsimplified_not(i32 %a, i32 %b) {
entry:
  %r = sub i32 %a, %b
  %nb = xor i32 %b, -1
  %n = icmp slt i32 %r, 0
  %axb = xor i32 %a, %nb
  %naxb = xor i32 %axb, -1
  %axr = xor i32 %a, %r
  %vand = and i32 %naxb, %axr
  %v = icmp slt i32 %vand, 0
  %ge = icmp eq i1 %n, %v
  ret i1 %ge
}
)IR";

    llvm::LLVMContext Ctx;
    auto M = parseIR(Ctx, kIR);
    mali_bionic::AArch64OptPassConfig cfg;
    cfg.enable_nzcv_fusion = true;
    cfg.enable_lr_elision = false;
    cfg.enable_tail_call_devirt = false;

    mali_bionic::AArch64OptPassStats stats{};
    int rc = mali_bionic::runAArch64OptimizationPasses(llvm::wrap(M.get()), cfg, stats);
    assert(rc == 0);
    assert(stats.nzcv_predicates_fused >= 3);

    std::string out = printIR(*M);
    assert(out.find("icmp sge i64 %a, %b") != std::string::npos);
    assert(out.find("icmp sgt i64 %a, %b") != std::string::npos);
    assert(out.find("icmp ugt i64 %a, %b") != std::string::npos);
    assert(out.find("xor i64 %a, %b") == std::string::npos);
    std::printf("[PASS] testNzcvPredicateFusion (fused=%d)\n", stats.nzcv_predicates_fused);
}

static void testLinkRegisterElision() {
    const char *kIR = R"IR(
define void @leaf_fn(ptr %cpu) {
entry:
  %p0 = getelementptr inbounds i8, ptr %cpu, i64 0
  %v0 = load i64, ptr %p0, align 8
  %v1 = add i64 %v0, 42
  store i64 %v1, ptr %p0, align 8
  ret void
}

define void @nonleaf_fn(ptr %cpu) {
entry:
  %p30 = getelementptr inbounds i8, ptr %cpu, i64 240
  %lr = load i64, ptr %p30, align 8
  %p0 = getelementptr inbounds i8, ptr %cpu, i64 0
  store i64 %lr, ptr %p0, align 8
  ret void
}

define void @caller_fn(ptr %cpu) {
entry:
  %p30_a = getelementptr inbounds i8, ptr %cpu, i64 240
  store i64 4096, ptr %p30_a, align 8
  call void @leaf_fn(ptr %cpu)
  store i64 8192, ptr %p30_a, align 8
  call void @nonleaf_fn(ptr %cpu)
  store i64 12288, ptr %p30_a, align 8
  ret void
}
)IR";

    llvm::LLVMContext Ctx;
    auto M = parseIR(Ctx, kIR);
    mali_bionic::AArch64OptPassConfig cfg;
    cfg.enable_nzcv_fusion = false;
    cfg.enable_lr_elision = true;
    cfg.enable_tail_call_devirt = false;

    mali_bionic::AArch64OptPassStats stats{};
    int rc = mali_bionic::runAArch64OptimizationPasses(llvm::wrap(M.get()), cfg, stats);
    assert(rc == 0);
    assert(stats.link_register_stores_elided == 1);

    std::string out = printIR(*M);
    assert(out.find("store i64 4096") == std::string::npos);
    assert(out.find("store i64 8192") != std::string::npos);
    std::printf("[PASS] testLinkRegisterElision (elided=%d)\n", stats.link_register_stores_elided);
}

static void testTailCallDevirtualization() {
    const char *kIR = R"IR(
declare void @target_fn(ptr)

define void @tail_wrapper(ptr %cpu) {
entry:
  call void @target_fn(ptr %cpu)
  ret void
}
)IR";

    llvm::LLVMContext Ctx;
    auto M = parseIR(Ctx, kIR);
    mali_bionic::AArch64OptPassConfig cfg;
    cfg.enable_nzcv_fusion = false;
    cfg.enable_lr_elision = false;
    cfg.enable_tail_call_devirt = true;

    mali_bionic::AArch64OptPassStats stats{};
    int rc = mali_bionic::runAArch64OptimizationPasses(llvm::wrap(M.get()), cfg, stats);
    assert(rc == 0);
    assert(stats.tail_calls_promoted == 1);

    std::string out = printIR(*M);
    assert(out.find("musttail call void @target_fn(ptr %cpu)") != std::string::npos);
    std::printf("[PASS] testTailCallDevirtualization (promoted=%d)\n", stats.tail_calls_promoted);
}

static void testLinkRegisterElisionLiftedAllocaAndTrace() {
    const char *kIR = R"IR(
declare void @aot_so_trace_fn_enter(ptr, i64)
declare void @aot_so_trace_fn_exit(ptr, i64)

define void @lifted_leaf_with_alloca_and_trace(ptr %c) {
entry:
  %reg_x0 = alloca i64, align 8
  %reg_x30 = alloca i64, align 8
  %rl0 = getelementptr inbounds i8, ptr %c, i64 0
  %rv0 = load i64, ptr %rl0, align 8
  store i64 %rv0, ptr %reg_x0, align 8
  %rl30 = getelementptr inbounds i8, ptr %c, i64 240
  %rv30 = load i64, ptr %rl30, align 8
  store i64 %rv30, ptr %reg_x30, align 8
  call void @aot_so_trace_fn_enter(ptr %c, i64 4096)
  %x0 = load i64, ptr %reg_x0, align 8
  %add = add i64 %x0, 7
  store i64 %add, ptr %rl0, align 8
  call void @aot_so_trace_fn_exit(ptr %c, i64 4096)
  ret void
}

define void @lifted_caller_alloca_flush(ptr %c) {
entry:
  %reg_x30 = alloca i64, align 8
  store i64 65536, ptr %reg_x30, align 8
  %fv = load i64, ptr %reg_x30, align 8
  %fl = getelementptr inbounds i8, ptr %c, i64 240
  store i64 %fv, ptr %fl, align 8
  call void @lifted_leaf_with_alloca_and_trace(ptr %c)
  br label %exit_ret
exit_ret:
  call void @aot_so_trace_fn_exit(ptr %c, i64 65532)
  ret void
}
)IR";

    llvm::LLVMContext Ctx;
    auto M = parseIR(Ctx, kIR);
    mali_bionic::AArch64OptPassConfig cfg;
    cfg.enable_nzcv_fusion = false;
    cfg.enable_lr_elision = true;
    cfg.enable_tail_call_devirt = false;

    mali_bionic::AArch64OptPassStats stats{};
    int rc = mali_bionic::runAArch64OptimizationPasses(llvm::wrap(M.get()), cfg, stats);
    assert(rc == 0);
    assert(stats.link_register_stores_elided == 1);

    std::string out = printIR(*M);
    assert(out.find("store i64 %fv, ptr %fl") == std::string::npos);
    std::printf("[PASS] testLinkRegisterElisionLiftedAllocaAndTrace (elided=%d)\n",
                stats.link_register_stores_elided);
}

static void testCrossChunkLinkRegisterElision() {
    const char *kIR = R"IR(
declare void @aot_sub_00001000(ptr)
declare void @aot_sub_00002000(ptr)

define void @cross_chunk_caller(ptr %cpu) {
entry:
  %p30 = getelementptr inbounds i8, ptr %cpu, i64 240
  store i64 16384, ptr %p30, align 8
  call void @aot_sub_00001000(ptr %cpu)
  store i64 20480, ptr %p30, align 8
  call void @aot_sub_00002000(ptr %cpu)
  store i64 24576, ptr %p30, align 8
  ret void
}
)IR";

    llvm::LLVMContext Ctx;
    auto M = parseIR(Ctx, kIR);
    std::unordered_set<std::string> externalLeafSafe = {"aot_sub_00001000"};
    mali_bionic::AArch64OptPassConfig cfg;
    cfg.enable_nzcv_fusion = false;
    cfg.enable_lr_elision = true;
    cfg.enable_tail_call_devirt = false;
    cfg.external_leaf_safe_funcs = &externalLeafSafe;

    mali_bionic::AArch64OptPassStats stats{};
    int rc = mali_bionic::runAArch64OptimizationPasses(llvm::wrap(M.get()), cfg, stats);
    assert(rc == 0);
    assert(stats.link_register_stores_elided == 1);

    std::string out = printIR(*M);
    assert(out.find("store i64 16384") == std::string::npos);
    assert(out.find("store i64 20480") != std::string::npos);
    std::printf("[PASS] testCrossChunkLinkRegisterElision (elided=%d)\n",
                stats.link_register_stores_elided);
}

static void testCrossChunkMustTailPromotion() {
    const char *ir = R"IR(
declare void @ext_tail_ok(ptr)
declare void @ext_tail_blocked(ptr)

define void @caller_ok(ptr %cpu) {
  call void @ext_tail_ok(ptr %cpu)
  ret void
}

define void @caller_blocked(ptr %cpu) {
  call void @ext_tail_blocked(ptr %cpu)
  ret void
}
)IR";
    llvm::LLVMContext ctx;
    auto mod = parseIR(ctx, ir);
    assert(mod != nullptr);
    std::unordered_set<std::string> allowed = {"ext_tail_ok"};
    mali_bionic::AArch64OptPassConfig cfg;
    cfg.enable_nzcv_fusion = false;
    cfg.enable_lr_elision = false;
    cfg.enable_tail_call_devirt = true;
    cfg.external_musttail_safe_funcs = &allowed;
    mali_bionic::AArch64OptPassStats stats;
    mali_bionic::runAArch64OptimizationPasses(llvm::wrap(mod.get()), cfg, stats);
    assert(stats.tail_calls_promoted == 1);
    std::printf("  [PASS] testCrossChunkMustTailPromotion (promoted=%d)\n", stats.tail_calls_promoted);
}

int main() {
    testNzcvPredicateFusion();
    testLinkRegisterElision();
    testLinkRegisterElisionLiftedAllocaAndTrace();
    testCrossChunkLinkRegisterElision();
    testCrossChunkMustTailPromotion();
    testTailCallDevirtualization();
    std::printf("[PASS] test_lowering_passes\n");
    return 0;
}
