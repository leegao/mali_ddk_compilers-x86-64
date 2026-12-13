#include "lifting/aarch64_mc_decoder.hpp"
#include "aarch64/abi_aapcs64.hpp"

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


    // AAPCS64 single source of truth masks and predicates (abi_aapcs64.hpp)
    {
        using namespace mali_bionic::lifter::abi;
        static_assert(kArgGprMask == 0x000001FFU, "X0..X8");
        static_assert(kRetGprMask == 0x000000FFU, "X0..X7");
        static_assert(kCalleeSavedGprMask == 0x3FF80000U, "X19..X29");
        static_assert(kCallerSavedAllGprMask == 0x4007FFFFU, "X0..X18 | X30");
        static_assert(kCallFlushGprMask == 0x600701FFU, "X0..X8 | X16..X18 | X29..X30");
        static_assert(kTailCallFlushGprMask == 0x7FFF01FFU, "X0..X8 | X16..X30");
        static_assert(kTraceGprMask == 0x00000003U, "X0..X1");
        static_assert(kArgFprCount == 8U, "V0..V7");
        static_assert(kCalleeSavedFprCount == 8U, "V8..V15");
        static_assert(kPreservedAndArgFprCount == 16U, "V0..V15");
        assert(is_arg_reg(0) && is_arg_reg(7) && is_arg_reg(8) && !is_arg_reg(9));
        assert(is_callee_saved_gpr(19) && is_callee_saved_gpr(29) && !is_callee_saved_gpr(18));
        assert(is_caller_saved(0) && is_caller_saved(18) && is_caller_saved(30));
    }

    // Dp1Src parity: REV16, REV32 (64-bit), REV (64-bit), CLS (64-bit)
    {
        // rev16 w0, w1 => 0x5ac00420
        const auto d_rev16 = dec.decode(0x3000ULL, 0x5ac00420U);
        assert(d_rev16.valid && d_rev16.kind == mali_bionic::AArch64OpcodeKind::Dp1Src);
        assert(!d_rev16.is_64bit && d_rev16.sub_op == 1U && d_rev16.rd == 0U && d_rev16.rn == 1U);

        // rev32 x0, x1 => 0xdac00820
        const auto d_rev32 = dec.decode(0x3004ULL, 0xdac00820U);
        assert(d_rev32.valid && d_rev32.kind == mali_bionic::AArch64OpcodeKind::Dp1Src);
        assert(d_rev32.is_64bit && d_rev32.sub_op == 2U && d_rev32.rd == 0U && d_rev32.rn == 1U);

        // rev x0, x1 => 0xdac00c20
        const auto d_rev64 = dec.decode(0x3008ULL, 0xdac00c20U);
        assert(d_rev64.valid && d_rev64.kind == mali_bionic::AArch64OpcodeKind::Dp1Src);
        assert(d_rev64.is_64bit && d_rev64.sub_op == 3U);

        // cls x2, x3 => 0xdac01462
        const auto d_cls = dec.decode(0x300cULL, 0xdac01462U);
        assert(d_cls.valid && d_cls.kind == mali_bionic::AArch64OpcodeKind::Dp1Src);
        assert(d_cls.is_64bit && d_cls.sub_op == 5U && d_cls.rd == 2U && d_cls.rn == 3U);
    }

    // FpCcmp parity: FCCMP s1, s2, #0x4, eq => 0x1e220424
    {
        const auto d = dec.decode(0x3010ULL, 0x1e220424U);
        assert(d.valid && d.kind == mali_bionic::AArch64OpcodeKind::FpCcmp);
        assert(d.fp_bits == 32U && d.rn == 1U && d.rm == 2U && d.cond == 0U && d.imm2 == 4U);
    }

    // SimdThreeSameSat parity: SQADD v0.4s, v1.4s, v2.4s (0x4ea20c20) & UQSUB v3.8h, v4.8h, v5.8h (0x6e652c83)
    {
        const auto d_sqadd = dec.decode(0x3020ULL, 0x4ea20c20U);
        assert(d_sqadd.valid && d_sqadd.kind == mali_bionic::AArch64OpcodeKind::SimdThreeSameSat);
        assert(d_sqadd.vec_q && d_sqadd.vec_esize == 4U && !d_sqadd.vec_u && !d_sqadd.is_sub);
        assert(d_sqadd.rd == 0U && d_sqadd.rn == 1U && d_sqadd.rm == 2U);

        const auto d_uqsub = dec.decode(0x3024ULL, 0x6e652c83U);
        assert(d_uqsub.valid && d_uqsub.kind == mali_bionic::AArch64OpcodeKind::SimdThreeSameSat);
        assert(d_uqsub.vec_q && d_uqsub.vec_esize == 2U && d_uqsub.vec_u && d_uqsub.is_sub);
        assert(d_uqsub.rd == 3U && d_uqsub.rn == 4U && d_uqsub.rm == 5U);
    }

    // SimdIndexed parity: MUL v0.4s, v1.4s, v2.s[3] (0x4fa28820) & FMLA v0.4s, v1.4s, v2.s[1] (0x4fa21020)
    {
        const auto d_mul = dec.decode(0x3030ULL, 0x4fa28820U);
        assert(d_mul.valid && d_mul.kind == mali_bionic::AArch64OpcodeKind::SimdIndexed);
        assert(d_mul.vec_q && d_mul.vec_esize == 4U && (d_mul.sub_op & 4U) == 0U && d_mul.sub_op == 0U);
        assert(d_mul.rd == 0U && d_mul.rn == 1U && d_mul.rm == 2U && d_mul.vec_lane_idx == 3U);

        const auto d_fmla = dec.decode(0x3034ULL, 0x4fa21020U);
        assert(d_fmla.valid && d_fmla.kind == mali_bionic::AArch64OpcodeKind::SimdIndexed);
        assert(d_fmla.vec_q && d_fmla.vec_esize == 4U && d_fmla.sub_op == 5U);
        assert(d_fmla.rd == 0U && d_fmla.rn == 1U && d_fmla.rm == 2U && d_fmla.vec_lane_idx == 1U);

        // Scalar FP32 indexed: FMUL s3, s7, v3.s[1] (0x5fa390e3) & FMUL s17, s17, v3.s[1] (0x5fa39231)
        const auto d_sfmul = dec.decode(0x3038ULL, 0x5fa390e3U);
        assert(d_sfmul.valid && d_sfmul.kind == mali_bionic::AArch64OpcodeKind::SimdIndexed);
        assert(!d_sfmul.vec_q && d_sfmul.vec_esize == 4U && d_sfmul.vec_lanes == 1U && d_sfmul.sub_op == 4U);
        assert(d_sfmul.rd == 3U && d_sfmul.rn == 7U && d_sfmul.rm == 3U && d_sfmul.vec_lane_idx == 1U);

        const auto d_sfmul2 = dec.decode(0x303cULL, 0x5fa39231U);
        assert(d_sfmul2.valid && d_sfmul2.kind == mali_bionic::AArch64OpcodeKind::SimdIndexed);
        assert(!d_sfmul2.vec_q && d_sfmul2.vec_esize == 4U && d_sfmul2.vec_lanes == 1U && d_sfmul2.sub_op == 4U);
        assert(d_sfmul2.rd == 17U && d_sfmul2.rn == 17U && d_sfmul2.rm == 3U && d_sfmul2.vec_lane_idx == 1U);

        // Scalar FP64 indexed: FMUL d0, d1, v2.d[1] (0x5fe29820)
        const auto d_dfmul = dec.decode(0x3040ULL, 0x5fe29820U);
        assert(d_dfmul.valid && d_dfmul.kind == mali_bionic::AArch64OpcodeKind::SimdIndexed);
        assert(!d_dfmul.vec_q && d_dfmul.vec_esize == 8U && d_dfmul.vec_lanes == 1U && d_dfmul.sub_op == 4U);
        assert(d_dfmul.rd == 0U && d_dfmul.rn == 1U && d_dfmul.rm == 2U && d_dfmul.vec_lane_idx == 1U);

        // Scalar FP32 FMLA/FMLS indexed: FMLA s0, s1, v2.s[3] (0x5fa21820), FMLS s0, s1, v2.s[2] (0x5fa25020)
        const auto d_sfmla = dec.decode(0x3044ULL, 0x5fa21820U);
        assert(d_sfmla.valid && d_sfmla.kind == mali_bionic::AArch64OpcodeKind::SimdIndexed);
        assert(!d_sfmla.vec_q && d_sfmla.vec_esize == 4U && d_sfmla.vec_lanes == 1U && d_sfmla.sub_op == 5U);
        assert(d_sfmla.rd == 0U && d_sfmla.rn == 1U && d_sfmla.rm == 2U && d_sfmla.vec_lane_idx == 3U);

        const auto d_sfmls = dec.decode(0x3048ULL, 0x5fa25020U);
        assert(d_sfmls.valid && d_sfmls.kind == mali_bionic::AArch64OpcodeKind::SimdIndexed);
        assert(!d_sfmls.vec_q && d_sfmls.vec_esize == 4U && d_sfmls.vec_lanes == 1U && d_sfmls.sub_op == 6U);
        assert(d_sfmls.rd == 0U && d_sfmls.rn == 1U && d_sfmls.rm == 2U && d_sfmls.vec_lane_idx == 2U);
    }

    // CryptoSha3 parity: EOR3 v0.16b, v1.16b, v2.16b, v3.16b (0xce020c20) & RAX1 v4.2d, v5.2d, v6.2d (0xce668ca4)
    {
        const auto d_eor3 = dec.decode(0x3040ULL, 0xce020c20U);
        assert(d_eor3.valid && d_eor3.kind == mali_bionic::AArch64OpcodeKind::CryptoSha3);
        assert(d_eor3.sub_op == 0U && d_eor3.rd == 0U && d_eor3.rn == 1U && d_eor3.rm == 2U && d_eor3.ra == 3U);

        const auto d_rax1 = dec.decode(0x3044ULL, 0xce668ca4U);
        assert(d_rax1.valid && d_rax1.kind == mali_bionic::AArch64OpcodeKind::CryptoSha3);
        assert(d_rax1.sub_op == 2U && d_rax1.rd == 4U && d_rax1.rn == 5U && d_rax1.rm == 6U);
    }


    // LogicalImm & Bitfield mask decoding (regression test for size/immediate arg order)
    {
        // and x0, x1, #0xff => N=1, immr=0, imms=7 => 0x92401c20
        const auto d_and = dec.decode(0x3050ULL, 0x92401c20U);
        assert(d_and.valid && d_and.kind == mali_bionic::AArch64OpcodeKind::LogicalImm);
        assert(d_and.is_64bit && d_and.bitmask == 0xFFULL);

        // ubfx x0, x1, #3, #8 => immr=3, imms=10 => 0xd3432820
        const auto d_ubfx = dec.decode(0x3054ULL, 0xd3432820U);
        assert(d_ubfx.valid && d_ubfx.kind == mali_bionic::AArch64OpcodeKind::Bitfield);
        assert(d_ubfx.is_64bit && d_ubfx.sub_op == 2U);
        assert(d_ubfx.bitfield_r == 3U && d_ubfx.bitfield_s == 10U);
        // ARMv8 DecodeBitMasks(N=1, imms=10, immr=3): wmask=ROR(0x7FF,3)=0xE0000000000000FF, tmask=ones(8)=0xFF
        assert(d_ubfx.wmask == 0xE0000000000000FFULL && d_ubfx.tmask == 0xFFULL);

        // bfi x0, x1, #8, #8 => immr=56, imms=7 => 0xb3781c20
        const auto d_bfi = dec.decode(0x3058ULL, 0xb3781c20U);
        assert(d_bfi.valid && d_bfi.kind == mali_bionic::AArch64OpcodeKind::Bitfield);
        assert(d_bfi.is_64bit && d_bfi.sub_op == 1U);
        // ARMv8 DecodeBitMasks(N=1, imms=7, immr=56): wmask=ROR(0xFF,56)=0xFF00, tmask=ones((7-56)&63 + 1)=0xFFFF
        assert(d_bfi.wmask == 0xFF00ULL && d_bfi.tmask == 0xFFFFULL);
    }

    // Scalar fixed-point FCVTZS/FCVTZU and AdvSIMD scalar FCVT{N,P,M,Z,A}{S,U}
    {
        // fcvtzs w0, s1, #16 => sf=0, type=00, rmode=11, opcode=000, scale=48(0x30) => 0x1e18c020
        const auto d_fcvtzs_fx = dec.decode(0x3060ULL, 0x1e18c020U);
        assert(d_fcvtzs_fx.valid && d_fcvtzs_fx.kind == mali_bionic::AArch64OpcodeKind::FpFixedCvt);
        assert(!d_fcvtzs_fx.is_64bit && d_fcvtzs_fx.sub_op == 1U && !d_fcvtzs_fx.vec_u && d_fcvtzs_fx.shift_amount == 16U);

        // fcvtzu x2, d3, #8 => sf=1, type=01, rmode=11, opcode=001, scale=56(0x38) => 0x9e59e062
        const auto d_fcvtzu_fx = dec.decode(0x3064ULL, 0x9e59e062U);
        assert(d_fcvtzu_fx.valid && d_fcvtzu_fx.kind == mali_bionic::AArch64OpcodeKind::FpFixedCvt);
        assert(d_fcvtzu_fx.is_64bit && d_fcvtzu_fx.sub_op == 1U && d_fcvtzu_fx.vec_u && d_fcvtzu_fx.shift_amount == 8U);

        // AdvSIMD scalar fcvtzs s0, s1 => U=0, sz=10, op=0x1B => 0x5ea1b820
        const auto d_sfcvtzs = dec.decode(0x3068ULL, 0x5ea1b820U);
        assert(d_sfcvtzs.valid && d_sfcvtzs.kind == mali_bionic::AArch64OpcodeKind::SimdScalarCvtInt);
        assert(d_sfcvtzs.fp_bits == 32U && d_sfcvtzs.sub_op == 0x1BU && d_sfcvtzs.sub_op2 == 2U);

        // AdvSIMD scalar fcvtmu d4, d5 => U=1, sz=11, op=0x1B => 0x7ee1b8a4
        const auto d_sfcvtmu = dec.decode(0x306cULL, 0x7ee1b8a4U);
        assert(d_sfcvtmu.valid && d_sfcvtmu.kind == mali_bionic::AArch64OpcodeKind::SimdScalarCvtInt);
        assert(d_sfcvtmu.fp_bits == 64U && d_sfcvtmu.sub_op == 0x1BU && d_sfcvtmu.sub_op2 == 3U);

        // AdvSIMD scalar fcvtas s6, s7 => U=0, sz=00, op=0x1C => 0x5e21c8e6
        const auto d_sfcvtas = dec.decode(0x3070ULL, 0x5e21c8e6U);
        assert(d_sfcvtas.valid && d_sfcvtas.kind == mali_bionic::AArch64OpcodeKind::SimdScalarCvtInt);
        assert(d_sfcvtas.fp_bits == 32U && d_sfcvtas.sub_op == 0x1CU && d_sfcvtas.sub_op2 == 0U);
    }

    std::printf("[PASS] test_aarch64_mc_decoder\n");
    return 0;
}
