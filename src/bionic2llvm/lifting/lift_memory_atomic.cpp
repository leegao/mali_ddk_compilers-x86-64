#include "lifting/aarch64_ir_lifter.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace mali_bionic {

bool AArch64ToLLVMIRLiftingPass::lift_ldst(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    switch (inst.kind) {
        case AArch64OpcodeKind::AtomicCas:
        case AArch64OpcodeKind::AtomicLse:
        case AArch64OpcodeKind::AtomicRcpc:
        case AArch64OpcodeKind::AtomicExcl:
            return lift_ldst_atomic(builder, inst);
        case AArch64OpcodeKind::LoadStorePair:
            return lift_ldst_pair(builder, inst);
        case AArch64OpcodeKind::LoadLiteral: {
            const uint64_t target_rva = static_cast<uint64_t>(static_cast<int64_t>(inst.pc) + inst.imm);
            const unsigned bytes = inst.mem_access_bytes;
            const IRType mty_t = intTypeForBytes(bytes);
            uint8_t buf[16] = {};
            const bool have_static =
                image_view != nullptr && bytes <= sizeof(buf) &&
                image_view->readLiteralBytes(target_rva, buf, bytes);
            if (!inst.is_vec_mem) {
                IRValue lv;
                if (have_static) {
                    uint64_t raw = 0;
                    std::memcpy(&raw, buf, bytes);
                    lv = IRValue::imm(mty_t, raw);
                } else {
                    if (cfg.relocatable_guest_base) {
                        IRValue base_v = builder.CreateLoad(IRType::Int64, IRValue::global_sym("@g_mali_guest_driver_base"), 8, mali_bionic::lifter::OpTag::RawIR, "gbase");
                        IRValue addr_v = builder.binop("add", IRType::Int64, base_v, IRValue::imm_u64(target_rva), "ldrlit_rel");
                        lv = emitGuestLoad(mty_t, addr_v, inst.pc, 1);
                    } else {
                        lv = emitGuestLoad(mty_t, IRValue::imm_u64(cfg.image_base + target_rva), inst.pc, 1);
                    }
                }
                if (inst.is_signed_load && inst.is_64bit && bytes == 4U) {
                    storeGpr(inst.rd, builder.cast("sext", lv, IRType::Int64, "ldrlit_sx"), true);
                } else {
                    storeGpr(inst.rd, lv, bytes == 8U);
                }
            } else {
                IRValue lv;
                if (have_static) {
                    if (bytes == 16U) {
                        uint64_t lo = 0, hi = 0;
                        std::memcpy(&lo, buf, 8);
                        std::memcpy(&hi, buf + 8, 8);
                        lv = IRValue::imm_i128(lo, hi);
                    } else {
                        uint64_t raw = 0;
                        std::memcpy(&raw, buf, bytes);
                        lv = IRValue::imm(mty_t, raw);
                    }
                } else {
                    if (cfg.relocatable_guest_base) {
                        IRValue base_v = builder.CreateLoad(IRType::Int64, IRValue::global_sym("@g_mali_guest_driver_base"), 8, mali_bionic::lifter::OpTag::RawIR, "gbase");
                        IRValue addr_v = builder.binop("add", IRType::Int64, base_v, IRValue::imm_u64(target_rva), "ldrlit_rel");
                        lv = emitGuestLoad(mty_t, addr_v, inst.pc, 1);
                    } else {
                        lv = emitGuestLoad(mty_t, IRValue::imm_u64(cfg.image_base + target_rva), inst.pc, 1);
                    }
                }
                storeVec(inst.rd, lv);
            }
            return true;
        }
        case AArch64OpcodeKind::LoadImmUnsigned:
        case AArch64OpcodeKind::StoreImmUnsigned:
        case AArch64OpcodeKind::LoadRegOffset:
        case AArch64OpcodeKind::LoadStoreReg:
            return lift_ldst_reg(builder, inst);
        case AArch64OpcodeKind::SimdLoadStoreSingle:
        case AArch64OpcodeKind::SimdLoadStoreMulti:
            return lift_ldst_simd(builder, inst);
        default:
            return false;
    }
}

