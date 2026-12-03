#include "lifting/aarch64_ir_lifter.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace mali_bionic {

bool AArch64ToLLVMIRLiftingPass::lift_system(IRBuilder &builder, const DecodedAArch64Insn &inst, const FunctionLiftContext &ctx) {
    const IRValue cpu = IRValue::cpu_ptr();
    switch (inst.kind) {
        case AArch64OpcodeKind::Hint:
            if (inst.is_pac_bti_hint) {
                builder.CreateVoidCall("llvm.mali.arm64.hint", {IRValue::imm_i32(inst.imm)});
            }
            return true;
        case AArch64OpcodeKind::Mrs: {
            const IRValue tp = builder.CreateCall(
                IRType::Int64, "llvm.mali.arm64.mrs",
                {cpu, IRValue::imm_i32(static_cast<int64_t>(inst.sys_reg))},
                "mrs_val", IROpTag::RawIR);
            storeGpr(inst.rd, tp, true);
            return true;
        }
        case AArch64OpcodeKind::DcZva:
            builder.CreateVoidCall("llvm.mali.arm64.dc_zva", {loadGpr(inst.rd, true)});
            return true;
        case AArch64OpcodeKind::Barrier:
            if (inst.sub_op == 2U) {
                // CLREX clears the per-thread exclusive reservation monitor.
                builder.CreateTlsStore(IRType::Int8, IRValue::imm(IRType::Int8, 0), "__aot_excl_valid", 1);
            } else if (inst.sub_op == 3U) {
                // DSB always enforces full system/shareability completion ordering.
                builder.CreateFence(mali_bionic::lifter::AtomicOrdering::SequentiallyConsistent);
            } else if (inst.sub_op == 0U) {
                // DMB: map CRm[1:0] (LD=1, ST=2, SY/full=3) to the tightest sound LLVM fence.
                const uint8_t access_bits = inst.barrier_opt & 0x3U;
                if (access_bits == 0x1U) {
                    builder.CreateFence(mali_bionic::lifter::AtomicOrdering::Acquire);
                } else if (access_bits == 0x2U) {
                    builder.CreateFence(mali_bionic::lifter::AtomicOrdering::Release);
                } else {
                    builder.CreateFence(mali_bionic::lifter::AtomicOrdering::SequentiallyConsistent);
                }
            } else if (inst.sub_op == 1U) {
                // ISB: prevent compiler hoisting of sysreg reads and notify any active plugin.
                builder.CreateFence(mali_bionic::lifter::AtomicOrdering::AcquireRelease);
                if (plugin) {
                    auto ectx = makeEmitContext(ctx);
                    plugin->onIsb(ectx, inst);
                }
            }
            return true;
        case AArch64OpcodeKind::Msr:
        case AArch64OpcodeKind::Svc:
        case AArch64OpcodeKind::Brk:
            return true;
        default:
            return false;
    }
}

