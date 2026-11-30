#include "aarch64_ir_lifter.h"

#include <cstdint>
#include <string>
#include <vector>

namespace mali_bionic {

void AArch64ToLLVMIRLiftingPass::liftFpOrSimdInsn(const DecodedAArch64Insn &d) {
    const uint32_t insn = d.raw_word;
    const unsigned rd = insn & 0x1FU;
    const unsigned rn = (insn >> 5) & 0x1FU;
    const unsigned rm = (insn >> 16) & 0x1FU;
    const unsigned ra = (insn >> 10) & 0x1FU;
    const unsigned sf = (insn >> 31) & 1U;
    const bool is64 = (sf == 1U);
    const IRType ty_t = intType(is64);
    (void)ra;
    (void)ty_t;

    do {
                    stats.simd_ops_lifted++;
                    unsigned Q = (insn >> 30) & 1;
                    unsigned U = (insn >> 29) & 1;
                    unsigned sz = (insn >> 22) & 3;

                    // Scalar FP <-> Integer conversions & FMOV GP <-> FP (SCVTF, UCVTF, FCVTZS, FCVTZU, FMOV)
                    if (((insn >> 24) & 0x5FU) == 0x1EU && ((insn >> 21) & 1U) == 1U && ((insn >> 10) & 0x3FU) == 0U) {
                        unsigned rmode = (insn >> 19) & 3;
                        unsigned opcode = (insn >> 16) & 7;
                        bool fp64 = (sz & 1) != 0;
                        IRType f_int_t = fp64 ? IRType::Int64 : IRType::Int32;
                        IRType f_t = fp64 ? IRType::Double : IRType::Float;
                        if (rmode == 0 && opcode == 6) {
                            storeGpr(rd, loadVec(rn, intType(is64)), is64);
                        } else if (rmode == 0 && opcode == 7) {
                            storeVec(rd, loadGpr(rn, is64));
                        } else if (rmode == 0 && (opcode == 2 || opcode == 3)) {
                            IRValue iv = loadGpr(rn, is64);
                            IRValue fv = B->cast(opcode == 2 ? "sitofp" : "uitofp", iv, f_t, "cvtf");
                            IRValue bv = B->cast("bitcast", fv, f_int_t, "cvtf_b");
                            storeVec(rd, bv);
                        } else if (opcode == 0 || opcode == 1) {
                            IRValue bv = loadVec(rn, f_int_t);
                            IRValue fv = B->cast("bitcast", bv, f_t, "fcvt_f");
                            if (rmode != 3) {
                                const char* rfn = (rmode == 0) ? "roundeven" : ((rmode == 1) ? "ceil" : "floor");
                                fv = B->CreateCall(f_t, std::string("llvm.") + rfn + "." + (fp64 ? "f64" : "f32"), {fv}, "fcvt_r", IROpTag::RawIR);
                            }
                            IRValue iv = B->cast(opcode == 0 ? "fptosi" : "fptoui", fv, ty_t, "fcvt_i");
                            storeGpr(rd, iv, is64);
                        }
                        continue;
                    }

                    // Scalar Floating-Point Data Processing (1-src, FCMP, FMOV imm, FCSEL, 2-src)
                    if (((insn >> 24) & 0x5FU) == 0x1EU && ((insn >> 21) & 1U) == 1U) {
                        bool fp64 = (sz & 1) != 0;
                        IRType f_int_t = fp64 ? IRType::Int64 : IRType::Int32;
                        IRType f_t = fp64 ? IRType::Double : IRType::Float;
                        unsigned low6 = (insn >> 10) & 0x3FU;
                        if ((low6 & 0x1FU) == 0x10U) {
                            unsigned opc1 = (insn >> 15) & 0x3FU;
                            IRValue vn_i = loadVec(rn, f_int_t);
                            if (opc1 == 0) {
                                storeVec(rd, vn_i);
                            } else if (opc1 == 1) {
                                uint64_t msk = fp64 ? 9223372036854775807ULL : 2147483647ULL;
                                IRValue r_i = B->binop("and", f_int_t, vn_i, IRValue::imm(f_int_t, msk), "fabs_i");
                                storeVec(rd, r_i);
                            } else if (opc1 == 2) {
                                IRValue vn_f = B->cast("bitcast", vn_i, f_t, "fneg_in");
                                IRValue r_f = B->CreateFNeg(f_t, vn_f, "fneg_r");
                                IRValue r_i = B->cast("bitcast", r_f, f_int_t, "fneg_i");
                                storeVec(rd, r_i);
                            } else if (opc1 == 3) {
                                IRValue vn_f = B->cast("bitcast", vn_i, f_t, "fsqrt_in");
                                IRValue r_f = B->CreateCall(f_t, std::string("llvm.sqrt.") + (fp64 ? "f64" : "f32"), {vn_f}, "fsqrt_r", IROpTag::RawIR);
                                IRValue r_i = B->cast("bitcast", r_f, f_int_t, "fsqrt_i");
                                storeVec(rd, r_i);
                            } else if (opc1 == 4 || opc1 == 5) {
                                IRValue vn_f = B->cast("bitcast", vn_i, f_t, "fcvt_in");
                                if (!fp64 && opc1 == 5) {
                                    IRValue r_f = B->cast("fpext", vn_f, IRType::Double, "fcvt_out");
                                    IRValue r_i = B->cast("bitcast", r_f, IRType::Int64, "fcvt_bi");
                                    storeVec(rd, r_i);
                                } else if (fp64 && opc1 == 4) {
                                    IRValue r_f = B->cast("fptrunc", vn_f, IRType::Float, "fcvt_out");
                                    IRValue r_i = B->cast("bitcast", r_f, IRType::Int32, "fcvt_bi");
                                    storeVec(rd, r_i);
                                } else {
                                    storeVec(rd, vn_i);
                                }
                            } else if (opc1 >= 8 && opc1 <= 15) {
                                const char* rfn = "nearbyint";
                                if (opc1 == 8) rfn = "roundeven";
                                else if (opc1 == 9) rfn = "ceil";
                                else if (opc1 == 10) rfn = "floor";
                                else if (opc1 == 11) rfn = "trunc";
                                else if (opc1 == 12) rfn = "round";
                                else if (opc1 == 14) rfn = "rint";
                                IRValue vn_f = B->cast("bitcast", vn_i, f_t, "frint_in");
                                IRValue r_f = B->CreateCall(f_t, std::string("llvm.") + rfn + "." + (fp64 ? "f64" : "f32"), {vn_f}, "frint_r", IROpTag::RawIR);
                                IRValue r_i = B->cast("bitcast", r_f, f_int_t, "frint_i");
                                storeVec(rd, r_i);
                            } else {
                                storeVec(rd, vn_i);
                            }
                            continue;
                        }
                        if (low6 == 0x08U) {
                            bool cmp_zero = ((insn >> 3) & 1U) != 0;
                            IRValue vn_i = loadVec(rn, f_int_t);
                            IRValue vm_i = cmp_zero ? IRValue::imm(f_int_t, 0) : loadVec(rm, f_int_t);
                            IRValue vn_f = B->cast("bitcast", vn_i, f_t, "fcmp_a");
                            IRValue vm_f = B->cast("bitcast", vm_i, f_t, "fcmp_b");
                            IRValue flt = B->fcmp("olt", f_t, vn_f, vm_f, "fc_lt");
                            IRValue feq = B->fcmp("oeq", f_t, vn_f, vm_f, "fc_eq");
                            IRValue fgt = B->fcmp("ogt", f_t, vn_f, vm_f, "fc_gt");
                            IRValue funo = B->fcmp("uno", f_t, vn_f, vm_f, "fc_un");
                            IRValue c_tmp = B->binop("or", IRType::Int1, feq, fgt, "fc_ct");
                            IRValue fc_val = B->binop("or", IRType::Int1, c_tmp, funo, "fc_c");
                            B->CreateStore(flt, flag_n_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
                            B->CreateStore(feq, flag_z_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
                            B->CreateStore(fc_val, flag_c_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
                            B->CreateStore(funo, flag_v_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
                            continue;
                        }
                        if ((low6 & 0x3U) == 0x1U) {
                            unsigned cond = (insn >> 12) & 0xFU;
                            unsigned nzcv = insn & 0xFU;
                            IRValue c_ok = evalCond(cond);
                            IRValue vn_i = loadVec(rn, f_int_t), vm_i = loadVec(rm, f_int_t);
                            IRValue vn_f = B->cast("bitcast", vn_i, f_t, "fcc_a");
                            IRValue vm_f = B->cast("bitcast", vm_i, f_t, "fcc_b");
                            IRValue flt = B->fcmp("olt", f_t, vn_f, vm_f, "fcc_lt");
                            IRValue feq = B->fcmp("oeq", f_t, vn_f, vm_f, "fcc_eq");
                            IRValue fgt = B->fcmp("ogt", f_t, vn_f, vm_f, "fcc_gt");
                            IRValue funo = B->fcmp("uno", f_t, vn_f, vm_f, "fcc_un");
                            IRValue fc_t = B->binop("or", IRType::Int1, feq, fgt, "fcc_ct");
                            IRValue fc_val = B->binop("or", IRType::Int1, fc_t, funo, "fcc_c");
                            IRValue sn = B->select(IRType::Int1, c_ok, flt, IRValue::imm(IRType::Int1, (nzcv >> 3) & 1), "fcc_sn");
                            IRValue sz_f = B->select(IRType::Int1, c_ok, feq, IRValue::imm(IRType::Int1, (nzcv >> 2) & 1), "fcc_sz");
                            IRValue sc = B->select(IRType::Int1, c_ok, fc_val, IRValue::imm(IRType::Int1, (nzcv >> 1) & 1), "fcc_sc");
                            IRValue sv = B->select(IRType::Int1, c_ok, funo, IRValue::imm(IRType::Int1, nzcv & 1), "fcc_sv");
                            B->CreateStore(sn, flag_n_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
                            B->CreateStore(sz_f, flag_z_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
                            B->CreateStore(sc, flag_c_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
                            B->CreateStore(sv, flag_v_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
                            continue;
                        }
                        if ((low6 & 0x7U) == 0x4U) {
                            unsigned imm8 = (insn >> 13) & 0xFFU;
                            if (fp64) {
                                uint64_t bits = expandVfpFloat64Imm(imm8);
                                storeVec(rd, IRValue::imm(IRType::Int64, bits));
                            } else {
                                uint32_t bits = expandVfpFloat32Imm(imm8);
                                storeVec(rd, IRValue::imm(IRType::Int32, bits));
                            }
                            continue;
                        }
                        if ((low6 & 0x3U) == 0x3U) {
                            unsigned cond = (insn >> 12) & 0xFU;
                            IRValue c_ok = evalCond(cond);
                            IRValue vn_i = loadVec(rn, f_int_t), vm_i = loadVec(rm, f_int_t);
                            IRValue res = B->select(f_int_t, c_ok, vn_i, vm_i, "fcsel");
                            storeVec(rd, res);
                            continue;
                        }
                        if ((low6 & 0x3U) == 0x2U) {
                            unsigned opc2 = (insn >> 12) & 0xFU;
                            IRValue vn_i = loadVec(rn, f_int_t), vm_i = loadVec(rm, f_int_t);
                            IRValue vn_f = B->cast("bitcast", vn_i, f_t, "fp2_a");
                            IRValue vm_f = B->cast("bitcast", vm_i, f_t, "fp2_b");
                            IRValue rf;
                            if (opc2 == 0) rf = B->binop("fmul", f_t, vn_f, vm_f, "fp2_r");
                            else if (opc2 == 1) rf = B->binop("fdiv", f_t, vn_f, vm_f, "fp2_r");
                            else if (opc2 == 2) rf = B->binop("fadd", f_t, vn_f, vm_f, "fp2_r");
                            else if (opc2 == 3) rf = B->binop("fsub", f_t, vn_f, vm_f, "fp2_r");
                            else if (opc2 == 4 || opc2 == 6) {
                                IRValue gt = B->fcmp("ogt", f_t, vn_f, vm_f, "fmax_c");
                                rf = B->select(f_t, gt, vn_f, vm_f, "fp2_r");
                            } else if (opc2 == 5 || opc2 == 7) {
                                IRValue lt = B->fcmp("olt", f_t, vn_f, vm_f, "fmin_c");
                                rf = B->select(f_t, lt, vn_f, vm_f, "fp2_r");
                            } else {
                                IRValue m_t = B->binop("fmul", f_t, vn_f, vm_f, "fnmul_t");
                                rf = B->CreateFNeg(f_t, m_t, "fp2_r");
                            }
                            IRValue ri = B->cast("bitcast", rf, f_int_t, "fp2_i");
                            storeVec(rd, ri);
                            continue;
                        }
                    }

                    // Scalar Floating-Point 3-Source (FMADD, FMSUB, FNMADD, FNMSUB)
                    if (((insn >> 24) & 0x5FU) == 0x1FU) {
                        bool fp64 = (sz & 1) != 0;
                        IRType f_int_t = fp64 ? IRType::Int64 : IRType::Int32;
                        IRType f_t = fp64 ? IRType::Double : IRType::Float;
                        unsigned o1 = (insn >> 21) & 1U;
                        unsigned o0 = (insn >> 15) & 1U;
                        IRValue vn_f = B->cast("bitcast", loadVec(rn, f_int_t), f_t, "fm3_n");
                        IRValue vm_f = B->cast("bitcast", loadVec(rm, f_int_t), f_t, "fm3_m");
                        IRValue va_f = B->cast("bitcast", loadVec(ra, f_int_t), f_t, "fm3_a");
                        IRValue p_f = B->binop("fmul", f_t, vn_f, vm_f, "fm3_p");
                        IRValue comb = B->binop(o0 ? "fsub" : "fadd", f_t, va_f, p_f, "fm3_c");
                        IRValue r_f = o1 ? B->CreateFNeg(f_t, comb, "fm3_r")
                                         : B->binop("fadd", f_t, comb, IRValue::imm_fp(f_t, "0.0"), "fm3_r");
                        IRValue r_i = B->cast("bitcast", r_f, f_int_t, "fm3_i");
                        storeVec(rd, r_i);
                        continue;
                    }

                    // AdvSIMD Scalar DUP sD/dD, vN.s/d[idx] (0x5E000400)
                    if ((insn & 0xFFE0FC00U) == 0x5E000400U) {
                        unsigned imm5 = (insn >> 16) & 0x1FU;
                        unsigned tz = imm5 ? __builtin_ctz(imm5) : 2;
                        unsigned esz = 1U << tz;
                        unsigned idx = imm5 >> (tz + 1);
                        IRType sty_t = intTypeForBytes(esz);
                        IRType full_vty_t = vecIntTypeFor(16 / esz, esz * 8);
                        IRValue vn = loadVec(rn, full_vty_t);
                        IRValue el = B->CreateExtractElement(full_vty_t, sty_t, vn, idx, "sdup_el");
                        storeVec(rd, el);
                        continue;
                    }

                    // ARMv8 Crypto SHA1H sD, sN (0x5E280800)
                    if ((insn & 0xFFFFFC00U) == 0x5E280800U) {
                        stats.crypto_sha1_lifted++;
                        IRValue sn = loadVec(rn, IRType::Int32);
                        IRValue res = B->CreateCall(IRType::Int32, "llvm.fshr.i32", {sn, sn, IRValue::imm_i32(2)}, "sha1h", IROpTag::RawIR);
                        storeVec(rd, res, true);
                        continue;
                    }

                    // ARMv8 Crypto SHA1SU1 vD.4s, vN.4s (0x5E281800)
                    if ((insn & 0xFFFFFC00U) == 0x5E281800U) {
                        stats.crypto_sha1_lifted++;
                        IRValue vd = loadVec(rd, IRType::Vec4xI32), vn = loadVec(rn, IRType::Vec4xI32);
                        IRValue n_shuf = B->CreateShuffleVector(IRType::Vec4xI32, vn, IRValue::zero_vec(IRType::Vec4xI32), {1, 2, 3, 4}, "su1_sh");
                        IRValue t_xor = B->binop("xor", IRType::Vec4xI32, vd, n_shuf, "su1_t");
                        IRValue c31 = IRValue{IRType::Vec4xI32, "<i32 31, i32 31, i32 31, i32 31>", true, 0, nullptr};
                        IRValue rol1 = B->CreateCall(IRType::Vec4xI32, "llvm.fshr.v4i32", {t_xor, t_xor, c31}, "su1_r1", IROpTag::RawIR);
                        IRValue r0 = B->CreateExtractElement(IRType::Vec4xI32, IRType::Int32, rol1, 0, "su1_r0");
                        IRValue r0_rol1 = B->CreateCall(IRType::Int32, "llvm.fshr.i32", {r0, r0, IRValue::imm_i32(31)}, "su1_r0r", IROpTag::RawIR);
                        IRValue r3 = B->CreateExtractElement(IRType::Vec4xI32, IRType::Int32, rol1, 3, "su1_r3");
                        IRValue r3_new = B->binop("xor", IRType::Int32, r3, r0_rol1, "su1_r3n");
                        IRValue res = B->CreateInsertElement(IRType::Vec4xI32, rol1, r3_new, 3, "su1_res");
                        storeVec(rd, res, false);
                        continue;
                    }

                    // ARMv8 Crypto SHA1C / SHA1P / SHA1M / SHA1SU0 (0x5E000000 .. 0x5E003000)
                    if ((insn & 0xFFE08C00U) == 0x5E000000U) {
                        stats.crypto_sha1_lifted++;
                        unsigned opc = (insn >> 12) & 7;
                        IRValue vd = loadVec(rd, IRType::Vec4xI32), vm = loadVec(rm, IRType::Vec4xI32);
                        if (opc == 3) {
                            IRValue vn = loadVec(rn, IRType::Vec4xI32);
                            IRValue sh = B->CreateShuffleVector(IRType::Vec4xI32, vd, vn, {2, 3, 4, 5}, "su0_sh");
                            IRValue x1 = B->binop("xor", IRType::Vec4xI32, sh, vd, "su0_x1");
                            IRValue res = B->binop("xor", IRType::Vec4xI32, x1, vm, "su0_r");
                            storeVec(rd, res, false);
                        } else {
                            IRValue a = B->CreateExtractElement(IRType::Vec4xI32, IRType::Int32, vd, 0, "sha_a");
                            IRValue b = B->CreateExtractElement(IRType::Vec4xI32, IRType::Int32, vd, 1, "sha_b");
                            IRValue c = B->CreateExtractElement(IRType::Vec4xI32, IRType::Int32, vd, 2, "sha_c");
                            IRValue d = B->CreateExtractElement(IRType::Vec4xI32, IRType::Int32, vd, 3, "sha_d");
                            IRValue e = loadVec(rn, IRType::Int32);
                            for (unsigned lane = 0; lane < 4; ++lane) {
                                IRValue w = B->CreateExtractElement(IRType::Vec4xI32, IRType::Int32, vm, lane, "sha_w");
                                IRValue t;
                                if (opc == 0) {
                                    IRValue cxd = B->binop("xor", IRType::Int32, c, d, "cxd");
                                    IRValue band = B->binop("and", IRType::Int32, b, cxd, "band");
                                    t = B->binop("xor", IRType::Int32, d, band, "sha_t");
                                } else if (opc == 1) {
                                    IRValue bxc = B->binop("xor", IRType::Int32, b, c, "bxc");
                                    t = B->binop("xor", IRType::Int32, bxc, d, "sha_t");
                                } else {
                                    IRValue bc = B->binop("and", IRType::Int32, b, c, "bc");
                                    IRValue borc = B->binop("or", IRType::Int32, b, c, "borc");
                                    IRValue bd = B->binop("and", IRType::Int32, borc, d, "bd");
                                    t = B->binop("or", IRType::Int32, bc, bd, "sha_t");
                                }
                                IRValue a_rol5 = B->CreateCall(IRType::Int32, "llvm.fshr.i32", {a, a, IRValue::imm_i32(27)}, "ar5", IROpTag::RawIR);
                                IRValue s1 = B->binop("add", IRType::Int32, e, a_rol5, "sh_s1");
                                IRValue s2 = B->binop("add", IRType::Int32, s1, t, "sh_s2");
                                IRValue e_new = B->binop("add", IRType::Int32, s2, w, "sh_en");
                                IRValue b_rol30 = B->CreateCall(IRType::Int32, "llvm.fshr.i32", {b, b, IRValue::imm_i32(2)}, "br30", IROpTag::RawIR);
                                e = d; d = c; c = b_rol30; b = a; a = e_new;
                            }
                            IRValue v0 = B->CreateInsertElement(IRType::Vec4xI32, IRValue::zero_vec(IRType::Vec4xI32), a, 0, "sh_v0");
                            IRValue v1 = B->CreateInsertElement(IRType::Vec4xI32, v0, b, 1, "sh_v1");
                            IRValue v2 = B->CreateInsertElement(IRType::Vec4xI32, v1, c, 2, "sh_v2");
                            IRValue v3 = B->CreateInsertElement(IRType::Vec4xI32, v2, d, 3, "sh_v3");
                            storeVec(rd, v3, false);
                        }
                        continue;
                    }

                    // AdvSIMD REV32 vD.16b, vN.16b (0x2E200800 / 0x6E200800)
                    if ((insn & 0xBF3FFC00U) == 0x2E200800U) {
                        IRType vty_t = Q ? IRType::Vec4xI32 : IRType::Vec2xI32;
                        const char *intr = Q ? "llvm.bswap.v4i32" : "llvm.bswap.v2i32";
                        IRValue vn = loadVec(rn, vty_t);
                        IRValue res = B->CreateCall(vty_t, intr, {vn}, "vrev32", IROpTag::RawIR);
                        storeVec(rd, res, Q == 0);
                        continue;
                    }

                    // AdvSIMD EXT vD.16b, vN.16b, vM.16b, #imm4
                    if ((insn & 0xBF208400U) == 0x2E000000U) {
                        unsigned imm4 = (insn >> 11) & 0xF;
                        unsigned lanes = Q ? 16 : 8;
                        IRType vty_t = vecIntTypeFor(lanes, 8);
                        IRValue vn = loadVec(rn, vty_t), vm = loadVec(rm, vty_t);
                        std::vector<int> mask;
                        mask.reserve(lanes);
                        for (unsigned i = 0; i < lanes; ++i) mask.push_back(static_cast<int>(imm4 + i));
                        IRValue res = B->CreateShuffleVector(vty_t, vn, vm, mask, "vext");
                        storeVec(rd, res, Q == 0);
                        continue;
                    }

                    // AdvSIMD modified immediate (MOVI / MVNI / ORR imm / BIC imm / FMOV imm)
                    if (((insn >> 19) & 0x1FF) == 0x1E0 && ((insn >> 10) & 3) == 1) {
                        unsigned cmode = (insn >> 12) & 0xF;
                        unsigned imm8 = (((insn >> 16) & 7) << 5) | ((insn >> 5) & 0x1F);
                        uint64_t v64 = expandAdvSimdImm(U, cmode, imm8);
                        if (cmode < 12 && (cmode & 1)) {
                            // ORR (U == 0) or BIC (U == 1) for both 32-bit (cmode 1,3,5,7) and 16-bit (cmode 9,11)
                            IRValue cur = loadVec(rd, IRType::Vec2xI64);
                            if (U == 1) {
                                uint64_t mask = ~v64;
                                IRValue mvec{IRType::Vec2xI64, "<i64 " + std::to_string(static_cast<int64_t>(mask)) + ", i64 " + std::to_string(Q ? static_cast<int64_t>(mask) : 0LL) + ">", true, 0, nullptr};
                                IRValue res = B->binop("and", IRType::Vec2xI64, cur, mvec, "vbic_i");
                                storeVec(rd, res, false);
                            } else {
                                if (!Q) {
                                    cur = B->CreateInsertElement(IRType::Vec2xI64, cur, IRValue::imm_u64(0), 1, "vorr_z");
                                }
                                IRValue mvec{IRType::Vec2xI64, "<i64 " + std::to_string(static_cast<int64_t>(v64)) + ", i64 " + std::to_string(Q ? static_cast<int64_t>(v64) : 0LL) + ">", true, 0, nullptr};
                                IRValue res = B->binop("or", IRType::Vec2xI64, cur, mvec, "vorr_i");
                                storeVec(rd, res, false);
                            }
                        } else {
                            // MVNI (U == 1, cmode in {0,2,4,6,8,10,12,13}) inverts the expanded immediate;
                            // MOVI 64-bit (U == 1, cmode == 14) and FMOV 64-bit (U == 1, cmode == 15) do not.
                            if (U == 1 && cmode != 14 && cmode != 15) {
                                v64 = ~v64;
                            }
                            IRValue cur_z = B->CreateInsertElement(IRType::Vec2xI64, IRValue::zero_vec(IRType::Vec2xI64), IRValue::imm_u64(v64), 0, "movi_v");
                            if (Q) {
                                cur_z = B->CreateInsertElement(IRType::Vec2xI64, cur_z, IRValue::imm_u64(v64), 1, "movi_v2");
                            }
                            storeVec(rd, cur_z, false);
                        }
                        continue;
                    }

                    // AdvSIMD Copy (UMOV, DUP vD, Rn, INS vD[idx], Rn, DUP vD, vN[idx])
                    if (((insn >> 21) & 0xFF) == 0x70 && ((insn >> 31) & 1) == 0 && ((insn >> 10) & 1) == 1) {
                        unsigned imm5 = (insn >> 16) & 0x1F;
                        unsigned imm4 = (insn >> 11) & 0xF;
                        unsigned tz = imm5 ? __builtin_ctz(imm5) : 4;
                        unsigned esz = 1U << tz;
                        unsigned idx = imm5 >> (tz + 1);
                        unsigned lanes = (Q ? 16U : 8U) / esz;
                        IRType sty_t = intTypeForBytes(esz);
                        IRType vty_t = vecIntTypeFor(lanes, esz * 8);
                        IRType full_vty_t = vecIntTypeFor(16 / esz, esz * 8);
                        if (U == 0 && imm4 == 7) {
                            IRValue v = loadVec(rn, full_vty_t);
                            IRValue el = B->CreateExtractElement(full_vty_t, sty_t, v, idx, "umov");
                            if (esz < 4) el = B->cast("zext", el, IRType::Int32, "umov_zx");
                            storeGpr(rd, el, Q == 1);
                        } else if (U == 0 && imm4 == 1) {
                            IRValue gval = loadGpr(rn, esz == 8);
                            if (esz < 4) gval = B->cast("trunc", gval, sty_t, "dup_tr");
                            IRValue cur = IRValue::zero_vec(vty_t);
                            for (unsigned i = 0; i < lanes; ++i) {
                                cur = B->CreateInsertElement(vty_t, cur, gval, i, "dup_v");
                            }
                            storeVec(rd, cur, Q == 0);
                        } else if (U == 0 && imm4 == 3) {
                            IRValue gval = loadGpr(rn, esz == 8);
                            if (esz < 4) gval = B->cast("trunc", gval, sty_t, "ins_tr");
                            IRValue cur = loadVec(rd, full_vty_t);
                            IRValue nxt = B->CreateInsertElement(full_vty_t, cur, gval, idx, "ins_v");
                            storeVec(rd, nxt, false);
                        } else if (U == 0 && imm4 == 0) {
                            IRValue vn = loadVec(rn, full_vty_t);
                            IRValue el = B->CreateExtractElement(full_vty_t, sty_t, vn, idx, "dupel");
                            IRValue cur = IRValue::zero_vec(vty_t);
                            for (unsigned i = 0; i < lanes; ++i) {
                                cur = B->CreateInsertElement(vty_t, cur, el, i, "dup_ve");
                            }
                            storeVec(rd, cur, Q == 0);
                        } else if (U == 1 && Q == 1) {
                            unsigned src_idx = imm4 >> tz;
                            IRValue vn = loadVec(rn, full_vty_t), vd = loadVec(rd, full_vty_t);
                            IRValue el = B->CreateExtractElement(full_vty_t, sty_t, vn, src_idx, "insel_v");
                            IRValue res = B->CreateInsertElement(full_vty_t, vd, el, idx, "insel_out");
                            storeVec(rd, res, false);
                        }
                        continue;
                    }

                    // AdvSIMD Shift-by-Immediate (SSHR / USHR / SHL)
                    if (((insn >> 23) & 0x3F) == 0x1E && ((insn >> 10) & 1) == 1 && ((insn >> 19) & 0xF) != 0) {
                        unsigned immh = (insn >> 19) & 0xF;
                        unsigned immb = (insn >> 16) & 7;
                        unsigned opcode = (insn >> 11) & 0x1F;
                        unsigned msb = 31U - static_cast<unsigned>(__builtin_clz(immh));
                        unsigned esz = 1U << msb;
                        unsigned bits = esz * 8U;
                        unsigned lanes = (Q ? 16U : 8U) / esz;
                        IRType vty_t = vecIntTypeFor(lanes, bits);
                        unsigned imm7 = (immh << 3) | immb;
                        if (opcode == 0x0A && U == 0) {
                            unsigned sh = imm7 - bits;
                            IRValue a = loadVec(rn, vty_t);
                            IRValue res = B->binop("shl", vty_t, a, splatUIntVec(vty_t, lanes, bits, sh), "vshli");
                            storeVec(rd, res, Q == 0);
                            continue;
                        } else if (opcode == 0x00) {
                            unsigned sh = (2U * bits) - imm7;
                            IRValue a = loadVec(rn, vty_t);
                            IRValue res;
                            if (sh >= bits) {
                                if (U) res = IRValue::zero_vec(vty_t);
                                else res = B->binop("ashr", vty_t, a, splatUIntVec(vty_t, lanes, bits, bits - 1), "vshri");
                            } else {
                                res = B->binop(U ? "lshr" : "ashr", vty_t, a, splatUIntVec(vty_t, lanes, bits, sh), "vshri");
                            }
                            storeVec(rd, res, Q == 0);
                            continue;
                        }
                    }

                    // AdvSIMD vector logical (AND, BIC, ORR, ORN, EOR, BSL, BIT, BIF)
                    if (((insn >> 24) & 0x1F) == 0x0E && ((insn >> 21) & 1) == 1 && ((insn >> 10) & 0x3F) == 0x07) {
                        IRType lty_t = Q ? IRType::Int128 : IRType::Int64;
                        IRValue n = loadVec(rn, lty_t), m = loadVec(rm, lty_t), res;
                        if (U == 0 && sz == 0) {
                            res = B->binop("and", lty_t, n, m, "vlog");
                        } else if (U == 0 && sz == 1) {
                            IRValue nm = B->binop("xor", lty_t, m, IRValue::imm(lty_t, ~0ULL), "vnot");
                            res = B->binop("and", lty_t, n, nm, "vlog");
                        } else if (U == 0 && sz == 2) {
                            res = B->binop("or", lty_t, n, m, "vlog");
                        } else if (U == 0 && sz == 3) {
                            IRValue nm = B->binop("xor", lty_t, m, IRValue::imm(lty_t, ~0ULL), "vorn");
                            res = B->binop("or", lty_t, n, nm, "vlog");
                        } else if (U == 1 && sz == 0) {
                            res = B->binop("xor", lty_t, n, m, "vlog");
                        } else if (U == 1 && sz == 1) {
                            IRValue d = loadVec(rd, lty_t);
                            IRValue nd = B->binop("xor", lty_t, d, IRValue::imm(lty_t, ~0ULL), "bsl_nd");
                            IRValue t1 = B->binop("and", lty_t, n, d, "bsl_1");
                            IRValue t2 = B->binop("and", lty_t, m, nd, "bsl_2");
                            res = B->binop("or", lty_t, t1, t2, "vlog");
                        } else if (U == 1 && sz == 2) {
                            IRValue d = loadVec(rd, lty_t);
                            IRValue nm = B->binop("xor", lty_t, m, IRValue::imm(lty_t, ~0ULL), "bit_nm");
                            IRValue t1 = B->binop("and", lty_t, n, m, "bit_1");
                            IRValue t2 = B->binop("and", lty_t, d, nm, "bit_2");
                            res = B->binop("or", lty_t, t1, t2, "vlog");
                        } else {
                            IRValue d = loadVec(rd, lty_t);
                            IRValue nm = B->binop("xor", lty_t, m, IRValue::imm(lty_t, ~0ULL), "bif_nm");
                            IRValue t1 = B->binop("and", lty_t, n, nm, "bif_1");
                            IRValue t2 = B->binop("and", lty_t, d, m, "bif_2");
                            res = B->binop("or", lty_t, t1, t2, "vlog");
                        }
                        storeVec(rd, res, Q == 0);
                        continue;
                    }

                    // AdvSIMD Three-Same (ADD / SUB / CMEQ / CMTST / CMGT / CMHI / CMGE / CMHS / SSHL / USHL / SMAX / UMAX / SMIN / UMIN / MUL)
                    if (((insn >> 24) & 0x1F) == 0x0E && ((insn >> 21) & 1) == 1 && ((insn >> 10) & 1) == 1) {
                        unsigned opcode = (insn >> 11) & 0x1F;
                        unsigned bits = 8U << sz;
                        unsigned lanes = (Q ? 16U : 8U) >> sz;
                        IRType vty_t = vecIntTypeFor(lanes, bits);
                        IRValue a = loadVec(rn, vty_t), b = loadVec(rm, vty_t), res;
                        if (opcode == 0x10) {
                            res = B->binop(U ? "sub" : "add", vty_t, a, b, "v3same");
                        } else if (opcode == 0x11 && U == 1) {
                            IRValue cmp_v = B->icmp("eq", vty_t, a, b, "vcmeq");
                            res = B->cast("sext", cmp_v, vty_t, "v3same");
                        } else if (opcode == 0x11 && U == 0) {
                            IRValue and_v = B->binop("and", vty_t, a, b, "vcmtst_a");
                            IRValue cmp_v = B->icmp("ne", vty_t, and_v, IRValue::zero_vec(vty_t), "vcmtst");
                            res = B->cast("sext", cmp_v, vty_t, "v3same");
                        } else if (opcode == 0x06) {
                            IRValue cmp_v = B->icmp(U ? "ugt" : "sgt", vty_t, a, b, "vcmgt");
                            res = B->cast("sext", cmp_v, vty_t, "v3same");
                        } else if (opcode == 0x07) {
                            IRValue cmp_v = B->icmp(U ? "uge" : "sge", vty_t, a, b, "vcmge");
                            res = B->cast("sext", cmp_v, vty_t, "v3same");
                        } else if (opcode == 0x08) {
                            IRValue sh_s = b;
                            if (sz > 0) {
                                IRType i8v_t = vecIntTypeFor(lanes, 8);
                                IRValue sh_tr = B->cast("trunc", b, i8v_t, "vshl_tr");
                                sh_s = B->cast("sext", sh_tr, vty_t, "vshl_sx");
                            }
                            IRValue width_v = splatIntVec(vty_t, lanes, bits, static_cast<int64_t>(bits));
                            IRValue maxsh_v = splatIntVec(vty_t, lanes, bits, static_cast<int64_t>(bits - 1));
                            IRValue zvec = IRValue::zero_vec(vty_t);
                            IRValue is_neg = B->icmp("slt", vty_t, sh_s, zvec, "vshl_isneg");
                            IRValue pos_lt = B->icmp("slt", vty_t, sh_s, width_v, "vshl_plt");
                            IRValue pos_amt = B->select(vty_t, pos_lt, sh_s, zvec, "vshl_pamt");
                            IRValue shl_raw = B->binop("shl", vty_t, a, pos_amt, "vshl_l");
                            IRValue shl_res = B->select(vty_t, pos_lt, shl_raw, zvec, "vshl_lr");
                            IRValue neg_s = B->binop("sub", vty_t, zvec, sh_s, "vshl_ns");
                            IRValue neg_lt = B->icmp("ult", vty_t, neg_s, width_v, "vshl_nlt");
                            IRValue neg_amt = B->select(vty_t, neg_lt, neg_s, maxsh_v, "vshl_namt");
                            IRValue rsh_res;
                            if (U) {
                                IRValue rsh_raw = B->binop("lshr", vty_t, a, neg_amt, "vshl_r");
                                rsh_res = B->select(vty_t, neg_lt, rsh_raw, zvec, "vshl_rr");
                            } else {
                                rsh_res = B->binop("ashr", vty_t, a, neg_amt, "vshl_rr");
                            }
                            res = B->select(vty_t, is_neg, rsh_res, shl_res, "v3same");
                        } else if (opcode == 0x0c || opcode == 0x0d) {
                            const char *pred = (opcode == 0x0c) ? (U ? "ugt" : "sgt") : (U ? "ult" : "slt");
                            IRValue cmp_v = B->icmp(pred, vty_t, a, b, "vmx");
                            res = B->select(vty_t, cmp_v, a, b, "v3same");
                        } else if (opcode == 0x13 && U == 0) {
                            res = B->binop("mul", vty_t, a, b, "v3same");
                        } else {
                            res = B->binop("add", vty_t, a, b, "v3same");
                        }
                        storeVec(rd, res, Q == 0);
                        continue;
                    }

                    // AdvSIMD SSHLL (U=0) / USHLL (U=1)
                    if (((insn >> 23) & 0x3F) == 0x1E && ((insn >> 10) & 0x3F) == 0x29 && ((insn >> 19) & 0xFU) != 0) {
                        unsigned immh = (insn >> 19) & 0xF;
                        unsigned immb = (insn >> 16) & 7;
                        unsigned l = 31 - __builtin_clz(immh);
                        unsigned esz = 1U << l;
                        unsigned sh = ((immh << 3) | immb) - (8U << l);
                        unsigned lanes = 8U / esz;
                        IRType src_t = vecIntTypeFor(lanes * 2, esz * 8);
                        IRType dst_t = vecIntTypeFor(lanes, esz * 16);
                        IRValue src_v = loadVec(rn, src_t);
                        std::vector<int> mask;
                        for (unsigned i = 0; i < lanes; ++i) mask.push_back(static_cast<int>(i + (Q ? lanes : 0)));
                        IRType half_t = vecIntTypeFor(lanes, esz * 8);
                        IRValue shuf = B->CreateShuffleVector(src_t, src_v, IRValue::poison(src_t), mask, "ushll_shuf", half_t);
                        IRValue zx = B->cast(U ? "zext" : "sext", shuf, dst_t, "ushll_zx");
                        if (sh > 0) {
                            zx = B->binop("shl", dst_t, zx, splatUIntVec(dst_t, lanes, esz * 16, sh), "ushll_sh");
                        }
                        storeVec(rd, zx, false);
                        continue;
                    }

                    // AdvSIMD Permute (UZP1, TRN1, ZIP1, UZP2, TRN2, ZIP2)
                    if (((insn >> 24) & 0x3F) == 0x0E && ((insn >> 21) & 1) == 0 && ((insn >> 10) & 3) == 2 && U == 0) {
                        unsigned perm_op = (insn >> 12) & 7;
                        unsigned esz = 1U << sz;
                        unsigned lanes = (Q ? 16U : 8U) / esz;
                        IRType vty_t = vecIntTypeFor(lanes, esz * 8);
                        IRValue a = loadVec(rn, vty_t), b = loadVec(rm, vty_t);
                        std::vector<int> mask;
                        mask.reserve(lanes);
                        for (unsigned i = 0; i < lanes; ++i) {
                            unsigned src_idx = i;
                            if (perm_op == 1) src_idx = i * 2;
                            else if (perm_op == 5) src_idx = i * 2 + 1;
                            else if (perm_op == 2) src_idx = (i & 1) ? (lanes + (i & ~1U)) : i;
                            else if (perm_op == 6) src_idx = (i & 1) ? (lanes + i) : (i + 1);
                            else if (perm_op == 3) src_idx = (i & 1) ? (lanes + (i >> 1)) : (i >> 1);
                            else if (perm_op == 7) {
                                unsigned h = lanes / 2;
                                src_idx = (i & 1) ? (lanes + h + (i >> 1)) : (h + (i >> 1));
                            }
                            mask.push_back(static_cast<int>(src_idx));
                        }
                        IRValue res = B->CreateShuffleVector(vty_t, a, b, mask, "vperm");
                        storeVec(rd, res, Q == 0);
                        continue;
                    }

                    // AdvSIMD Two-Register Misc: CNT, MVN, CM{EQ,GT,GE,LE,LT} #0, ABS, NEG
                    if (((insn >> 24) & 0x1F) == 0x0E && ((insn >> 17) & 0x1F) == 0x10 && ((insn >> 10) & 3) == 2) {
                        unsigned opcode = (insn >> 12) & 0x1F;
                        unsigned esz = 1U << sz;
                        unsigned lanes = (Q ? 16U : 8U) / esz;
                        IRType vty_t = vecIntTypeFor(lanes, esz * 8);
                        if (opcode == 0x05) {
                            if (U == 0) {
                                unsigned clanes = Q ? 16U : 8U;
                                IRType cty_t = vecIntTypeFor(clanes, 8);
                                IRValue vin = loadVec(rn, cty_t);
                                IRValue vout = B->CreateCall(cty_t, "llvm.ctpop.v" + std::to_string(clanes) + "i8", {vin}, "vcnt", IROpTag::RawIR);
                                storeVec(rd, vout, Q == 0);
                            } else {
                                IRValue vin = loadVec(rn, IRType::Int128);
                                IRValue vout = B->binop("xor", IRType::Int128, vin, IRValue::imm(IRType::Int128, ~0ULL), "vmvn");
                                storeVec(rd, vout, false);
                            }
                        } else if ((opcode == 0x08) || (opcode == 0x09) || (opcode == 0x0A && U == 0)) {
                            const char* pred = "eq";
                            if (opcode == 0x08 && U == 0) pred = "sgt";
                            else if (opcode == 0x08 && U == 1) pred = "sge";
                            else if (opcode == 0x09 && U == 0) pred = "eq";
                            else if (opcode == 0x09 && U == 1) pred = "sle";
                            else if (opcode == 0x0A && U == 0) pred = "slt";
                            IRValue vin = loadVec(rn, vty_t);
                            IRValue cmp_v = B->icmp(pred, vty_t, vin, IRValue::zero_vec(vty_t), "vcm0");
                            IRValue sext_v = B->cast("sext", cmp_v, vty_t, "vcm0_sx");
                            storeVec(rd, sext_v, Q == 0);
                        } else if (opcode == 0x0B) {
                            IRValue vin = loadVec(rn, vty_t);
                            IRValue neg_v = B->binop("sub", vty_t, IRValue::zero_vec(vty_t), vin, "vneg");
                            if (U == 0) {
                                IRValue is_neg = B->icmp("slt", vty_t, vin, IRValue::zero_vec(vty_t), "vabs_c");
                                IRValue abs_v = B->select(vty_t, is_neg, neg_v, vin, "vabs");
                                storeVec(rd, abs_v, Q == 0);
                            } else {
                                storeVec(rd, neg_v, Q == 0);
                            }
                        } else if (opcode == 0x00 && U == 0 && esz < 8) {
                            unsigned per64 = 8U / esz;
                            IRValue vin = loadVec(rn, vty_t);
                            std::vector<int> mask;
                            for (unsigned i = 0; i < lanes; ++i) {
                                unsigned base = (i / per64) * per64;
                                mask.push_back(static_cast<int>(base + (per64 - 1 - (i % per64))));
                            }
                            IRValue res = B->CreateShuffleVector(vty_t, vin, IRValue::poison(vty_t), mask, "vrev64");
                            storeVec(rd, res, Q == 0);
                        } else if (opcode == 0x01 && U == 0 && esz == 1) {
                            IRValue vin = loadVec(rn, vty_t);
                            std::vector<int> mask;
                            for (unsigned i = 0; i < lanes; ++i) mask.push_back(static_cast<int>(i ^ 1U));
                            IRValue res = B->CreateShuffleVector(vty_t, vin, IRValue::poison(vty_t), mask, "vrev16");
                            storeVec(rd, res, Q == 0);
                        } else if (opcode == 0x12 && U == 0 && sz < 3) {
                            unsigned nlanes = 8U / esz;
                            IRType src_t = vecIntTypeFor(nlanes, esz * 16U);
                            IRType half_t = vecIntTypeFor(nlanes, esz * 8U);
                            IRValue vin = loadVec(rn, src_t);
                            IRValue tr = B->cast("trunc", vin, half_t, "vxtn");
                            if (Q == 0) {
                                storeVec(rd, tr, true);
                            } else {
                                IRValue lo_v = loadVec(rd, half_t);
                                std::vector<int> mask;
                                for (unsigned i = 0; i < nlanes * 2; ++i) mask.push_back(static_cast<int>(i));
                                IRType full_t = vecIntTypeFor(nlanes * 2, esz * 8U);
                                IRValue res = B->CreateShuffleVector(half_t, lo_v, tr, mask, "vxtn2", full_t);
                                storeVec(rd, res, false);
                            }
                        } else if (opcode == 0x14 && sz < 3) {
                            unsigned nlanes = 8U / esz;
                            IRType src_t = vecIntTypeFor(nlanes, esz * 16U);
                            IRType half_t = vecIntTypeFor(nlanes, esz * 8U);
                            IRValue vin = loadVec(rn, src_t);
                            int64_t lo_b = U ? 0 : -(1LL << (esz * 8U - 1U));
                            int64_t hi_b = U ? ((1LL << (esz * 8U)) - 1LL) : ((1LL << (esz * 8U - 1U)) - 1LL);
                            IRValue lo_v = splatIntVec(src_t, nlanes, esz * 16U, lo_b);
                            IRValue hi_v = splatIntVec(src_t, nlanes, esz * 16U, hi_b);
                            IRValue c_hi = B->icmp(U ? "ugt" : "sgt", src_t, vin, hi_v, "qxt_chi");
                            IRValue s1 = B->select(src_t, c_hi, hi_v, vin, "qxt_s1");
                            IRValue tr;
                            if (U) {
                                tr = B->cast("trunc", s1, half_t, "qxt_tr");
                            } else {
                                IRValue c_lo = B->icmp("slt", src_t, s1, lo_v, "qxt_clo");
                                IRValue s2 = B->select(src_t, c_lo, lo_v, s1, "qxt_s2");
                                tr = B->cast("trunc", s2, half_t, "qxt_tr");
                            }
                            if (Q == 0) {
                                storeVec(rd, tr, true);
                            } else {
                                IRValue lo_h = loadVec(rd, half_t);
                                std::vector<int> mask;
                                for (unsigned i = 0; i < nlanes * 2; ++i) mask.push_back(static_cast<int>(i));
                                IRType full_t = vecIntTypeFor(nlanes * 2, esz * 8U);
                                IRValue res = B->CreateShuffleVector(half_t, lo_h, tr, mask, "qxt2", full_t);
                                storeVec(rd, res, false);
                            }
                        }
                        continue;
                    }

                    // AdvSIMD Across Lanes: ADDV / SMAXV / UMAXV / SMINV / UMINV
                    if (((insn >> 24) & 0x1F) == 0x0E && ((insn >> 17) & 0x1F) == 0x18 && ((insn >> 10) & 3) == 2) {
                        unsigned opcode = (insn >> 12) & 0x1F;
                        unsigned esz = 1U << sz;
                        unsigned lanes = (Q ? 16U : 8U) / esz;
                        IRType vty_t = vecIntTypeFor(lanes, esz * 8);
                        IRType sty_t = intTypeForBytes(esz);
                        IRValue vin = loadVec(rn, vty_t);
                        const char* intr = "add";
                        if (opcode == 0x1B) intr = "add";
                        else if (opcode == 0x0A) intr = U ? "umax" : "smax";
                        else if (opcode == 0x1A) intr = U ? "umin" : "smin";
                        std::string iname = std::string("llvm.vector.reduce.") + intr + ".v" + std::to_string(lanes) + "i" + std::to_string(esz * 8);
                        IRValue res = B->CreateCall(sty_t, iname, {vin}, "vred", IROpTag::RawIR);
                        storeVec(rd, res);
                        continue;
                    }

                    // AdvSIMD TBL / TBX
                    if (((insn >> 24) & 0xBF) == 0x0E && ((insn >> 21) & 1) == 0 && ((insn >> 15) & 1) == 0 && ((insn >> 10) & 3) == 0) {
                        unsigned len = ((insn >> 13) & 3U) + 1U;
                        unsigned is_tbx = (insn >> 12) & 1U;
                        unsigned nbytes = Q ? 16U : 8U;
                        IRType vty_t = vecIntTypeFor(nbytes, 8);
                        std::vector<IRValue> tbl_regs;
                        for (unsigned t = 0; t < len; ++t) {
                            tbl_regs.push_back(loadVec((rn + t) & 31U, IRType::Vec16xI8));
                        }
                        IRValue idx_v = loadVec(rm, vty_t);
                        IRValue base_out = is_tbx ? loadVec(rd, vty_t) : IRValue::zero_vec(vty_t);
                        IRValue cur_out = base_out;
                        for (unsigned i = 0; i < nbytes; ++i) {
                            IRValue ie = B->CreateExtractElement(vty_t, IRType::Int8, idx_v, i, "tbl_i");
                            IRValue acc = is_tbx ? B->CreateExtractElement(vty_t, IRType::Int8, base_out, i, "tbx_fb")
                                                 : IRValue::imm(IRType::Int8, 0);
                            for (unsigned t = 0; t < len; ++t) {
                                IRValue ic = B->icmp("ult", IRType::Int8, ie, IRValue::imm(IRType::Int8, (t + 1U) * 16U), "tbl_c");
                                IRValue in_rng = ic;
                                if (t > 0) {
                                    IRValue ge = B->icmp("uge", IRType::Int8, ie, IRValue::imm(IRType::Int8, t * 16U), "tbl_ge");
                                    in_rng = B->binop("and", IRType::Int1, ic, ge, "tbl_ir");
                                }
                                IRValue cl = B->binop("and", IRType::Int8, ie, IRValue::imm(IRType::Int8, 15), "tbl_cl");
                                IRValue tv = B->CreateExtractElementDyn(IRType::Vec16xI8, IRType::Int8, tbl_regs[t], cl, "tbl_v");
                                acc = B->select(IRType::Int8, in_rng, tv, acc, "tbl_s");
                            }
                            cur_out = B->CreateInsertElement(vty_t, cur_out, acc, i, "tbl_o");
                        }
                        storeVec(rd, cur_out, Q == 0);
                    }
    } while (false);
}

} // namespace mali_bionic