bool AArch64ToLLVMIRLiftingPass::lift_ldst_atomic(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    stats.atomic_ops_lifted++;
    const unsigned bytes = inst.mem_access_bytes;
    const IRType mty_t = intTypeForBytes(bytes);

    if (inst.kind == AArch64OpcodeKind::AtomicCas) {
        const IRValue addr_val = loadGprOrSp(inst.rn, true);
        const IRValue ptr_v = builder.CreateIntToPtr(addr_val, "cas_ptr");
        IRValue cmp_v = loadGpr(inst.rm, bytes == 8U);
        IRValue new_v = loadGpr(inst.rd, bytes == 8U);
        if (bytes < 4U) {
            cmp_v = builder.cast("trunc", cmp_v, mty_t, "cas_ctr");
            new_v = builder.cast("trunc", new_v, mty_t, "cas_ntr");
        }
        IRValue old_v = builder.CreateAtomicCmpXchgVal(mty_t, ptr_v, cmp_v, new_v, bytes);
        if (inst.rm != 31U) {
            if (bytes < 4U) old_v = builder.cast("zext", old_v, IRType::Int32, "cas_zx");
            storeGpr(inst.rm, old_v, bytes == 8U);
        }
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::AtomicLse) {
        static const char *const kLseRmwOps[] = {
            "add", "and", "xor", "or", "max", "min", "umax", "umin", "xchg"
        };
        const char *rmw_op = (inst.sub_op < 9U) ? kLseRmwOps[inst.sub_op] : "add";
        const IRValue addr_val = loadGprOrSp(inst.rn, true);
        const IRValue ptr_v = builder.CreateIntToPtr(addr_val, "lse_ptr");
        IRValue val = loadGpr(inst.rm, bytes == 8U);
        if (bytes < 4U) val = builder.cast("trunc", val, mty_t, "lse_tr");
        if (inst.invert_rhs) val = builder.binop("xor", mty_t, val, IRValue::imm(mty_t, ~0ULL), "lse_inv");
        IRValue old_v = builder.CreateAtomicRMW(rmw_op, mty_t, ptr_v, val, bytes);
        if (bytes < 4U) old_v = builder.cast("zext", old_v, IRType::Int32, "lse_zx");
        storeGpr(inst.rd, old_v, bytes == 8U);
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::AtomicRcpc) {
        const IRValue base_val = loadGprOrSp(inst.rn, true);
        const IRValue addr_val = builder.binop("add", IRType::Int64, base_val, IRValue::imm(IRType::Int64, static_cast<uint64_t>(inst.imm)), "rcpc_a");
        const IRValue ptr_v = builder.CreateIntToPtr(addr_val, "rcpc_p");
        if (inst.sub_op == 0U) {
            IRValue val = loadGpr(inst.rd, bytes == 8U);
            if (bytes < 4U) val = builder.cast("trunc", val, mty_t, "stlur_tr");
            builder.CreateAtomicStore(mty_t, val, ptr_v, bytes, mali_bionic::lifter::AtomicOrdering::Release);
        } else if (inst.sub_op == 1U) {
            IRValue lv = builder.CreateAtomicLoad(mty_t, ptr_v, bytes, mali_bionic::lifter::AtomicOrdering::Acquire);
            if (bytes < 4U) lv = builder.cast("zext", lv, IRType::Int32, "ldapur_zx");
            storeGpr(inst.rd, lv, bytes == 8U);
        } else if (inst.sub_op == 2U && bytes < 8U) {
            const IRValue lv = builder.CreateAtomicLoad(mty_t, ptr_v, bytes, mali_bionic::lifter::AtomicOrdering::Acquire);
            storeGpr(inst.rd, builder.cast("sext", lv, IRType::Int64, "ldapurs_sx"), true);
        } else if (inst.sub_op == 3U && bytes < 4U) {
            const IRValue lv = builder.CreateAtomicLoad(mty_t, ptr_v, bytes, mali_bionic::lifter::AtomicOrdering::Acquire);
            storeGpr(inst.rd, builder.cast("sext", lv, IRType::Int32, "ldapursw_sx"), false);
        } else {
            return false;
        }
        return true;
    }

    // AtomicExcl: LDAR / STLR / LDAXR / STLXR / LDXR / STXR / LDAPR
    const IRValue addr_val = loadGprOrSp(inst.rn, true);
    const IRValue ptr_v = builder.CreateIntToPtr(addr_val, "at_ptr");
    if (inst.is_load) {
        IRValue lv = builder.CreateAtomicLoad(mty_t, ptr_v, bytes, mali_bionic::lifter::AtomicOrdering::Acquire);
        if (inst.sub_op == 0U) {
            // Record exclusive reservation for paired STXR/STLXR compare-exchange.
            IRValue lv64 = (bytes < 8U) ? builder.cast("zext", lv, IRType::Int64, "ldxr_z64") : lv;
            builder.CreateTlsStore(IRType::Int64, addr_val, "__aot_excl_addr", 8);
            builder.CreateTlsStore(IRType::Int64, lv64, "__aot_excl_val", 8);
            builder.CreateTlsStore(IRType::Int8, IRValue::imm(IRType::Int8, 1), "__aot_excl_valid", 1);
        }
        if (bytes < 4U) lv = builder.cast("zext", lv, IRType::Int32, "ldar_zx");
        storeGpr(inst.rd, lv, bytes == 8U);
    } else if (inst.sub_op == 0U) {
        // Exclusive store (STXR / STLXR): validate per-thread reservation and cmpxchg.
        IRValue val = loadGpr(inst.rd, bytes == 8U);
        if (bytes < 4U) val = builder.cast("trunc", val, mty_t, "stxr_tr");
        const IRValue valid = builder.CreateTlsLoad(IRType::Int8, "__aot_excl_valid", 1, "ex_v");
        const IRValue raddr = builder.CreateTlsLoad(IRType::Int64, "__aot_excl_addr", 8, "ex_a");
        const IRValue rval64 = builder.CreateTlsLoad(IRType::Int64, "__aot_excl_val", 8, "ex_d");
        builder.CreateTlsStore(IRType::Int8, IRValue::imm(IRType::Int8, 0), "__aot_excl_valid", 1);
        const IRValue is_v = builder.icmp("ne", IRType::Int8, valid, IRValue::imm(IRType::Int8, 0), "ex_okv");
        const IRValue same_a = builder.icmp("eq", IRType::Int64, raddr, addr_val, "ex_oka");
        const IRValue can_cas = builder.binop("and", IRType::Int1, is_v, same_a, "ex_go");

        const std::string tag = hex8(inst.pc) + "_" + std::to_string(++tmp_id);
        const std::string cas_lbl = "stxr_cas_" + tag;
        const std::string fail_lbl = "stxr_fail_" + tag;
        const std::string done_lbl = "stxr_done_" + tag;
        builder.CreateCondBr(can_cas, cas_lbl, fail_lbl, inst.pc, inst.pc);

        IRBasicBlock *cas_bb = builder.cur_fn()->create_block(cas_lbl, inst.pc);
        IRBasicBlock *fail_bb = builder.cur_fn()->create_block(fail_lbl, inst.pc);
        IRBasicBlock *done_bb = builder.cur_fn()->create_block(done_lbl, inst.pc);

        builder.set_insert_point(cas_bb);
        IRValue exp_v = (bytes < 8U) ? builder.cast("trunc", rval64, mty_t, "ex_exp") : rval64;
        const IRValue ok = builder.CreateAtomicCmpXchgOk(mty_t, ptr_v, exp_v, val, bytes);
        const IRValue st_cas = builder.select(IRType::Int32, ok, IRValue::imm(IRType::Int32, 0), IRValue::imm(IRType::Int32, 1), "stxr_st");
        storeGpr(inst.rm, st_cas, false);
        builder.CreateBr(done_lbl, inst.pc);

        builder.set_insert_point(fail_bb);
        storeGpr(inst.rm, IRValue::imm(IRType::Int32, 1), false);
        builder.CreateBr(done_lbl, inst.pc);

        builder.set_insert_point(done_bb);
    } else {
        // Non-exclusive release store (STLR)
        IRValue val = loadGpr(inst.rd, bytes == 8U);
        if (bytes < 4U) val = builder.cast("trunc", val, mty_t, "stlr_tr");
        builder.CreateAtomicStore(mty_t, val, ptr_v, bytes, mali_bionic::lifter::AtomicOrdering::Release);
    }
    return true;
}

