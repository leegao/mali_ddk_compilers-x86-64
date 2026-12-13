#include "lifting/aarch64_ir_lifter.hpp"

#include <string>
#include <vector>

namespace mali_bionic {

namespace {

using IRType = AArch64ToLLVMIRLiftingPass::IRType;
using IRValue = AArch64ToLLVMIRLiftingPass::IRValue;
using IRBuilder = AArch64ToLLVMIRLiftingPass::IRBuilder;

IRValue emitVectorCompareMask(IRBuilder &builder, const char *pred, IRType vty_t,
                              const IRValue &a, const IRValue &b,
                              const char *cmp_name, const char *sext_name) {
    const IRValue cmp = builder.icmp(pred, vty_t, a, b, cmp_name);
    return builder.cast("sext", cmp, vty_t, sext_name);
}

IRValue emitVectorMinMax(IRBuilder &builder, const char *pred, IRType vty_t,
                         const IRValue &a, const IRValue &b,
                         const char *cmp_name, const char *sel_name) {
    const IRValue cmp = builder.icmp(pred, vty_t, a, b, cmp_name);
    return builder.select(vty_t, cmp, a, b, sel_name);
}

IRValue emitBitwiseSelect(IRBuilder &builder, IRType vty_t, const IRValue &mask,
                          const IRValue &on_true, const IRValue &on_false,
                          const char *not_name, const char *t1_name,
                          const char *t2_name, const char *out_name) {
    const IRValue nmask = builder.binop("xor", vty_t, mask, IRValue::imm(vty_t, ~0ULL), not_name);
    const IRValue t1 = builder.binop("and", vty_t, mask, on_true, t1_name);
    const IRValue t2 = builder.binop("and", vty_t, nmask, on_false, t2_name);
    return builder.binop("or", vty_t, t1, t2, out_name);
}

} // namespace

bool AArch64ToLLVMIRLiftingPass::lift_fp_simd(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    if ((inst.raw_word & 0xbfe0fc00U) == 0x0e20e000U) {
        const bool is_hi = ((inst.raw_word >> 30) & 1U) != 0;
        const unsigned vrd = inst.raw_word & 31U;
        const unsigned vrn = (inst.raw_word >> 5) & 31U;
        const unsigned vrm = (inst.raw_word >> 16) & 31U;
        const IRValue vn = loadVec(vrn, IRType::Vec16xI8);
        const IRValue vm = loadVec(vrm, IRType::Vec16xI8);
        IRValue out = IRValue::zero_vec(IRType::Vec8xI16);
        const unsigned base_lane = is_hi ? 8U : 0U;
        for (unsigned i = 0; i < 8U; ++i) {
            IRValue a8 = builder.CreateExtractElement(IRType::Vec16xI8, IRType::Int8, vn, base_lane + i, "pm_a8");
            IRValue b8 = builder.CreateExtractElement(IRType::Vec16xI8, IRType::Int8, vm, base_lane + i, "pm_b8");
            IRValue a16 = builder.cast("zext", a8, IRType::Int16, "pm_a16");
            IRValue b16 = builder.cast("zext", b8, IRType::Int16, "pm_b16");
            IRValue acc = IRValue::imm(IRType::Int16, 0);
            for (unsigned bit = 0; bit < 8U; ++bit) {
                IRValue sb = builder.binop("lshr", IRType::Int16, b16, IRValue::imm(IRType::Int16, bit), "pm_sb");
                IRValue mb = builder.binop("and", IRType::Int16, sb, IRValue::imm(IRType::Int16, 1), "pm_mb");
                IRValue cond = builder.icmp("ne", IRType::Int16, mb, IRValue::imm(IRType::Int16, 0), "pm_c");
                IRValue term = builder.binop("shl", IRType::Int16, a16, IRValue::imm(IRType::Int16, bit), "pm_t");
                IRValue xored = builder.binop("xor", IRType::Int16, acc, term, "pm_x");
                acc = builder.select(IRType::Int16, cond, xored, acc, "pm_acc");
            }
            out = builder.CreateInsertElement(IRType::Vec8xI16, out, acc, i, "pm_o");
        }
        storeVec(vrd, out, false);
        return true;
    }

    stats.simd_ops_lifted++;
    switch (inst.kind) {
        case AArch64OpcodeKind::FpCvtInt:
        case AArch64OpcodeKind::FpData1:
        case AArch64OpcodeKind::FpCmp:
        case AArch64OpcodeKind::FpCcmp:
        case AArch64OpcodeKind::FpMovImm:
        case AArch64OpcodeKind::FpCsel:
        case AArch64OpcodeKind::FpData2:
        case AArch64OpcodeKind::FpData3:
            return lift_fp_scalar(builder, inst);
        case AArch64OpcodeKind::CryptoSha1H:
        case AArch64OpcodeKind::CryptoSha1Su1:
        case AArch64OpcodeKind::CryptoSha1Op:
            return lift_crypto_sha1(builder, inst);
        case AArch64OpcodeKind::CryptoSha3:
            return lift_crypto_sha3(builder, inst);
        case AArch64OpcodeKind::SimdScalarDup: {
            const unsigned esz = inst.vec_esize;
            const unsigned idx = inst.vec_lane_idx;
            const IRType sty_t = intTypeForBytes(esz);
            const IRType full_vty_t = vecIntTypeFor(16U / esz, esz * 8U);
            const IRValue vn = loadVec(inst.rn, full_vty_t);
            const IRValue el = builder.CreateExtractElement(full_vty_t, sty_t, vn, idx, "sdup_el");
            storeVec(inst.rd, el, true);
            return true;
        }
        case AArch64OpcodeKind::SimdRev32: {
            const unsigned lanes = inst.vec_q ? 4U : 2U;
            const IRType vty_t = vecIntTypeFor(lanes, 32U);
            const IRValue vn = loadVec(inst.rn, vty_t);
            const IRValue res = builder.CreateCall(
                vty_t, "llvm.bswap.v" + std::to_string(lanes) + "i32", {vn}, "vrev32", IROpTag::RawIR);
            storeVec(inst.rd, res, !inst.vec_q);
            return true;
        }
        case AArch64OpcodeKind::SimdExt: {
            const unsigned lanes = inst.vec_lanes;
            const IRType vty_t = vecIntTypeFor(lanes, 8U);
            const IRValue vn = loadVec(inst.rn, vty_t);
            const IRValue vm = loadVec(inst.rm, vty_t);
            std::vector<int> mask;
            mask.reserve(lanes);
            for (unsigned i = 0; i < lanes; ++i) {
                mask.push_back(static_cast<int>(inst.vec_lane_idx + i));
            }
            const IRValue res = builder.CreateShuffleVector(vty_t, vn, vm, mask, "vext");
            storeVec(inst.rd, res, !inst.vec_q);
            return true;
        }
        case AArch64OpcodeKind::SimdModImm:
            return lift_simd_modimm(builder, inst);
        case AArch64OpcodeKind::SimdCopy:
            return lift_simd_copy(builder, inst);
        case AArch64OpcodeKind::SimdShiftImm:
        case AArch64OpcodeKind::SimdShiftLong:
            return lift_simd_shift_imm(builder, inst);
        case AArch64OpcodeKind::SimdLogical:
            return lift_simd_logical(builder, inst);
        case AArch64OpcodeKind::SimdThreeSame:
            return lift_simd_three_same(builder, inst);
        case AArch64OpcodeKind::SimdThreeSameSat:
            return lift_simd_three_same_sat(builder, inst);
        case AArch64OpcodeKind::SimdIndexed:
            return lift_simd_indexed(builder, inst);
        case AArch64OpcodeKind::SimdPermute:
            return lift_simd_permute(builder, inst);
        case AArch64OpcodeKind::SimdMisc2:
            return lift_simd_misc2(builder, inst);
        case AArch64OpcodeKind::SimdAcross:
            return lift_simd_across(builder, inst);
        case AArch64OpcodeKind::SimdTbl:
            return lift_simd_tbl(builder, inst);
        case AArch64OpcodeKind::SimdDot: {
            const unsigned lanes = inst.vec_lanes; // 2 (Q=0) or 4 (Q=1)
            const unsigned byte_lanes = lanes * 4U;
            const IRType bty_t = vecIntTypeFor(byte_lanes, 8U);
            const IRType ity_t = vecIntTypeFor(lanes, 32U);
            const IRValue vn = loadVec(inst.rn, bty_t);
            const IRValue vm = loadVec(inst.rm, bty_t);
            const IRValue vd = loadVec(inst.rd, ity_t);
            const char *ext_op = inst.vec_u ? "zext" : "sext";
            IRValue out = vd;
            for (unsigned i = 0; i < lanes; ++i) {
                IRValue acc = builder.CreateExtractElement(ity_t, IRType::Int32, vd, i, "dot_a");
                for (unsigned k = 0; k < 4U; ++k) {
                    const IRValue a8 = builder.CreateExtractElement(bty_t, IRType::Int8, vn, i * 4U + k, "dot_n8");
                    const IRValue b8 = builder.CreateExtractElement(bty_t, IRType::Int8, vm, i * 4U + k, "dot_m8");
                    const IRValue a32 = builder.cast(ext_op, a8, IRType::Int32, "dot_n32");
                    const IRValue b32 = builder.cast(ext_op, b8, IRType::Int32, "dot_m32");
                    const IRValue p = builder.binop("mul", IRType::Int32, a32, b32, "dot_p");
                    acc = builder.binop("add", IRType::Int32, acc, p, "dot_s");
                }
                out = builder.CreateInsertElement(ity_t, out, acc, i, "dot_o");
            }
            storeVec(inst.rd, out, !inst.vec_q);
            return true;
        }
        case AArch64OpcodeKind::SimdScalarAddp: {
            const IRValue vn = loadVec(inst.rn, IRType::Vec2xI64);
            const IRValue e0 = builder.CreateExtractElement(IRType::Vec2xI64, IRType::Int64, vn, 0, "addp_0");
            const IRValue e1 = builder.CreateExtractElement(IRType::Vec2xI64, IRType::Int64, vn, 1, "addp_1");
            storeVec(inst.rd, builder.binop("add", IRType::Int64, e0, e1, "addp_s"), true);
            return true;
        }
        case AArch64OpcodeKind::FpFixedCvt: {
            if (inst.fp_bits != 32U && inst.fp_bits != 64U) return false;
            const bool is_f64 = (inst.fp_bits == 64U);
            const IRType fty_t = is_f64 ? IRType::Double : IRType::Float;
            const IRType bty_t = is_f64 ? IRType::Int64 : IRType::Int32;
            if (inst.sub_op == 0U) {
                const IRValue iv = loadGpr(inst.rn, inst.is_64bit);
                const IRValue fv = builder.cast(inst.vec_u ? "uitofp" : "sitofp", iv, fty_t, "fxcvt_f");
                const uint64_t scale_bits = is_f64
                    ? (static_cast<uint64_t>(1023U - inst.shift_amount) << 52)
                    : (static_cast<uint64_t>(127U - inst.shift_amount) << 23);
                const IRValue scale_v = builder.cast("bitcast", IRValue::imm(bty_t, scale_bits), fty_t, "fxcvt_s");
                storeVec(inst.rd, builder.binop("fmul", fty_t, fv, scale_v, "fxcvt"), true);
            } else {
                const IRValue fv = loadVec(inst.rn, fty_t);
                const uint64_t scale_bits = is_f64
                    ? (static_cast<uint64_t>(1023U + inst.shift_amount) << 52)
                    : (static_cast<uint64_t>(127U + inst.shift_amount) << 23);
                const IRValue scale_v = builder.cast("bitcast", IRValue::imm(bty_t, scale_bits), fty_t, "fxcvt_s");
                const IRValue scaled = builder.binop("fmul", fty_t, fv, scale_v, "fxcvt_m");
                const IRType dst_t = inst.is_64bit ? IRType::Int64 : IRType::Int32;
                const std::string intr = std::string(inst.vec_u ? "llvm.fptoui.sat." : "llvm.fptosi.sat.") +
                                         (inst.is_64bit ? "i64." : "i32.") + (is_f64 ? "f64" : "f32");
                storeGpr(inst.rd, builder.CreateCall(dst_t, intr, {scaled}, "fxcvt_i", IROpTag::RawIR), inst.is_64bit);
            }
            return true;
        }
        case AArch64OpcodeKind::SimdScalarCvtInt: {
            const bool is_f64 = (inst.fp_bits == 64U);
            const IRType ity_t = is_f64 ? IRType::Int64 : IRType::Int32;
            const IRType fty_t = is_f64 ? IRType::Double : IRType::Float;
            const std::string fty = is_f64 ? "f64" : "f32";
            if (inst.sub_op == 0x1DU || inst.sub_op == 0U) {
                const IRValue iv = loadVec(inst.rn, ity_t);
                storeVec(inst.rd, builder.cast(inst.vec_u ? "uitofp" : "sitofp", iv, fty_t, "scvt_i2f"), true);
                return true;
            }
            IRValue fv = loadVec(inst.rn, fty_t);
            const bool op_hi = (inst.sub_op2 & 2U) != 0U;
            if (inst.sub_op == 0x1AU && !op_hi) {
                fv = builder.CreateCall(fty_t, "llvm.roundeven." + fty, {fv}, "sfcvtn_r", IROpTag::RawIR);
            } else if (inst.sub_op == 0x1AU && op_hi) {
                fv = builder.CreateCall(fty_t, "llvm.ceil." + fty, {fv}, "sfcvtp_r", IROpTag::RawIR);
            } else if (inst.sub_op == 0x1BU && !op_hi) {
                fv = builder.CreateCall(fty_t, "llvm.floor." + fty, {fv}, "sfcvtm_r", IROpTag::RawIR);
            } else if (inst.sub_op == 0x1CU && !op_hi) {
                fv = builder.CreateCall(fty_t, "llvm.round." + fty, {fv}, "sfcvta_r", IROpTag::RawIR);
            } else if (!(inst.sub_op == 0x1BU && op_hi)) {
                return false;
            }
            const std::string intr = std::string(inst.vec_u ? "llvm.fptoui.sat." : "llvm.fptosi.sat.") +
                                     (is_f64 ? "i64.f64" : "i32.f32");
            storeVec(inst.rd, builder.CreateCall(ity_t, intr, {fv}, "scvt_f2i", IROpTag::RawIR), true);
            return true;
        }
        case AArch64OpcodeKind::SimdThreeDiff: {
            const unsigned esz = inst.vec_esize;
            const unsigned lanes = inst.vec_lanes;
            const bool Q = inst.vec_q;
            const bool U = inst.vec_u;
            const unsigned op = inst.sub_op; // 0=ADDL, 1=ADDW, 2=SUBL, 3=SUBW
            const bool is_wide_lhs = (op == 1U || op == 3U);
            const bool is_sub = (op == 2U || op == 3U);
            const IRType full_narrow_t = vecIntTypeFor(lanes * 2U, esz * 8U);
            const IRType half_narrow_t = vecIntTypeFor(lanes, esz * 8U);
            const IRType wide_t = vecIntTypeFor(lanes, esz * 16U);
            std::vector<int> half_mask;
            half_mask.reserve(lanes);
            for (unsigned i = 0; i < lanes; ++i) half_mask.push_back(static_cast<int>(i + (Q ? lanes : 0U)));
            const char *ext_op = U ? "zext" : "sext";
            IRValue lhs;
            if (is_wide_lhs) {
                lhs = loadVec(inst.rn, wide_t);
            } else {
                const IRValue vn_full = loadVec(inst.rn, full_narrow_t);
                const IRValue vn_half = builder.CreateShuffleVector(full_narrow_t, vn_full, IRValue::poison(full_narrow_t), half_mask, "v3d_nh", half_narrow_t);
                lhs = builder.cast(ext_op, vn_half, wide_t, "v3d_nl");
            }
            const IRValue vm_full = loadVec(inst.rm, full_narrow_t);
            const IRValue vm_half = builder.CreateShuffleVector(full_narrow_t, vm_full, IRValue::poison(full_narrow_t), half_mask, "v3d_mh", half_narrow_t);
            const IRValue rhs = builder.cast(ext_op, vm_half, wide_t, "v3d_ml");
            storeVec(inst.rd, builder.binop(is_sub ? "sub" : "add", wide_t, lhs, rhs, "v3d"), false);
            return true;
        }
        default:
            return false;
    }
}

bool AArch64ToLLVMIRLiftingPass::lift_fp_scalar(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned rd = inst.rd;
    const unsigned rn = inst.rn;
    const unsigned rm = inst.rm;
    const unsigned ra = inst.ra;
    const bool is64 = inst.is_64bit;
    const IRType ty_t = intType(is64);

    if (inst.kind == AArch64OpcodeKind::FpCvtInt) {
        const unsigned opcode = inst.sub_op;
        const unsigned rmode = inst.sub_op2;
        if (inst.fp_bits == 0U && rmode == 1U && is64) {
            if (opcode == 6U) { // FMOV Xd, Vn.D[1]
                const IRValue vn = loadVec(rn, IRType::Vec2xI64);
                const IRValue hi = builder.CreateExtractElement(IRType::Vec2xI64, IRType::Int64, vn, 1, "fmov_d1_x");
                storeGpr(rd, hi, true);
                return true;
            }
            if (opcode == 7U) { // FMOV Vd.D[1], Xn
                const IRValue vd = loadVec(rd, IRType::Vec2xI64);
                const IRValue xv = loadGpr(rn, true);
                storeVec(rd, builder.CreateInsertElement(IRType::Vec2xI64, vd, xv, 1, "fmov_x_d1"), false);
                return true;
            }
        }
        if (inst.fp_bits != 32U && inst.fp_bits != 64U) return false;
        const bool is_f64 = (inst.fp_bits == 64U);
        const IRType fty_t = is_f64 ? IRType::Double : IRType::Float;
        const IRType bty_t = is_f64 ? IRType::Int64 : IRType::Int32;
        const std::string fty = is_f64 ? "f64" : "f32";
        if (opcode == 2U && rmode == 0U) { // SCVTF
            const IRValue iv = loadGpr(rn, is64);
            storeVec(rd, builder.cast("sitofp", iv, fty_t, "scvtf"), true);
        } else if (opcode == 3U && rmode == 0U) { // UCVTF
            const IRValue iv = loadGpr(rn, is64);
            storeVec(rd, builder.cast("uitofp", iv, fty_t, "ucvtf"), true);
        } else if (opcode == 0U || opcode == 1U || ((opcode == 4U || opcode == 5U) && rmode == 0U)) {
            // ARMv8 saturating FP->Int conversions with rounding mode:
            //   opcode 0/1: rmode 0=N (roundeven), 1=P (ceil), 2=M (floor), 3=Z (trunc)
            //   opcode 4/5: rmode 0=A (round, ties away from zero)
            const bool is_unsigned = (opcode == 1U || opcode == 5U);
            IRValue fv = loadVec(rn, fty_t);
            if (opcode == 4U || opcode == 5U) {
                fv = builder.CreateCall(fty_t, "llvm.round." + fty, {fv}, "fcvta_r", IROpTag::RawIR);
            } else if (rmode == 0U) {
                fv = builder.CreateCall(fty_t, "llvm.roundeven." + fty, {fv}, "fcvtn_r", IROpTag::RawIR);
            } else if (rmode == 1U) {
                fv = builder.CreateCall(fty_t, "llvm.ceil." + fty, {fv}, "fcvtp_r", IROpTag::RawIR);
            } else if (rmode == 2U) {
                fv = builder.CreateCall(fty_t, "llvm.floor." + fty, {fv}, "fcvtm_r", IROpTag::RawIR);
            }
            const std::string intr = std::string(is_unsigned ? "llvm.fptoui.sat." : "llvm.fptosi.sat.") +
                                     (is64 ? "i64." : "i32.") + fty;
            storeGpr(rd, builder.CreateCall(ty_t, intr, {fv}, is_unsigned ? "fcvtu" : "fcvts", IROpTag::RawIR), is64);
        } else if (opcode == 6U) { // FMOV GP <- FP
            const IRValue iv = loadVec(rn, bty_t);
            storeGpr(rd, iv, is64);
        } else if (opcode == 7U) { // FMOV FP <- GP
            const IRValue iv = loadGpr(rn, is64);
            storeVec(rd, iv, true);
        } else {
            return false;
        }
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::FpMovImm) {
        const IRType imm_bty_t = (inst.fp_bits == 64U) ? IRType::Int64
                               : ((inst.fp_bits == 16U) ? IRType::Int16 : IRType::Int32);
        storeVec(rd, IRValue::imm(imm_bty_t, inst.vec_imm64), true);
        return true;
    }

    const bool is_f64 = (inst.fp_bits == 64U);
    if (!is_f64 && inst.fp_bits != 32U) return false;
    const IRType fty_t = is_f64 ? IRType::Double : IRType::Float;
    const IRType bty_t = is_f64 ? IRType::Int64 : IRType::Int32;
    const std::string fty = is_f64 ? "f64" : "f32";

    if (inst.kind == AArch64OpcodeKind::FpData1) {
        const unsigned opc = inst.sub_op;
        const IRValue a = loadVec(rn, fty_t);
        IRValue res;
        if (opc == 0U) {
            res = a;
        } else if (opc == 1U) {
            const IRType bty_t = is_f64 ? IRType::Int64 : IRType::Int32;
            const IRValue bi = loadVec(rn, bty_t);
            const uint64_t mask = is_f64 ? 0x7FFFFFFFFFFFFFFFULL : 0x7FFFFFFFULL;
            storeVec(rd, builder.binop("and", bty_t, bi, IRValue::imm(bty_t, mask), "fabs"), true);
            return true;
        } else if (opc == 2U) {
            res = builder.CreateFNeg(fty_t, a, "fneg");
        } else if (opc == 3U) {
            res = builder.CreateCall(fty_t, "llvm.sqrt." + fty, {a}, "fsqrt", IROpTag::RawIR);
        } else if (opc == 4U) {
            // FCVT Sd, Dn (fptrunc double->float); avoid invalid fpext float->float
            res = is_f64 ? builder.cast("fptrunc", a, IRType::Float, "fcvt") : a;
        } else if (opc == 5U) {
            // FCVT Dd, Sn (fpext float->double); avoid invalid fpext double->double
            res = is_f64 ? a : builder.cast("fpext", a, IRType::Double, "fcvt");
        } else if (opc == 8U) {
            res = builder.CreateCall(fty_t, "llvm.roundeven." + fty, {a}, "frintn", IROpTag::RawIR);
        } else if (opc == 9U) {
            res = builder.CreateCall(fty_t, "llvm.ceil." + fty, {a}, "frintp", IROpTag::RawIR);
        } else if (opc == 10U) {
            res = builder.CreateCall(fty_t, "llvm.floor." + fty, {a}, "frintm", IROpTag::RawIR);
        } else if (opc == 11U) {
            res = builder.CreateCall(fty_t, "llvm.trunc." + fty, {a}, "frintz", IROpTag::RawIR);
        } else if (opc == 12U) {
            res = builder.CreateCall(fty_t, "llvm.round." + fty, {a}, "frinta", IROpTag::RawIR);
        } else if (opc == 14U) {
            res = builder.CreateCall(fty_t, "llvm.rint." + fty, {a}, "frintx", IROpTag::RawIR);
        } else if (opc == 15U) {
            res = builder.CreateCall(fty_t, "llvm.nearbyint." + fty, {a}, "frinti", IROpTag::RawIR);
        } else {
            return false;
        }
        storeVec(rd, res, true);
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::FpCmp || inst.kind == AArch64OpcodeKind::FpCcmp) {
        const IRValue a = loadVec(rn, fty_t);
        const bool cmp_zero = (inst.kind == AArch64OpcodeKind::FpCmp) && ((inst.sub_op & 8U) != 0U);
        const IRValue b = cmp_zero ? builder.cast("bitcast", IRValue::imm(bty_t, 0), fty_t, "fc_z") : loadVec(rm, fty_t);
        const IRValue is_un = builder.fcmp("uno", fty_t, a, b, "fc_un");
        const IRValue is_lt = builder.fcmp("olt", fty_t, a, b, "fc_lt");
        const IRValue is_eq = builder.fcmp("oeq", fty_t, a, b, "fc_eq");
        const IRValue is_ge = builder.fcmp("oge", fty_t, a, b, "fc_ge");
        IRValue fn_v = is_lt;
        IRValue fz_v = is_eq;
        IRValue fc_v = builder.binop("or", IRType::Int1, is_ge, is_un, "fc_c");
        IRValue fv_v = is_un;
        if (inst.kind == AArch64OpcodeKind::FpCcmp) {
            const IRValue c_ok = evalCond(inst.cond);
            const unsigned nzcv = static_cast<unsigned>(inst.imm2) & 0xFU;
            fn_v = builder.select(IRType::Int1, c_ok, fn_v, IRValue::imm(IRType::Int1, (nzcv >> 3) & 1U), "fcc_n");
            fz_v = builder.select(IRType::Int1, c_ok, fz_v, IRValue::imm(IRType::Int1, (nzcv >> 2) & 1U), "fcc_z");
            fc_v = builder.select(IRType::Int1, c_ok, fc_v, IRValue::imm(IRType::Int1, (nzcv >> 1) & 1U), "fcc_c");
            fv_v = builder.select(IRType::Int1, c_ok, fv_v, IRValue::imm(IRType::Int1, nzcv & 1U), "fcc_v");
        }
        builder.CreateStore(fn_v, flag_n_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
        builder.CreateStore(fz_v, flag_z_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
        builder.CreateStore(fc_v, flag_c_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
        builder.CreateStore(fv_v, flag_v_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::FpCsel) {
        const IRValue c_ok = evalCond(inst.cond);
        const IRValue a = loadVec(rn, fty_t);
        const IRValue b = loadVec(rm, fty_t);
        storeVec(rd, builder.select(fty_t, c_ok, a, b, "fcsel"), true);
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::FpData2) {
        const unsigned opc = inst.sub_op;
        const IRValue a = loadVec(rn, fty_t);
        const IRValue b = loadVec(rm, fty_t);
        IRValue res;
        if (opc == 0U) res = builder.binop("fmul", fty_t, a, b, "fp");
        else if (opc == 1U) res = builder.binop("fdiv", fty_t, a, b, "fp");
        else if (opc == 2U) res = builder.binop("fadd", fty_t, a, b, "fp");
        else if (opc == 3U) res = builder.binop("fsub", fty_t, a, b, "fp");
        else if (opc == 4U) res = builder.CreateCall(fty_t, "llvm.maximum." + fty, {a, b}, "fmax", IROpTag::RawIR);
        else if (opc == 5U) res = builder.CreateCall(fty_t, "llvm.minimum." + fty, {a, b}, "fmin", IROpTag::RawIR);
        else if (opc == 6U) res = builder.CreateCall(fty_t, "llvm.maxnum." + fty, {a, b}, "fmaxnm", IROpTag::RawIR);
        else if (opc == 7U) res = builder.CreateCall(fty_t, "llvm.minnum." + fty, {a, b}, "fminnm", IROpTag::RawIR);
        else if (opc == 8U) {
            const IRValue p = builder.binop("fmul", fty_t, a, b, "fnmul_p");
            res = builder.CreateFNeg(fty_t, p, "fnmul");
        } else {
            return false;
        }
        storeVec(rd, res, true);
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::FpData3) {
        const unsigned o1 = inst.sub_op;
        const unsigned o0 = inst.sub_op2;
        const IRValue a = loadVec(ra, fty_t);
        const IRValue n = loadVec(rn, fty_t);
        const IRValue m = loadVec(rm, fty_t);
        const IRValue p = builder.binop("fmul", fty_t, n, m, "fma_p");
        IRValue res;
        if (o1 == 0U && o0 == 0U) res = builder.binop("fadd", fty_t, a, p, "fmadd");
        else if (o1 == 0U && o0 == 1U) res = builder.binop("fsub", fty_t, a, p, "fmsub");
        else if (o1 == 1U && o0 == 0U) {
            const IRValue na = builder.CreateFNeg(fty_t, a, "fnm_a");
            res = builder.binop("fsub", fty_t, na, p, "fnmadd");
        } else {
            res = builder.binop("fsub", fty_t, p, a, "fnmsub");
        }
        storeVec(rd, res, true);
        return true;
    }

    return false;
}

bool AArch64ToLLVMIRLiftingPass::lift_crypto_sha1(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    stats.crypto_sha1_lifted++;
    const unsigned rd = inst.rd;
    const unsigned rn = inst.rn;
    const unsigned rm = inst.rm;

    if (inst.kind == AArch64OpcodeKind::CryptoSha1H) {
        const IRValue x = loadVec(rn, IRType::Int32);
        const IRValue r = builder.CreateCall(
            IRType::Int32, "llvm.fshr.i32", {x, x, IRValue::imm(IRType::Int32, 2)}, "sha1h", IROpTag::RawIR);
        storeVec(rd, r, true);
        return true;
    }
    if (inst.kind == AArch64OpcodeKind::CryptoSha1Su1) {
        const IRValue vd = loadVec(rd, IRType::Vec4xI32);
        const IRValue vn = loadVec(rn, IRType::Vec4xI32);
        const IRValue t_shuf = builder.CreateShuffleVector(IRType::Vec4xI32, vn, IRValue::zero_vec(IRType::Vec4xI32), {1, 2, 3, 4}, "su1_t0");
        const IRValue t = builder.binop("xor", IRType::Vec4xI32, vd, t_shuf, "su1_t1");
        const IRValue t0 = builder.CreateExtractElement(IRType::Vec4xI32, IRType::Int32, t, 0, "su1_e0");
        const IRValue t1 = builder.CreateExtractElement(IRType::Vec4xI32, IRType::Int32, t, 1, "su1_e1");
        const IRValue t2 = builder.CreateExtractElement(IRType::Vec4xI32, IRType::Int32, t, 2, "su1_e2");
        const IRValue t3 = builder.CreateExtractElement(IRType::Vec4xI32, IRType::Int32, t, 3, "su1_e3");
        const IRValue t3_x = builder.binop("xor", IRType::Int32, t3, t0, "su1_e3x");
        IRValue r_in = builder.CreateInsertElement(IRType::Vec4xI32, t, t3_x, 3, "su1_in");
        const IRValue sh_v = splatUIntVec(IRType::Vec4xI32, 4, 32, 31);
        const IRValue rot = builder.CreateCall(IRType::Vec4xI32, "llvm.fshr.v4i32", {r_in, r_in, sh_v}, "su1_rot", IROpTag::RawIR);
        const IRValue r0 = builder.CreateExtractElement(IRType::Vec4xI32, IRType::Int32, rot, 0, "su1_r0");
        const IRValue r3 = builder.CreateExtractElement(IRType::Vec4xI32, IRType::Int32, rot, 3, "su1_r3");
        const IRValue r3_rot = builder.CreateCall(IRType::Int32, "llvm.fshr.i32", {r3, r3, IRValue::imm(IRType::Int32, 31)}, "su1_r3r", IROpTag::RawIR);
        const IRValue r3_f = builder.binop("xor", IRType::Int32, r3_rot, r0, "su1_r3f");
        const IRValue out = builder.CreateInsertElement(IRType::Vec4xI32, rot, r3_f, 3, "su1_out");
        (void)t1; (void)t2;
        storeVec(rd, out, false);
        return true;
    }
    if (inst.kind == AArch64OpcodeKind::CryptoSha1Op) {
        const unsigned opc = inst.sub_op;
        if (opc == 3U) { // SHA1SU0
            const IRValue vd = loadVec(rd, IRType::Vec4xI32);
            const IRValue vn = loadVec(rn, IRType::Vec4xI32);
            const IRValue vm = loadVec(rm, IRType::Vec4xI32);
            const IRValue s2 = builder.CreateShuffleVector(IRType::Vec4xI32, vd, vn, {2, 3, 4, 5}, "su0_s");
            const IRValue x1 = builder.binop("xor", IRType::Vec4xI32, vd, s2, "su0_x1");
            const IRValue out = builder.binop("xor", IRType::Vec4xI32, x1, vm, "su0_out");
            storeVec(rd, out, false);
            return true;
        }
        const IRValue vd = loadVec(rd, IRType::Vec4xI32);
        const IRValue vm = loadVec(rm, IRType::Vec4xI32);
        IRValue x0 = builder.CreateExtractElement(IRType::Vec4xI32, IRType::Int32, vd, 0, "sh_a");
        IRValue x1 = builder.CreateExtractElement(IRType::Vec4xI32, IRType::Int32, vd, 1, "sh_b");
        IRValue x2 = builder.CreateExtractElement(IRType::Vec4xI32, IRType::Int32, vd, 2, "sh_c");
        IRValue x3 = builder.CreateExtractElement(IRType::Vec4xI32, IRType::Int32, vd, 3, "sh_d");
        IRValue y  = loadVec(rn, IRType::Int32);
        for (unsigned e = 0; e < 4U; ++e) {
            const IRValue we = builder.CreateExtractElement(IRType::Vec4xI32, IRType::Int32, vm, e, "sh_w");
            IRValue f;
            if (opc == 0U) {
                const IRValue bc = builder.binop("and", IRType::Int32, x1, x2, "shc1");
                const IRValue nb = builder.binop("xor", IRType::Int32, x1, IRValue::imm(IRType::Int32, ~0ULL), "shc2");
                const IRValue nbd = builder.binop("and", IRType::Int32, nb, x3, "shc3");
                f = builder.binop("or", IRType::Int32, bc, nbd, "shcf");
            } else if (opc == 1U) {
                const IRValue bc = builder.binop("xor", IRType::Int32, x1, x2, "shp1");
                f = builder.binop("xor", IRType::Int32, bc, x3, "shpf");
            } else {
                const IRValue bc = builder.binop("and", IRType::Int32, x1, x2, "shm1");
                const IRValue bd = builder.binop("and", IRType::Int32, x1, x3, "shm2");
                const IRValue cd = builder.binop("and", IRType::Int32, x2, x3, "shm3");
                const IRValue m1 = builder.binop("or", IRType::Int32, bc, bd, "shm4");
                f = builder.binop("or", IRType::Int32, m1, cd, "shmf");
            }
            const IRValue r5 = builder.CreateCall(IRType::Int32, "llvm.fshr.i32", {x0, x0, IRValue::imm(IRType::Int32, 27)}, "shr5", IROpTag::RawIR);
            const IRValue t1 = builder.binop("add", IRType::Int32, y, r5, "sht1");
            const IRValue t2 = builder.binop("add", IRType::Int32, t1, f, "sht2");
            const IRValue t  = builder.binop("add", IRType::Int32, t2, we, "sht");
            const IRValue nb_rot = builder.CreateCall(IRType::Int32, "llvm.fshr.i32", {x1, x1, IRValue::imm(IRType::Int32, 2)}, "shr30", IROpTag::RawIR);
            y = x3; x3 = x2; x2 = nb_rot; x1 = x0; x0 = t;
        }
        IRValue out = IRValue::zero_vec(IRType::Vec4xI32);
        out = builder.CreateInsertElement(IRType::Vec4xI32, out, x0, 0, "sho0");
        out = builder.CreateInsertElement(IRType::Vec4xI32, out, x1, 1, "sho1");
        out = builder.CreateInsertElement(IRType::Vec4xI32, out, x2, 2, "sho2");
        out = builder.CreateInsertElement(IRType::Vec4xI32, out, x3, 3, "sho3");
        storeVec(rd, out, false);
        return true;
    }
    return false;
}

bool AArch64ToLLVMIRLiftingPass::lift_crypto_sha3(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned rd = inst.rd;
    const unsigned rn = inst.rn;
    const unsigned rm = inst.rm;
    const unsigned ra = inst.ra;
    if (inst.sub_op == 0U) { // EOR3: Vd = Vn ^ Vm ^ Va
        const IRValue a = loadVec(rn, IRType::Int128);
        const IRValue b = loadVec(rm, IRType::Int128);
        const IRValue c = loadVec(ra, IRType::Int128);
        const IRValue ab = builder.binop("xor", IRType::Int128, a, b, "eor3_1");
        storeVec(rd, builder.binop("xor", IRType::Int128, ab, c, "eor3"), false);
        return true;
    }
    if (inst.sub_op == 1U) { // BCAX: Vd = Vn ^ (Vm & ~Va)
        const IRValue a = loadVec(rn, IRType::Int128);
        const IRValue b = loadVec(rm, IRType::Int128);
        const IRValue c = loadVec(ra, IRType::Int128);
        const IRValue nc = builder.binop("xor", IRType::Int128, c, IRValue::imm(IRType::Int128, ~0ULL), "bcax_nc");
        const IRValue bc = builder.binop("and", IRType::Int128, b, nc, "bcax_and");
        storeVec(rd, builder.binop("xor", IRType::Int128, a, bc, "bcax"), false);
        return true;
    }
    if (inst.sub_op == 2U) { // RAX1: Vd.2d = Vn.2d ^ ROL(Vm.2d, 1)
        const IRValue a = loadVec(rn, IRType::Vec2xI64);
        const IRValue b = loadVec(rm, IRType::Vec2xI64);
        const IRValue shl = builder.binop("shl", IRType::Vec2xI64, b, splatUIntVec(IRType::Vec2xI64, 2, 64, 1), "rax_l");
        const IRValue shr = builder.binop("lshr", IRType::Vec2xI64, b, splatUIntVec(IRType::Vec2xI64, 2, 64, 63), "rax_r");
        const IRValue rot = builder.binop("or", IRType::Vec2xI64, shl, shr, "rax_rot");
        storeVec(rd, builder.binop("xor", IRType::Vec2xI64, a, rot, "rax1"), false);
        return true;
    }
    if (inst.sub_op == 3U) { // XAR: Vd.2d = ROR(Vn.2d ^ Vm.2d, imm6)
        const IRValue a = loadVec(rn, IRType::Vec2xI64);
        const IRValue b = loadVec(rm, IRType::Vec2xI64);
        const IRValue x = builder.binop("xor", IRType::Vec2xI64, a, b, "xar_x");
        const unsigned r = inst.shift_amount & 63U;
        if (r == 0U) {
            storeVec(rd, x, false);
        } else {
            const IRValue shr = builder.binop("lshr", IRType::Vec2xI64, x, splatUIntVec(IRType::Vec2xI64, 2, 64, r), "xar_r");
            const IRValue shl = builder.binop("shl", IRType::Vec2xI64, x, splatUIntVec(IRType::Vec2xI64, 2, 64, 64U - r), "xar_l");
            storeVec(rd, builder.binop("or", IRType::Vec2xI64, shr, shl, "xar"), false);
        }
        return true;
    }
    return false;
}

bool AArch64ToLLVMIRLiftingPass::lift_simd_modimm(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned cmode = inst.sub_op;
    const bool Q = inst.vec_q;
    const bool U = inst.vec_u;
    uint64_t v64 = inst.vec_imm64;
    if (cmode < 12U && (cmode & 1U) != 0U) {
        IRValue cur = loadVec(inst.rd, IRType::Vec2xI64);
        if (U) {
            const uint64_t mask = ~v64;
            const IRValue mvec{IRType::Vec2xI64, "<i64 " + std::to_string(static_cast<int64_t>(mask)) + ", i64 " + std::to_string(Q ? static_cast<int64_t>(mask) : 0LL) + ">", true, 0, nullptr};
            storeVec(inst.rd, builder.binop("and", IRType::Vec2xI64, cur, mvec, "vbic_i"), false);
        } else {
            if (!Q) {
                cur = builder.CreateInsertElement(IRType::Vec2xI64, cur, IRValue::imm_u64(0), 1, "vorr_z");
            }
            const IRValue mvec{IRType::Vec2xI64, "<i64 " + std::to_string(static_cast<int64_t>(v64)) + ", i64 " + std::to_string(Q ? static_cast<int64_t>(v64) : 0LL) + ">", true, 0, nullptr};
            storeVec(inst.rd, builder.binop("or", IRType::Vec2xI64, cur, mvec, "vorr_i"), false);
        }
    } else {
        if (U && cmode != 14U && cmode != 15U) {
            v64 = ~v64;
        }
        IRValue cur_z = builder.CreateInsertElement(IRType::Vec2xI64, IRValue::zero_vec(IRType::Vec2xI64), IRValue::imm_u64(v64), 0, "movi_v");
        if (Q) {
            cur_z = builder.CreateInsertElement(IRType::Vec2xI64, cur_z, IRValue::imm_u64(v64), 1, "movi_v2");
        }
        storeVec(inst.rd, cur_z, false);
    }
    return true;
}

bool AArch64ToLLVMIRLiftingPass::lift_simd_copy(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned esz = inst.vec_esize;
    const unsigned lanes = inst.vec_lanes;
    const unsigned idx = inst.vec_lane_idx;
    const unsigned imm4 = inst.sub_op;
    const bool Q = inst.vec_q;
    const bool U = inst.vec_u;
    const IRType sty_t = intTypeForBytes(esz);
    const IRType vty_t = vecIntTypeFor(lanes, esz * 8U);
    const IRType full_vty_t = vecIntTypeFor(16U / esz, esz * 8U);

    if (!U && imm4 == 7U) { // UMOV
        const IRValue v = loadVec(inst.rn, full_vty_t);
        IRValue el = builder.CreateExtractElement(full_vty_t, sty_t, v, idx, "umov");
        if (esz < 4U) el = builder.cast("zext", el, IRType::Int32, "umov_zx");
        storeGpr(inst.rd, el, Q);
    } else if (!U && imm4 == 5U) { // SMOV
        const IRValue v = loadVec(inst.rn, full_vty_t);
        IRValue el = builder.CreateExtractElement(full_vty_t, sty_t, v, idx, "smov");
        const IRType dst_t = Q ? IRType::Int64 : IRType::Int32;
        if (esz < (Q ? 8U : 4U)) el = builder.cast("sext", el, dst_t, "smov_sx");
        storeGpr(inst.rd, el, Q);
    } else if (!U && imm4 == 1U) { // DUP vD, Rn
        IRValue gval = loadGpr(inst.rn, esz == 8U);
        if (esz < 4U) gval = builder.cast("trunc", gval, sty_t, "dup_tr");
        IRValue cur = IRValue::zero_vec(vty_t);
        for (unsigned i = 0; i < lanes; ++i) {
            cur = builder.CreateInsertElement(vty_t, cur, gval, i, "dup_v");
        }
        storeVec(inst.rd, cur, !Q);
    } else if (!U && imm4 == 3U) { // INS vD[idx], Rn
        IRValue gval = loadGpr(inst.rn, esz == 8U);
        if (esz < 4U) gval = builder.cast("trunc", gval, sty_t, "ins_tr");
        const IRValue cur = loadVec(inst.rd, full_vty_t);
        storeVec(inst.rd, builder.CreateInsertElement(full_vty_t, cur, gval, idx, "ins_v"), false);
    } else if (!U && imm4 == 0U) { // DUP vD, vN[idx]
        const IRValue vn = loadVec(inst.rn, full_vty_t);
        const IRValue el = builder.CreateExtractElement(full_vty_t, sty_t, vn, idx, "dupel");
        IRValue cur = IRValue::zero_vec(vty_t);
        for (unsigned i = 0; i < lanes; ++i) {
            cur = builder.CreateInsertElement(vty_t, cur, el, i, "dup_ve");
        }
        storeVec(inst.rd, cur, !Q);
    } else if (U && Q) { // INS vD[dst_idx], vN[src_idx]
        const IRValue vn = loadVec(inst.rn, full_vty_t);
        const IRValue vd = loadVec(inst.rd, full_vty_t);
        const IRValue el = builder.CreateExtractElement(full_vty_t, sty_t, vn, inst.vec_lane_idx2, "insel_v");
        storeVec(inst.rd, builder.CreateInsertElement(full_vty_t, vd, el, idx, "insel_out"), false);
    } else {
        return false;
    }
    return true;
}

bool AArch64ToLLVMIRLiftingPass::lift_simd_shift_imm(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned esz = inst.vec_esize;
    const unsigned lanes = inst.vec_lanes;
    const bool Q = inst.vec_q;
    const bool U = inst.vec_u;

    if (inst.kind == AArch64OpcodeKind::SimdShiftLong) {
        const IRType src_t = vecIntTypeFor(lanes * 2U, esz * 8U);
        const IRType dst_t = vecIntTypeFor(lanes, esz * 16U);
        const IRValue src_v = loadVec(inst.rn, src_t);
        std::vector<int> mask;
        for (unsigned i = 0; i < lanes; ++i) mask.push_back(static_cast<int>(i + (Q ? lanes : 0U)));
        const IRType half_t = vecIntTypeFor(lanes, esz * 8U);
        const IRValue shuf = builder.CreateShuffleVector(src_t, src_v, IRValue::poison(src_t), mask, "ushll_shuf", half_t);
        IRValue zx = builder.cast(U ? "zext" : "sext", shuf, dst_t, "ushll_zx");
        if (inst.shift_amount > 0U) {
            zx = builder.binop("shl", dst_t, zx, splatUIntVec(dst_t, lanes, esz * 16U, inst.shift_amount), "ushll_sh");
        }
        storeVec(inst.rd, zx, false);
        return true;
    }

    const unsigned bits = esz * 8U;
    const unsigned opcode = inst.sub_op;
    const unsigned imm_hb = static_cast<unsigned>(inst.imm);
    const IRType vty_t = vecIntTypeFor(lanes, bits);
    const IRValue vn = loadVec(inst.rn, vty_t);
    if (opcode == 0x0AU) { // SHL
        const unsigned sh = imm_hb - bits;
        const IRValue res = builder.binop("shl", vty_t, vn, splatUIntVec(vty_t, lanes, bits, sh), "vshl_i");
        storeVec(inst.rd, res, !Q);
    } else if (opcode == 0x00U || opcode == 0x02U) { // SSHR / USHR
        const unsigned sh = (bits * 2U) - imm_hb;
        if (sh >= bits) {
            if (U) {
                storeVec(inst.rd, IRValue::zero_vec(vty_t), !Q);
            } else {
                const IRValue res = builder.binop("ashr", vty_t, vn, splatUIntVec(vty_t, lanes, bits, bits - 1U), "vsshr_m");
                storeVec(inst.rd, res, !Q);
            }
        } else {
            const IRValue res = builder.binop(U ? "lshr" : "ashr", vty_t, vn, splatUIntVec(vty_t, lanes, bits, sh), "vshr_i");
            storeVec(inst.rd, res, !Q);
        }
    } else if (opcode == 0x10U && !U && esz <= 4U) { // SHRN / SHRN2
        const unsigned nlanes = 8U / esz;
        const unsigned wide_bits = esz * 16U;
        const unsigned sh = wide_bits - imm_hb;
        const IRType wide_t = vecIntTypeFor(nlanes, wide_bits);
        const IRType narrow_t = vecIntTypeFor(nlanes, esz * 8U);
        const IRValue src = loadVec(inst.rn, wide_t);
        const IRValue shifted = builder.binop("lshr", wide_t, src, splatUIntVec(wide_t, nlanes, wide_bits, sh), "vshrn_s");
        const IRValue tr = builder.cast("trunc", shifted, narrow_t, "vshrn");
        if (!Q) {
            storeVec(inst.rd, tr, true);
        } else {
            const IRType full_t = vecIntTypeFor(nlanes * 2U, esz * 8U);
            const IRValue cur = loadVec(inst.rd, full_t);
            const IRValue tr_lo = builder.CreateShuffleVector(narrow_t, tr, IRValue::poison(narrow_t),
                [nlanes]() { std::vector<int> m; for (unsigned i = 0; i < nlanes * 2U; ++i) m.push_back(static_cast<int>(i % nlanes)); return m; }(),
                "vshrn_ext", full_t);
            std::vector<int> merge_m;
            for (unsigned i = 0; i < nlanes; ++i) merge_m.push_back(static_cast<int>(i));
            for (unsigned i = 0; i < nlanes; ++i) merge_m.push_back(static_cast<int>(nlanes * 2U + i));
            storeVec(inst.rd, builder.CreateShuffleVector(full_t, cur, tr_lo, merge_m, "vshrn2"), false);
        }
    } else if ((opcode == 0x1CU || opcode == 0x1FU) && (esz == 4U || esz == 8U)) {
        // AdvSIMD Vector Fixed-Point SCVTF/UCVTF (0x1C) and FCVTZS/FCVTZU (0x1F)
        const bool is_f64 = (esz == 8U);
        if (is_f64 && !Q) return false;
        const unsigned flanes = is_f64 ? 2U : (Q ? 4U : 2U);
        const unsigned fbits = (bits * 2U) - imm_hb;
        const IRType ivty_t = vecIntTypeFor(flanes, bits);
        const IRType fvty_t = vecFloatTypeFor(flanes, is_f64);
        if (opcode == 0x1CU) {
            const IRValue vin = loadVec(inst.rn, ivty_t);
            const IRValue fv = builder.cast(U ? "uitofp" : "sitofp", vin, fvty_t, "vfxcvt_f");
            const uint64_t scale_bits = is_f64
                ? (static_cast<uint64_t>(1023U - fbits) << 52)
                : (static_cast<uint64_t>(127U - fbits) << 23);
            const IRValue scale_v = builder.cast("bitcast", splatUIntVec(ivty_t, flanes, bits, scale_bits), fvty_t, "vfxcvt_s");
            storeVec(inst.rd, builder.binop("fmul", fvty_t, fv, scale_v, "vfxcvt"), !Q);
        } else {
            const IRValue fv = loadVec(inst.rn, fvty_t);
            const uint64_t scale_bits = is_f64
                ? (static_cast<uint64_t>(1023U + fbits) << 52)
                : (static_cast<uint64_t>(127U + fbits) << 23);
            const IRValue scale_v = builder.cast("bitcast", splatUIntVec(ivty_t, flanes, bits, scale_bits), fvty_t, "vfxcvt_s");
            const IRValue scaled = builder.binop("fmul", fvty_t, fv, scale_v, "vfxcvt_m");
            const std::string suffix = is_f64 ? "v2i64.v2f64" : (Q ? "v4i32.v4f32" : "v2i32.v2f32");
            const std::string intr = std::string(U ? "llvm.fptoui.sat." : "llvm.fptosi.sat.") + suffix;
            storeVec(inst.rd, builder.CreateCall(ivty_t, intr, {scaled}, "vfxcvt_i", IROpTag::RawIR), !Q);
        }
    } else {
        return false;
    }
    return true;
}

bool AArch64ToLLVMIRLiftingPass::lift_simd_logical(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned sz = inst.sub_op;
    const bool U = inst.vec_u;
    const IRType vty_t = inst.vec_q ? IRType::Int128 : IRType::Int64;
    return emitVectorBinaryOp(inst, vty_t, [&](const IRValue &a, const IRValue &b, IRValue &res) {
        if (!U) {
            if (sz == 0U) res = builder.binop("and", vty_t, a, b, "vand");
            else if (sz == 1U) {
                const IRValue nb = builder.binop("xor", vty_t, b, IRValue::imm(vty_t, ~0ULL), "vbic_n");
                res = builder.binop("and", vty_t, a, nb, "vbic");
            } else if (sz == 2U) res = builder.binop("or", vty_t, a, b, "vorr");
            else {
                const IRValue nb = builder.binop("xor", vty_t, b, IRValue::imm(vty_t, ~0ULL), "vorn_n");
                res = builder.binop("or", vty_t, a, nb, "vorn");
            }
        } else {
            if (sz == 0U) res = builder.binop("xor", vty_t, a, b, "veor");
            else if (sz == 1U) { // BSL
                const IRValue d = loadVec(inst.rd, vty_t);
                res = emitBitwiseSelect(builder, vty_t, d, a, b, "bsl_nd", "bsl_1", "bsl_2", "vbsl");
            } else if (sz == 2U) { // BIT
                const IRValue d = loadVec(inst.rd, vty_t);
                res = emitBitwiseSelect(builder, vty_t, b, a, d, "bit_nb", "bit_1", "bit_2", "vbit");
            } else { // BIF
                const IRValue d = loadVec(inst.rd, vty_t);
                const IRValue nb = builder.binop("xor", vty_t, b, IRValue::imm(vty_t, ~0ULL), "bif_nb");
                const IRValue t1 = builder.binop("and", vty_t, nb, a, "bif_1");
                const IRValue t2 = builder.binop("and", vty_t, b, d, "bif_2");
                res = builder.binop("or", vty_t, t1, t2, "vbif");
            }
        }
        return true;
    });
}

bool AArch64ToLLVMIRLiftingPass::lift_simd_three_same(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned opcode = inst.sub_op;
    const bool U = inst.vec_u;
    // AdvSIMD FP32/FP64 Three-Same (opcode 0x18..0x1F; bit 23 = op_hi, bit 22 = sz: 0=f32, 1=f64)
    if (opcode >= 0x18U) {
        const unsigned sz_bits = inst.sub_op2;
        const bool is_f64 = (sz_bits & 1U) != 0U;
        const bool op_hi = (sz_bits & 2U) != 0U;
        if (is_f64 && !inst.vec_q) return false;
        const unsigned flanes = is_f64 ? 2U : (inst.vec_q ? 4U : 2U);
        const IRType fvty_t = vecFloatTypeFor(flanes, is_f64);
        const IRType ivty_t = vecIntTypeFor(flanes, is_f64 ? 64U : 32U);
        const std::string fstr = is_f64 ? "v2f64" : (inst.vec_q ? "v4f32" : "v2f32");
        const IRValue a = loadVec(inst.rn, fvty_t);
        const IRValue b = loadVec(inst.rm, fvty_t);
        IRValue res;
        if (!U && !op_hi && opcode == 0x1AU) {
            res = builder.binop("fadd", fvty_t, a, b, "vfadd");
        } else if (!U && op_hi && opcode == 0x1AU) {
            res = builder.binop("fsub", fvty_t, a, b, "vfsub");
        } else if (U && !op_hi && opcode == 0x1BU) {
            res = builder.binop("fmul", fvty_t, a, b, "vfmul");
        } else if (U && !op_hi && opcode == 0x1FU) {
            res = builder.binop("fdiv", fvty_t, a, b, "vfdiv");
        } else if (!U && !op_hi && opcode == 0x1EU) {
            res = builder.CreateCall(fvty_t, "llvm.maximum." + fstr, {a, b}, "vfmax", IROpTag::RawIR);
        } else if (!U && op_hi && opcode == 0x1EU) {
            res = builder.CreateCall(fvty_t, "llvm.minimum." + fstr, {a, b}, "vfmin", IROpTag::RawIR);
        } else if (!U && !op_hi && opcode == 0x18U) {
            res = builder.CreateCall(fvty_t, "llvm.maxnum." + fstr, {a, b}, "vfmaxnm", IROpTag::RawIR);
        } else if (!U && op_hi && opcode == 0x18U) {
            res = builder.CreateCall(fvty_t, "llvm.minnum." + fstr, {a, b}, "vfminnm", IROpTag::RawIR);
        } else if (!U && !op_hi && opcode == 0x1CU) {
            const IRValue cmp = builder.fcmp("oeq", fvty_t, a, b, "vfcmeq_c");
            storeVec(inst.rd, builder.cast("sext", cmp, ivty_t, "vfcmeq"), !inst.vec_q);
            return true;
        } else if (U && op_hi && opcode == 0x1CU) {
            const IRValue cmp = builder.fcmp("ogt", fvty_t, a, b, "vfcmgt_c");
            storeVec(inst.rd, builder.cast("sext", cmp, ivty_t, "vfcmgt"), !inst.vec_q);
            return true;
        } else if (U && !op_hi && opcode == 0x1CU) {
            const IRValue cmp = builder.fcmp("oge", fvty_t, a, b, "vfcmge_c");
            storeVec(inst.rd, builder.cast("sext", cmp, ivty_t, "vfcmge"), !inst.vec_q);
            return true;
        } else if (!U && !op_hi && opcode == 0x19U) {
            const IRValue d = loadVec(inst.rd, fvty_t);
            res = builder.CreateCall(fvty_t, "llvm.fma." + fstr, {a, b, d}, "vfmla", IROpTag::RawIR);
        } else if (!U && op_hi && opcode == 0x19U) {
            const IRValue d = loadVec(inst.rd, fvty_t);
            const IRValue na = builder.CreateFNeg(fvty_t, a, "vfmls_n");
            res = builder.CreateCall(fvty_t, "llvm.fma." + fstr, {na, b, d}, "vfmls", IROpTag::RawIR);
        } else {
            return false;
        }
        storeVec(inst.rd, res, !inst.vec_q);
        return true;
    }

    const unsigned esz = inst.vec_esize;
    const unsigned lanes = inst.vec_lanes;
    const IRType vty_t = vecIntTypeFor(lanes, esz * 8U);
    return emitVectorBinaryOp(inst, vty_t, [&](const IRValue &a, const IRValue &b, IRValue &res) {
        if (opcode == 0x10U) {
            res = builder.binop(U ? "sub" : "add", vty_t, a, b, "vaddsub");
        } else if (opcode == 0x11U && U) {
            res = emitVectorCompareMask(builder, "eq", vty_t, a, b, "vcmeq_c", "vcmeq");
        } else if (opcode == 0x11U && !U) {
            const IRValue an = builder.binop("and", vty_t, a, b, "vcmtst_a");
            res = emitVectorCompareMask(builder, "ne", vty_t, an, IRValue::zero_vec(vty_t), "vcmtst_c", "vcmtst");
        } else if (opcode == 0x06U) {
            res = emitVectorCompareMask(builder, U ? "ugt" : "sgt", vty_t, a, b, "vcmgt_c", "vcmgt");
        } else if (opcode == 0x07U) {
            res = emitVectorCompareMask(builder, U ? "uge" : "sge", vty_t, a, b, "vcmge_c", "vcmge");
        } else if (opcode == 0x08U) { // SSHL / USHL
            const unsigned bits = esz * 8U;
            const IRType b8_t = vecIntTypeFor(lanes, 8U);
            const IRValue b_tr = (esz > 1U) ? builder.cast("trunc", b, b8_t, "vshl_b8") : b;
            const IRValue sh_s = (esz > 1U) ? builder.cast("sext", b_tr, vty_t, "vshl_sx") : b_tr;
            const IRValue is_neg = builder.icmp("slt", vty_t, sh_s, IRValue::zero_vec(vty_t), "vshl_neg");
            const IRValue neg_sh = builder.binop("sub", vty_t, IRValue::zero_vec(vty_t), sh_s, "vshl_ns");
            const IRValue max_sh = splatUIntVec(vty_t, lanes, bits, bits - 1U);
            const IRValue sh_l_oob = builder.icmp("sge", vty_t, sh_s, splatUIntVec(vty_t, lanes, bits, bits), "vshl_lo");
            const IRValue sh_l_amt = builder.select(vty_t, sh_l_oob, IRValue::zero_vec(vty_t), sh_s, "vshl_la");
            const IRValue lval_raw = builder.binop("shl", vty_t, a, sh_l_amt, "vshl_lr");
            const IRValue lval = builder.select(vty_t, sh_l_oob, IRValue::zero_vec(vty_t), lval_raw, "vshl_l");
            const IRValue sh_r_oob = builder.icmp("sge", vty_t, neg_sh, splatUIntVec(vty_t, lanes, bits, bits), "vshl_ro");
            const IRValue sh_r_amt = builder.select(vty_t, sh_r_oob, max_sh, neg_sh, "vshl_ra");
            const IRValue rval_raw = builder.binop(U ? "lshr" : "ashr", vty_t, a, sh_r_amt, "vshl_rr");
            const IRValue rval = U ? builder.select(vty_t, sh_r_oob, IRValue::zero_vec(vty_t), rval_raw, "vshl_r") : rval_raw;
            res = builder.select(vty_t, is_neg, rval, lval, "vshl");
        } else if (opcode == 0x0CU) {
            res = emitVectorMinMax(builder, U ? "ugt" : "sgt", vty_t, a, b, "vmax_c", "vmax");
        } else if (opcode == 0x0DU) {
            res = emitVectorMinMax(builder, U ? "ult" : "slt", vty_t, a, b, "vmin_c", "vmin");
        } else if (opcode == 0x12U) { // MLA (U=0) / MLS (U=1)
            const IRValue d = loadVec(inst.rd, vty_t);
            const IRValue p = builder.binop("mul", vty_t, a, b, "vmla_p");
            res = builder.binop(U ? "sub" : "add", vty_t, d, p, U ? "vmls" : "vmla");
        } else if (opcode == 0x13U && !U) {
            res = builder.binop("mul", vty_t, a, b, "vmul");
        } else {
            return false;
        }
        return true;
    });
}

bool AArch64ToLLVMIRLiftingPass::lift_simd_three_same_sat(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned bits = inst.vec_esize * 8U;
    const unsigned lanes = inst.vec_lanes;
    const IRType vty_t = vecIntTypeFor(lanes, bits);
    return emitVectorBinaryOp(inst, vty_t, [&](const IRValue &a, const IRValue &b, IRValue &res) {
        const std::string intr = std::string("llvm.") + (inst.vec_u ? "u" : "s") +
                                 (inst.is_sub ? "sub" : "add") + ".sat.v" +
                                 std::to_string(lanes) + "i" + std::to_string(bits);
        res = builder.CreateCall(vty_t, intr, {a, b}, "vsat", IROpTag::RawIR);
        return true;
    });
}

bool AArch64ToLLVMIRLiftingPass::lift_simd_indexed(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned esz = inst.vec_esize;
    const unsigned lanes = inst.vec_lanes;
    const bool is_fp = (inst.sub_op & 4U) != 0U;
    const unsigned acc_mode = inst.sub_op & 3U; // 0=MUL, 1=MLA, 2=MLS
    if (is_fp && esz != 4U && esz != 8U) return false;

    const unsigned full_lanes = 16U / esz;
    if (lanes == 1U) {
        if (!is_fp) return false;
        const bool is_f64 = (esz == 8U);
        const IRType fty = is_f64 ? IRType::Double : IRType::Float;
        const IRType full_vty_t = vecFloatTypeFor(full_lanes, is_f64);
        const IRValue vn = loadVec(inst.rn, fty);
        const IRValue vm_full = loadVec(inst.rm, full_vty_t);
        const IRValue vm_el = builder.CreateExtractElement(full_vty_t, fty, vm_full, inst.vec_lane_idx, "vidx_el");
        IRValue res;
        if (acc_mode == 0U) {
            res = builder.binop("fmul", fty, vn, vm_el, "vidx_mul");
        } else {
            const IRValue vd = loadVec(inst.rd, fty);
            const std::string fstr = is_f64 ? "f64" : "f32";
            const IRValue lhs = (acc_mode == 2U) ? builder.CreateFNeg(fty, vn, "vidx_neg") : vn;
            res = builder.CreateCall(fty, "llvm.fma." + fstr, {lhs, vm_el, vd},
                                     acc_mode == 2U ? "vidx_fmls" : "vidx_fmla", IROpTag::RawIR);
        }
        storeVec(inst.rd, res, true);
        return true;
    }

    const IRType vty_t = is_fp ? vecFloatTypeFor(lanes, esz == 8U) : vecIntTypeFor(lanes, esz * 8U);
    const IRType full_vty_t = is_fp ? vecFloatTypeFor(full_lanes, esz == 8U) : vecIntTypeFor(full_lanes, esz * 8U);
    const IRValue vn = loadVec(inst.rn, vty_t);
    const IRValue vm_full = loadVec(inst.rm, full_vty_t);
    std::vector<int> splat_mask(lanes, static_cast<int>(inst.vec_lane_idx));
    const IRValue vm_splat = builder.CreateShuffleVector(full_vty_t, vm_full, IRValue::poison(full_vty_t), splat_mask, "vidx_sp", vty_t);
    IRValue res;
    if (is_fp && acc_mode != 0U) {
        const IRValue vd = loadVec(inst.rd, vty_t);
        const bool is_f64 = (esz == 8U);
        const std::string fstr = is_f64 ? "v2f64" : (lanes == 2U ? "v2f32" : "v4f32");
        const IRValue lhs = (acc_mode == 2U) ? builder.CreateFNeg(vty_t, vn, "vidx_neg") : vn;
        res = builder.CreateCall(vty_t, "llvm.fma." + fstr, {lhs, vm_splat, vd},
                                 acc_mode == 2U ? "vidx_fmls" : "vidx_fmla", IROpTag::RawIR);
    } else {
        const IRValue prod = builder.binop(is_fp ? "fmul" : "mul", vty_t, vn, vm_splat, "vidx_mul");
        res = prod;
        if (acc_mode != 0U) {
            const IRValue vd = loadVec(inst.rd, vty_t);
            const char *acc_op = (acc_mode == 2U ? "sub" : "add");
            res = builder.binop(acc_op, vty_t, vd, prod, "vidx_acc");
        }
    }
    storeVec(inst.rd, res, !inst.vec_q);
    return true;
}

bool AArch64ToLLVMIRLiftingPass::lift_simd_permute(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned perm_op = inst.sub_op;
    const unsigned esz = inst.vec_esize;
    const unsigned lanes = inst.vec_lanes;
    const IRType vty_t = vecIntTypeFor(lanes, esz * 8U);
    const IRValue a = loadVec(inst.rn, vty_t);
    const IRValue b = loadVec(inst.rm, vty_t);
    std::vector<int> mask;
    mask.reserve(lanes);
    for (unsigned i = 0; i < lanes; ++i) {
        unsigned src_idx = i;
        if (perm_op == 1U) src_idx = i * 2U;
        else if (perm_op == 5U) src_idx = i * 2U + 1U;
        else if (perm_op == 2U) src_idx = (i & 1U) ? (lanes + (i & ~1U)) : i;
        else if (perm_op == 6U) src_idx = (i & 1U) ? (lanes + i) : (i + 1U);
        else if (perm_op == 3U) src_idx = (i & 1U) ? (lanes + (i >> 1)) : (i >> 1);
        else if (perm_op == 7U) {
            const unsigned h = lanes / 2U;
            src_idx = (i & 1U) ? (lanes + h + (i >> 1)) : (h + (i >> 1));
        }
        mask.push_back(static_cast<int>(src_idx));
    }
    storeVec(inst.rd, builder.CreateShuffleVector(vty_t, a, b, mask, "vperm"), !inst.vec_q);
    return true;
}

bool AArch64ToLLVMIRLiftingPass::lift_simd_misc2(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned opcode = inst.sub_op;
    const unsigned sz = inst.sub_op2;
    const unsigned esz = inst.vec_esize;
    const unsigned lanes = inst.vec_lanes;
    const bool Q = inst.vec_q;
    const bool U = inst.vec_u;
    const IRType vty_t = vecIntTypeFor(lanes, esz * 8U);

    if (opcode == 0x05U && sz == 0U) {
        if (!U) {
            const unsigned clanes = Q ? 16U : 8U;
            const IRType cty_t = vecIntTypeFor(clanes, 8U);
            const IRValue vin = loadVec(inst.rn, cty_t);
            const IRValue vout = builder.CreateCall(cty_t, "llvm.ctpop.v" + std::to_string(clanes) + "i8", {vin}, "vcnt", IROpTag::RawIR);
            storeVec(inst.rd, vout, !Q);
        } else {
            // NOT / MVN: Q=0 (.8b) inverts low 64 bits and zeroes upper 64 bits;
            // Q=1 (.16b) inverts all 128 bits (~0ULL in both lo and hi halves).
            if (Q) {
                const IRValue vin = loadVec(inst.rn, IRType::Int128);
                storeVec(inst.rd, builder.binop("xor", IRType::Int128, vin, IRValue::imm_i128(~0ULL, ~0ULL), "vmvn16"), false);
            } else {
                const IRValue vin = loadVec(inst.rn, IRType::Int64);
                storeVec(inst.rd, builder.binop("xor", IRType::Int64, vin, IRValue::imm(IRType::Int64, ~0ULL), "vmvn8"), true);
            }
        }
    } else if (opcode == 0x05U && U && sz == 1U) { // RBIT vD.{8b,16b}, vN.{8b,16b}
        const unsigned rlanes = Q ? 16U : 8U;
        const IRType rty_t = vecIntTypeFor(rlanes, 8U);
        const IRValue vin = loadVec(inst.rn, rty_t);
        const IRValue vout = builder.CreateCall(rty_t, "llvm.bitreverse.v" + std::to_string(rlanes) + "i8", {vin}, "vrbit", IROpTag::RawIR);
        storeVec(inst.rd, vout, !Q);
    } else if (opcode == 0x08U || opcode == 0x09U || (opcode == 0x0AU && !U)) {
        const char *pred = "eq";
        if (opcode == 0x08U && !U) pred = "sgt";
        else if (opcode == 0x08U && U) pred = "sge";
        else if (opcode == 0x09U && !U) pred = "eq";
        else if (opcode == 0x09U && U) pred = "sle";
        else if (opcode == 0x0AU && !U) pred = "slt";
        const IRValue vin = loadVec(inst.rn, vty_t);
        storeVec(inst.rd, emitVectorCompareMask(builder, pred, vty_t, vin, IRValue::zero_vec(vty_t), "vcm0_c", "vcm0"), !Q);
    } else if (opcode == 0x0BU && !U) { // ABS
        const IRValue vin = loadVec(inst.rn, vty_t);
        const IRValue neg = builder.binop("sub", vty_t, IRValue::zero_vec(vty_t), vin, "vabs_n");
        const IRValue cmp = builder.icmp("slt", vty_t, vin, IRValue::zero_vec(vty_t), "vabs_c");
        storeVec(inst.rd, builder.select(vty_t, cmp, neg, vin, "vabs"), !Q);
    } else if (opcode == 0x0BU && U) { // NEG
        const IRValue vin = loadVec(inst.rn, vty_t);
        storeVec(inst.rd, builder.binop("sub", vty_t, IRValue::zero_vec(vty_t), vin, "vneg"), !Q);
    } else if (((opcode == 0x14U) || (opcode == 0x12U && U)) && sz <= 2U) { // SQXTN / UQXTN / SQXTUN (+2)
        const unsigned narrow_esz = 1U << sz;
        const unsigned nlanes = 8U / narrow_esz;
        const unsigned wide_bits = narrow_esz * 16U;
        const unsigned narrow_bits = narrow_esz * 8U;
        const IRType wide_t = vecIntTypeFor(nlanes, wide_bits);
        const IRType narrow_t = vecIntTypeFor(nlanes, narrow_bits);
        const IRValue src = loadVec(inst.rn, wide_t);
        IRValue clamped;
        if (opcode == 0x14U && !U) { // SQXTN: signed -> signed
            const int64_t lo_s = -(1LL << (narrow_bits - 1U));
            const int64_t hi_s = (1LL << (narrow_bits - 1U)) - 1LL;
            const IRValue vlo = splatIntVec(wide_t, nlanes, wide_bits, lo_s);
            const IRValue vhi = splatIntVec(wide_t, nlanes, wide_bits, hi_s);
            const IRValue c_lo = builder.icmp("slt", wide_t, src, vlo, "sqx_cl");
            const IRValue t1 = builder.select(wide_t, c_lo, vlo, src, "sqx_t1");
            const IRValue c_hi = builder.icmp("sgt", wide_t, t1, vhi, "sqx_ch");
            clamped = builder.select(wide_t, c_hi, vhi, t1, "sqx_c");
        } else if (opcode == 0x14U && U) { // UQXTN: unsigned -> unsigned
            const uint64_t hi_u = (1ULL << narrow_bits) - 1ULL;
            const IRValue vhi = splatUIntVec(wide_t, nlanes, wide_bits, hi_u);
            const IRValue c_hi = builder.icmp("ugt", wide_t, src, vhi, "uqx_ch");
            clamped = builder.select(wide_t, c_hi, vhi, src, "uqx_c");
        } else { // SQXTUN: signed -> unsigned
            const uint64_t hi_u = (1ULL << narrow_bits) - 1ULL;
            const IRValue vhi = splatUIntVec(wide_t, nlanes, wide_bits, hi_u);
            const IRValue c_lo = builder.icmp("slt", wide_t, src, IRValue::zero_vec(wide_t), "sqxu_cl");
            const IRValue t1 = builder.select(wide_t, c_lo, IRValue::zero_vec(wide_t), src, "sqxu_t1");
            const IRValue c_hi = builder.icmp("sgt", wide_t, t1, vhi, "sqxu_ch");
            clamped = builder.select(wide_t, c_hi, vhi, t1, "sqxu_c");
        }
        const IRValue tr = builder.cast("trunc", clamped, narrow_t, "vqxt");
        if (!Q) {
            storeVec(inst.rd, tr, true);
        } else {
            const IRType full_t = vecIntTypeFor(nlanes * 2U, narrow_bits);
            const IRValue cur = loadVec(inst.rd, full_t);
            const IRValue tr_lo = builder.CreateShuffleVector(narrow_t, tr, IRValue::poison(narrow_t),
                [nlanes]() { std::vector<int> m; for (unsigned i = 0; i < nlanes * 2U; ++i) m.push_back(static_cast<int>(i % nlanes)); return m; }(),
                "vqxt_ext", full_t);
            std::vector<int> merge_m;
            for (unsigned i = 0; i < nlanes; ++i) merge_m.push_back(static_cast<int>(i));
            for (unsigned i = 0; i < nlanes; ++i) merge_m.push_back(static_cast<int>(nlanes * 2U + i));
            storeVec(inst.rd, builder.CreateShuffleVector(full_t, cur, tr_lo, merge_m, "vqxt2"), false);
        }
    } else if (opcode == 0x13U && U && sz <= 2U) { // SHLL / SHLL2
        const unsigned narrow_esz = 1U << sz;
        const unsigned nlanes = 8U / narrow_esz;
        const IRType full_narrow_t = vecIntTypeFor(nlanes * 2U, narrow_esz * 8U);
        const IRType half_narrow_t = vecIntTypeFor(nlanes, narrow_esz * 8U);
        const IRType wide_t = vecIntTypeFor(nlanes, narrow_esz * 16U);
        const IRValue src = loadVec(inst.rn, full_narrow_t);
        std::vector<int> mask;
        for (unsigned i = 0; i < nlanes; ++i) mask.push_back(static_cast<int>(i + (Q ? nlanes : 0U)));
        const IRValue half = builder.CreateShuffleVector(full_narrow_t, src, IRValue::poison(full_narrow_t), mask, "vshll_h", half_narrow_t);
        const IRValue zx = builder.cast("zext", half, wide_t, "vshll_z");
        const IRValue res = builder.binop("shl", wide_t, zx, splatUIntVec(wide_t, nlanes, narrow_esz * 16U, narrow_esz * 8U), "vshll");
        storeVec(inst.rd, res, false);
    } else if (opcode == 0x12U && !U) { // XTN / XTN2
        const unsigned narrow_esz = 1U << sz;
        const unsigned nlanes = 8U / narrow_esz;
        const IRType wide_t = vecIntTypeFor(nlanes, narrow_esz * 16U);
        const IRType narrow_t = vecIntTypeFor(nlanes, narrow_esz * 8U);
        const IRValue src = loadVec(inst.rn, wide_t);
        const IRValue tr = builder.cast("trunc", src, narrow_t, "vxtn");
        if (!Q) {
            storeVec(inst.rd, tr, true);
        } else {
            const IRType full_t = vecIntTypeFor(nlanes * 2U, narrow_esz * 8U);
            const IRValue cur = loadVec(inst.rd, full_t);
            const IRValue tr_lo = builder.CreateShuffleVector(narrow_t, tr, IRValue::poison(narrow_t),
                [nlanes]() { std::vector<int> m; for (unsigned i = 0; i < nlanes * 2U; ++i) m.push_back(static_cast<int>(i % nlanes)); return m; }(),
                "vxtn_ext", full_t);
            std::vector<int> merge_m;
            for (unsigned i = 0; i < nlanes; ++i) merge_m.push_back(static_cast<int>(i));
            for (unsigned i = 0; i < nlanes; ++i) merge_m.push_back(static_cast<int>(nlanes * 2U + i));
            storeVec(inst.rd, builder.CreateShuffleVector(full_t, cur, tr_lo, merge_m, "vxtn2"), false);
        }
    } else if (opcode == 0x1DU) { // SCVTF / UCVTF vector
        const bool is_f64 = (sz & 1U) != 0U;
        const unsigned flanes = is_f64 ? 2U : (Q ? 4U : 2U);
        const IRType ivty_t = vecIntTypeFor(flanes, is_f64 ? 64U : 32U);
        const IRType fvty_t = vecFloatTypeFor(flanes, is_f64);
        const IRValue vin = loadVec(inst.rn, ivty_t);
        storeVec(inst.rd, builder.cast(U ? "uitofp" : "sitofp", vin, fvty_t, "vcvt_i2f"), !Q);
    } else if (opcode == 0x1AU || opcode == 0x1BU || (opcode == 0x1CU && (sz & 2U) == 0U)) {
        // Vector FCVT{N,P,M,Z,A}{S,U} (ARMv8 saturating FP->Int with explicit rounding mode)
        const bool is_f64 = (sz & 1U) != 0U;
        const bool op_hi = (sz & 2U) != 0U;
        if (is_f64 && !Q) return false;
        const unsigned flanes = is_f64 ? 2U : (Q ? 4U : 2U);
        const IRType ivty_t = vecIntTypeFor(flanes, is_f64 ? 64U : 32U);
        const IRType fvty_t = vecFloatTypeFor(flanes, is_f64);
        const std::string fvec = is_f64 ? "v2f64" : (Q ? "v4f32" : "v2f32");
        const std::string ivec = is_f64 ? "v2i64" : (Q ? "v4i32" : "v2i32");
        IRValue vin = loadVec(inst.rn, fvty_t);
        if (opcode == 0x1AU && !op_hi) {
            vin = builder.CreateCall(fvty_t, "llvm.roundeven." + fvec, {vin}, "vfcvtn_r", IROpTag::RawIR);
        } else if (opcode == 0x1AU && op_hi) {
            vin = builder.CreateCall(fvty_t, "llvm.ceil." + fvec, {vin}, "vfcvtp_r", IROpTag::RawIR);
        } else if (opcode == 0x1BU && !op_hi) {
            vin = builder.CreateCall(fvty_t, "llvm.floor." + fvec, {vin}, "vfcvtm_r", IROpTag::RawIR);
        } else if (opcode == 0x1CU && !op_hi) {
            vin = builder.CreateCall(fvty_t, "llvm.round." + fvec, {vin}, "vfcvta_r", IROpTag::RawIR);
        }
        const std::string intr = std::string(U ? "llvm.fptoui.sat." : "llvm.fptosi.sat.") + ivec + "." + fvec;
        storeVec(inst.rd, builder.CreateCall(ivty_t, intr, {vin}, "vcvt_f2i", IROpTag::RawIR), !Q);
    } else if (opcode == 0x0FU && (sz & 2U) != 0U) { // FABS / FNEG vector
        const bool is_f64 = (sz & 1U) != 0U;
        const unsigned flanes = is_f64 ? 2U : (Q ? 4U : 2U);
        const IRType ivty_t = vecIntTypeFor(flanes, is_f64 ? 64U : 32U);
        const IRValue vin = loadVec(inst.rn, ivty_t);
        if (!U) {
            const uint64_t m = is_f64 ? 0x7FFFFFFFFFFFFFFFULL : 0x7FFFFFFFULL;
            storeVec(inst.rd, builder.binop("and", ivty_t, vin, splatUIntVec(ivty_t, flanes, is_f64 ? 64U : 32U, m), "vfabs"), !Q);
        } else {
            const uint64_t m = is_f64 ? 0x8000000000000000ULL : 0x80000000ULL;
            storeVec(inst.rd, builder.binop("xor", ivty_t, vin, splatUIntVec(ivty_t, flanes, is_f64 ? 64U : 32U, m), "vfneg"), !Q);
        }
    } else if (opcode == 0x00U && !U) { // REV64
        const IRValue vin = loadVec(inst.rn, vty_t);
        const unsigned per64 = 8U / esz;
        std::vector<int> mask;
        for (unsigned i = 0; i < lanes; ++i) {
            const unsigned grp = (i / per64) * per64;
            mask.push_back(static_cast<int>(grp + (per64 - 1U - (i % per64))));
        }
        storeVec(inst.rd, builder.CreateShuffleVector(vty_t, vin, IRValue::poison(vty_t), mask, "vrev64"), !Q);
    } else if (opcode == 0x02U && sz <= 2U) { // SADDLP (U=0) / UADDLP (U=1)
        const unsigned src_bits = esz * 8U;
        const unsigned dst_bits = src_bits * 2U;
        const unsigned dst_lanes = lanes / 2U;
        const IRValue vin = loadVec(inst.rn, vty_t);
        const char *ext_op = U ? "zext" : "sext";
        const IRType dst_ety = intTypeForBytes(esz * 2U);
        if (dst_lanes == 1U) {
            const IRValue e0 = builder.cast(ext_op, builder.CreateExtractElement(vty_t, intTypeForBytes(esz), vin, 0, "addlp_0"), dst_ety, "addlp_e0");
            const IRValue e1 = builder.cast(ext_op, builder.CreateExtractElement(vty_t, intTypeForBytes(esz), vin, 1, "addlp_1"), dst_ety, "addlp_e1");
            storeVec(inst.rd, builder.binop("add", dst_ety, e0, e1, "addlp_s"), true);
        } else {
            const IRType dst_vty = vecIntTypeFor(dst_lanes, dst_bits);
            IRValue out = IRValue::zero_vec(dst_vty);
            for (unsigned i = 0; i < dst_lanes; ++i) {
                const IRValue e0 = builder.cast(ext_op, builder.CreateExtractElement(vty_t, intTypeForBytes(esz), vin, 2U * i, "addlp_0"), dst_ety, "addlp_e0");
                const IRValue e1 = builder.cast(ext_op, builder.CreateExtractElement(vty_t, intTypeForBytes(esz), vin, 2U * i + 1U, "addlp_1"), dst_ety, "addlp_e1");
                const IRValue s = builder.binop("add", dst_ety, e0, e1, "addlp_s");
                out = builder.CreateInsertElement(dst_vty, out, s, i, "addlp_o");
            }
            storeVec(inst.rd, out, !Q);
        }
    } else if (opcode == 0x01U && !U) { // REV16
        const IRValue vin = loadVec(inst.rn, vty_t);
        std::vector<int> mask;
        for (unsigned i = 0; i < lanes; ++i) mask.push_back(static_cast<int>(i ^ 1U));
        storeVec(inst.rd, builder.CreateShuffleVector(vty_t, vin, IRValue::poison(vty_t), mask, "vrev16"), !Q);
    } else {
        return false;
    }
    return true;
}

bool AArch64ToLLVMIRLiftingPass::lift_simd_across(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned opcode = inst.sub_op;
    const unsigned esz = inst.vec_esize;
    const unsigned lanes = inst.vec_lanes;
    const bool U = inst.vec_u;
    const IRType vty_t = vecIntTypeFor(lanes, esz * 8U);
    const IRType sty_t = intTypeForBytes(esz);
    const IRValue vin = loadVec(inst.rn, vty_t);
    if (opcode == 0x03U && esz <= 4U) { // SADDLV (U=0) / UADDLV (U=1)
        const unsigned wide_bits = esz * 16U;
        const IRType wide_sty = intTypeForBytes(esz * 2U);
        const char *ext_op = U ? "zext" : "sext";
        if (!inst.vec_q) {
            const IRType wide_vty = vecIntTypeFor(lanes, wide_bits);
            const IRValue wvin = builder.cast(ext_op, vin, wide_vty, "vaddlv_w");
            const std::string intr = "llvm.vector.reduce.add.v" + std::to_string(lanes) + "i" + std::to_string(wide_bits);
            const IRValue res = builder.CreateCall(wide_sty, intr, {wvin}, "vaddlv", IROpTag::RawIR);
            storeVec(inst.rd, res, true);
        } else {
            const unsigned half_lanes = lanes / 2U;
            const IRType half_narrow_t = vecIntTypeFor(half_lanes, esz * 8U);
            const IRType half_wide_t = vecIntTypeFor(half_lanes, wide_bits);
            std::vector<int> lo_m, hi_m;
            for (unsigned i = 0; i < half_lanes; ++i) {
                lo_m.push_back(static_cast<int>(i));
                hi_m.push_back(static_cast<int>(half_lanes + i));
            }
            const IRValue lo_h = builder.CreateShuffleVector(vty_t, vin, IRValue::poison(vty_t), lo_m, "vaddlv_lo", half_narrow_t);
            const IRValue hi_h = builder.CreateShuffleVector(vty_t, vin, IRValue::poison(vty_t), hi_m, "vaddlv_hi", half_narrow_t);
            const IRValue lo_w = builder.cast(ext_op, lo_h, half_wide_t, "vaddlv_lw");
            const IRValue hi_w = builder.cast(ext_op, hi_h, half_wide_t, "vaddlv_hw");
            const IRValue sum_w = builder.binop("add", half_wide_t, lo_w, hi_w, "vaddlv_s");
            const std::string intr = "llvm.vector.reduce.add.v" + std::to_string(half_lanes) + "i" + std::to_string(wide_bits);
            const IRValue res = builder.CreateCall(wide_sty, intr, {sum_w}, "vaddlv", IROpTag::RawIR);
            storeVec(inst.rd, res, true);
        }
        return true;
    }
    std::string red_op;
    if (opcode == 0x1BU && !U) red_op = "add";
    else if (opcode == 0x0AU) red_op = U ? "umax" : "smax";
    else if (opcode == 0x1AU) red_op = U ? "umin" : "smin";
    if (red_op.empty()) {
        return false;
    }
    const std::string intr = "llvm.vector.reduce." + red_op + ".v" + std::to_string(lanes) + "i" + std::to_string(esz * 8U);
    const IRValue res = builder.CreateCall(sty_t, intr, {vin}, "vred", IROpTag::RawIR);
    storeVec(inst.rd, res, true);
    return true;
}

bool AArch64ToLLVMIRLiftingPass::lift_simd_tbl(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned nregs = inst.vec_nregs;
    const bool is_tbx = (inst.sub_op != 0U);
    const unsigned lanes = inst.vec_lanes;
    const IRType vty_t = vecIntTypeFor(lanes, 8U);
    const IRValue idx_v = loadVec(inst.rm, vty_t);
    const IRValue base_v = is_tbx ? loadVec(inst.rd, vty_t) : IRValue::zero_vec(vty_t);
    std::vector<IRValue> tbls;
    tbls.reserve(nregs);
    for (unsigned r = 0; r < nregs; ++r) {
        tbls.push_back(loadVec((inst.rn + r) & 31U, IRType::Vec16xI8));
    }
    IRValue out = base_v;
    for (unsigned i = 0; i < lanes; ++i) {
        const IRValue idx_b = builder.CreateExtractElement(vty_t, IRType::Int8, idx_v, i, "tbl_i");
        IRValue sel_b = is_tbx ? builder.CreateExtractElement(vty_t, IRType::Int8, base_v, i, "tbx_d")
                               : IRValue::imm(IRType::Int8, 0);
        for (unsigned r = 0; r < nregs; ++r) {
            const IRValue lo = IRValue::imm(IRType::Int8, r * 16U);
            const IRValue hi = IRValue::imm(IRType::Int8, (r + 1U) * 16U);
            const IRValue ge = builder.icmp("uge", IRType::Int8, idx_b, lo, "tbl_ge");
            const IRValue lt = builder.icmp("ult", IRType::Int8, idx_b, hi, "tbl_lt");
            const IRValue in_r = builder.binop("and", IRType::Int1, ge, lt, "tbl_in");
            const IRValue sub_i = builder.binop("sub", IRType::Int8, idx_b, lo, "tbl_si");
            const IRValue m_i = builder.binop("and", IRType::Int8, sub_i, IRValue::imm(IRType::Int8, 15U), "tbl_mi");
            const IRValue val_b = builder.CreateExtractElementDyn(IRType::Vec16xI8, IRType::Int8, tbls[r], m_i, "tbl_v");
            sel_b = builder.select(IRType::Int8, in_r, val_b, sel_b, "tbl_s");
        }
        out = builder.CreateInsertElement(vty_t, out, sel_b, i, "tbl_o");
    }
    storeVec(inst.rd, out, !inst.vec_q);
    return true;
}

} // namespace mali_bionic