bool AArch64ToLLVMIRLiftingPass::lift_branch_sys(IRBuilder &builder, const DecodedAArch64Insn &inst,
                                                 const FunctionLiftContext &ctx, bool &terminated) {
    namespace abi = mali_bionic::lifter::abi;
    const uint64_t pc = inst.pc;
    const IRValue cpu = IRValue::cpu_ptr();

    if ((inst.kind == AArch64OpcodeKind::BranchUncond || inst.kind == AArch64OpcodeKind::BranchLink) &&
        inst.has_branch_target) {
        const uint64_t target = inst.branch_target;
        if (inst.kind == AArch64OpcodeKind::BranchLink) {
            storeGpr(mali_bionic::lifter::regs::LR, IRValue::imm_u64(cfg.image_base + pc + 4), true);
            if (plugin) {
                LifterEmitContext ec = makeEmitContext(ctx);
                if (plugin->tryEmitCall(ec, inst, false)) return true;
            }
            if (foreign_reg && foreign_reg->hasRva(target)) {
                emitCallToTarget(target, pc);
            } else {
                flushState(builder, abi::kCallFlushGprMask, true, abi::kArgFprCount, ctx.used_gpr_mask);
                emitCallToTarget(target, pc);
                reloadState(builder, abi::kArgGprMask, false, abi::kArgFprCount, ctx.used_gpr_mask);
            }
            return true;
        }
        if (target >= ctx.faddr && target < ctx.end_addr) {
            if (plugin) {
                LifterEmitContext ec = makeEmitContext(ctx);
                plugin->onBeforeBlockTerminator(ec);
            }
            builder.CreateBr(bbLabel(target), target);
        } else {
            bool handled_by_plugin = false;
            if (plugin) {
                LifterEmitContext ec = makeEmitContext(ctx);
                handled_by_plugin = plugin->tryEmitCall(ec, inst, true);
            }
            if (!handled_by_plugin) {
                if (foreign_reg && foreign_reg->hasRva(target)) {
                    emitCallToTarget(target, pc);
                    builder.CreateBr("exit_ret", ctx.end_addr);
                } else {
                    flushState(builder, abi::kTailCallFlushGprMask, true, abi::kPreservedAndArgFprCount, ctx.used_gpr_mask);
                    if (instrument_calls) {
                        builder.CreateVoidCall("aot_so_trace_fn_exit",
                                               {IRValue::cpu_ptr(), IRValue::imm_u64(cfg.image_base + ctx.faddr),
                                                IRValue::global_sym("@." + cfg.prefix + "_fn_str_" + hex8(ctx.faddr))});
                    }
                    emitCallToTarget(target, pc);
                    builder.CreateRetVoid(ctx.end_addr);
                }
            }
        }
        terminated = true;
        return true;
    }

    if (inst.is_conditional_branch && inst.has_branch_target) {
        const uint64_t target = inst.branch_target;
        IRValue cval;
        if (inst.kind == AArch64OpcodeKind::BranchCond) {
            cval = evalCond(inst.cond);
        } else if (inst.kind == AArch64OpcodeKind::CompareBranch) {
            const IRType cb_ty = intType(inst.is_64bit);
            const IRValue v = loadGpr(inst.rd, inst.is_64bit);
            cval = builder.icmp(inst.is_non_zero_branch ? "ne" : "eq", cb_ty, v, IRValue::imm(cb_ty, 0), "cbz");
        } else {
            const IRValue v = loadGpr(inst.rd, true);
            const IRValue masked = builder.binop("and", IRType::Int64, v, IRValue::imm(IRType::Int64, 1ULL << inst.shift_amount), "tbz_m");
            cval = builder.icmp(inst.is_non_zero_branch ? "ne" : "eq", IRType::Int64, masked, IRValue::imm(IRType::Int64, 0), "tbz_c");
        }
        if (plugin) {
            LifterEmitContext ec = makeEmitContext(ctx);
            plugin->onBeforeBlockTerminator(ec);
        }
        const std::string fallthrough_lbl = (pc + 4 < ctx.end_addr) ? bbLabel(pc + 4) : "exit_ret";
        if (target >= ctx.faddr && target < ctx.end_addr) {
            builder.CreateCondBr(cval, bbLabel(target), fallthrough_lbl, target, pc + 4);
        } else if (plugin) {
            builder.CreateCondBr(cval, "exit_ret", fallthrough_lbl, target, pc + 4);
        } else {
            const std::string tc_lbl = "tailcall_" + hex8(pc) + "_" + std::to_string(++tmp_id);
            builder.CreateCondBr(cval, tc_lbl, fallthrough_lbl, target, pc + 4);
            IRBasicBlock *tc_bb = ctx.fn->create_block(tc_lbl, pc);
            builder.set_insert_point(tc_bb);
            if (foreign_reg && foreign_reg->hasRva(target)) {
                emitCallToTarget(target, pc);
                builder.CreateBr("exit_ret", ctx.end_addr);
            } else {
                flushState(builder, abi::kTailCallFlushGprMask, true, abi::kPreservedAndArgFprCount, ctx.used_gpr_mask);
                if (instrument_calls) {
                    builder.CreateVoidCall("aot_so_trace_fn_exit",
                                           {IRValue::cpu_ptr(), IRValue::imm_u64(cfg.image_base + ctx.faddr),
                                            IRValue::global_sym("@." + cfg.prefix + "_fn_str_" + hex8(ctx.faddr))});
                }
                emitCallToTarget(target, pc);
                builder.CreateRetVoid(ctx.end_addr);
            }
        }
        terminated = true;
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::Return) {
        if (inst.is_retaa) {
            builder.CreateVoidCall("llvm.mali.arm64.retaa", {});
        }
        if (plugin) {
            LifterEmitContext ec = makeEmitContext(ctx);
            plugin->onBeforeBlockTerminator(ec);
        }
        builder.CreateBr("exit_ret", ctx.end_addr);
        terminated = true;
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::IndirectCall) {
        if (plugin) {
            LifterEmitContext ec = makeEmitContext(ctx);
            if (plugin->tryEmitIndirectCall(ec, inst)) return true;
        }
        const IRValue tgt = loadGpr(inst.rn, true);
        storeGpr(mali_bionic::lifter::regs::LR, IRValue::imm_u64(cfg.image_base + pc + 4), true);
        flushState(builder, abi::kCallFlushGprMask, true, abi::kArgFprCount, ctx.used_gpr_mask);
        builder.CreateVoidCall(cfg.prefix + "_indirect_dispatch", {cpu, tgt}, IROpTag::IndirectCall);
        reloadState(builder, abi::kArgGprMask, false, abi::kArgFprCount, ctx.used_gpr_mask);
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::IndirectBranch) {
        if (plugin) {
            LifterEmitContext ec = makeEmitContext(ctx);
            if (plugin->tryEmitIndirectBranch(ec, inst, terminated)) {
                stats.jump_tables_lowered++;
                return true;
            }
        }
        const auto jtit = ctx.jtables ? ctx.jtables->find(pc) : std::map<uint64_t, std::vector<uint64_t>>::const_iterator{};
        if (ctx.jtables && jtit != ctx.jtables->end()) {
            stats.jump_tables_lowered++;
            const IRValue tgt = loadGpr(inst.rn, true);
            std::vector<std::pair<uint64_t, std::string>> cases;
            std::set<uint64_t> seen;
            for (uint64_t t_rva : jtit->second) {
                if (seen.insert(t_rva).second) {
                    cases.emplace_back(cfg.image_base + t_rva, bbLabel(t_rva));
                }
            }
            const std::string def_lbl = "jt_def_" + hex8(pc);
            builder.CreateSwitch(tgt, def_lbl, cases);
            IRBasicBlock *def_bb = ctx.fn->create_block(def_lbl, pc);
            builder.set_insert_point(def_bb);
            builder.CreateVoidCall("aot_so_warn_jt_miss",
                                   {IRValue::imm_u64(cfg.image_base + ctx.faddr),
                                    IRValue::imm_u64(cfg.image_base + pc),
                                    tgt});
            flushState(builder, abi::kTailCallFlushGprMask, true, abi::kPreservedAndArgFprCount, ctx.used_gpr_mask);
            builder.CreateVoidCall(cfg.prefix + "_indirect_dispatch", {cpu, tgt}, IROpTag::IndirectCall);
            reloadState(builder, abi::kArgGprMask, false, abi::kArgFprCount, ctx.used_gpr_mask);
            builder.CreateBr("exit_ret", ctx.end_addr);
        } else {
            const IRValue tgt = loadGpr(inst.rn, true);
            flushState(builder, abi::kTailCallFlushGprMask, true, abi::kPreservedAndArgFprCount, ctx.used_gpr_mask);
            builder.CreateVoidCall(cfg.prefix + "_indirect_dispatch", {cpu, tgt}, IROpTag::IndirectCall);
            reloadState(builder, abi::kArgGprMask, false, abi::kArgFprCount, ctx.used_gpr_mask);
            builder.CreateBr("exit_ret", ctx.end_addr);
        }
        terminated = true;
        return true;
    }

    return lift_system(builder, inst, ctx);
}

} // namespace mali_bionic