bool AArch64ToLLVMIRLiftingPass::lift_ldst_pair(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const IRValue base_val = loadGprOrSp(inst.rn, true);
    IRValue addr_val = base_val;
    if (!inst.is_post_index && inst.imm != 0) {
        addr_val = builder.binop("add", IRType::Int64, base_val, IRValue::imm(IRType::Int64, static_cast<uint64_t>(inst.imm)), "ldp_a");
    }
    const unsigned esz = inst.mem_access_bytes;
    const IRValue addr2_val = builder.binop("add", IRType::Int64, addr_val, IRValue::imm_u64(esz), "ldp_a2");
    if (!inst.is_vec_mem) {
        const IRType mty_t = (esz == 4U) ? IRType::Int32 : IRType::Int64;
        if (inst.is_store) {
            emitGuestStore(loadGpr(inst.rd, esz == 8U), addr_val, inst.pc, 1);
            emitGuestStore(loadGpr(inst.rt2, esz == 8U), addr2_val, inst.pc, 1);
        } else {
            IRValue v1 = emitGuestLoad(mty_t, addr_val, inst.pc, 1);
            IRValue v2 = emitGuestLoad(mty_t, addr2_val, inst.pc, 1);
            if (inst.is_signed_load) { // LDPSW
                v1 = builder.cast("sext", v1, IRType::Int64, "ldpsw1");
                v2 = builder.cast("sext", v2, IRType::Int64, "ldpsw2");
                storeGpr(inst.rd, v1, true);
                storeGpr(inst.rt2, v2, true);
            } else {
                storeGpr(inst.rd, v1, esz == 8U);
                storeGpr(inst.rt2, v2, esz == 8U);
            }
        }
    } else {
        const IRType vty_t = intTypeForBytes(esz);
        if (inst.is_store) {
            emitGuestStore(loadVec(inst.rd, vty_t), addr_val, inst.pc, 1);
            emitGuestStore(loadVec(inst.rt2, vty_t), addr2_val, inst.pc, 1);
        } else {
            storeVec(inst.rd, emitGuestLoad(vty_t, addr_val, inst.pc, 1));
            storeVec(inst.rt2, emitGuestLoad(vty_t, addr2_val, inst.pc, 1));
        }
    }
    if (inst.is_writeback) {
        const IRValue wb = builder.binop("add", IRType::Int64, base_val, IRValue::imm(IRType::Int64, static_cast<uint64_t>(inst.imm)), "wb");
        storeGprOrSp(inst.rn, wb, true);
    }
    return true;
}

