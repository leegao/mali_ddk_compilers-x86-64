// Scoped AArch64 -> LLVM IR Lowering Pass Implementation

#include "lowering/passes.hpp"

namespace ultrs::passes {

namespace {

constexpr uint32_t pack_sys(unsigned op0, unsigned op1, unsigned crn, unsigned crm, unsigned op2) {
    return (op0 << 14) | (op1 << 11) | (crn << 7) | (crm << 3) | op2;
}

void lower_sysreg_read(Function& fn, BasicBlock& bb, size_t idx) {
    Instruction& inst = bb.insts[idx];
    int rt = inst.arch_reg;
    if (rt == 31) {
        inst.dead = true;
        return;
    }
    uint32_t k = inst.sys_key;
    std::string val_repr = "0";
    Instruction pre_inst;
    bool has_pre = false;

    if (k == pack_sys(3, 3, 13, 0, 2) || k == pack_sys(3, 3, 13, 0, 3)) { // TPIDR_EL0 / TPIDRRO_EL0
        std::string off_str = (k == pack_sys(3, 3, 13, 0, 2)) ? "280" : "288";
        std::string p = fn.next_reg("tp_p");
        std::string v = fn.next_reg("tp");
        pre_inst.tag = OpTag::RawIR;
        pre_inst.dst_reg = v;
        pre_inst.dst_type = TypeKind::Int64;
        pre_inst.text = p + " = getelementptr inbounds i8, ptr %c, i64 " + off_str + "\n  " +
                        v + " = load i64, ptr " + p + ", align 8, !alias.scope !3, !noalias !4";
        has_pre = true;
        val_repr = v;
    } else if (k == pack_sys(3, 3, 4, 2, 0)) { // NZCV -> arch_reg 32
        std::string v = fn.next_reg("nzcv_v");
        std::string p = v + ".p";
        pre_inst.tag = OpTag::CpuRegRead;
        pre_inst.arch_reg = 32;
        pre_inst.dst_reg = v;
        pre_inst.dst_type = TypeKind::Int64;
        pre_inst.text = p + " = getelementptr inbounds i8, ptr %c, i64 272\n  " +
                        v + " = load i64, ptr " + p + ", align 8, !alias.scope !3, !noalias !4";
        has_pre = true;
        val_repr = v;
    } else if (k == pack_sys(3, 3, 4, 4, 0) || k == pack_sys(3, 3, 4, 4, 1)) { // FPCR / FPSR
        std::string off_str = (k == pack_sys(3, 3, 4, 4, 0)) ? "320" : "328";
        std::string p = fn.next_reg("fp_p");
        std::string v = fn.next_reg("fp_v");
        pre_inst.tag = OpTag::RawIR;
        pre_inst.text = p + " = getelementptr inbounds i8, ptr %c, i64 " + off_str + "\n  " +
                        v + " = load i64, ptr " + p + ", align 8, !alias.scope !3, !noalias !4";
        has_pre = true;
        val_repr = v;
    } else if (k == pack_sys(3, 3, 0, 0, 7)) { // DCZID_EL0
        val_repr = "4";
    } else if (k == pack_sys(3, 3, 0, 0, 1)) { // CTR_EL0
        val_repr = "2219098116";
    }

    std::string wp = fn.next_reg("mrsw");
    inst.tag = OpTag::CpuRegWrite;
    inst.arch_reg = rt;
    inst.op0 = Value::reg(TypeKind::Int64, val_repr);
    inst.text = wp + " = getelementptr inbounds i8, ptr %c, i64 " + std::to_string(rt * 8) + "\n  " +
                "store i64 " + val_repr + ", ptr " + wp + ", align 8, !alias.scope !3, !noalias !4";
    if (has_pre) {
        bb.insts.insert(bb.insts.begin() + static_cast<ptrdiff_t>(idx), std::move(pre_inst));
    }
}

void lower_sysreg_write(Function& fn, BasicBlock& bb, size_t idx) {
    Instruction& inst = bb.insts[idx];
    uint32_t k = inst.sys_key;
    std::string v = inst.op0.repr;
    if (k == pack_sys(3, 3, 13, 0, 2)) { // TPIDR_EL0
        std::string p = fn.next_reg("msrp");
        inst.text = p + " = getelementptr inbounds i8, ptr %c, i64 280\n  "
                    "store i64 " + v + ", ptr " + p + ", align 8, !alias.scope !3, !noalias !4";
        inst.tag = OpTag::RawIR;
    } else if (k == pack_sys(3, 3, 4, 2, 0)) { // NZCV
        std::string m = fn.next_reg("nzcv_m");
        std::string p = fn.next_reg("nzcv_p");
        std::string pre = m + " = and i64 " + v + ", 4026531840";
        inst.tag = OpTag::FlagWrite;
        inst.arch_reg = 32;
        inst.op0 = Value::reg(TypeKind::Int64, m);
        inst.prefix_ir = pre;
        inst.text = pre + "\n  " + p + " = getelementptr inbounds i8, ptr %c, i64 272\n  "
                    "store i64 " + m + ", ptr " + p + ", align 8, !alias.scope !3, !noalias !4";
    } else if (k == pack_sys(3, 3, 4, 4, 0) || k == pack_sys(3, 3, 4, 4, 1)) { // FPCR / FPSR
        std::string off_str = (k == pack_sys(3, 3, 4, 4, 0)) ? "320" : "328";
        std::string p = fn.next_reg("fpp");
        inst.text = p + " = getelementptr inbounds i8, ptr %c, i64 " + off_str + "\n  "
                    "store i64 " + v + ", ptr " + p + ", align 8, !alias.scope !3, !noalias !4";
        inst.tag = OpTag::RawIR;
    } else {
        inst.dead = true;
    }
}

} // namespace

bool AArch64SysBarrierLoweringPass::run(Module& M) {
    bool changed = false;
    for (auto& fn : M.functions) {
        for (auto& bb : fn->blocks) {
            for (size_t i = 0; i < bb->insts.size(); ++i) {
                Instruction& inst = bb->insts[i];
                if (inst.dead) continue;
                switch (inst.tag) {
                    case OpTag::SvcTrap: {
                        inst.text = "fence seq_cst";
                        inst.tag = OpTag::RawIR;
                        changed = true;
                        break;
                    }
                    case OpTag::BrkTrap:
                    case OpTag::UdfTrap: {
                        inst.text = "unreachable";
                        changed = true;
                        break;
                    }
                    case OpTag::MemBarrier: {
                        if (inst.sys_key == 2) { // CLREX
                            std::string p = fn->next_reg("clrex");
                            inst.text = p + " = getelementptr inbounds i8, ptr %c, i64 296\n  "
                                        "store i64 -1, ptr " + p + ", align 8, !alias.scope !3, !noalias !4";
                        } else {
                            inst.text = "fence seq_cst";
                        }
                        inst.tag = OpTag::RawIR;
                        changed = true;
                        break;
                    }
                    case OpTag::DcZva: {
                        std::string aligned = fn->next_reg("zva_a");
                        std::string ptr_r   = fn->next_reg("zva_p");
                        inst.text = aligned + " = and i64 " + inst.op0.repr + ", -64\n  " +
                                    ptr_r + " = inttoptr i64 " + aligned + " to ptr\n  " +
                                    "call void @llvm.memset.p0.i64(ptr align 64 " + ptr_r + ", i8 0, i64 64, i1 false)";
                        inst.tag = OpTag::RawIR;
                        changed = true;
                        break;
                    }
                    case OpTag::SysRegRead: {
                        lower_sysreg_read(*fn, *bb, i);
                        changed = true;
                        break;
                    }
                    case OpTag::SysRegWrite: {
                        lower_sysreg_write(*fn, *bb, i);
                        changed = true;
                        break;
                    }
                    case OpTag::GuestMemLoad:
                    case OpTag::GuestMemStore: {
                        if (mode_ != LoweringMode::KernelModuleKo && M.needs_noalias_md &&
                            inst.text.find("!noalias") == std::string::npos) {
                            inst.text += ", !alias.scope !4, !noalias !3";
                            changed = true;
                        }
                        break;
                    }
                    default:
                        break;
                }
            }
        }
    }
    return changed;
}

} // namespace ultrs::passes
