#include "aarch64_mc_decoder.h"

#include <cassert>
#include <cstdio>

int main() {
    const auto &dec = mali_bionic::AArch64MCDecoder::instance();

    // 1. ADRP X8, #0x10000 at pc = 0x1004 -> page = 0x11000
    {
        // adrp x8, #0x10000 => imm21 = 0x10 -> immlo=0, immhi=4 => 0x90000088
        const auto d = dec.decode(0x1004ULL, 0x90000088U);
        assert(d.valid);
        assert(d.group == mali_bionic::AArch64InsnGroup::DataProcImm);
        assert(d.kind == mali_bionic::AArch64OpcodeKind::Adrp);
        assert(d.operandRegIndex(0) == 8U);
        assert(d.adrpTargetRva() == 0x11000ULL);
        assert(d.writesGpr(8));
        assert(!d.writesGpr(9));
    }

    // 2. ADD X8, X8, #0x123
    {
        // add x8, x8, #0x123 => 0x91048d08
        const auto d = dec.decode(0x1008ULL, 0x91048d08U);
        assert(d.valid);
        assert(d.kind == mali_bionic::AArch64OpcodeKind::AddSubImm);
        assert(d.is_64bit && !d.is_sub && !d.sets_flags);
        assert(d.operandRegIndex(0) == 8U);
        assert(d.operandRegIndex(1) == 8U);
        assert(d.addSubImmValue() == 0x123ULL);
        assert(d.writesGpr(8));
    }

    // 3. BL #0x2000 from pc = 0x1000 -> target = 0x3000, clobbers X0..X18, X30
    {
        // bl +0x2000 => imm26 = 0x800 => 0x94000800
        const auto d = dec.decode(0x1000ULL, 0x94000800U);
        assert(d.valid);
        assert(d.kind == mali_bionic::AArch64OpcodeKind::BranchLink);
        assert(d.is_call);
        assert(d.has_branch_target && d.branch_target == 0x3000ULL);
        assert(d.writesGpr(0));
        assert(d.writesGpr(18));
        assert(d.writesGpr(30));
        assert(!d.writesGpr(19));
    }

    // 4. B.EQ +0x40 from pc = 0x2000 -> target = 0x2040, cond = 0 (EQ)
    {
        // b.eq +0x40 => imm19 = 0x10 => 0x54000200
        const auto d = dec.decode(0x2000ULL, 0x54000200U);
        assert(d.valid);
        assert(d.kind == mali_bionic::AArch64OpcodeKind::BranchCond);
        assert(d.is_conditional_branch);
        assert(d.has_branch_target && d.branch_target == 0x2040ULL);
        assert(d.branchCondCode() == 0U);
        assert(!d.writesGpr(0));
    }

    // 5. LDRB W9, [X8, X10] (PIC jump table byte load)
    {
        // ldrb w9, [x8, x10] => 0x386a6909
        const auto d = dec.decode(0x2010ULL, 0x386a6909U);
        assert(d.valid);
        assert(d.kind == mali_bionic::AArch64OpcodeKind::LoadRegOffset);
        assert(d.mem_access_bytes == 1U);
        assert(d.operandRegIndex(0) == 9U);
        assert(d.operandRegIndex(1) == 8U);
        assert(d.operandRegIndex(2) == 10U);
        assert(d.writesGpr(9));
        assert(!d.writesGpr(8));
    }

    // 6. BR X16 (indirect jump)
    {
        // br x16 => 0xd61f0200
        const auto d = dec.decode(0x2020ULL, 0xd61f0200U);
        assert(d.valid);
        assert(d.kind == mali_bionic::AArch64OpcodeKind::IndirectBranch);
        assert(d.is_indirect_branch);
        assert(d.operandRegIndex(0) == 16U);
    }

    // 7. FADD V0.4S, V1.4S, V2.4S -> FpSimd + uses_vec_or_fp
    {
        // fadd v0.4s, v1.4s, v2.4s => 0x4e22d420
        const auto d = dec.decode(0x2030ULL, 0x4e22d420U);
        assert(d.valid);
        assert(d.group == mali_bionic::AArch64InsnGroup::FpSimd);
        assert(d.uses_vec_or_fp);
        assert((d.vec_def_mask & 1U) != 0U);
        assert((d.vec_use_mask & ((1U << 1) | (1U << 2))) == ((1U << 1) | (1U << 2)));
        assert(!d.writesGpr(0));
    }

    // 8. LDP X29, X30, [SP], #16 (post-index writeback writes X29, X30, and SP)
    {
        // ldp x29, x30, [sp], #16 => 0xa8c17bfd
        const auto d = dec.decode(0x2040ULL, 0xa8c17bfdU);
        assert(d.valid);
        assert(d.group == mali_bionic::AArch64InsnGroup::LoadStoreAtomic);
        assert(d.writesGpr(29));
        assert(d.writesGpr(30));
        assert((d.gpr_def_mask & (1U << 31)) != 0U); // SP writeback
    }

    std::printf("[PASS] test_aarch64_mc_decoder\n");
    return 0;
}