bool AArch64ToLLVMIRLiftingPass::lift_ldst_reg(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    const IRValue base_val = loadGprOrSp(inst.rn, true);
    IRValue addr_val = base_val;
    IRValue wb_val = base_val;
    if (inst.addr_mode == AArch64MemAddrMode::UnsignedOffset) {
        if (inst.imm != 0) {
            addr_val = builder.binop("add", IRType::Int64, base_val, IRValue::imm_u64(static_cast<uint64_t>(inst.imm)), "addr");
        }
    } else if (inst.addr_mode == AArch64MemAddrMode::RegOffset) {
        const IRValue ext_rm = emitExtendReg(inst.rm, inst.extend_type, inst.shift_amount);
        addr_val = builder.binop("add", IRType::Int64, base_val, ext_rm, "addr_reg");
    } else {
        const IRValue off_val = builder.binop("add", IRType::Int64, base_val, IRValue::imm(IRType::Int64, static_cast<uint64_t>(inst.imm)), "addr_imm9");
        if (inst.is_post_index) {
            addr_val = base_val;
            wb_val = off_val;
        } else {
            addr_val = off_val;
            wb_val = off_val;
        }
    }

    const unsigned bytes = inst.mem_access_bytes;
    const IRType mty_t = intTypeForBytes(bytes);
    if (!inst.is_vec_mem) {
        if (inst.is_store) {
            IRValue val = loadGpr(inst.rd, bytes == 8U);
            if (bytes < 4U) val = builder.cast("trunc", val, mty_t, "str_tr");
            emitGuestStore(val, addr_val, inst.pc, 1);
        } else if (!inst.is_signed_load) {
            IRValue lv = emitGuestLoad(mty_t, addr_val, inst.pc, 1);
            if (bytes < 4U) lv = builder.cast("zext", lv, IRType::Int32, "ldr_zx");
            storeGpr(inst.rd, lv, bytes == 8U);
        } else if (inst.is_64bit && bytes < 8U) {
            const IRValue lv = emitGuestLoad(mty_t, addr_val, inst.pc, 1);
            storeGpr(inst.rd, builder.cast("sext", lv, IRType::Int64, "ldr_sx64"), true);
        } else if (!inst.is_64bit && bytes < 4U) {
            const IRValue lv = emitGuestLoad(mty_t, addr_val, inst.pc, 1);
            storeGpr(inst.rd, builder.cast("sext", lv, IRType::Int32, "ldr_sx32"), false);
        } else {
            return false;
        }
    } else {
        if (inst.is_store) {
            emitGuestStore(loadVec(inst.rd, mty_t), addr_val, inst.pc, 1);
        } else {
            storeVec(inst.rd, emitGuestLoad(mty_t, addr_val, inst.pc, 1));
        }
    }
    if (inst.is_writeback) {
        storeGprOrSp(inst.rn, wb_val, true);
    }
    return true;
}

