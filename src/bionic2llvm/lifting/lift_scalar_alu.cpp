#include "lifting/aarch64_ir_lifter.hpp"

#include <cstdint>
#include <string>

namespace mali_bionic {

bool AArch64ToLLVMIRLiftingPass::lift_dp_imm(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned rd = inst.rd;
    const unsigned rn = inst.rn;
    const unsigned rm = inst.rm;
    const bool is64 = inst.is_64bit;
    const IRType ty_t = intType(is64);
    const std::string ty = intTyStr(is64);

    switch (inst.kind) {
        case AArch64OpcodeKind::Adrp:
        case AArch64OpcodeKind::Adr: {
            if (cfg.relocatable_guest_base) {
                IRValue base_v = builder.CreateLoad(IRType::Int64, IRValue::global_sym("@g_mali_guest_driver_base"), 8, mali_bionic::lifter::OpTag::RawIR, "gbase");
                IRValue val_v = (inst.imm == 0)
                    ? base_v
                    : builder.binop("add", IRType::Int64, base_v, IRValue::imm_u64(static_cast<uint64_t>(inst.imm)), "adrp_rel");
                storeGpr(rd, val_v, true);
            } else {
                const uint64_t val = cfg.image_base + static_cast<uint64_t>(inst.imm);
                storeGpr(rd, IRValue::imm_u64(val), true);
            }
            return true;
        }
        case AArch64OpcodeKind::AddSubImm: {
            const uint64_t imm12 = static_cast<uint64_t>(inst.imm);
            const IRValue a = loadGprOrSp(rn, is64);
            const IRValue res = builder.binop(inst.is_sub ? "sub" : "add", ty_t, a, IRValue::imm(ty_t, imm12), "alu");
            if (inst.sets_flags) {
                const uint64_t rhs_v = inst.is_sub ? (is64 ? ~imm12 : static_cast<uint32_t>(~imm12)) : imm12;
                emitFlagsAdd(a, IRValue::imm(ty_t, rhs_v), IRValue::imm(ty_t, inst.is_sub ? 1ULL : 0ULL), res, is64);
                storeGpr(rd, res, is64);
            } else {
                storeGprOrSp(rd, res, is64);
            }
            return true;
        }
        case AArch64OpcodeKind::LogicalImm: {
            const uint64_t mval = is64 ? inst.bitmask : static_cast<uint32_t>(inst.bitmask);
            const IRValue a = loadGpr(rn, is64);
            const char *op_str = (inst.sub_op == 0U || inst.sub_op == 3U) ? "and" : (inst.sub_op == 1U ? "or" : "xor");
            const IRValue res = builder.binop(op_str, ty_t, a, IRValue::imm(ty_t, mval), "log");
            if (inst.sets_flags) {
                emitFlagsLogic(res, is64);
                storeGpr(rd, res, is64);
            } else {
                storeGprOrSp(rd, res, is64);
            }
            return true;
        }
        case AArch64OpcodeKind::MoveWide: {
            const uint64_t imm16 = static_cast<uint64_t>(inst.imm) & 0xFFFFULL;
            const unsigned hw = inst.shift_amount;
            if (inst.sub_op == 0U) { // MOVN
                const uint64_t v = is64 ? ~(imm16 << hw) : static_cast<uint32_t>(~(imm16 << hw));
                storeGpr(rd, IRValue::imm(ty_t, v), is64);
            } else if (inst.sub_op == 2U) { // MOVZ
                const uint64_t v = is64 ? (imm16 << hw) : static_cast<uint32_t>(imm16 << hw);
                storeGpr(rd, IRValue::imm(ty_t, v), is64);
            } else if (inst.sub_op == 3U) { // MOVK
                const IRValue cur = loadGpr(rd, is64);
                const uint64_t cm = is64 ? ~(0xFFFFULL << hw) : static_cast<uint32_t>(~(0xFFFFULL << hw));
                const uint64_t iv = is64 ? (imm16 << hw) : static_cast<uint32_t>(imm16 << hw);
                const IRValue c1 = builder.binop("and", ty_t, cur, IRValue::imm(ty_t, cm), "movk1");
                const IRValue c2 = builder.binop("or", ty_t, c1, IRValue::imm(ty_t, iv), "movk2");
                storeGpr(rd, c2, is64);
            } else {
                return false;
            }
            return true;
        }
        case AArch64OpcodeKind::Bitfield: {
            const uint64_t wmask = is64 ? inst.wmask : static_cast<uint32_t>(inst.wmask);
            const uint64_t tmask = is64 ? inst.tmask : static_cast<uint32_t>(inst.tmask);
            const IRValue src = loadGpr(rn, is64);
            const IRValue rot = emitShiftReg(src, 3U, inst.bitfield_r, is64);
            const IRValue bot = builder.binop("and", ty_t, rot, IRValue::imm(ty_t, wmask), "bf_bot");
            if (inst.sub_op == 2U) { // UBFM
                storeGpr(rd, builder.binop("and", ty_t, bot, IRValue::imm(ty_t, tmask), "ubfm"), is64);
            } else if (inst.sub_op == 1U) { // BFM
                const IRValue dst = loadGpr(rd, is64);
                const uint64_t bmask = wmask & tmask;
                const uint64_t nbmask = is64 ? ~bmask : static_cast<uint32_t>(~bmask);
                const IRValue d1 = builder.binop("and", ty_t, dst, IRValue::imm(ty_t, nbmask), "bfm1");
                const IRValue b1 = builder.binop("and", ty_t, bot, IRValue::imm(ty_t, bmask), "bfm2");
                storeGpr(rd, builder.binop("or", ty_t, d1, b1, "bfm"), is64);
            } else { // SBFM
                const uint64_t ntmask = is64 ? ~tmask : static_cast<uint32_t>(~tmask);
                const IRValue sh_s = builder.binop("lshr", ty_t, src, IRValue::imm(ty_t, inst.bitfield_s), "sbfm_sh");
                const IRValue bit_s = builder.binop("and", ty_t, sh_s, IRValue::imm(ty_t, 1), "sbfm_b");
                const IRValue sext_s = builder.binop("sub", ty_t, IRValue::imm(ty_t, 0), bit_s, "sbfm_sx");
                const IRValue top = builder.binop("and", ty_t, sext_s, IRValue::imm(ty_t, ntmask), "sbfm_top");
                const IRValue b1 = builder.binop("and", ty_t, bot, IRValue::imm(ty_t, tmask), "sbfm_bot");
                storeGpr(rd, builder.binop("or", ty_t, top, b1, "sbfm"), is64);
            }
            return true;
        }
        case AArch64OpcodeKind::Extract: {
            const IRValue n_val = loadGpr(rn, is64);
            const IRValue m_val = loadGpr(rm, is64);
            if (inst.shift_amount == 0U) {
                storeGpr(rd, m_val, is64);
            } else {
                const IRValue res = builder.CreateCall(
                    ty_t, "llvm.fshr." + ty, {n_val, m_val, IRValue::imm(ty_t, inst.shift_amount)}, "extr", IROpTag::RawIR);
                storeGpr(rd, res, is64);
            }
            return true;
        }
        default:
            return false;
    }
}

bool AArch64ToLLVMIRLiftingPass::lift_dp_reg(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const unsigned rd = inst.rd;
    const unsigned rn = inst.rn;
    const unsigned rm = inst.rm;
    const unsigned ra = inst.ra;
    const bool is64 = inst.is_64bit;
    const IRType ty_t = intType(is64);
    const std::string ty = intTyStr(is64);

    switch (inst.kind) {
        case AArch64OpcodeKind::LogicalShift: {
            const IRValue a = loadGpr(rn, is64);
            IRValue b = emitShiftReg(loadGpr(rm, is64), inst.shift_type, inst.shift_amount, is64);
            if (inst.invert_rhs) b = builder.binop("xor", ty_t, b, IRValue::imm(ty_t, ~0ULL), "orn");
            const char *op_str = (inst.sub_op == 0U || inst.sub_op == 3U) ? "and" : (inst.sub_op == 1U ? "or" : "xor");
            const IRValue res = builder.binop(op_str, ty_t, a, b, "logr");
            if (inst.sets_flags) emitFlagsLogic(res, is64);
            storeGpr(rd, res, is64);
            return true;
        }
        case AArch64OpcodeKind::AddSubShift:
        case AArch64OpcodeKind::AddSubExt: {
            const bool is_ext = (inst.kind == AArch64OpcodeKind::AddSubExt);
            IRValue a, b;
            if (!is_ext) {
                a = loadGpr(rn, is64);
                b = emitShiftReg(loadGpr(rm, is64), inst.shift_type, inst.shift_amount, is64);
            } else {
                a = loadGprOrSp(rn, is64);
                const IRValue b64 = emitExtendReg(rm, inst.extend_type, inst.shift_amount);
                b = is64 ? b64 : builder.cast("trunc", b64, IRType::Int32, "b32");
            }
            const IRValue res = builder.binop(inst.is_sub ? "sub" : "add", ty_t, a, b, "addsub");
            if (inst.sets_flags) {
                if (inst.is_sub) {
                    const IRValue nb = builder.binop("xor", ty_t, b, IRValue::imm(ty_t, ~0ULL), "nb");
                    emitFlagsAdd(a, nb, IRValue::imm(ty_t, 1), res, is64);
                } else {
                    emitFlagsAdd(a, b, IRValue::imm(ty_t, 0), res, is64);
                }
                storeGpr(rd, res, is64);
            } else if (is_ext) {
                storeGprOrSp(rd, res, is64);
            } else {
                storeGpr(rd, res, is64);
            }
            return true;
        }
        case AArch64OpcodeKind::AddSubCarry: {
            const IRValue a = loadGpr(rn, is64);
            IRValue b = loadGpr(rm, is64);
            if (inst.is_sub) b = builder.binop("xor", ty_t, b, IRValue::imm(ty_t, ~0ULL), "sbc_nb");
            const IRValue fc = builder.CreateLoad(IRType::Int1, flag_c_alloca, 1, IROpTag::CpuRegRead, "adc_c", {}, 0, 32);
            const IRValue cin = builder.cast("zext", fc, ty_t, "adc_cin");
            const IRValue ab = builder.binop("add", ty_t, a, b, "adc_ab");
            const IRValue res = builder.binop("add", ty_t, ab, cin, "adc_r");
            if (inst.sets_flags) emitFlagsAdd(a, b, cin, res, is64);
            storeGpr(rd, res, is64);
            return true;
        }
        case AArch64OpcodeKind::CondCompare: {
            const IRValue c_ok = evalCond(inst.cond);
            const IRValue a = loadGpr(rn, is64);
            const IRValue b = inst.is_imm_rhs ? IRValue::imm(ty_t, static_cast<uint64_t>(inst.imm)) : loadGpr(rm, is64);
            const IRValue res = builder.binop(inst.is_sub ? "sub" : "add", ty_t, a, b, "ccmp_r");
            if (inst.is_sub) {
                const IRValue nb = builder.binop("xor", ty_t, b, IRValue::imm(ty_t, ~0ULL), "ccmp_nb");
                emitFlagsAdd(a, nb, IRValue::imm(ty_t, 1), res, is64);
            } else {
                emitFlagsAdd(a, b, IRValue::imm(ty_t, 0), res, is64);
            }
            const unsigned nzcv = static_cast<unsigned>(inst.imm2) & 0xFU;
            const IRValue fn_v = builder.CreateLoad(IRType::Int1, flag_n_alloca, 1, IROpTag::CpuRegRead, "cc_n", {}, 0, 32);
            const IRValue fz_v = builder.CreateLoad(IRType::Int1, flag_z_alloca, 1, IROpTag::CpuRegRead, "cc_z", {}, 0, 32);
            const IRValue fc_v = builder.CreateLoad(IRType::Int1, flag_c_alloca, 1, IROpTag::CpuRegRead, "cc_c", {}, 0, 32);
            const IRValue fv_v = builder.CreateLoad(IRType::Int1, flag_v_alloca, 1, IROpTag::CpuRegRead, "cc_v", {}, 0, 32);
            builder.CreateStore(builder.select(IRType::Int1, c_ok, fn_v, IRValue::imm(IRType::Int1, (nzcv >> 3) & 1U), "s_n"), flag_n_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
            builder.CreateStore(builder.select(IRType::Int1, c_ok, fz_v, IRValue::imm(IRType::Int1, (nzcv >> 2) & 1U), "s_z"), flag_z_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
            builder.CreateStore(builder.select(IRType::Int1, c_ok, fc_v, IRValue::imm(IRType::Int1, (nzcv >> 1) & 1U), "s_c"), flag_c_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
            builder.CreateStore(builder.select(IRType::Int1, c_ok, fv_v, IRValue::imm(IRType::Int1, nzcv & 1U), "s_v"), flag_v_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
            return true;
        }
        case AArch64OpcodeKind::CondSelect: {
            const IRValue c_ok = evalCond(inst.cond);
            const IRValue t_val = loadGpr(rn, is64);
            IRValue f_val = loadGpr(rm, is64);
            if (inst.invert_rhs) f_val = builder.binop("xor", ty_t, f_val, IRValue::imm(ty_t, ~0ULL), "csinv");
            if (inst.sub_op != 0U) f_val = builder.binop("add", ty_t, f_val, IRValue::imm(ty_t, 1), "csinc");
            storeGpr(rd, builder.select(ty_t, c_ok, t_val, f_val, "csel"), is64);
            return true;
        }
        case AArch64OpcodeKind::Dp2Src: {
            const IRValue n = loadGpr(rn, is64);
            const IRValue m = loadGpr(rm, is64);
            const unsigned opcode2 = inst.sub_op;
            if (opcode2 == 0x02U) { // UDIV
                const IRValue iz = builder.icmp("eq", ty_t, m, IRValue::imm(ty_t, 0), "udiv_z");
                const IRValue sm = builder.select(ty_t, iz, IRValue::imm(ty_t, 1), m, "udiv_m");
                const IRValue q = builder.CreateUDiv(ty_t, n, sm);
                storeGpr(rd, builder.select(ty_t, iz, IRValue::imm(ty_t, 0), q, "udiv_r"), is64);
            } else if (opcode2 == 0x03U) { // SDIV
                const uint64_t min_u = is64 ? 0x8000000000000000ULL : 0xFFFFFFFF80000000ULL;
                const IRValue int_min = IRValue::imm(ty_t, min_u);
                const IRValue iz = builder.icmp("eq", ty_t, m, IRValue::imm(ty_t, 0), "sdiv_z");
                const IRValue imin = builder.icmp("eq", ty_t, n, int_min, "sdiv_min");
                const IRValue im1 = builder.icmp("eq", ty_t, m, IRValue::imm(ty_t, ~0ULL), "sdiv_m1");
                const IRValue iovf = builder.binop("and", IRType::Int1, imin, im1, "sdiv_ovf");
                const IRValue bad = builder.binop("or", IRType::Int1, iz, iovf, "sdiv_bad");
                const IRValue sm = builder.select(ty_t, bad, IRValue::imm(ty_t, 1), m, "sdiv_m");
                const IRValue q = builder.CreateSDiv(ty_t, n, sm);
                const IRValue r1 = builder.select(ty_t, iovf, int_min, q, "sdiv_r1");
                storeGpr(rd, builder.select(ty_t, iz, IRValue::imm(ty_t, 0), r1, "sdiv_r"), is64);
            } else if (opcode2 >= 0x08U && opcode2 <= 0x0BU) {
                const unsigned mask = is64 ? 63U : 31U;
                const IRValue sh_amt = builder.binop("and", ty_t, m, IRValue::imm(ty_t, mask), "sh_amt");
                IRValue res;
                if (opcode2 == 0x08U) res = builder.CreateShl(ty_t, n, sh_amt);
                else if (opcode2 == 0x09U) res = builder.CreateLShr(ty_t, n, sh_amt);
                else if (opcode2 == 0x0AU) res = builder.CreateAShr(ty_t, n, sh_amt);
                else res = builder.CreateCall(ty_t, "llvm.fshr." + ty, {n, n, sh_amt}, "shv", IROpTag::RawIR);
                storeGpr(rd, res, is64);
            } else if (opcode2 >= 0x10U && opcode2 <= 0x17U) { // CRC32{,C}{B,H,W,X}
                const bool is_crc32c = (opcode2 & 4U) != 0;
                const unsigned sz = opcode2 & 3U; // 0=B(8), 1=H(16), 2=W(32), 3=X(64)
                const unsigned nbits = 8U << sz;
                const uint32_t poly = is_crc32c ? 0x82f63b78U : 0xedb88320U;
                IRValue crc = loadGpr(rn, false);
                IRValue data = loadGpr(rm, sz == 3U);
                for (unsigned b = 0; b < nbits; ++b) {
                    IRValue dbit = (sz == 3U)
                        ? builder.binop("lshr", IRType::Int64, data, IRValue::imm(IRType::Int64, b), "crc_db")
                        : builder.binop("lshr", IRType::Int32, data, IRValue::imm(IRType::Int32, b), "crc_db");
                    IRValue dbit32 = (sz == 3U) ? builder.cast("trunc", dbit, IRType::Int32, "crc_dt") : dbit;
                    IRValue x = builder.binop("xor", IRType::Int32, crc, dbit32, "crc_x");
                    IRValue lsb = builder.binop("and", IRType::Int32, x, IRValue::imm(IRType::Int32, 1), "crc_lsb");
                    IRValue is1 = builder.icmp("ne", IRType::Int32, lsb, IRValue::imm(IRType::Int32, 0), "crc_is1");
                    IRValue shr = builder.binop("lshr", IRType::Int32, crc, IRValue::imm(IRType::Int32, 1), "crc_sh");
                    IRValue xpoly = builder.binop("xor", IRType::Int32, shr, IRValue::imm(IRType::Int32, poly), "crc_xp");
                    crc = builder.select(IRType::Int32, is1, xpoly, shr, "crc_nx");
                }
                storeGpr(rd, crc, false);
            } else {
                return false;
            }
            return true;
        }
        case AArch64OpcodeKind::Dp1Src: {
            const IRValue n = loadGpr(rn, is64);
            const unsigned opcode2 = inst.sub_op;
            IRValue res;
            if (opcode2 == 0x00U) { // RBIT
                res = builder.CreateCall(ty_t, "llvm.bitreverse." + ty, {n}, "rbit", IROpTag::RawIR);
            } else if (opcode2 == 0x01U) { // REV16 (swap bytes within each 16-bit halfword)
                const uint64_t lo_m = is64 ? 0x00FF00FF00FF00FFULL : 0x00FF00FFULL;
                const uint64_t hi_m = is64 ? 0xFF00FF00FF00FF00ULL : 0xFF00FF00ULL;
                const IRValue lo = builder.binop("shl", ty_t, builder.binop("and", ty_t, n, IRValue::imm(ty_t, lo_m), "r16_lo"), IRValue::imm(ty_t, 8), "r16_shl");
                const IRValue hi = builder.binop("lshr", ty_t, builder.binop("and", ty_t, n, IRValue::imm(ty_t, hi_m), "r16_hi"), IRValue::imm(ty_t, 8), "r16_shr");
                res = builder.binop("or", ty_t, lo, hi, "rev16");
            } else if (opcode2 == 0x02U && is64) { // REV32 (64-bit: swap bytes within each 32-bit half)
                const IRValue sw = builder.CreateCall(IRType::Int64, "llvm.bswap.i64", {n}, "r32_sw", IROpTag::RawIR);
                res = builder.CreateCall(IRType::Int64, "llvm.fshr.i64", {sw, sw, IRValue::imm(IRType::Int64, 32)}, "rev32", IROpTag::RawIR);
            } else if (opcode2 == 0x02U || opcode2 == 0x03U) { // REV (32-bit or 64-bit full bswap)
                res = builder.CreateCall(ty_t, "llvm.bswap." + ty, {n}, "rev", IROpTag::RawIR);
            } else if (opcode2 == 0x04U) { // CLZ
                res = builder.CreateCall(ty_t, "llvm.ctlz." + ty, {n, IRValue::imm(IRType::Int1, 0)}, "clz", IROpTag::RawIR);
            } else if (opcode2 == 0x05U) { // CLS (count leading sign bits = ctlz(n ^ (n >>s (W-1))) - 1)
                const IRValue sign = builder.binop("ashr", ty_t, n, IRValue::imm(ty_t, is64 ? 63U : 31U), "cls_s");
                const IRValue x = builder.binop("xor", ty_t, n, sign, "cls_x");
                const IRValue lz = builder.CreateCall(ty_t, "llvm.ctlz." + ty, {x, IRValue::imm(IRType::Int1, 0)}, "cls_lz", IROpTag::RawIR);
                res = builder.binop("sub", ty_t, lz, IRValue::imm(ty_t, 1), "cls");
            } else {
                return false;
            }
            storeGpr(rd, res, is64);
            return true;
        }
        case AArch64OpcodeKind::Dp3Src: {
            if (inst.sub_op2 == 0U && inst.sub_op == 0U) { // MADD / MSUB
                const IRValue a = loadGpr(ra, is64);
                const IRValue n = loadGpr(rn, is64);
                const IRValue m = loadGpr(rm, is64);
                const IRValue pr = builder.binop("mul", ty_t, n, m, "mul");
                storeGpr(rd, builder.binop(inst.is_sub ? "sub" : "add", ty_t, a, pr, "madd"), is64);
            } else if (inst.sub_op2 == 0U && (inst.sub_op == 1U || inst.sub_op == 5U)) { // SMADDL / UMADDL
                const IRValue a = loadGpr(ra, true);
                const IRValue n32 = loadGpr(rn, false);
                const IRValue m32 = loadGpr(rm, false);
                const char *ext_op = (inst.sub_op == 1U) ? "sext" : "zext";
                const IRValue n64 = builder.cast(ext_op, n32, IRType::Int64, "m_n");
                const IRValue m64 = builder.cast(ext_op, m32, IRType::Int64, "m_m");
                const IRValue pr = builder.binop("mul", IRType::Int64, n64, m64, "m_p");
                storeGpr(rd, builder.binop(inst.is_sub ? "sub" : "add", IRType::Int64, a, pr, "maddl"), true);
            } else if (inst.sub_op2 == 0U && (inst.sub_op == 2U || inst.sub_op == 6U)) { // SMULH / UMULH
                const IRValue n64 = loadGpr(rn, true);
                const IRValue m64 = loadGpr(rm, true);
                const char *ext_op = (inst.sub_op == 2U) ? "sext" : "zext";
                const IRValue n128 = builder.cast(ext_op, n64, IRType::Int128, "mh_n");
                const IRValue m128 = builder.cast(ext_op, m64, IRType::Int128, "mh_m");
                const IRValue p128 = builder.binop("mul", IRType::Int128, n128, m128, "mh_p");
                const IRValue sh128 = builder.binop("lshr", IRType::Int128, p128, IRValue::imm(IRType::Int128, 64), "mh_s");
                storeGpr(rd, builder.cast("trunc", sh128, IRType::Int64, "mulh"), true);
            } else {
                return false;
            }
            return true;
        }
        default:
            return false;
    }
}

} // namespace mali_bionic