bool AArch64ToLLVMIRLiftingPass::lift_ldst_simd(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    stats.simd_ops_lifted++;
    const IRValue addr_val = loadGprOrSp(inst.rn, true);
    const unsigned esz = inst.vec_esize;

    if (inst.kind == AArch64OpcodeKind::SimdLoadStoreSingle) {
        if (inst.sub_op == 1U) { // LD1R..LD4R replicate
            const unsigned nregs = inst.vec_nregs;
            const unsigned active_lanes = inst.vec_lanes;
            const unsigned total_lanes = 16U / esz;
            const IRType vty_t = vecIntTypeFor(total_lanes, esz * 8U);
            const IRType ety_t = intTypeForBytes(esz);
            for (unsigned ri = 0; ri < nregs; ++ri) {
                const IRValue cur_addr = (ri == 0U) ? addr_val : builder.CreateAdd(IRType::Int64, addr_val, IRValue::imm_u64(ri * esz));
                const IRValue elem = emitGuestLoad(ety_t, cur_addr, inst.pc, 1);
                IRValue vec = IRValue::zero_vec(vty_t);
                for (unsigned li = 0; li < active_lanes; ++li) {
                    vec = builder.CreateInsertElement(vty_t, vec, elem, li, "ld1r_v");
                }
                storeVec((inst.rd + ri) & 31U, vec, false);
            }
            if (inst.is_post_index) {
                const IRValue delta = (inst.rm == 31U) ? IRValue::imm_u64(nregs * esz) : loadGpr(inst.rm, true);
                storeGprOrSp(inst.rn, builder.CreateAdd(IRType::Int64, addr_val, delta), true);
            }
            return true;
        }
        // Single-lane LD1..4 / ST1..4 {vT..}[lane]
        const unsigned nregs = inst.vec_nregs ? inst.vec_nregs : 1U;
        const IRType vty_t = vecIntTypeFor(16U / esz, esz * 8U);
        const IRType ety_t = intTypeForBytes(esz);
        for (unsigned ri = 0; ri < nregs; ++ri) {
            const unsigned vreg = (inst.rd + ri) & 31U;
            const IRValue cur_addr = (ri == 0U) ? addr_val : builder.CreateAdd(IRType::Int64, addr_val, IRValue::imm_u64(ri * esz));
            if (inst.is_load) {
                const IRValue elem = emitGuestLoad(ety_t, cur_addr, inst.pc, 1);
                const IRValue cur_v = loadVec(vreg, vty_t);
                storeVec(vreg, builder.CreateInsertElement(vty_t, cur_v, elem, inst.vec_lane_idx, "ld1_v"), false);
            } else {
                const IRValue cur_v = loadVec(vreg, vty_t);
                const IRValue elem = builder.CreateExtractElement(vty_t, ety_t, cur_v, inst.vec_lane_idx, "st1_e");
                emitGuestStore(elem, cur_addr, inst.pc, 1);
            }
        }
        if (inst.is_post_index) {
            const IRValue delta = (inst.rm == 31U) ? IRValue::imm_u64(nregs * esz) : loadGpr(inst.rm, true);
            storeGprOrSp(inst.rn, builder.CreateAdd(IRType::Int64, addr_val, delta), true);
        }
        return true;
    }

    // SimdLoadStoreMulti (LD1..4 / ST1..4)
    const unsigned reg_bytes = inst.vec_q ? 16U : 8U;
    const unsigned ld_op = inst.sub_op;
    unsigned nregs = 1U;
    bool is_struct = true;
    if (ld_op == 0x0U) { nregs = 4; is_struct = true; }
    else if (ld_op == 0x2U) { nregs = 4; is_struct = false; }
    else if (ld_op == 0x4U) { nregs = 3; is_struct = true; }
    else if (ld_op == 0x6U) { nregs = 3; is_struct = false; }
    else if (ld_op == 0x7U) { nregs = 1; is_struct = false; }
    else if (ld_op == 0x8U) { nregs = 2; is_struct = true; }
    else if (ld_op == 0xAU) { nregs = 2; is_struct = false; }

    if (!is_struct) {
        const IRType rty_t = inst.vec_q ? IRType::Int128 : IRType::Int64;
        for (unsigned r_idx = 0; r_idx < nregs; ++r_idx) {
            const unsigned vreg = (inst.rd + r_idx) & 31U;
            const IRValue ma = builder.binop("add", IRType::Int64, addr_val, IRValue::imm_u64(r_idx * reg_bytes), "ld1_a");
            if (inst.is_load) {
                storeVec(vreg, emitGuestLoad(rty_t, ma, inst.pc, 1), !inst.vec_q);
            } else {
                emitGuestStore(loadVec(vreg, rty_t), ma, inst.pc, 1);
            }
        }
    } else {
        const unsigned lanes = reg_bytes / esz;
        const IRType ety_t = intTypeForBytes(esz);
        const IRType vty_t = vecIntTypeFor(lanes, esz * 8U);
        if (inst.is_load) {
            for (unsigned r_idx = 0; r_idx < nregs; ++r_idx) {
                builder.CreateStore(IRValue::imm(IRType::Int128, 0), reg_v_alloca[(inst.rd + r_idx) & 31U], 16);
            }
        }
        for (unsigned lane = 0; lane < lanes; ++lane) {
            for (unsigned r_idx = 0; r_idx < nregs; ++r_idx) {
                const unsigned vreg = (inst.rd + r_idx) & 31U;
                const unsigned m_off = (lane * nregs + r_idx) * esz;
                const IRValue ma = builder.binop("add", IRType::Int64, addr_val, IRValue::imm_u64(m_off), "ldn_a");
                if (inst.is_load) {
                    const IRValue mv = emitGuestLoad(ety_t, ma, inst.pc, 1);
                    const IRValue cv = loadVec(vreg, vty_t);
                    storeVec(vreg, builder.CreateInsertElement(vty_t, cv, mv, lane, "ldn_nv"), !inst.vec_q);
                } else {
                    const IRValue cv = loadVec(vreg, vty_t);
                    emitGuestStore(builder.CreateExtractElement(vty_t, ety_t, cv, lane, "stn_e"), ma, inst.pc, 1);
                }
            }
        }
    }
    if (inst.is_post_index) {
        const IRValue wb = (inst.rm == 31U)
            ? builder.binop("add", IRType::Int64, addr_val, IRValue::imm_u64(nregs * reg_bytes), "ldst_wb")
            : builder.binop("add", IRType::Int64, addr_val, loadGpr(inst.rm, true), "ldst_wb");
        storeGprOrSp(inst.rn, wb, true);
    }
    return true;
}

} // namespace mali_bionic
