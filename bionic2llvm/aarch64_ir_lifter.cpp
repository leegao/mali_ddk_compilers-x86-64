#include "aarch64_ir_lifter.h"

#include "aarch64_mc_decoder.h"
#include "passes.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

namespace mali_bionic {

AArch64ToLLVMIRLiftingPass::AArch64ToLLVMIRLiftingPass(const ELF64LoaderAndCallGraphPass &ld,
                                                       const LifterConfig &config,
                                                       const std::map<std::string, size_t> &plt_idx,
                                                       bool inst_calls)
        : loader(ld), cfg(config), plt_index_map(plt_idx),
          func_set(ld.closure_funcs.begin(), ld.closure_funcs.end()), instrument_calls(inst_calls) {
        stats.total_functions = static_cast<int>(ld.closure_funcs.size());
    }

std::string AArch64ToLLVMIRLiftingPass::escapeIrString(const std::string &str) {
        std::ostringstream oss;
        for (unsigned char c : str) {
            if (c >= 32 && c < 127 && c != '"' && c != '\\') oss << static_cast<char>(c);
            else {
                char b[8];
                std::snprintf(b, sizeof(b), "\\%02X", static_cast<unsigned>(c));
                oss << b;
            }
        }
        return oss.str();
    }

std::string AArch64ToLLVMIRLiftingPass::hex8(uint64_t v) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%08" PRIx64, v);
        return buf;
    }

AArch64ToLLVMIRLiftingPass::IRType AArch64ToLLVMIRLiftingPass::intType(bool is64) { return is64 ? IRType::Int64 : IRType::Int32; }
std::string AArch64ToLLVMIRLiftingPass::intTyStr(bool is64) { return is64 ? "i64" : "i32"; }

AArch64ToLLVMIRLiftingPass::IRType AArch64ToLLVMIRLiftingPass::intTypeForBytes(unsigned bytes) {
        switch (bytes) {
            case 1: return IRType::Int8;
            case 2: return IRType::Int16;
            case 4: return IRType::Int32;
            case 8: return IRType::Int64;
            case 16: return IRType::Int128;
            default: return IRType::Int64;
        }
    }

AArch64ToLLVMIRLiftingPass::IRType AArch64ToLLVMIRLiftingPass::vecIntTypeFor(unsigned lanes, unsigned esz_bits) {
        if (esz_bits == 8) {
            if (lanes == 2) return IRType::Vec2xI8;
            if (lanes == 4) return IRType::Vec4xI8;
            return (lanes == 8) ? IRType::Vec8xI8 : IRType::Vec16xI8;
        }
        if (esz_bits == 16) {
            if (lanes == 2) return IRType::Vec2xI16;
            return (lanes == 4) ? IRType::Vec4xI16 : IRType::Vec8xI16;
        }
        if (esz_bits == 32) return (lanes == 2) ? IRType::Vec2xI32 : IRType::Vec4xI32;
        return IRType::Vec2xI64;
    }

AArch64ToLLVMIRLiftingPass::IRType AArch64ToLLVMIRLiftingPass::vecFloatTypeFor(unsigned lanes, bool fp64) {
        if (fp64) return IRType::Vec2xF64;
        return (lanes == 2) ? IRType::Vec2xF32 : IRType::Vec4xF32;
    }

AArch64ToLLVMIRLiftingPass::IRType AArch64ToLLVMIRLiftingPass::vecBoolTypeFor(unsigned lanes) {
        if (lanes == 16) return IRType::Vec16xI1;
        if (lanes == 8) return IRType::Vec8xI1;
        if (lanes == 4) return IRType::Vec4xI1;
        return IRType::Vec2xI1;
    }

AArch64ToLLVMIRLiftingPass::IRValue AArch64ToLLVMIRLiftingPass::splatIntVec(IRType vt, unsigned lanes, unsigned bits, int64_t val) {
        std::ostringstream ss;
        ss << "<";
        for (unsigned i = 0; i < lanes; ++i) {
            if (i > 0) ss << ", ";
            ss << "i" << bits << " " << val;
        }
        ss << ">";
        return IRValue{vt, ss.str(), true, 0, nullptr};
    }

AArch64ToLLVMIRLiftingPass::IRValue AArch64ToLLVMIRLiftingPass::splatUIntVec(IRType vt, unsigned lanes, unsigned bits, uint64_t val) {
        std::ostringstream ss;
        ss << "<";
        for (unsigned i = 0; i < lanes; ++i) {
            if (i > 0) ss << ", ";
            ss << "i" << bits << " " << val;
        }
        ss << ">";
        return IRValue{vt, ss.str(), true, 0, nullptr};
    }

bool AArch64ToLLVMIRLiftingPass::isFullVecType(IRType t) {
        return t == IRType::Int128 || t == IRType::Vec16xI8 || t == IRType::Vec8xI16 ||
               t == IRType::Vec4xI32 || t == IRType::Vec2xI64 || t == IRType::Vec4xF32 ||
               t == IRType::Vec2xF64;
    }

AArch64ToLLVMIRLiftingPass::IRValue AArch64ToLLVMIRLiftingPass::loadGpr(unsigned r, bool is64) {
        if (r == 31) return IRValue::imm(intType(is64), 0);
        IRValue t = B->CreateLoad(IRType::Int64, reg_x_alloca[r], 8, IROpTag::CpuRegRead, "x", {}, 0, static_cast<int>(r));
        if (!is64) return B->cast("trunc", t, IRType::Int32, "w");
        return t;
    }

AArch64ToLLVMIRLiftingPass::IRValue AArch64ToLLVMIRLiftingPass::loadGprOrSp(unsigned r, bool is64) {
        const IRValue &ptr = (r == 31) ? reg_sp_alloca : reg_x_alloca[r];
        IRValue t = B->CreateLoad(IRType::Int64, ptr, 8, IROpTag::CpuRegRead, "xsp", {}, 0, static_cast<int>(r));
        if (!is64) return B->cast("trunc", t, IRType::Int32, "wsp");
        return t;
    }

void AArch64ToLLVMIRLiftingPass::storeGpr(unsigned r, const IRValue &val, bool is64) {
        if (r == 31) return;
        IRValue v64 = is64 ? val : B->cast("zext", val, IRType::Int64, "zext");
        B->CreateStore(v64, reg_x_alloca[r], 8, IROpTag::CpuRegWrite, {}, 0, static_cast<int>(r));
    }

void AArch64ToLLVMIRLiftingPass::storeGprOrSp(unsigned r, const IRValue &val, bool is64) {
        IRValue v64 = is64 ? val : B->cast("zext", val, IRType::Int64, "zext_sp");
        const IRValue &ptr = (r == 31) ? reg_sp_alloca : reg_x_alloca[r];
        B->CreateStore(v64, ptr, 8, IROpTag::CpuRegWrite, {}, 0, static_cast<int>(r));
    }

AArch64ToLLVMIRLiftingPass::IRValue AArch64ToLLVMIRLiftingPass::loadVec(unsigned vr, IRType ty) {
        return B->CreateLoad(ty, reg_v_alloca[vr], 16, IROpTag::CpuRegRead, "vld", {}, 0, 64 + static_cast<int>(vr));
    }

void AArch64ToLLVMIRLiftingPass::storeVec(unsigned vr, const IRValue &val, bool zero_full) {
        if (zero_full && !isFullVecType(val.type)) {
            B->CreateStore(IRValue::imm(IRType::Int128, 0), reg_v_alloca[vr], 16, IROpTag::RawIR);
        }
        B->CreateStore(val, reg_v_alloca[vr], 16, IROpTag::CpuRegWrite, {}, 0, 64 + static_cast<int>(vr));
    }

AArch64ToLLVMIRLiftingPass::IRValue AArch64ToLLVMIRLiftingPass::emitGuestLoad(IRType ty, const IRValue &addr_i64, uint64_t pc, unsigned align) {
        IRValue ptr = B->CreateIntToPtr(addr_i64, "mptr");
        return B->CreateLoad(ty, ptr, align, IROpTag::GuestMemLoad, "gld", addr_i64, pc);
    }

void AArch64ToLLVMIRLiftingPass::emitGuestStore(const IRValue &val, const IRValue &addr_i64, uint64_t pc, unsigned align) {
        IRValue ptr = B->CreateIntToPtr(addr_i64, "mptr");
        B->CreateStore(val, ptr, align, IROpTag::GuestMemStore, addr_i64, pc);
    }

void AArch64ToLLVMIRLiftingPass::emitFlagsLogic(const IRValue &res, bool is64) {
        IRType t = intType(is64);
        IRValue n_cmp = B->icmp("slt", t, res, IRValue::imm(t, 0), "fl_n");
        B->CreateStore(n_cmp, flag_n_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
        IRValue z_cmp = B->icmp("eq", t, res, IRValue::imm(t, 0), "fl_z");
        B->CreateStore(z_cmp, flag_z_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
        B->CreateStore(IRValue::imm(IRType::Int1, 0), flag_c_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
        B->CreateStore(IRValue::imm(IRType::Int1, 0), flag_v_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
    }

void AArch64ToLLVMIRLiftingPass::emitFlagsAdd(const IRValue &a, const IRValue &b, const IRValue &cin, const IRValue &res, bool is64) {
        IRType ty = intType(is64);
        IRType ext_ty = is64 ? IRType::Int128 : IRType::Int64;
        unsigned shift = is64 ? 63 : 31;

        IRValue n_cmp = B->icmp("slt", ty, res, IRValue::imm(ty, 0), "fl_n");
        B->CreateStore(n_cmp, flag_n_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);

        IRValue z_cmp = B->icmp("eq", ty, res, IRValue::imm(ty, 0), "fl_z");
        B->CreateStore(z_cmp, flag_z_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);

        IRValue ea = B->cast("zext", a, ext_ty, "ea");
        IRValue eb = B->cast("zext", b, ext_ty, "eb");
        IRValue ec = B->cast("zext", cin, ext_ty, "ec");
        IRValue s1 = B->binop("add", ext_ty, ea, eb, "s1");
        IRValue s2 = B->binop("add", ext_ty, s1, ec, "s2");
        IRValue csh = B->binop("lshr", ext_ty, s2, IRValue::imm(ext_ty, shift + 1), "csh");
        IRValue c_cmp = B->icmp("ne", ext_ty, csh, IRValue::imm(ext_ty, 0), "fl_c");
        B->CreateStore(c_cmp, flag_c_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);

        IRValue all1 = IRValue::imm(ty, ~0ULL);
        IRValue axb = B->binop("xor", ty, a, b, "axb");
        IRValue naxb = B->binop("xor", ty, axb, all1, "naxb");
        IRValue axr = B->binop("xor", ty, a, res, "axr");
        IRValue vand = B->binop("and", ty, naxb, axr, "vand");
        IRValue v_cmp = B->icmp("slt", ty, vand, IRValue::imm(ty, 0), "fl_v");
        B->CreateStore(v_cmp, flag_v_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
    }

AArch64ToLLVMIRLiftingPass::IRValue AArch64ToLLVMIRLiftingPass::evalCond(unsigned cond) {
        unsigned c_hi = cond >> 1;
        IRValue res;
        if (c_hi == 0) res = B->CreateLoad(IRType::Int1, flag_z_alloca, 1, IROpTag::CpuRegRead, "cond", {}, 0, 32);
        else if (c_hi == 1) res = B->CreateLoad(IRType::Int1, flag_c_alloca, 1, IROpTag::CpuRegRead, "cond", {}, 0, 32);
        else if (c_hi == 2) res = B->CreateLoad(IRType::Int1, flag_n_alloca, 1, IROpTag::CpuRegRead, "cond", {}, 0, 32);
        else if (c_hi == 3) res = B->CreateLoad(IRType::Int1, flag_v_alloca, 1, IROpTag::CpuRegRead, "cond", {}, 0, 32);
        else if (c_hi == 4) {
            IRValue fc = B->CreateLoad(IRType::Int1, flag_c_alloca, 1, IROpTag::CpuRegRead, "fc", {}, 0, 32);
            IRValue fz = B->CreateLoad(IRType::Int1, flag_z_alloca, 1, IROpTag::CpuRegRead, "fz", {}, 0, 32);
            IRValue nz = B->binop("xor", IRType::Int1, fz, IRValue::imm(IRType::Int1, 1), "nz");
            res = B->binop("and", IRType::Int1, fc, nz, "cond");
        } else if (c_hi == 5) {
            IRValue fn = B->CreateLoad(IRType::Int1, flag_n_alloca, 1, IROpTag::CpuRegRead, "fn", {}, 0, 32);
            IRValue fv = B->CreateLoad(IRType::Int1, flag_v_alloca, 1, IROpTag::CpuRegRead, "fv", {}, 0, 32);
            res = B->icmp("eq", IRType::Int1, fn, fv, "cond");
        } else if (c_hi == 6) {
            IRValue fn = B->CreateLoad(IRType::Int1, flag_n_alloca, 1, IROpTag::CpuRegRead, "fn", {}, 0, 32);
            IRValue fv = B->CreateLoad(IRType::Int1, flag_v_alloca, 1, IROpTag::CpuRegRead, "fv", {}, 0, 32);
            IRValue fz = B->CreateLoad(IRType::Int1, flag_z_alloca, 1, IROpTag::CpuRegRead, "fz", {}, 0, 32);
            IRValue nv = B->icmp("eq", IRType::Int1, fn, fv, "nv");
            IRValue nz = B->binop("xor", IRType::Int1, fz, IRValue::imm(IRType::Int1, 1), "nz");
            res = B->binop("and", IRType::Int1, nv, nz, "cond");
        } else {
            return IRValue::imm(IRType::Int1, 1);
        }
        if ((cond & 1) && cond != 0xF) {
            return B->binop("xor", IRType::Int1, res, IRValue::imm(IRType::Int1, 1), "cinv");
        }
        return res;
    }

AArch64ToLLVMIRLiftingPass::IRValue AArch64ToLLVMIRLiftingPass::emitExtendReg(unsigned rm, unsigned option, unsigned shift) {
        IRValue raw = loadGpr(rm, true);
        unsigned opt = option & 7;
        IRValue ext = raw;
        if (opt != 3 && opt != 7) {
            unsigned bits = ((opt & 3) == 0) ? 8 : (((opt & 3) == 1) ? 16 : 32);
            IRType sub_t = intTypeForBytes(bits / 8);
            IRValue tr = B->cast("trunc", raw, sub_t, "tr");
            ext = B->cast((opt & 4) ? "sext" : "zext", tr, IRType::Int64, "ext");
        }
        if (shift > 0) {
            return B->binop("shl", IRType::Int64, ext, IRValue::imm(IRType::Int64, shift), "sh");
        }
        return ext;
    }

AArch64ToLLVMIRLiftingPass::IRValue AArch64ToLLVMIRLiftingPass::emitShiftReg(const IRValue &val, unsigned shift_type, unsigned amount, bool is64) {
        if (amount == 0) return val;
        IRType ty = intType(is64);
        unsigned st = shift_type & 3;
        IRValue amt = IRValue::imm(ty, amount);
        if (st == 0) return B->binop("shl", ty, val, amt, "sh");
        if (st == 1) return B->binop("lshr", ty, val, amt, "sh");
        if (st == 2) return B->binop("ashr", ty, val, amt, "sh");
        return B->CreateCall(ty, "llvm.fshr." + intTyStr(is64), {val, val, amt}, "sh", IROpTag::RawIR);
    }

void AArch64ToLLVMIRLiftingPass::emitBionicPltCall(const std::string &sym) {
        IRValue cpu = IRValue::cpu_ptr();
        for (unsigned r = 0; r <= 8; ++r) {
            IRValue rv = loadGpr(r, true);
            IRValue rp = B->CreateGEP_i8(cpu, static_cast<int64_t>(r * 8), "plt_in");
            B->CreateStore(rv, rp, 8);
        }
        {
            IRValue lr_v = loadGpr(30, true);
            IRValue lr_p = B->CreateGEP_i8(cpu, 240, "plt_lr");
            B->CreateStore(lr_v, lr_p, 8);
            IRValue sp_v = B->CreateLoad(IRType::Int64, reg_sp_alloca, 8, IROpTag::CpuRegRead, "plt_spv", {}, 0, 31);
            IRValue sp_p = B->CreateGEP_i8(cpu, 248, "plt_spp");
            B->CreateStore(sp_v, sp_p, 8);
        }
        if (cur_uses_vec) {
            for (unsigned r = 0; r < 8; ++r) {
                IRValue vv = B->CreateLoad(IRType::Int128, reg_v_alloca[r], 16, IROpTag::CpuRegRead, "plt_vin", {}, 0, 64 + static_cast<int>(r));
                IRValue pv = B->CreateGEP_i8(cpu, static_cast<int64_t>(272 + r * 16), "plt_vptr");
                B->CreateStore(vv, pv, 16);
            }
        }
        auto it = plt_index_map.find(sym);
        if (!isHotInlinePltSym(sym) && it != plt_index_map.end()) {
            IRValue slot_p = B->CreateGEP_ptr(IRValue::global_sym(cfg.plt_table_name), IRValue::imm_u64(it->second), "plt_slot");
            IRValue fn_p = B->CreateLoad(IRType::Pointer, slot_p, 8, IROpTag::RawIR, "plt_fn");
            B->CreateVoidCallPtr(fn_p, {cpu}, IROpTag::IndirectCall);
        } else {
            B->CreateVoidCall("llvm.mali.bionic.plt64." + sym, {cpu}, IROpTag::IndirectCall);
        }
        if (cur_uses_vec) {
            IRValue pv0 = B->CreateGEP_i8(cpu, 272, "plt_vout");
            IRValue vv0 = B->CreateLoad(IRType::Int128, pv0, 16, IROpTag::RawIR, "plt_vres");
            B->CreateStore(vv0, reg_v_alloca[0], 16, IROpTag::CpuRegWrite, {}, 0, 64);
        }
        for (unsigned r = 0; r < 2; ++r) {
            IRValue ro_p = B->CreateGEP_i8(cpu, static_cast<int64_t>(r * 8), "plt_out");
            IRValue ro_v = B->CreateLoad(IRType::Int64, ro_p, 8, IROpTag::RawIR, "plt_res");
            storeGpr(r, ro_v, true);
        }
    }

void AArch64ToLLVMIRLiftingPass::emitCallToTarget(uint64_t target_rva, uint64_t pc) {
        if (loader.closure_plts.count(target_rva)) {
            emitBionicPltCall(loader.closure_plts.at(target_rva));
        } else if (func_set.count(target_rva) || (cfg.is_jit_module && cfg.aot_known_funcs.count(target_rva))) {
            called_guest_fns.insert(target_rva);
            B->CreateDirectCall(cfg.prefix + "_sub_" + hex8(target_rva), pc, target_rva);
        } else {
            uint64_t fst = loader.findFuncStart(target_rva);
            if (fst != 0 && fst == target_rva &&
                (func_set.count(fst) || (cfg.is_jit_module && cfg.aot_known_funcs.count(fst)))) {
                called_guest_fns.insert(fst);
                B->CreateDirectCall(cfg.prefix + "_sub_" + hex8(fst), pc, fst);
            } else if (!cfg.is_libcpp) {
                B->CreateVoidCall("mali_jit_dispatch",
                                  {IRValue::cpu_ptr(), IRValue::imm_u64(cfg.image_base + target_rva)},
                                  IROpTag::IndirectCall);
            } else {
                B->CreateVoidCall(cfg.prefix + "_indirect_dispatch",
                                  {IRValue::cpu_ptr(), IRValue::imm_u64(cfg.image_base + target_rva)},
                                  IROpTag::IndirectCall);
            }
        }
    }

bool AArch64ToLLVMIRLiftingPass::insnWritesGpr(uint32_t w, unsigned reg) {
    if (reg >= 31U) return false;
    return AArch64MCDecoder::instance().decode(0, w).writesGpr(reg);
}

    // Pass 2: CFGRecoveryAndPicJumpTablePass helper (supports both inline and loop-hoisted PIC jump tables)
std::vector<uint64_t> AArch64ToLLVMIRLiftingPass::detectPicJumpTable(
        uint64_t faddr, uint64_t end_addr, uint64_t pc,
        const std::vector<uint64_t> &sorted_leaders,
        const std::map<uint64_t, std::vector<uint64_t>> &preds) {
        std::vector<uint64_t> targets;
        if (pc < faddr + 20) return targets;

        const auto &mc_dec = AArch64MCDecoder::instance();
        const auto d_br = mc_dec.decode(pc, readU32(loader.elf, pc));
        if (d_br.kind != AArch64OpcodeKind::IndirectBranch) return targets;
        const unsigned br_reg = d_br.operandRegIndex(0);

        DecodedAArch64Insn d_ldrb{};
        DecodedAArch64Insn d_adr{};
        uint64_t ldrb_pc = 0, adr_pc = 0;
        uint32_t elem_sz = 0;
        for (uint64_t back = 4; back <= 128 && pc >= faddr + back; back += 4) {
            const uint64_t cur_pc = pc - back;
            const auto d_cur = mc_dec.decode(cur_pc, readU32(loader.elf, cur_pc));
            if (!d_ldrb.valid && d_cur.kind == AArch64OpcodeKind::LoadRegOffset &&
                (d_cur.mem_access_bytes == 1U || d_cur.mem_access_bytes == 2U || d_cur.mem_access_bytes == 4U)) {
                d_ldrb = d_cur;
                ldrb_pc = cur_pc;
                elem_sz = d_cur.mem_access_bytes;
            } else if (!d_adr.valid && d_cur.kind == AArch64OpcodeKind::Adr && d_cur.operandRegIndex(0) == br_reg) {
                d_adr = d_cur;
                adr_pc = cur_pc;
            }
        }
        if (!d_ldrb.valid || !d_adr.valid || elem_sz == 0) return targets;

        const uint32_t w_adr = d_adr.raw_word;
        (void)w_adr;
        const unsigned tbl_reg = d_ldrb.operandRegIndex(1);
        const unsigned idx_reg = d_ldrb.operandRegIndex(2);

        auto blockStartFor = [&](uint64_t addr) -> uint64_t {
            auto it = std::upper_bound(sorted_leaders.begin(), sorted_leaders.end(), addr);
            if (it == sorted_leaders.begin()) return faddr;
            return *(--it);
        };
        auto blockEndFor = [&](uint64_t bstart) -> uint64_t {
            auto it = std::upper_bound(sorted_leaders.begin(), sorted_leaders.end(), bstart);
            return (it == sorted_leaders.end()) ? end_addr : *it;
        };

        struct BaseSearchState {
            uint64_t blk_start;
            uint64_t scan_pc;
            unsigned cur_reg;
            uint32_t w_add;
        };
        uint64_t tbl_addr = 0;
        bool found_tbl = false;
        if (ldrb_pc > faddr) {
            std::vector<BaseSearchState> queue;
            std::set<std::tuple<uint64_t, unsigned, uint32_t>> visited;
            uint64_t start_blk = blockStartFor(ldrb_pc);
            queue.push_back({start_blk, ldrb_pc - 4, tbl_reg, 0});
            visited.insert({start_blk, tbl_reg, 0});

            for (size_t qi = 0; qi < queue.size() && qi < 2048; ++qi) {
                BaseSearchState st = queue[qi];
                bool clobbered = false;
                for (int64_t p = static_cast<int64_t>(st.scan_pc); p >= static_cast<int64_t>(st.blk_start); p -= 4) {
                    uint64_t up = static_cast<uint64_t>(p);
                    const uint32_t w = readU32(loader.elf, up);
                    const auto d_up = mc_dec.decode(up, w);
                    if (st.w_add == 0 && d_up.kind == AArch64OpcodeKind::AddSubImm &&
                        d_up.is_64bit && !d_up.is_sub && !d_up.sets_flags && d_up.operandRegIndex(0) == st.cur_reg) {
                        st.w_add = w;
                        st.cur_reg = d_up.operandRegIndex(1);
                        continue;
                    }
                    if (d_up.kind == AArch64OpcodeKind::Adrp && d_up.operandRegIndex(0) == st.cur_reg) {
                        const uint64_t page = d_up.adrpTargetRva();
                        uint64_t off12 = 0;
                        if (st.w_add != 0) {
                            off12 = mc_dec.decode(0, st.w_add).addSubImmValue();
                        }
                        tbl_addr = page + off12;
                        found_tbl = true;
                        break;
                    }
                    if (st.w_add == 0 && (w & 0x9F00001FU) == (0x10000000U | st.cur_reg)) {
                        int64_t imm21 = sext64(((w >> 5) & 0x7FFFFU) << 2 | ((w >> 29) & 3U), 21);
                        tbl_addr = static_cast<uint64_t>(static_cast<int64_t>(up) + imm21);
                        found_tbl = true;
                        break;
                    }
                    if (insnWritesGpr(w, st.cur_reg)) {
                        clobbered = true;
                        break;
                    }
                }
                if (found_tbl) break;
                if (!clobbered) {
                    auto pit = preds.find(st.blk_start);
                    if (pit != preds.end()) {
                        for (uint64_t pblk : pit->second) {
                            uint64_t pend = blockEndFor(pblk);
                            if (pend <= pblk) continue;
                            auto key = std::make_tuple(pblk, st.cur_reg, st.w_add);
                            if (visited.insert(key).second) {
                                queue.push_back({pblk, pend - 4, st.cur_reg, st.w_add});
                            }
                        }
                    }
                }
            }
        }
        if (!found_tbl && ldrb_pc > faddr) {
            // Linear intra-function fallback for loop-hoisted table base registers
            // whose predecessor chain crosses an earlier switch block.
            uint32_t lin_add = 0;
            unsigned lin_reg = tbl_reg;
            for (int64_t p = static_cast<int64_t>(ldrb_pc) - 4; p >= static_cast<int64_t>(faddr); p -= 4) {
                uint64_t up = static_cast<uint64_t>(p);
                uint32_t w = readU32(loader.elf, up);
                if (lin_add == 0 && (w & 0xFF80001FU) == (0x91000000U | lin_reg)) {
                    lin_add = w;
                    lin_reg = (w >> 5) & 0x1FU;
                    continue;
                }
                if ((w & 0x9F00001FU) == (0x90000000U | lin_reg)) {
                    int64_t imm21 = sext64(((w >> 5) & 0x7FFFFU) << 2 | ((w >> 29) & 3U), 21);
                    uint64_t page = (up & ~0xFFFULL) + static_cast<uint64_t>(imm21 << 12);
                    uint64_t off12 = 0;
                    if (lin_add != 0) {
                        off12 = (lin_add >> 10) & 0xFFFULL;
                        if (((lin_add >> 22) & 1U) != 0U) off12 <<= 12;
                    }
                    tbl_addr = page + off12;
                    found_tbl = true;
                    break;
                }
                if (lin_add == 0 && (w & 0x9F00001FU) == (0x10000000U | lin_reg)) {
                    int64_t imm21 = sext64(((w >> 5) & 0x7FFFFU) << 2 | ((w >> 29) & 3U), 21);
                    tbl_addr = static_cast<uint64_t>(static_cast<int64_t>(up) + imm21);
                    found_tbl = true;
                    break;
                }
            }
        }
        if (!found_tbl) return targets;

        int max_idx = -1;
        unsigned cur_idx_reg = idx_reg;
        for (int64_t p = static_cast<int64_t>(ldrb_pc) - 4; p >= static_cast<int64_t>(faddr) && p >= static_cast<int64_t>(ldrb_pc) - 128; p -= 4) {
            uint32_t w = readU32(loader.elf, static_cast<uint64_t>(p));
            if ((w & 0x7F80001FU) == 0x7100001FU && (((w >> 5) & 31U) == cur_idx_reg)) {
                max_idx = static_cast<int>((w >> 10) & 0xFFFU);
                break;
            }
            // Match AND W_idx/X_idx, src, #mask (logic immediate with immr == 0 and imms < 8)
            if ((w & 0xFFC0001FU) == (0x12000000U | cur_idx_reg) || (w & 0xFFC0001FU) == (0x92400000U | cur_idx_reg)) {
                unsigned immr = (w >> 16) & 0x3FU;
                unsigned imms = (w >> 10) & 0x3FU;
                if (immr == 0 && imms < 8) {
                    max_idx = (1 << (imms + 1)) - 1;
                    break;
                }
            }
            // Follow register copy MOV Wd/Xd, Wm/Xm (ORR Wd/Xd, WZR/XZR, Wm/Xm) or ADD Wd/Xd, Wn/Xn, #0
            if ((w & 0x7FE0FFE0U) == 0x2A0003E0U && (w & 31U) == cur_idx_reg) {
                cur_idx_reg = (w >> 16) & 31U;
                continue;
            }
            if ((w & 0x7FFFFC1FU) == (0x11000000U | cur_idx_reg)) {
                cur_idx_reg = (w >> 5) & 31U;
                continue;
            }
            // Stop scanning if cur_idx_reg is overwritten by an unrelated instruction so we
            // never match an earlier stale CMP on the same register (e.g., SPIR2LIR::on_Variable).
            if (insnWritesGpr(w, cur_idx_reg)) {
                break;
            }
        }
        int64_t adr_imm = sext64(((w_adr >> 5) & 0x7FFFFU) << 2 | ((w_adr >> 29) & 3U), 21);
        uint64_t base_addr = static_cast<uint64_t>(static_cast<int64_t>(adr_pc) + adr_imm);
        if (max_idx < 0) {
            // Bounds check was in an earlier BB or implicit via enum/struct field:
            // scan consecutive valid in-function entries in the .rodata jump table.
            int scanned = -1;
            int trailing_end = 0;
            for (int idx = 0; idx < 1024; ++idx) {
                uint64_t eoff = tbl_addr + static_cast<uint64_t>(idx) * elem_sz;
                if (eoff + elem_sz > loader.elf.size()) break;
                int64_t sval = 0;
                if (elem_sz == 1) sval = static_cast<int64_t>(loader.elf[eoff]);
                else if (elem_sz == 2) sval = static_cast<int64_t>(static_cast<uint16_t>(loader.elf[eoff]) | (static_cast<uint16_t>(loader.elf[eoff + 1]) << 8));
                else {
                    uint32_t v = readU32(loader.elf, eoff);
                    sval = d_ldrb.is_signed_load ? static_cast<int64_t>(static_cast<int32_t>(v)) : static_cast<int64_t>(v);
                }
                uint64_t t_rva = static_cast<uint64_t>(static_cast<int64_t>(base_addr) + (sval << 2));
                if (t_rva < faddr || t_rva > end_addr || (t_rva & 3ULL) != 0) break;
                if (t_rva == end_addr) {
                    if (++trailing_end > 64) break;
                    continue;
                }
                trailing_end = 0;
                scanned = idx;
            }
            max_idx = scanned;
        }
        if (max_idx < 0 || max_idx > 4096) return targets;

        for (int idx = 0; idx <= max_idx; ++idx) {
            uint64_t eoff = tbl_addr + static_cast<uint64_t>(idx) * elem_sz;
            if (eoff + elem_sz > loader.elf.size()) break;
            int64_t sval = 0;
            if (elem_sz == 1) {
                sval = static_cast<int64_t>(loader.elf[eoff]);
            } else if (elem_sz == 2) {
                uint16_t h = static_cast<uint16_t>(loader.elf[eoff]) | (static_cast<uint16_t>(loader.elf[eoff + 1]) << 8);
                sval = static_cast<int64_t>(h);
            } else {
                uint32_t v = readU32(loader.elf, eoff);
                sval = d_ldrb.is_signed_load
                     ? static_cast<int64_t>(static_cast<int32_t>(v))
                     : static_cast<int64_t>(v);
            }
            uint64_t t_rva = static_cast<uint64_t>(static_cast<int64_t>(base_addr) + (sval << 2));
            if (t_rva >= faddr && t_rva < end_addr) targets.push_back(t_rva);
        }
        return targets;
    }


std::vector<AArch64ToLLVMIRLiftingPass::JtVerifyFinding> AArch64ToLLVMIRLiftingPass::verifyJumpTablesInFunction(uint64_t faddr) {
        std::vector<JtVerifyFinding> findings;
        uint64_t fsize = loader.getFuncExtent(faddr);
        if (fsize == 0) fsize = 4;
        uint64_t end_addr = faddr + fsize;
        std::set<uint64_t> leaders = {faddr};
        std::vector<uint64_t> br_pcs;
        for (uint64_t pc = faddr; pc < end_addr; pc += 4) {
            uint32_t insn = readU32(loader.elf, pc);
            unsigned top6 = (insn >> 26) & 0x3F;
            if (top6 == 0x05) {
                uint64_t tgt = static_cast<uint64_t>(static_cast<int64_t>(pc) + (sext64(insn & 0x3FFFFFFU, 26) << 2));
                if (tgt >= faddr && tgt < end_addr) leaders.insert(tgt);
                if (pc + 4 < end_addr) leaders.insert(pc + 4);
            } else if (((insn >> 24) & 0xFF) == 0x54 || ((insn >> 25) & 0x3F) == 0x1A) {
                uint64_t tgt = static_cast<uint64_t>(static_cast<int64_t>(pc) + (sext64((insn >> 5) & 0x7FFFFU, 19) << 2));
                if (tgt >= faddr && tgt < end_addr) leaders.insert(tgt);
                if (pc + 4 < end_addr) leaders.insert(pc + 4);
            } else if (((insn >> 25) & 0x3F) == 0x1B) {
                uint64_t tgt = static_cast<uint64_t>(static_cast<int64_t>(pc) + (sext64((insn >> 5) & 0x3FFFU, 14) << 2));
                if (tgt >= faddr && tgt < end_addr) leaders.insert(tgt);
                if (pc + 4 < end_addr) leaders.insert(pc + 4);
            } else if ((insn & 0xFE000000U) == 0xD6000000U) {
                unsigned opc = (insn >> 21) & 0xF;
                if (opc == 0 || opc == 2 || opc == 4) {
                    if (opc == 0) br_pcs.push_back(pc);
                    if (pc + 4 < end_addr) leaders.insert(pc + 4);
                }
            }
        }
        if (br_pcs.empty()) return findings;
        std::vector<uint64_t> cfg_leaders(leaders.begin(), leaders.end());
        std::map<uint64_t, std::vector<uint64_t>> preds;
        for (size_t i = 0; i < cfg_leaders.size(); ++i) {
            uint64_t bstart = cfg_leaders[i];
            uint64_t bend = (i + 1 < cfg_leaders.size()) ? cfg_leaders[i + 1] : end_addr;
            if (bend <= bstart) continue;
            uint64_t last_pc = bend - 4;
            uint32_t insn = readU32(loader.elf, last_pc);
            unsigned top6 = (insn >> 26) & 0x3F;
            bool falls_through = true;
            if (top6 == 0x05) {
                uint64_t tgt = static_cast<uint64_t>(static_cast<int64_t>(last_pc) + (sext64(insn & 0x3FFFFFFU, 26) << 2));
                if (tgt >= faddr && tgt < end_addr) preds[tgt].push_back(bstart);
                falls_through = false;
            } else if (((insn >> 24) & 0xFF) == 0x54 || ((insn >> 25) & 0x3F) == 0x1A) {
                uint64_t tgt = static_cast<uint64_t>(static_cast<int64_t>(last_pc) + (sext64((insn >> 5) & 0x7FFFFU, 19) << 2));
                if (tgt >= faddr && tgt < end_addr) preds[tgt].push_back(bstart);
            } else if (((insn >> 25) & 0x3F) == 0x1B) {
                uint64_t tgt = static_cast<uint64_t>(static_cast<int64_t>(last_pc) + (sext64((insn >> 5) & 0x3FFFU, 14) << 2));
                if (tgt >= faddr && tgt < end_addr) preds[tgt].push_back(bstart);
            } else if ((insn & 0xFE000000U) == 0xD6000000U) {
                unsigned opc = (insn >> 21) & 0xF;
                if (opc == 0 || opc == 4) falls_through = false;
            }
            if (falls_through && bend < end_addr) preds[bend].push_back(bstart);
        }
        for (uint64_t pc : br_pcs) {
            JtVerifyFinding f;
            f.fn_rva = faddr;
            f.br_rva = pc;
            auto jt = detectPicJumpTable(faddr, end_addr, pc, cfg_leaders, preds);
            if (!jt.empty()) {
                f.resolved = true;
                f.looks_like_pic_jt = true;
                f.target_count = jt.size();
            } else {
                // Check if nearby instructions contain both ADR <br_reg> and LDRB/LDRH/LDRSW (indicating a PIC JT whose base resolution failed).
                unsigned br_reg = (readU32(loader.elf, pc) >> 5) & 0x1FU;
                bool saw_ldr = false, saw_adr = false;
                for (uint64_t back = 4; back <= 128 && pc >= faddr + back; back += 4) {
                    uint32_t w = readU32(loader.elf, pc - back);
                    if ((w & 0xFFE00C00U) == 0x38600800U || (w & 0xFFE00C00U) == 0x78600800U ||
                        (w & 0xFFE00C00U) == 0xB8600800U || (w & 0xFFE00C00U) == 0xB8A00800U) saw_ldr = true;
                    if ((w & 0x9F00001FU) == (0x10000000U | br_reg)) saw_adr = true;
                }
                f.looks_like_pic_jt = (saw_ldr && saw_adr);
            }
            findings.push_back(f);
        }
        return findings;
    }

    // Inline 2-instruction AArch64 Cortex-A53 Erratum 843419 linker veneers:
    //   pc:     B target
    //   target: <single non-PC-rel load/store insn>
    //   target+4: B (pc + 4)
    // Without inlining, B target is treated as an out-of-function tail call that
    // loses SIMD/V-register state (e.g., D0 in SmallPtrSet init on mtk_r49p1-dash).
uint32_t AArch64ToLLVMIRLiftingPass::readInsnResolveVeneer(uint64_t pc) const {
    const uint32_t insn = readU32(loader.elf, pc);
    const auto &mc_dec = AArch64MCDecoder::instance();
    const auto d = mc_dec.decode(pc, insn);
    if (d.kind == AArch64OpcodeKind::BranchUncond && d.has_branch_target) {
        const uint64_t tgt = d.branch_target;
        if (tgt != pc && tgt + 8 <= loader.elf.size()) {
            const auto d1 = mc_dec.decode(tgt + 4, readU32(loader.elf, tgt + 4));
            if (d1.kind == AArch64OpcodeKind::BranchUncond && d1.has_branch_target && d1.branch_target == pc + 4) {
                const uint32_t v0 = readU32(loader.elf, tgt);
                const auto d0 = mc_dec.decode(tgt, v0);
                if (d0.valid &&
                    d0.kind != AArch64OpcodeKind::Adr &&
                    d0.kind != AArch64OpcodeKind::Adrp &&
                    d0.kind != AArch64OpcodeKind::LoadLiteral &&
                    d0.kind != AArch64OpcodeKind::BranchUncond &&
                    d0.kind != AArch64OpcodeKind::BranchLink) {
                    return v0;
                }
            }
        }
    }
    return insn;
}

void AArch64ToLLVMIRLiftingPass::liftFunction(uint64_t faddr, IRModule &M, IRFunction *fn) {
        uint64_t fsize = loader.getFuncExtent(faddr);
        if (fsize == 0) fsize = 4;
        uint64_t end_addr = faddr + fsize;

        // Discover Basic Blocks, PIC Jump Tables, and Register Usage via LLVM MCDisassembler.
        const auto &mc_dec = AArch64MCDecoder::instance();
        const size_t num_insns = static_cast<size_t>((end_addr - faddr) / 4);
        std::vector<DecodedAArch64Insn> decoded_insns;
        decoded_insns.reserve(num_insns);

        std::set<uint64_t> leaders = {faddr};
        std::vector<uint64_t> br_pcs;
        bool uses_vec = false;
        uint32_t used_gpr_mask = (1U << 0) | (1U << 30);

        for (uint64_t pc = faddr; pc < end_addr; pc += 4) {
            const uint32_t insn = readInsnResolveVeneer(pc);
            decoded_insns.push_back(mc_dec.decode(pc, insn));
            const auto &d = decoded_insns.back();

            if (d.uses_vec_or_fp) {
                uses_vec = true;
            }
            used_gpr_mask |= (d.gpr_def_mask | d.gpr_use_mask) & 0x7FFFFFFFU;
            if (!d.valid) {
                const unsigned r0 = insn & 0x1FU, r1 = (insn >> 5) & 0x1FU,
                               r2 = (insn >> 10) & 0x1FU, r3 = (insn >> 16) & 0x1FU;
                if (r0 < 31) used_gpr_mask |= (1U << r0);
                if (r1 < 31) used_gpr_mask |= (1U << r1);
                if (r2 < 31) used_gpr_mask |= (1U << r2);
                if (r3 < 31) used_gpr_mask |= (1U << r3);
            }

            if (d.kind == AArch64OpcodeKind::BranchLink || d.kind == AArch64OpcodeKind::BranchUncond) {
                if (d.has_branch_target && loader.closure_plts.count(d.branch_target)) {
                    used_gpr_mask |= 0x1FFU;
                }
            }

            if (d.kind == AArch64OpcodeKind::BranchUncond || d.is_conditional_branch) {
                if (d.has_branch_target && d.branch_target >= faddr && d.branch_target < end_addr) {
                    leaders.insert(d.branch_target);
                }
                if (pc + 4 < end_addr) leaders.insert(pc + 4);
            } else if (d.kind == AArch64OpcodeKind::IndirectBranch || d.kind == AArch64OpcodeKind::Return) {
                if (d.kind == AArch64OpcodeKind::IndirectBranch) br_pcs.push_back(pc);
                if (pc + 4 < end_addr) leaders.insert(pc + 4);
            }
        }

        std::map<uint64_t, std::vector<uint64_t>> jtables;
        if (!br_pcs.empty()) {
            std::vector<uint64_t> cfg_leaders(leaders.begin(), leaders.end());
            std::map<uint64_t, std::vector<uint64_t>> preds;
            for (size_t i = 0; i < cfg_leaders.size(); ++i) {
                uint64_t bstart = cfg_leaders[i];
                uint64_t bend = (i + 1 < cfg_leaders.size()) ? cfg_leaders[i + 1] : end_addr;
                if (bend <= bstart) continue;
                uint64_t last_pc = bend - 4;
                const auto &d = decoded_insns[static_cast<size_t>((last_pc - faddr) / 4)];
                bool falls_through = true;
                if (d.kind == AArch64OpcodeKind::BranchUncond) {
                    if (d.has_branch_target && d.branch_target >= faddr && d.branch_target < end_addr) {
                        preds[d.branch_target].push_back(bstart);
                    }
                    falls_through = false;
                } else if (d.is_conditional_branch) {
                    if (d.has_branch_target && d.branch_target >= faddr && d.branch_target < end_addr) {
                        preds[d.branch_target].push_back(bstart);
                    }
                } else if (d.kind == AArch64OpcodeKind::IndirectBranch || d.kind == AArch64OpcodeKind::Return) {
                    falls_through = false;
                }
                if (falls_through && bend < end_addr) {
                    preds[bend].push_back(bstart);
                }
            }
            for (uint64_t pc : br_pcs) {
                auto jt = detectPicJumpTable(faddr, end_addr, pc, cfg_leaders, preds);
                if (!jt.empty()) {
                    jtables[pc] = jt;
                    for (uint64_t t : jt) leaders.insert(t);
                }
            }
        }
        std::vector<uint64_t> sorted_leaders(leaders.begin(), leaders.end());
        cur_uses_vec = uses_vec;
        IRBasicBlock *entry_bb = fn->create_block("entry", faddr);
        B = std::make_unique<IRBuilder>(fn, entry_bb);
        IRValue cpu = IRValue::cpu_ptr();
        for (unsigned r = 0; r < 31; ++r) {
            if ((used_gpr_mask >> r) & 1U) {
                reg_x_alloca[r] = B->CreateNamedAlloca(IRType::Int64, "reg_x" + std::to_string(r), 8);
            }
        }
        reg_sp_alloca = B->CreateNamedAlloca(IRType::Int64, "reg_sp", 8);
        if (uses_vec) {
            for (unsigned r = 0; r < 32; ++r) {
                reg_v_alloca[r] = B->CreateNamedAlloca(IRType::Int128, "reg_v" + std::to_string(r), 16);
            }
        }
        flag_n_alloca = B->CreateNamedAlloca(IRType::Int1, "flag_n", 1);
        flag_z_alloca = B->CreateNamedAlloca(IRType::Int1, "flag_z", 1);
        flag_c_alloca = B->CreateNamedAlloca(IRType::Int1, "flag_c", 1);
        flag_v_alloca = B->CreateNamedAlloca(IRType::Int1, "flag_v", 1);

        auto reloadState = [&](uint32_t gpr_mask, bool include_sp, unsigned vec_count) {
            for (unsigned r = 0; r < 31; ++r) {
                if (!((used_gpr_mask & gpr_mask) >> r & 1U)) continue;
                IRValue p = B->CreateGEP_i8(cpu, static_cast<int64_t>(r * 8), "rl_x");
                IRValue v = B->CreateLoad(IRType::Int64, p, 8, IROpTag::RawIR, "rv_x");
                B->CreateStore(v, reg_x_alloca[r], 8, IROpTag::CpuRegWrite, {}, 0, static_cast<int>(r));
            }
            if (include_sp) {
                IRValue psp = B->CreateGEP_i8(cpu, 248, "rl_sp");
                IRValue vsp = B->CreateLoad(IRType::Int64, psp, 8, IROpTag::RawIR, "rv_sp");
                B->CreateStore(vsp, reg_sp_alloca, 8, IROpTag::CpuRegWrite, {}, 0, 31);
            }
            if (uses_vec && vec_count > 0) {
                for (unsigned r = 0; r < vec_count; ++r) {
                    IRValue pv = B->CreateGEP_i8(cpu, static_cast<int64_t>(272 + r * 16), "rl_v");
                    IRValue vv = B->CreateLoad(IRType::Int128, pv, 16, IROpTag::RawIR, "rv_v");
                    B->CreateStore(vv, reg_v_alloca[r], 16, IROpTag::CpuRegWrite, {}, 0, 64 + static_cast<int>(r));
                }
            }
        };

        auto flushState = [&](uint32_t gpr_mask, bool include_sp, unsigned vec_count) {
            for (unsigned r = 0; r < 31; ++r) {
                if (!((used_gpr_mask & gpr_mask) >> r & 1U)) continue;
                IRValue v = B->CreateLoad(IRType::Int64, reg_x_alloca[r], 8, IROpTag::CpuRegRead, "fv_x", {}, 0, static_cast<int>(r));
                IRValue p = B->CreateGEP_i8(cpu, static_cast<int64_t>(r * 8), "fl_x");
                B->CreateStore(v, p, 8);
            }
            if (include_sp) {
                IRValue vsp = B->CreateLoad(IRType::Int64, reg_sp_alloca, 8, IROpTag::CpuRegRead, "fv_sp", {}, 0, 31);
                IRValue psp = B->CreateGEP_i8(cpu, 248, "fl_sp");
                B->CreateStore(vsp, psp, 8);
            }
            if (uses_vec && vec_count > 0) {
                for (unsigned r = 0; r < vec_count; ++r) {
                    IRValue vv = B->CreateLoad(IRType::Int128, reg_v_alloca[r], 16, IROpTag::CpuRegRead, "fv_v", {}, 0, 64 + static_cast<int>(r));
                    IRValue pv = B->CreateGEP_i8(cpu, static_cast<int64_t>(272 + r * 16), "fl_v");
                    B->CreateStore(vv, pv, 16);
                }
            }
        };

        reloadState(0x7FFF01FFU, true, 16);
        B->CreateStore(IRValue::imm(IRType::Int1, 0), flag_n_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
        B->CreateStore(IRValue::imm(IRType::Int1, 0), flag_z_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
        B->CreateStore(IRValue::imm(IRType::Int1, 0), flag_c_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
        B->CreateStore(IRValue::imm(IRType::Int1, 0), flag_v_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
        if (cfg.is_jit_module) {
            B->CreateVoidCall("mali_jit_on_enter",
                              {cpu, IRValue::imm_u64(faddr)});
        }
        std::string bb_trace_flag_reg;
        if (instrument_calls) {
            B->CreateVoidCall("aot_so_trace_fn_enter",
                              {cpu, IRValue::imm_u64(cfg.image_base + faddr),
                               IRValue::global_sym("@." + cfg.prefix + "_fn_str_" + hex8(faddr))});
            std::string tr_val = fn->next_reg("bb_tr_v");
            std::string tr_eq  = fn->next_reg("bb_tr_eq");
            std::string tr_all = fn->next_reg("bb_tr_all");
            bb_trace_flag_reg  = fn->next_reg("bb_tr_on");
            B->emit_raw(tr_val + " = load i64, ptr @g_aot_so_trace_bb_target, align 8");
            B->emit_raw(tr_eq + " = icmp eq i64 " + tr_val + ", " + std::to_string(cfg.image_base + faddr));
            B->emit_raw(tr_all + " = icmp eq i64 " + tr_val + ", -1");
            B->emit_raw(bb_trace_flag_reg + " = or i1 " + tr_eq + ", " + tr_all);
        }
        B->CreateBr("bb_" + hex8(faddr), faddr);

        for (size_t bi = 0; bi < sorted_leaders.size(); ++bi) {
            uint64_t b_start = sorted_leaders[bi];
            uint64_t b_stop = (bi + 1 < sorted_leaders.size()) ? sorted_leaders[bi + 1] : end_addr;
            IRBasicBlock *cur_bb = fn->create_block("bb_" + hex8(b_start), b_start);
            B->set_insert_point(cur_bb);
            if (instrument_calls && !bb_trace_flag_reg.empty()) {
                std::string tr_lbl   = "bb_" + hex8(b_start) + "_tr";
                std::string body_lbl = "bb_" + hex8(b_start) + "_body";
                B->emit_raw("br i1 " + bb_trace_flag_reg + ", label %" + tr_lbl + ", label %" + body_lbl, IROpTag::CondBranch);
                IRBasicBlock *tr_bb = fn->create_block(tr_lbl, b_start);
                B->set_insert_point(tr_bb);
                flushState(0x00000003U, true, 0);
                B->CreateVoidCall("aot_so_trace_bb",
                                  {cpu, IRValue::imm_u64(cfg.image_base + faddr),
                                   IRValue::imm_u64(cfg.image_base + b_start)});
                B->CreateBr(body_lbl, b_start);
                cur_bb = fn->create_block(body_lbl, b_start);
                B->set_insert_point(cur_bb);
            }
            bool terminated = false;

            for (uint64_t pc = b_start; pc < b_stop; pc += 4) {
                const auto &d = decoded_insns[static_cast<size_t>((pc - faddr) / 4)];
                const uint32_t insn = d.raw_word;
                B->emit_guest_marker(pc, insn);
                stats.total_instructions++;
                if (insn == 0) {
                    B->CreateBr("exit_ret", end_addr);
                    terminated = true;
                    break;
                }
                unsigned op0 = (insn >> 25) & 0xF;
                unsigned rd = insn & 0x1F;
                unsigned rn = (insn >> 5) & 0x1F;
                unsigned rm = (insn >> 16) & 0x1F;
                unsigned ra = (insn >> 10) & 0x1F;
                unsigned sf = (insn >> 31) & 1;
                bool is64 = (sf == 1);
                IRType ty_t = intType(is64);
                std::string ty = is64 ? "i64" : "i32";

                // Data Processing -- Immediate (decoded via LLVM MCDisassembler)
                if (d.group == AArch64InsnGroup::DataProcImm || (op0 & 0xE) == 0x8) {
                    unsigned subop = (insn >> 23) & 0x7;
                    if (d.kind == AArch64OpcodeKind::Adrp || d.kind == AArch64OpcodeKind::Adr) {
                        const uint64_t val = cfg.image_base +
                            (d.kind == AArch64OpcodeKind::Adrp ? d.adrpTargetRva() : d.adrTargetRva());
                        storeGpr(d.operandRegIndex(0), IRValue::imm_u64(val), true);
                    } else if (d.kind == AArch64OpcodeKind::AddSubImm) {
                        const uint64_t imm12 = d.addSubImmValue();
                        const bool op_sub = d.is_sub;
                        const bool set_s = d.sets_flags;
                        const bool imm_is64 = d.is_64bit;
                        const IRType imm_ty = intType(imm_is64);
                        IRValue a = loadGprOrSp(d.operandRegIndex(1), imm_is64);
                        IRValue res = B->binop(op_sub ? "sub" : "add", imm_ty, a, IRValue::imm(imm_ty, imm12), "alu");
                        if (set_s) {
                            uint64_t rhs_v = op_sub ? (imm_is64 ? ~imm12 : static_cast<uint32_t>(~imm12)) : imm12;
                            emitFlagsAdd(a, IRValue::imm(imm_ty, rhs_v), IRValue::imm(imm_ty, op_sub ? 1ULL : 0ULL), res, imm_is64);
                            storeGpr(d.operandRegIndex(0), res, imm_is64);
                        } else {
                            storeGprOrSp(d.operandRegIndex(0), res, imm_is64);
                        }
                    } else if (subop == 4) {
                        unsigned opc = (insn >> 29) & 3;
                        auto masks = decodeBitMasks(sf, (insn >> 22) & 1, (insn >> 10) & 0x3F, (insn >> 16) & 0x3F);
                        uint64_t mval = is64 ? masks.first : static_cast<uint32_t>(masks.first);
                        IRValue a = loadGpr(rn, is64);
                        const char *op_str = (opc == 0 || opc == 3) ? "and" : (opc == 1 ? "or" : "xor");
                        IRValue res = B->binop(op_str, ty_t, a, IRValue::imm(ty_t, mval), "log");
                        if (opc == 3) {
                            emitFlagsLogic(res, is64);
                            storeGpr(rd, res, is64);
                        } else {
                            storeGprOrSp(rd, res, is64);
                        }
                    } else if (subop == 5) {
                        unsigned opc = (insn >> 29) & 3;
                        unsigned hw = ((insn >> 21) & 3) * 16;
                        uint64_t imm16 = (insn >> 5) & 0xFFFFULL;
                        if (opc == 0) {
                            uint64_t v = is64 ? ~(imm16 << hw) : static_cast<uint32_t>(~(imm16 << hw));
                            storeGpr(rd, IRValue::imm(ty_t, v), is64);
                        } else if (opc == 2) {
                            uint64_t v = is64 ? (imm16 << hw) : static_cast<uint32_t>(imm16 << hw);
                            storeGpr(rd, IRValue::imm(ty_t, v), is64);
                        } else if (opc == 3) {
                            IRValue cur = loadGpr(rd, is64);
                            uint64_t cm = is64 ? ~(0xFFFFULL << hw) : static_cast<uint32_t>(~(0xFFFFULL << hw));
                            uint64_t iv = is64 ? (imm16 << hw) : static_cast<uint32_t>(imm16 << hw);
                            IRValue c1 = B->binop("and", ty_t, cur, IRValue::imm(ty_t, cm), "movk1");
                            IRValue c2 = B->binop("or", ty_t, c1, IRValue::imm(ty_t, iv), "movk2");
                            storeGpr(rd, c2, is64);
                        }
                    } else if (subop == 6) {
                        unsigned opc = (insn >> 29) & 3;
                        unsigned immr = (insn >> 16) & 0x3F;
                        unsigned imms = (insn >> 10) & 0x3F;
                        auto masks = decodeBitMasks(sf, (insn >> 22) & 1, imms, immr);
                        uint64_t wmask = is64 ? masks.first : static_cast<uint32_t>(masks.first);
                        uint64_t tmask = is64 ? masks.second : static_cast<uint32_t>(masks.second);
                        IRValue src = loadGpr(rn, is64);
                        IRValue rot = emitShiftReg(src, 3, immr, is64);
                        IRValue bot = B->binop("and", ty_t, rot, IRValue::imm(ty_t, wmask), "bf_bot");
                        if (opc == 2) {
                            IRValue res = B->binop("and", ty_t, bot, IRValue::imm(ty_t, tmask), "ubfm");
                            storeGpr(rd, res, is64);
                        } else if (opc == 1) {
                            IRValue dst = loadGpr(rd, is64);
                            uint64_t bmask = wmask & tmask;
                            uint64_t nbmask = is64 ? ~bmask : static_cast<uint32_t>(~bmask);
                            IRValue d1 = B->binop("and", ty_t, dst, IRValue::imm(ty_t, nbmask), "bfm1");
                            IRValue b1 = B->binop("and", ty_t, bot, IRValue::imm(ty_t, bmask), "bfm2");
                            IRValue res = B->binop("or", ty_t, d1, b1, "bfm");
                            storeGpr(rd, res, is64);
                        } else {
                            uint64_t ntmask = is64 ? ~tmask : static_cast<uint32_t>(~tmask);
                            IRValue sh_s = B->binop("lshr", ty_t, src, IRValue::imm(ty_t, imms), "sbfm_sh");
                            IRValue bit_s = B->binop("and", ty_t, sh_s, IRValue::imm(ty_t, 1), "sbfm_b");
                            IRValue sext_s = B->binop("sub", ty_t, IRValue::imm(ty_t, 0), bit_s, "sbfm_sx");
                            IRValue top = B->binop("and", ty_t, sext_s, IRValue::imm(ty_t, ntmask), "sbfm_top");
                            IRValue b1 = B->binop("and", ty_t, bot, IRValue::imm(ty_t, tmask), "sbfm_bot");
                            IRValue res = B->binop("or", ty_t, top, b1, "sbfm");
                            storeGpr(rd, res, is64);
                        }
                    } else if (subop == 7) {
                        unsigned imms = (insn >> 10) & 0x3F;
                        IRValue n_val = loadGpr(rn, is64);
                        IRValue m_val = loadGpr(rm, is64);
                        if (imms == 0) {
                            storeGpr(rd, m_val, is64);
                        } else {
                            IRValue res = B->CreateCall(ty_t, "llvm.fshr." + ty, {n_val, m_val, IRValue::imm(ty_t, imms)}, "extr", IROpTag::RawIR);
                            storeGpr(rd, res, is64);
                        }
                    }
                    continue;
                }

                // Branches, System Instructions, PAC/BTI, TPIDR_EL0 (decoded via LLVM MCDisassembler)
                if (d.group == AArch64InsnGroup::BranchSystem || (op0 & 0xE) == 0xA) {
                    if ((d.kind == AArch64OpcodeKind::BranchUncond || d.kind == AArch64OpcodeKind::BranchLink) &&
                        d.has_branch_target) {
                        const uint64_t target = d.branch_target;
                        if (d.kind == AArch64OpcodeKind::BranchLink) {
                            storeGpr(30, IRValue::imm_u64(cfg.image_base + pc + 4), true);
                            if (loader.closure_plts.count(target)) {
                                emitCallToTarget(target, pc);
                            } else {
                                flushState(0x600701FFU, true, 8);
                                emitCallToTarget(target, pc);
                                reloadState(0x000001FFU, false, 8);
                            }
                        } else {
                            if (target >= faddr && target < end_addr) {
                                B->CreateBr("bb_" + hex8(target), target);
                            } else {
                                if (loader.closure_plts.count(target)) {
                                    emitCallToTarget(target, pc);
                                } else {
                                    flushState(0x7FFF01FFU, true, 16);
                                    emitCallToTarget(target, pc);
                                    reloadState(0x000001FFU, false, 8);
                                }
                                B->CreateBr("exit_ret", end_addr);
                            }
                            terminated = true;
                            break;
                        }
                        continue;
                    }
                    if (d.is_conditional_branch && d.has_branch_target) {
                        const uint64_t target = d.branch_target;
                        IRValue cval;
                        if (d.kind == AArch64OpcodeKind::BranchCond) {
                            cval = evalCond(d.branchCondCode());
                        } else if (d.kind == AArch64OpcodeKind::CompareBranch) {
                            const IRType cb_ty = intType(d.is_64bit);
                            IRValue v = loadGpr(d.operandRegIndex(0), d.is_64bit);
                            cval = B->icmp(d.is_non_zero_branch ? "ne" : "eq", cb_ty, v, IRValue::imm(cb_ty, 0), "cbz");
                        } else {
                            const unsigned bpos = d.testBranchBit();
                            IRValue v = loadGpr(d.operandRegIndex(0), true);
                            IRValue masked = B->binop("and", IRType::Int64, v, IRValue::imm(IRType::Int64, 1ULL << bpos), "tbz_m");
                            cval = B->icmp(d.is_non_zero_branch ? "ne" : "eq", IRType::Int64, masked, IRValue::imm(IRType::Int64, 0), "tbz_c");
                        }
                        std::string fallthrough_lbl = (pc + 4 < end_addr) ? ("bb_" + hex8(pc + 4)) : "exit_ret";
                        if (target >= faddr && target < end_addr) {
                            B->CreateCondBr(cval, "bb_" + hex8(target), fallthrough_lbl, target, pc + 4);
                        } else {
                            std::string tc_lbl = "tailcall_" + hex8(pc) + "_" + std::to_string(++tmp_id);
                            B->CreateCondBr(cval, tc_lbl, fallthrough_lbl, target, pc + 4);
                            IRBasicBlock *tc_bb = fn->create_block(tc_lbl, pc);
                            B->set_insert_point(tc_bb);
                            if (loader.closure_plts.count(target)) {
                                emitCallToTarget(target, pc);
                            } else {
                                flushState(0x7FFF01FFU, true, 16);
                                emitCallToTarget(target, pc);
                                reloadState(0x000001FFU, false, 8);
                            }
                            B->CreateBr("exit_ret", end_addr);
                        }
                        terminated = true;
                        break;
                    }
                    if ((insn & 0xFE000000U) == 0xD6000000U) {
                        unsigned opc = (insn >> 21) & 0xF;
                        if (opc == 2 || opc == 4) {
                            if (insn == 0xD65F0BFFU || insn == 0xD65F0FFFU) {
                                B->CreateVoidCall("llvm.mali.arm64.retaa", {});
                            }
                            B->CreateBr("exit_ret", end_addr);
                            terminated = true;
                            break;
                        } else if (opc == 1) {
                            IRValue tgt = loadGpr(rn, true);
                            storeGpr(30, IRValue::imm_u64(cfg.image_base + pc + 4), true);
                            flushState(0x600701FFU, true, 8);
                            B->CreateVoidCall(cfg.prefix + "_indirect_dispatch", {cpu, tgt}, IROpTag::IndirectCall);
                            reloadState(0x000001FFU, false, 8);
                            continue;
                        } else if (opc == 0) {
                            if (jtables.count(pc)) {
                                stats.jump_tables_lowered++;
                                IRValue tgt = loadGpr(rn, true);
                                std::vector<std::pair<uint64_t, std::string>> cases;
                                std::set<uint64_t> seen;
                                for (uint64_t t_rva : jtables[pc]) {
                                    if (seen.insert(t_rva).second) {
                                        cases.emplace_back(cfg.image_base + t_rva, "bb_" + hex8(t_rva));
                                    }
                                }
                                std::string def_lbl = "jt_def_" + hex8(pc);
                                B->CreateSwitch(tgt, def_lbl, cases);
                                IRBasicBlock *def_bb = fn->create_block(def_lbl, pc);
                                B->set_insert_point(def_bb);
                                B->CreateVoidCall("aot_so_warn_jt_miss",
                                                  {IRValue::imm_u64(cfg.image_base + faddr),
                                                   IRValue::imm_u64(cfg.image_base + pc),
                                                   tgt});
                                flushState(0x7FFF01FFU, true, 16);
                                B->CreateVoidCall(cfg.prefix + "_indirect_dispatch", {cpu, tgt}, IROpTag::IndirectCall);
                                reloadState(0x000001FFU, false, 8);
                                B->CreateBr("exit_ret", end_addr);
                                terminated = true;
                                break;
                            } else {
                                IRValue tgt = loadGpr(rn, true);
                                flushState(0x7FFF01FFU, true, 16);
                                B->CreateVoidCall(cfg.prefix + "_indirect_dispatch", {cpu, tgt}, IROpTag::IndirectCall);
                                reloadState(0x000001FFU, false, 8);
                                B->CreateBr("exit_ret", end_addr);
                                terminated = true;
                                break;
                            }
                        }
                    }
                    if ((insn & 0xFFF00000U) == 0xD5000000U || (insn & 0xFFF00000U) == 0xD5100000U ||
                        (insn & 0xFFF00000U) == 0xD5200000U || (insn & 0xFFF00000U) == 0xD5300000U) {
                        unsigned L = (insn >> 21) & 1;
                        unsigned sysreg = (insn >> 5) & 0xFFFF;
                        if (insn == 0xD503233FU || insn == 0xD50323BFU || insn == 0xD503245FU ||
                            insn == 0xD503249FU || insn == 0xD50324DFU) {
                            unsigned imm_hint = (insn >> 5) & 0x7F;
                            B->CreateVoidCall("llvm.mali.arm64.hint", {IRValue::imm_i32(static_cast<int64_t>(imm_hint))});
                            continue;
                        }
                        if ((insn & 0xFFE00000U) == 0xD5200000U && L == 1) {
                            IRValue tp = B->CreateCall(IRType::Int64, "llvm.mali.arm64.mrs",
                                                       {cpu, IRValue::imm_i32(static_cast<int64_t>(sysreg))},
                                                       "mrs_val", IROpTag::RawIR);
                            storeGpr(rd, tp, true);
                        }
                        continue;
                    }
                }

                // 3. Loads, Stores, and Load-Acquire / Store-Release Atomics
                if ((op0 & 0x5) == 0x4) {
                    unsigned size = (insn >> 30) & 3;
                    unsigned vr = (insn >> 26) & 1;
                    unsigned opc = (insn >> 22) & 3;

                    // Compare-and-Swap (CAS / CASA / CASL / CASAL) via shared ultrs::aarch64_isa::decode_cas
                    ultrs::aarch64_isa::CasInsn cas_info;
                    if (vr == 0 && ultrs::aarch64_isa::decode_cas(insn, cas_info)) {
                        stats.atomic_ops_lifted++;
                        unsigned cs_sz = cas_info.size;
                        unsigned rs = cas_info.rs;
                        IRValue addr_val = loadGprOrSp(cas_info.rn, true);
                        IRValue ptr_v = B->CreateIntToPtr(addr_val, "cas_ptr");
                        IRType mty_t = intTypeForBytes(1U << cs_sz);
                        IRValue cmp_v = loadGpr(rs, cs_sz == 3);
                        IRValue new_v = loadGpr(cas_info.rt, cs_sz == 3);
                        if (cs_sz < 2) {
                            cmp_v = B->cast("trunc", cmp_v, mty_t, "cas_ctr");
                            new_v = B->cast("trunc", new_v, mty_t, "cas_ntr");
                        }
                        IRValue old_v = B->CreateAtomicCmpXchgVal(
                            mty_t, ptr_v, cmp_v, new_v, 1U << cs_sz);
                        if (rs != 31U) {
                            if (cs_sz < 2) {
                                old_v = B->cast("zext", old_v, IRType::Int32, "cas_zx");
                            }
                            storeGpr(rs, old_v, cs_sz == 3);
                        }
                        continue;
                    }

                    // LSE Atomics (LDADD*, LDCLR*, LDEOR*, LDSET*, LDSMAX*, LDSMIN*, LDUMAX*, LDUMIN*, SWP*) via shared ultrs::aarch64_isa::decode_lse_atomic
                    ultrs::aarch64_isa::LseAtomicInsn lse_info;
                    if (vr == 0 && ultrs::aarch64_isa::decode_lse_atomic(insn, lse_info)) {
                        stats.atomic_ops_lifted++;
                        IRValue addr_val = loadGprOrSp(lse_info.rn, true);
                        IRValue ptr_v = B->CreateIntToPtr(addr_val, "lse_ptr");
                        IRType mty_t = intTypeForBytes(1U << lse_info.size);
                        IRValue val = loadGpr(lse_info.rs, lse_info.size == 3);
                        if (lse_info.size < 2) {
                            val = B->cast("trunc", val, mty_t, "lse_tr");
                        }
                        if (lse_info.invert_src) {
                            val = B->binop("xor", mty_t, val, IRValue::imm(mty_t, ~0ULL), "lse_inv");
                        }
                        IRValue old_v = B->CreateAtomicRMW(lse_info.llvm_rmw_op, mty_t, ptr_v, val, 1U << lse_info.size);
                        if (lse_info.size < 2) {
                            old_v = B->cast("zext", old_v, IRType::Int32, "lse_zx");
                        }
                        storeGpr(lse_info.rt, old_v, lse_info.size == 3);
                        continue;
                    }

                    // ARMv8.4-RCPC2 LDAPUR / STLUR via shared ultrs::aarch64_isa::decode_rcpc_unscaled
                    ultrs::aarch64_isa::RcpcUnscaledInsn rcpc_info;
                    if (vr == 0 && ultrs::aarch64_isa::decode_rcpc_unscaled(insn, rcpc_info)) {
                        stats.atomic_ops_lifted++;
                        IRValue base_val = loadGprOrSp(rcpc_info.rn, true);
                        IRValue addr_val = B->binop("add", IRType::Int64, base_val, IRValue::imm(IRType::Int64, static_cast<uint64_t>(rcpc_info.imm9)), "rcpc_a");
                        IRValue ptr_v = B->CreateIntToPtr(addr_val, "rcpc_p");
                        IRType mty_t = intTypeForBytes(1U << rcpc_info.size);
                        if (rcpc_info.opc == 0) {
                            IRValue val = loadGpr(rcpc_info.rt, rcpc_info.size == 3);
                            if (rcpc_info.size < 2) {
                                val = B->cast("trunc", val, mty_t, "stlur_tr");
                            }
                            B->CreateAtomicStore(mty_t, val, ptr_v, 1U << rcpc_info.size, ultrs::llvm_ir::AtomicOrdering::Release);
                        } else if (rcpc_info.opc == 1) {
                            IRValue lv = B->CreateAtomicLoad(mty_t, ptr_v, 1U << rcpc_info.size, ultrs::llvm_ir::AtomicOrdering::Acquire);
                            if (rcpc_info.size < 2) {
                                lv = B->cast("zext", lv, IRType::Int32, "ldapur_zx");
                            }
                            storeGpr(rcpc_info.rt, lv, rcpc_info.size == 3);
                        } else if (rcpc_info.opc == 2 && rcpc_info.size < 3) {
                            IRValue lv = B->CreateAtomicLoad(mty_t, ptr_v, 1U << rcpc_info.size, ultrs::llvm_ir::AtomicOrdering::Acquire);
                            IRValue sx = B->cast("sext", lv, IRType::Int64, "ldapurs_sx");
                            storeGpr(rcpc_info.rt, sx, true);
                        } else if (rcpc_info.opc == 3 && rcpc_info.size < 2) {
                            IRValue lv = B->CreateAtomicLoad(mty_t, ptr_v, 1U << rcpc_info.size, ultrs::llvm_ir::AtomicOrdering::Acquire);
                            IRValue sx = B->cast("sext", lv, IRType::Int32, "ldapursw_sx");
                            storeGpr(rcpc_info.rt, sx, false);
                        }
                        continue;
                    }

                    // Load-Acquire / Store-Release / Exclusive (LDAR, LDARB, LDARH, LDAXR, STLR, STLRB, STLRH, STLXR)
                    // and ARMv8.3-RCPC LDAPR / LDAPRB / LDAPRH ((insn & 0x3FFFFC00) == 0x38BFC000).
                    if ((((insn >> 24) & 0x3FU) == 0x08U && ((insn >> 21) & 1U) == 0U) || (insn & 0x3FFFFC00U) == 0x38BFC000U) {
                        stats.atomic_ops_lifted++;
                        bool is_ldapr = (insn & 0x3FFFFC00U) == 0x38BFC000U;
                        unsigned L = is_ldapr ? 1U : ((insn >> 22) & 1);
                        unsigned o2 = is_ldapr ? 1U : ((insn >> 23) & 1);
                        IRValue addr_val = loadGprOrSp(rn, true);
                        IRValue ptr_v = B->CreateIntToPtr(addr_val, "at_ptr");
                        IRType mty_t = intTypeForBytes(1U << size);
                        if (L == 1) {
                            IRValue lv = B->CreateAtomicLoad(mty_t, ptr_v, 1U << size, ultrs::llvm_ir::AtomicOrdering::Acquire);
                            if (size < 2) {
                                lv = B->cast("zext", lv, IRType::Int32, "ldar_zx");
                            }
                            storeGpr(rd, lv, size == 3);
                        } else {
                            IRValue val = loadGpr(rd, size == 3);
                            if (size < 2) {
                                val = B->cast("trunc", val, mty_t, "stlr_tr");
                            }
                            B->CreateAtomicStore(mty_t, val, ptr_v, 1U << size, ultrs::llvm_ir::AtomicOrdering::Release);
                            if (o2 == 0) {
                                storeGpr(rm, IRValue::imm(IRType::Int32, 0), false);
                            }
                        }
                        continue;
                    }

                    if (((insn >> 27) & 7) == 5) {
                        unsigned mode = (insn >> 23) & 3;
                        unsigned L = (insn >> 22) & 1;
                        unsigned rt2 = (insn >> 10) & 0x1F;
                        int64_t imm7 = sext64((insn >> 15) & 0x7FU, 7);
                        unsigned scale = vr ? (2 + size) : (2 + (size >> 1));
                        int64_t off = imm7 << scale;
                        IRValue base_val = loadGprOrSp(rn, true);
                        IRValue addr_val = base_val;
                        if (mode != 1 && off != 0) {
                            addr_val = B->binop("add", IRType::Int64, base_val, IRValue::imm(IRType::Int64, static_cast<uint64_t>(off)), "ldp_a");
                        }
                        unsigned esz = 1U << scale;
                        IRValue addr2_val = B->binop("add", IRType::Int64, addr_val, IRValue::imm_u64(esz), "ldp_a2");
                        if (vr == 0) {
                            IRType mty_t = (size == 0) ? IRType::Int32 : IRType::Int64;
                            if (L == 0) {
                                IRValue v1 = loadGpr(rd, size != 0), v2 = loadGpr(rt2, size != 0);
                                emitGuestStore(v1, addr_val, pc, 1);
                                emitGuestStore(v2, addr2_val, pc, 1);
                            } else {
                                if (size == 0) {
                                    IRValue v1 = emitGuestLoad(IRType::Int32, addr_val, pc, 1);
                                    IRValue v2 = emitGuestLoad(IRType::Int32, addr2_val, pc, 1);
                                    storeGpr(rd, v1, false);
                                    storeGpr(rt2, v2, false);
                                } else if (size == 1) {
                                    IRValue v1 = emitGuestLoad(IRType::Int32, addr_val, pc, 1);
                                    IRValue v2 = emitGuestLoad(IRType::Int32, addr2_val, pc, 1);
                                    IRValue sx1 = B->cast("sext", v1, IRType::Int64, "sx1");
                                    IRValue sx2 = B->cast("sext", v2, IRType::Int64, "sx2");
                                    storeGpr(rd, sx1, true);
                                    storeGpr(rt2, sx2, true);
                                } else {
                                    IRValue v1 = emitGuestLoad(mty_t, addr_val, pc, 1);
                                    IRValue v2 = emitGuestLoad(mty_t, addr2_val, pc, 1);
                                    storeGpr(rd, v1, true);
                                    storeGpr(rt2, v2, true);
                                }
                            }
                        } else {
                            IRType vty_t = intTypeForBytes(esz);
                            if (L == 0) {
                                IRValue v1 = loadVec(rd, vty_t), v2 = loadVec(rt2, vty_t);
                                emitGuestStore(v1, addr_val, pc, 1);
                                emitGuestStore(v2, addr2_val, pc, 1);
                            } else {
                                IRValue v1 = emitGuestLoad(vty_t, addr_val, pc, 1);
                                IRValue v2 = emitGuestLoad(vty_t, addr2_val, pc, 1);
                                storeVec(rd, v1);
                                storeVec(rt2, v2);
                            }
                        }
                        if (mode == 1 || mode == 3) {
                            IRValue wb = B->binop("add", IRType::Int64, base_val, IRValue::imm(IRType::Int64, static_cast<uint64_t>(off)), "wb");
                            storeGprOrSp(rn, wb, true);
                        }
                        continue;
                    }

                    if (((insn >> 27) & 7) == 7) {
                        unsigned p1_bit = (insn >> 24) & 1;
                        IRValue base_val = loadGprOrSp(rn, true);
                        unsigned scale = (vr == 1 && (opc & 2) != 0 && size == 0) ? 4 : size;
                        bool writeback = false;
                        IRValue wb_val = base_val, addr_val = base_val;
                        if (p1_bit == 1) {
                            uint64_t imm12 = static_cast<uint64_t>((insn >> 10) & 0xFFFU) << scale;
                            if (imm12 != 0) {
                                addr_val = B->binop("add", IRType::Int64, base_val, IRValue::imm_u64(imm12), "addr");
                            }
                        } else if (((insn >> 21) & 1) == 0) {
                            unsigned mode = (insn >> 10) & 3;
                            int64_t imm9 = sext64((insn >> 12) & 0x1FFU, 9);
                            IRValue off_val = B->binop("add", IRType::Int64, base_val, IRValue::imm(IRType::Int64, static_cast<uint64_t>(imm9)), "addr_imm9");
                            if (mode == 1) { addr_val = base_val; wb_val = off_val; writeback = true; }
                            else if (mode == 3) { addr_val = off_val; wb_val = off_val; writeback = true; }
                            else { addr_val = off_val; }
                        } else {
                            unsigned option = (insn >> 13) & 7;
                            unsigned S = (insn >> 12) & 1;
                            IRValue ext_rm = emitExtendReg(rm, option, S ? scale : 0);
                            addr_val = B->binop("add", IRType::Int64, base_val, ext_rm, "addr_reg");
                        }
                        IRType mty_t = intTypeForBytes(1U << scale);
                        if (vr == 0) {
                            if (opc == 0) {
                                IRValue val = loadGpr(rd, size == 3);
                                if (size < 2) {
                                    val = B->cast("trunc", val, mty_t, "str_tr");
                                }
                                emitGuestStore(val, addr_val, pc, 1);
                            } else if (opc == 1) {
                                IRValue lv = emitGuestLoad(mty_t, addr_val, pc, 1);
                                if (size < 2) {
                                    lv = B->cast("zext", lv, IRType::Int32, "ldr_zx");
                                }
                                storeGpr(rd, lv, size == 3);
                            } else if (opc == 2 && size < 3) {
                                IRValue lv = emitGuestLoad(mty_t, addr_val, pc, 1);
                                IRValue sx = B->cast("sext", lv, IRType::Int64, "ldr_sx64");
                                storeGpr(rd, sx, true);
                            } else if (opc == 3 && size < 2) {
                                IRValue lv = emitGuestLoad(mty_t, addr_val, pc, 1);
                                IRValue sx = B->cast("sext", lv, IRType::Int32, "ldr_sx32");
                                storeGpr(rd, sx, false);
                            }
                        } else {
                            if ((opc & 1) == 0) {
                                IRValue vv = loadVec(rd, mty_t);
                                emitGuestStore(vv, addr_val, pc, 1);
                            } else {
                                IRValue vv = emitGuestLoad(mty_t, addr_val, pc, 1);
                                storeVec(rd, vv);
                            }
                        }
                        if (writeback) storeGprOrSp(rn, wb_val, true);
                        continue;
                    }

                    if (((insn >> 24) & 0xBF) == 0x0D) {
                        stats.simd_ops_lifted++;
                        unsigned Q = (insn >> 30) & 1;
                        unsigned post_idx = (insn >> 23) & 1;
                        unsigned L = (insn >> 22) & 1;
                        unsigned R = (insn >> 21) & 1;
                        unsigned rm = (insn >> 16) & 31;
                        unsigned opcode = (insn >> 13) & 7;
                        unsigned S = (insn >> 12) & 1;
                        unsigned sz_bits = (insn >> 10) & 3;
                        IRValue addr_val = loadGprOrSp(rn, true);
                        if (L == 1 && opcode == 6) {
                            // LD1R / LD2R / LD3R / LD4R: load single element per structure and replicate to all lanes.
                            unsigned esz = 1U << sz_bits;
                            unsigned nregs = ((S << 1) | R) + 1U;
                            unsigned active_lanes = (Q ? 16U : 8U) / esz;
                            unsigned total_lanes = 16U / esz;
                            IRType vty_t = vecIntTypeFor(total_lanes, esz * 8);
                            IRType ety_t = intTypeForBytes(esz);
                            for (unsigned ri = 0; ri < nregs; ++ri) {
                                IRValue cur_addr = (ri == 0) ? addr_val : B->CreateAdd(IRType::Int64, addr_val, IRValue::imm_u64(ri * esz));
                                IRValue elem = emitGuestLoad(ety_t, cur_addr, pc, 1);
                                IRValue vec = IRValue::zero_vec(vty_t);
                                for (unsigned li = 0; li < active_lanes; ++li) {
                                    vec = B->CreateInsertElement(vty_t, vec, elem, li, "ld1r_v");
                                }
                                storeVec((rd + ri) & 31, vec, false);
                            }
                            if (post_idx) {
                                IRValue delta = (rm == 31) ? IRValue::imm_u64(nregs * esz) : loadGpr(rm, true);
                                storeGprOrSp(rn, B->CreateAdd(IRType::Int64, addr_val, delta), true);
                            }
                            continue;
                        }
                        unsigned esz = (opcode == 4 || opcode == 5) ? ((sz_bits & 1) ? 8 : 4) : (1U << (opcode >> 1));
                        unsigned lane = (esz == 8) ? Q : ((esz == 4) ? ((Q << 1) | S) : ((Q << 2) | (S << 1) | (sz_bits >> 1)));
                        IRType vty_t = vecIntTypeFor(16 / esz, esz * 8);
                        IRType ety_t = intTypeForBytes(esz);
                        IRValue elem = emitGuestLoad(ety_t, addr_val, pc, 1);
                        IRValue cur_v = loadVec(rd, vty_t);
                        IRValue new_v = B->CreateInsertElement(vty_t, cur_v, elem, lane, "ld1_v");
                        storeVec(rd, new_v, false);
                        if (post_idx) {
                            IRValue delta = (rm == 31) ? IRValue::imm_u64(esz) : loadGpr(rm, true);
                            storeGprOrSp(rn, B->CreateAdd(IRType::Int64, addr_val, delta), true);
                        }
                        continue;
                    }

                    if (((insn >> 23) & 0x1F) == 0x18 || ((insn >> 23) & 0x1F) == 0x19) {
                        stats.simd_ops_lifted++;
                        unsigned post_idx = (insn >> 23) & 1U;
                        unsigned L = (insn >> 22) & 1U;
                        unsigned Q = (insn >> 30) & 1U;
                        unsigned ld_op = (insn >> 12) & 0xFU;
                        unsigned esz_log = (insn >> 10) & 3U;
                        unsigned esz = 1U << esz_log;
                        unsigned reg_bytes = Q ? 16U : 8U;
                        unsigned nregs = 1U;
                        bool is_struct = true;
                        if (ld_op == 0x0U) { nregs = 4; is_struct = true; }
                        else if (ld_op == 0x2U) { nregs = 4; is_struct = false; }
                        else if (ld_op == 0x4U) { nregs = 3; is_struct = true; }
                        else if (ld_op == 0x6U) { nregs = 3; is_struct = false; }
                        else if (ld_op == 0x7U) { nregs = 1; is_struct = false; }
                        else if (ld_op == 0x8U) { nregs = 2; is_struct = true; }
                        else if (ld_op == 0xAU) { nregs = 2; is_struct = false; }
                        IRValue addr_val = loadGprOrSp(rn, true);
                        if (!is_struct) {
                            IRType rty_t = Q ? IRType::Int128 : IRType::Int64;
                            for (unsigned r_idx = 0; r_idx < nregs; ++r_idx) {
                                unsigned vreg = (rd + r_idx) & 31U;
                                IRValue ma = B->binop("add", IRType::Int64, addr_val, IRValue::imm_u64(r_idx * reg_bytes), "ld1_a");
                                if (L) {
                                    IRValue mv = emitGuestLoad(rty_t, ma, pc, 1);
                                    storeVec(vreg, mv, Q == 0);
                                } else {
                                    IRValue vv = loadVec(vreg, rty_t);
                                    emitGuestStore(vv, ma, pc, 1);
                                }
                            }
                        } else {
                            unsigned lanes = reg_bytes / esz;
                            IRType ety_t = intTypeForBytes(esz);
                            IRType vty_t = vecIntTypeFor(lanes, esz * 8U);
                            if (L) {
                                for (unsigned r_idx = 0; r_idx < nregs; ++r_idx) {
                                    B->CreateStore(IRValue::imm(IRType::Int128, 0), reg_v_alloca[(rd + r_idx) & 31U], 16);
                                }
                            }
                            for (unsigned lane = 0; lane < lanes; ++lane) {
                                for (unsigned r_idx = 0; r_idx < nregs; ++r_idx) {
                                    unsigned vreg = (rd + r_idx) & 31U;
                                    unsigned m_off = (lane * nregs + r_idx) * esz;
                                    IRValue ma = B->binop("add", IRType::Int64, addr_val, IRValue::imm_u64(m_off), "ldn_a");
                                    if (L) {
                                        IRValue mv = emitGuestLoad(ety_t, ma, pc, 1);
                                        IRValue cv = loadVec(vreg, vty_t);
                                        IRValue nv = B->CreateInsertElement(vty_t, cv, mv, lane, "ldn_nv");
                                        storeVec(vreg, nv, Q == 0);
                                    } else {
                                        IRValue cv = loadVec(vreg, vty_t);
                                        IRValue ev = B->CreateExtractElement(vty_t, ety_t, cv, lane, "stn_e");
                                        emitGuestStore(ev, ma, pc, 1);
                                    }
                                }
                            }
                        }
                        if (post_idx) {
                            IRValue wb;
                            if (rm == 31U) {
                                wb = B->binop("add", IRType::Int64, addr_val, IRValue::imm_u64(nregs * reg_bytes), "ldst_wb");
                            } else {
                                IRValue off_v = loadGpr(rm, true);
                                wb = B->binop("add", IRType::Int64, addr_val, off_v, "ldst_wb");
                            }
                            storeGprOrSp(rn, wb, true);
                        }
                        continue;
                    }
                }

                // 4. Data Processing -- Register
                if ((op0 & 0x7) == 0x5) {
                    unsigned op1 = (insn >> 28) & 1;
                    unsigned op2 = (insn >> 21) & 0xF;
                    if (op1 == 0 && (op2 & 8) == 0) {
                        unsigned opc = (insn >> 29) & 3;
                        unsigned N = (insn >> 21) & 1;
                        unsigned shift_type = (insn >> 22) & 3;
                        unsigned imm6 = (insn >> 10) & 0x3F;
                        IRValue a = loadGpr(rn, is64);
                        IRValue b = emitShiftReg(loadGpr(rm, is64), shift_type, imm6, is64);
                        if (N) {
                            b = B->binop("xor", ty_t, b, IRValue::imm(ty_t, ~0ULL), "orn");
                        }
                        const char *op_str = (opc == 0 || opc == 3) ? "and" : (opc == 1 ? "or" : "xor");
                        IRValue res = B->binop(op_str, ty_t, a, b, "logr");
                        if (opc == 3) {
                            emitFlagsLogic(res, is64);
                        }
                        storeGpr(rd, res, is64);
                    } else if (op1 == 0 && (op2 & 8) == 8) {
                        unsigned op = (insn >> 30) & 1;
                        unsigned S = (insn >> 29) & 1;
                        unsigned ext = (insn >> 21) & 1;
                        IRValue a, b;
                        if (ext == 0) {
                            a = loadGpr(rn, is64);
                            b = emitShiftReg(loadGpr(rm, is64), (insn >> 22) & 3, (insn >> 10) & 0x3F, is64);
                        } else {
                            a = loadGprOrSp(rn, is64);
                            IRValue b64 = emitExtendReg(rm, (insn >> 13) & 7, (insn >> 10) & 7);
                            b = is64 ? b64 : B->cast("trunc", b64, IRType::Int32, "b32");
                        }
                        IRValue res = B->binop(op ? "sub" : "add", ty_t, a, b, "addsub");
                        if (S) {
                            if (op) {
                                IRValue nb = B->binop("xor", ty_t, b, IRValue::imm(ty_t, ~0ULL), "nb");
                                emitFlagsAdd(a, nb, IRValue::imm(ty_t, 1), res, is64);
                            } else {
                                emitFlagsAdd(a, b, IRValue::imm(ty_t, 0), res, is64);
                            }
                            storeGpr(rd, res, is64);
                        } else if (ext) {
                            storeGprOrSp(rd, res, is64);
                        } else {
                            storeGpr(rd, res, is64);
                        }
                    } else if (op1 == 1 && op2 == 0) {
                        // Add/subtract (with carry): ADC, ADCS, SBC, SBCS
                        unsigned op = (insn >> 30) & 1;
                        unsigned S = (insn >> 29) & 1;
                        IRValue a = loadGpr(rn, is64);
                        IRValue b = loadGpr(rm, is64);
                        if (op) {
                            b = B->binop("xor", ty_t, b, IRValue::imm(ty_t, ~0ULL), "sbc_nb");
                        }
                        IRValue fc = B->CreateLoad(IRType::Int1, flag_c_alloca, 1, IROpTag::CpuRegRead, "adc_c", {}, 0, 32);
                        IRValue cin = B->cast("zext", fc, ty_t, "adc_cin");
                        IRValue ab = B->binop("add", ty_t, a, b, "adc_ab");
                        IRValue res = B->binop("add", ty_t, ab, cin, "adc_r");
                        if (S) {
                            emitFlagsAdd(a, b, cin, res, is64);
                        }
                        storeGpr(rd, res, is64);
                    } else if (op1 == 1 && op2 == 2) {
                        unsigned op = (insn >> 30) & 1;
                        unsigned cond = (insn >> 12) & 0xF;
                        unsigned is_imm = (insn >> 11) & 1;
                        unsigned nzcv = insn & 0xF;
                        IRValue c_ok = evalCond(cond);
                        IRValue a = loadGpr(rn, is64);
                        IRValue b = is_imm ? IRValue::imm(ty_t, rm) : loadGpr(rm, is64);
                        IRValue res = B->binop(op ? "sub" : "add", ty_t, a, b, "ccmp_r");
                        if (op) {
                            IRValue nb = B->binop("xor", ty_t, b, IRValue::imm(ty_t, ~0ULL), "ccmp_nb");
                            emitFlagsAdd(a, nb, IRValue::imm(ty_t, 1), res, is64);
                        } else {
                            emitFlagsAdd(a, b, IRValue::imm(ty_t, 0), res, is64);
                        }
                        IRValue fn_v = B->CreateLoad(IRType::Int1, flag_n_alloca, 1, IROpTag::CpuRegRead, "cc_n", {}, 0, 32);
                        IRValue fz_v = B->CreateLoad(IRType::Int1, flag_z_alloca, 1, IROpTag::CpuRegRead, "cc_z", {}, 0, 32);
                        IRValue fc_v = B->CreateLoad(IRType::Int1, flag_c_alloca, 1, IROpTag::CpuRegRead, "cc_c", {}, 0, 32);
                        IRValue fv_v = B->CreateLoad(IRType::Int1, flag_v_alloca, 1, IROpTag::CpuRegRead, "cc_v", {}, 0, 32);
                        IRValue sn = B->select(IRType::Int1, c_ok, fn_v, IRValue::imm(IRType::Int1, (nzcv >> 3) & 1), "s_n");
                        IRValue sz = B->select(IRType::Int1, c_ok, fz_v, IRValue::imm(IRType::Int1, (nzcv >> 2) & 1), "s_z");
                        IRValue sc = B->select(IRType::Int1, c_ok, fc_v, IRValue::imm(IRType::Int1, (nzcv >> 1) & 1), "s_c");
                        IRValue sv = B->select(IRType::Int1, c_ok, fv_v, IRValue::imm(IRType::Int1, nzcv & 1), "s_v");
                        B->CreateStore(sn, flag_n_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
                        B->CreateStore(sz, flag_z_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
                        B->CreateStore(sc, flag_c_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
                        B->CreateStore(sv, flag_v_alloca, 1, IROpTag::FlagWrite, {}, 0, 32);
                    } else if (op1 == 1 && op2 == 4) {
                        unsigned op = (insn >> 30) & 1;
                        unsigned o2 = (insn >> 10) & 1;
                        unsigned cond = (insn >> 12) & 0xF;
                        IRValue c_ok = evalCond(cond);
                        IRValue t_val = loadGpr(rn, is64), f_val = loadGpr(rm, is64);
                        if (op) {
                            f_val = B->binop("xor", ty_t, f_val, IRValue::imm(ty_t, ~0ULL), "csinv");
                        }
                        if (o2) {
                            f_val = B->binop("add", ty_t, f_val, IRValue::imm(ty_t, 1), "csinc");
                        }
                        IRValue res = B->select(ty_t, c_ok, t_val, f_val, "csel");
                        storeGpr(rd, res, is64);
                    } else if (op1 == 1 && op2 == 6) {
                        unsigned is_1src = (insn >> 30) & 1;
                        unsigned opcode2 = (insn >> 10) & 0x3F;
                        if (is_1src == 0) {
                            IRValue n = loadGpr(rn, is64), m = loadGpr(rm, is64);
                            if (opcode2 == 0x02) {
                                IRValue iz = B->icmp("eq", ty_t, m, IRValue::imm(ty_t, 0), "udiv_z");
                                IRValue sm = B->select(ty_t, iz, IRValue::imm(ty_t, 1), m, "udiv_m");
                                IRValue q = B->CreateUDiv(ty_t, n, sm);
                                IRValue res = B->select(ty_t, iz, IRValue::imm(ty_t, 0), q, "udiv_r");
                                storeGpr(rd, res, is64);
                            } else if (opcode2 == 0x03) {
                                uint64_t min_u = is64 ? 0x8000000000000000ULL : 0xFFFFFFFF80000000ULL;
                                IRValue int_min = IRValue::imm(ty_t, min_u);
                                IRValue iz = B->icmp("eq", ty_t, m, IRValue::imm(ty_t, 0), "sdiv_z");
                                IRValue imin = B->icmp("eq", ty_t, n, int_min, "sdiv_min");
                                IRValue im1 = B->icmp("eq", ty_t, m, IRValue::imm(ty_t, ~0ULL), "sdiv_m1");
                                IRValue iovf = B->binop("and", IRType::Int1, imin, im1, "sdiv_ovf");
                                IRValue bad = B->binop("or", IRType::Int1, iz, iovf, "sdiv_bad");
                                IRValue sm = B->select(ty_t, bad, IRValue::imm(ty_t, 1), m, "sdiv_m");
                                IRValue q = B->CreateSDiv(ty_t, n, sm);
                                IRValue r1 = B->select(ty_t, iovf, int_min, q, "sdiv_r1");
                                IRValue res = B->select(ty_t, iz, IRValue::imm(ty_t, 0), r1, "sdiv_r");
                                storeGpr(rd, res, is64);
                            } else if (opcode2 >= 0x08 && opcode2 <= 0x0B) {
                                unsigned mask = is64 ? 63 : 31;
                                IRValue sh_amt = B->binop("and", ty_t, m, IRValue::imm(ty_t, mask), "sh_amt");
                                IRValue res;
                                if (opcode2 == 0x08) res = B->CreateShl(ty_t, n, sh_amt);
                                else if (opcode2 == 0x09) res = B->CreateLShr(ty_t, n, sh_amt);
                                else if (opcode2 == 0x0A) res = B->CreateAShr(ty_t, n, sh_amt);
                                else res = B->CreateCall(ty_t, "llvm.fshr." + ty, {n, n, sh_amt}, "shv", IROpTag::RawIR);
                                storeGpr(rd, res, is64);
                            }
                        } else {
                            IRValue n = loadGpr(rn, is64), res;
                            if (opcode2 == 0x00) res = B->CreateCall(ty_t, "llvm.bitreverse." + ty, {n}, "dp1", IROpTag::RawIR);
                            else if (opcode2 == 0x02 || opcode2 == 0x03) res = B->CreateCall(ty_t, "llvm.bswap." + ty, {n}, "dp1", IROpTag::RawIR);
                            else if (opcode2 == 0x04) res = B->CreateCall(ty_t, "llvm.ctlz." + ty, {n, IRValue::imm(IRType::Int1, 0)}, "dp1", IROpTag::RawIR);
                            else res = B->binop("add", ty_t, n, IRValue::imm(ty_t, 0), "dp1");
                            storeGpr(rd, res, is64);
                        }
                    } else if (op1 == 1 && (op2 & 8) == 8) {
                        unsigned op54 = (insn >> 29) & 3;
                        unsigned op31 = (insn >> 21) & 7;
                        unsigned o0 = (insn >> 15) & 1;
                        if (op54 == 0 && op31 == 0) {
                            IRValue a = loadGpr(ra, is64), n = loadGpr(rn, is64), m = loadGpr(rm, is64);
                            IRValue pr = B->binop("mul", ty_t, n, m, "mul");
                            IRValue res = B->binop(o0 ? "sub" : "add", ty_t, a, pr, "madd");
                            storeGpr(rd, res, is64);
                        } else if (op54 == 0 && (op31 == 1 || op31 == 5)) {
                            IRValue a = loadGpr(ra, true), n32 = loadGpr(rn, false), m32 = loadGpr(rm, false);
                            const char *ext_op = (op31 == 1) ? "sext" : "zext";
                            IRValue n64 = B->cast(ext_op, n32, IRType::Int64, "m_n");
                            IRValue m64 = B->cast(ext_op, m32, IRType::Int64, "m_m");
                            IRValue pr = B->binop("mul", IRType::Int64, n64, m64, "m_p");
                            IRValue res = B->binop(o0 ? "sub" : "add", IRType::Int64, a, pr, "maddl");
                            storeGpr(rd, res, true);
                        } else if (op54 == 0 && (op31 == 2 || op31 == 6)) {
                            IRValue n64 = loadGpr(rn, true), m64 = loadGpr(rm, true);
                            const char *ext_op = (op31 == 2) ? "sext" : "zext";
                            IRValue n128 = B->cast(ext_op, n64, IRType::Int128, "mh_n");
                            IRValue m128 = B->cast(ext_op, m64, IRType::Int128, "mh_m");
                            IRValue p128 = B->binop("mul", IRType::Int128, n128, m128, "mh_p");
                            IRValue sh128 = B->binop("lshr", IRType::Int128, p128, IRValue::imm(IRType::Int128, 64), "mh_s");
                            IRValue res = B->cast("trunc", sh128, IRType::Int64, "mulh");
                            storeGpr(rd, res, true);
                        }
                    }
                    continue;
                }

                if (d.group == AArch64InsnGroup::FpSimd || (op0 & 0x7) == 0x7) {
                    liftFpOrSimdInsn(d);
                    continue;
                }
            }

            if (!terminated) {
                if (b_stop < end_addr) B->CreateBr("bb_" + hex8(b_stop), b_stop);
                else B->CreateBr("exit_ret", end_addr);
            }
        }
        IRBasicBlock *exit_bb = fn->create_block("exit_ret", end_addr);
        B->set_insert_point(exit_bb);
        flushState(0x000001FFU, true, 8);
        if (instrument_calls) {
            B->CreateVoidCall("aot_so_trace_fn_exit",
                              {cpu, IRValue::imm_u64(cfg.image_base + faddr),
                               IRValue::global_sym("@." + cfg.prefix + "_fn_str_" + hex8(faddr))});
        }
        B->CreateRetVoid(end_addr);
    }

void AArch64ToLLVMIRLiftingPass::populateModuleHeader(IRModule &M, const std::set<uint64_t> &defined_funcs, bool is_runtime_chunk) {
        M.emit_horizon_runtime_decls = false;
        M.emit_debug_info = !is_runtime_chunk && cfg.emit_debug_info;
        M.debug_default_file = cfg.is_libcpp ? "libc++_shared.so" : "libGLES_mali.so";
        if (loader.has_dwarf_lines) {
            M.debug_line_map = loader.dwarf_lines;
        }
        M.needs_noalias_md = true;
        M.target_triple = "x86_64-pc-linux-gnu";
        M.data_layout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128";

        static const char *const kFixedDecls[] = {
            "declare void @llvm.mali.arm64.hint(i32)",
            "declare void @llvm.mali.arm64.retaa()",
            "declare i64 @llvm.mali.arm64.mrs(ptr, i32)",
            "declare void @llvm.mali.arm64.dc_zva(i64)",
            "declare i64 @llvm.mali.bionic.tlsdesc(i64)",
            "declare ptr @calloc(i64, i64)",
            "declare ptr @realloc(ptr, i64)",
            "declare void @free(ptr)",
            "declare i32 @getpid()",
            "declare i32 @access(ptr, i32)",
            "declare i32 @stat(ptr, ptr)",
            "declare i32 @fstat(i32, ptr)",
            "declare i32 @dup(i32)",
            "declare i32 @dup2(i32, i32)",
            "declare i32 @fcntl(i32, i32, ...)",
            "declare i32 @eventfd(i32, i32)",
            "declare i32 @clock_gettime(i32, ptr)",
            "declare ptr @strncpy(ptr, ptr, i64)",
            "declare ptr @strndup(ptr, i64)",
            "declare i64 @strnlen(ptr, i64)",
            "declare i64 @strspn(ptr, ptr)",
            "declare ptr @strstr(ptr, ptr)",
            "declare i64 @strtol(ptr, ptr, i32)",
            "declare i64 @strtoul(ptr, ptr, i32)",
            "declare i64 @strtoull(ptr, ptr, i32)",
            "declare i64 @strlen(ptr)",
            "declare ptr @strchr(ptr, i32)",
            "declare i64 @strcspn(ptr, ptr)",
            "declare i32 @strncasecmp(ptr, ptr, i64)",
            "declare i32 @strcmp(ptr, ptr)",
            "declare i32 @strncmp(ptr, ptr, i64)",
            "declare ptr @strncat(ptr, ptr, i64)",
            "declare i32 @memcmp(ptr, ptr, i64)",
            "declare ptr @__errno_location()",
            "declare i64 @bionic_aapcs64_vsnprintf_bridge(i64, i64, i64, i64)",
            "declare i64 @bionic_mali_kbase_ioctl_stub(i64, i64, i64)",
            "declare i64 @bionic_mali_open_stub(i64, i64)",
            "declare i64 @bionic_mali_close_stub(i64)",
            "declare i64 @bionic_mali_mmap_stub(i64, i64, i64, i64, i64, i64)",
            "declare i64 @bionic_mali_munmap_stub(i64, i64)",
            "declare i64 @bionic_mali_read_stub(i64, i64, i64)",
            "declare i64 @bionic_mali_poll_stub(i64, i64, i64)",
            "declare i64 @bionic_mali_stat_stub(i64, i64)",
            "declare i64 @bionic_mali_fstat_stub(i64, i64)",
            "declare i64 @bionic_mali_access_stub(i64, i64)",
            "declare void @aot_unhandled_plt(ptr, i64)",
            "declare void @mali_jit_dispatch(ptr, i64)",
            "declare void @mali_jit_on_enter(ptr, i64)",
            "@g_aot_so_trace_bb_target = external global i64",
            "declare void @aot_so_trace_fn_enter(ptr, i64, ptr)",
            "declare void @aot_so_trace_fn_exit(ptr, i64, ptr)",
            "declare void @aot_so_trace_bb(ptr, i64, i64) cold",
            "declare void @aot_so_warn_jt_miss(i64, i64, i64) cold",
            "declare i32 @llvm.fshr.i32(i32, i32, i32)",
            "declare i64 @llvm.fshr.i64(i64, i64, i64)",
            "declare <4 x i32> @llvm.fshr.v4i32(<4 x i32>, <4 x i32>, <4 x i32>)",
            "declare i32 @llvm.bitreverse.i32(i32)",
            "declare i64 @llvm.bitreverse.i64(i64)",
            "declare i32 @llvm.bswap.i32(i32)",
            "declare i64 @llvm.bswap.i64(i64)",
            "declare <2 x i32> @llvm.bswap.v2i32(<2 x i32>)",
            "declare <4 x i32> @llvm.bswap.v4i32(<4 x i32>)",
            "declare i32 @llvm.ctlz.i32(i32, i1 immarg)",
            "declare i64 @llvm.ctlz.i64(i64, i1 immarg)",
            "declare void @llvm.memcpy.p0.p0.i64(ptr noalias nocapture writeonly, ptr noalias nocapture readonly, i64, i1 immarg)",
            "declare void @llvm.memmove.p0.p0.i64(ptr nocapture writeonly, ptr nocapture readonly, i64, i1 immarg)",
            "declare void @llvm.memset.p0.i64(ptr nocapture writeonly, i8, i64, i1 immarg)",
            "declare <8 x i8> @llvm.ctpop.v8i8(<8 x i8>)",
            "declare <16 x i8> @llvm.ctpop.v16i8(<16 x i8>)",
            "declare i8 @llvm.vector.reduce.add.v8i8(<8 x i8>)",
            "declare i8 @llvm.vector.reduce.add.v16i8(<16 x i8>)",
            "declare i16 @llvm.vector.reduce.add.v4i16(<4 x i16>)",
            "declare i16 @llvm.vector.reduce.add.v8i16(<8 x i16>)",
            "declare i32 @llvm.vector.reduce.add.v2i32(<2 x i32>)",
            "declare i32 @llvm.vector.reduce.add.v4i32(<4 x i32>)",
            "declare i8 @llvm.vector.reduce.umax.v8i8(<8 x i8>)",
            "declare i8 @llvm.vector.reduce.umax.v16i8(<16 x i8>)",
            "declare i16 @llvm.vector.reduce.umax.v4i16(<4 x i16>)",
            "declare i16 @llvm.vector.reduce.umax.v8i16(<8 x i16>)",
            "declare i32 @llvm.vector.reduce.umax.v2i32(<2 x i32>)",
            "declare i32 @llvm.vector.reduce.umax.v4i32(<4 x i32>)",
            "declare i8 @llvm.vector.reduce.smax.v8i8(<8 x i8>)",
            "declare i8 @llvm.vector.reduce.smax.v16i8(<16 x i8>)",
            "declare i16 @llvm.vector.reduce.smax.v4i16(<4 x i16>)",
            "declare i16 @llvm.vector.reduce.smax.v8i16(<8 x i16>)",
            "declare i32 @llvm.vector.reduce.smax.v2i32(<2 x i32>)",
            "declare i32 @llvm.vector.reduce.smax.v4i32(<4 x i32>)",
            "declare i8 @llvm.vector.reduce.smin.v8i8(<8 x i8>)",
            "declare i8 @llvm.vector.reduce.smin.v16i8(<16 x i8>)",
            "declare i16 @llvm.vector.reduce.smin.v4i16(<4 x i16>)",
            "declare i16 @llvm.vector.reduce.smin.v8i16(<8 x i16>)",
            "declare i32 @llvm.vector.reduce.smin.v2i32(<2 x i32>)",
            "declare i32 @llvm.vector.reduce.smin.v4i32(<4 x i32>)",
            "declare i8 @llvm.vector.reduce.umin.v8i8(<8 x i8>)",
            "declare i8 @llvm.vector.reduce.umin.v16i8(<16 x i8>)",
            "declare i16 @llvm.vector.reduce.umin.v4i16(<4 x i16>)",
            "declare i16 @llvm.vector.reduce.umin.v8i16(<8 x i16>)",
            "declare i32 @llvm.vector.reduce.umin.v2i32(<2 x i32>)",
            "declare i32 @llvm.vector.reduce.umin.v4i32(<4 x i32>)",
            "declare float @llvm.sqrt.f32(float)",
            "declare double @llvm.sqrt.f64(double)",
            "declare float @llvm.roundeven.f32(float)",
            "declare double @llvm.roundeven.f64(double)",
            "declare float @llvm.ceil.f32(float)",
            "declare double @llvm.ceil.f64(double)",
            "declare float @llvm.floor.f32(float)",
            "declare double @llvm.floor.f64(double)",
            "declare float @llvm.trunc.f32(float)",
            "declare double @llvm.trunc.f64(double)",
            "declare float @llvm.round.f32(float)",
            "declare double @llvm.round.f64(double)",
            "declare float @llvm.rint.f32(float)",
            "declare double @llvm.rint.f64(double)",
            "declare float @llvm.nearbyint.f32(float)",
            "declare double @llvm.nearbyint.f64(double)",
        };
        for (const char *d : kFixedDecls) M.extra_decls.emplace_back(d);

        std::set<std::string> plt_syms = {"malloc", "free"};
        for (const auto &kv : loader.closure_plts) {
            if (isHotInlinePltSym(kv.second)) plt_syms.insert(kv.second);
        }
        for (const auto &sym : plt_syms) {
            M.extra_decls.push_back("declare void @llvm.mali.bionic.plt64." + sym + "(ptr)");
        }
        if (!plt_index_map.empty()) {
            M.global_defs.push_back("@" + cfg.plt_table_name + " = external global ptr, align 8");
        }
        if (!is_runtime_chunk) {
            M.extra_decls.push_back("declare void @" + cfg.prefix + "_indirect_dispatch(ptr, i64)");
        }
        const std::set<uint64_t> &needed_decls = is_runtime_chunk
            ? std::set<uint64_t>(loader.closure_funcs.begin(), loader.closure_funcs.end())
            : called_guest_fns;
        for (uint64_t faddr : needed_decls) {
            if (!defined_funcs.count(faddr)) {
                M.external_guest_fns.insert(cfg.prefix + "_sub_" + hex8(faddr));
            }
        }
        if (instrument_calls && !defined_funcs.empty()) {
            for (uint64_t faddr : defined_funcs) {
                auto fname_sz = loader.func_by_addr.count(faddr) ? loader.func_by_addr.at(faddr) : std::make_pair("sub_" + hex8(faddr), uint64_t(4));
                std::string fn_label = fname_sz.first.empty() ? ("sub_" + hex8(faddr)) : fname_sz.first;
                M.global_defs.push_back("@." + cfg.prefix + "_fn_str_" + hex8(faddr) + " = private unnamed_addr constant [" +
                                        std::to_string(fn_label.size() + 1) + " x i8] c\"" + escapeIrString(fn_label) + "\\00\", align 1");
            }
        }
    }

void AArch64ToLLVMIRLiftingPass::buildWrappersAndRuntime(IRModule &M) {
        // @<prefix>_get_init_array_count() -> i64
        M.extra_raw_functions.push_back(
            "define i64 @" + cfg.prefix + "_get_init_array_count() nounwind {\n"
            "  ret i64 " + std::to_string(loader.init_array_funcs.size()) + "\n"
            "}");

        // @<prefix>_get_init_array_entry(i64 %idx) -> i64
        {
            std::ostringstream fn_ss;
            fn_ss << "define i64 @" << cfg.prefix << "_get_init_array_entry(i64 %idx) nounwind {\nentry:\n"
                  << "  switch i64 %idx, label %def [ ";
            for (size_t i = 0; i < loader.init_array_funcs.size(); ++i) {
                fn_ss << "i64 " << i << ", label %e" << i << " ";
            }
            fn_ss << "]\ndef:\n  ret i64 0\n";
            for (size_t i = 0; i < loader.init_array_funcs.size(); ++i) {
                fn_ss << "e" << i << ":\n  ret i64 " << (cfg.image_base + loader.init_array_funcs[i]) << "\n";
            }
            fn_ss << "}";
            M.extra_raw_functions.push_back(fn_ss.str());
        }

        // @<prefix>_run_dt_init_array_entry(ptr %c, i64 %idx)
        {
            std::ostringstream fn_ss;
            fn_ss << "define void @" << cfg.prefix << "_run_dt_init_array_entry(ptr %c, i64 %idx) nounwind {\nentry:\n"
                  << "  switch i64 %idx, label %done [ ";
            for (size_t i = 0; i < loader.init_array_funcs.size(); ++i) {
                if (func_set.count(loader.init_array_funcs[i])) {
                    fn_ss << "i64 " << i << ", label %init_" << i << " ";
                }
            }
            fn_ss << "]\n";
            for (size_t i = 0; i < loader.init_array_funcs.size(); ++i) {
                uint64_t rva = loader.init_array_funcs[i];
                if (func_set.count(rva)) {
                    fn_ss << "init_" << i << ":\n  call void @" << cfg.prefix << "_sub_" << hex8(rva) << "(ptr %c)\n  ret void\n";
                }
            }
            fn_ss << "done:\n  ret void\n}";
            M.extra_raw_functions.push_back(fn_ss.str());
        }

        // @<prefix>_run_dt_init_array(ptr %c) via IRBuilder
        {
            IRFunction *fn = M.create_function(cfg.prefix + "_run_dt_init_array", 0, 0);
            IRBasicBlock *bb = fn->create_block("entry", 0);
            IRBuilder wb(fn, bb);
            for (uint64_t rva : loader.init_array_funcs) {
                if (func_set.count(rva)) {
                    wb.CreateDirectCall(cfg.prefix + "_sub_" + hex8(rva), 0, rva);
                }
            }
            wb.CreateRetVoid(0);
        }

        if (!cfg.is_libcpp) {
            std::set<std::string> emitted_aot_wrappers;
            auto emit_wrapper = [&](const std::string &wname, uint64_t rva) {
                IRFunction *fn = M.create_function("aot_" + wname, rva, rva + 4);
                IRBasicBlock *bb = fn->create_block("entry", rva);
                IRBuilder wb(fn, bb);
                if (func_set.count(rva)) {
                    wb.CreateDirectCall("aot_sub_" + hex8(rva), rva, rva);
                } else {
                    wb.CreateVoidCall("mali_jit_dispatch",
                                      {IRValue::cpu_ptr(), IRValue::imm_u64(cfg.image_base + rva)},
                                      IROpTag::IndirectCall);
                }
                wb.CreateRetVoid(rva);
            };
            for (const auto &vk_ent : loader.vk_dispatch_entries) {
                uint64_t rva = loader.findFuncStart(vk_ent.second);
                if (rva == 0) rva = vk_ent.second;
                if (emitted_aot_wrappers.insert(vk_ent.first).second) {
                    emit_wrapper(vk_ent.first, rva);
                }
            }
            for (const char *sym : {
                     "cmpbe_v2_deserialize_MBS2_to_C", "cmpbe_v2_init_options", "cmpbe_v2_set_option_value",
                     "cmpbe_v2_free_compilation_result", "cmpbe_v2_compile_multiple_shaders",
                     "cmpbe_v2_compile_single_shader", "cmpbe_blend_shadergen_generate_shader",
                     "cmpbep_v2_get_variant_info", "cmpbe_has_robustness", "cmpbep_shutdown_llvm",
                     "vk_hal_open", "vkGetInstanceProcAddr", "vkGetDeviceProcAddr",
                     "vkEnumerateInstanceVersion", "vkEnumerateInstanceLayerProperties",
                     "vkEnumerateInstanceExtensionProperties", "vkEnumeratePhysicalDevices",
                     "vkEnumeratePhysicalDeviceGroups", "vkGetPhysicalDeviceProperties",
                     "vkGetPhysicalDeviceFeatures", "vkGetPhysicalDeviceFeatures2",
                     "vkGetPhysicalDeviceMemoryProperties", "vkGetPhysicalDeviceMemoryProperties2",
                     "vkGetPhysicalDeviceQueueFamilyProperties", "vkGetPhysicalDeviceQueueFamilyProperties2",
                     "vkEnumerateDeviceExtensionProperties", "vkEnumerateDeviceLayerProperties",
                     "vkGetDeviceQueue", "vkGetDeviceQueue2", "vkGetBufferMemoryRequirements",
                     "vkGetBufferMemoryRequirements2", "vkGetBufferDeviceAddress",
                     "vkGetImageMemoryRequirements", "vkGetImageMemoryRequirements2",
                     "vkMapMemory", "vkUnmapMemory", "vkResetFences", "vkDestroyFence",
                     "vkDestroyDescriptorSetLayout", "vkDestroyPipelineLayout",
                     "vkCreateShaderModule", "vkDestroyShaderModule",
                     "vkCmdSetBlendConstants", "vkCmdSetDepthBias", "vkCmdSetDepthBounds",
                     "vkCmdSetLineWidth", "vkCmdSetStencilCompareMask", "vkCmdSetStencilReference",
                     "vkCmdSetStencilWriteMask", "mali_gpu_props_get",
                     "kbase_version_check_csf", "kbase_version_check_jm", "kbase_version_check_reserved",
                     "kbase_set_flags", "kbase_job_submit", "kbase_post_term", "kbase_soft_event_update",
                     "kbase_mem_jit_init", "kbase_mem_exec_init", "kbase_mem_alloc", "kbase_mem_free",
                     "kbase_mem_query", "kbase_mem_commit", "kbase_mem_alias", "kbase_mem_import",
                     "kbase_mem_flags_change", "kbase_mem_sync", "kbase_cs_get_glb_iface",
                     "kbase_cs_queue_register", "kbase_cs_queue_register_ex", "kbase_cs_queue_terminate",
                     "kbase_cs_queue_bind", "kbase_cs_queue_kick", "kbase_cs_queue_group_create",
                     "kbase_cs_queue_group_terminate", "kbase_cs_tiler_heap_init", "kbase_cs_tiler_heap_term",
                     "kbase_kcpu_queue_create", "kbase_kcpu_queue_delete", "kbase_kcpu_queue_enqueue",
                 }) {
                if (loader.addr_by_name.count(sym) && !emitted_aot_wrappers.count(sym)) {
                    uint64_t rva = loader.findFuncStart(loader.addr_by_name.at(sym));
                    if (rva == 0) rva = loader.addr_by_name.at(sym);
                    if (emitted_aot_wrappers.insert(sym).second) {
                        emit_wrapper(sym, rva);
                    }
                }
            }
        }

        // @<prefix>_indirect_dispatch(ptr %c, i64 %target_va)
        //
        // The dispatch covers every closure function. Emitting it as a single
        // switch with ~65k cases produces one enormous function that LLVM
        // optimizes/codegens very slowly, so split it into bounded-size part
        // functions and have the top-level dispatcher range-check into them.
        {
            static constexpr size_t kDispatchPartSize = 1024;
            std::vector<uint64_t> sorted_funcs(loader.closure_funcs.begin(), loader.closure_funcs.end());
            std::sort(sorted_funcs.begin(), sorted_funcs.end());

            struct DispatchPart {
                size_t begin;
                size_t end;
                uint64_t lo;
                uint64_t hi;
            };
            std::vector<DispatchPart> parts;
            for (size_t i = 0; i < sorted_funcs.size(); i += kDispatchPartSize) {
                size_t j = std::min(i + kDispatchPartSize, sorted_funcs.size());
                parts.push_back({i, j, cfg.image_base + sorted_funcs[i], cfg.image_base + sorted_funcs[j - 1]});
            }

            // Emit one bounded-size switch function per part. `noinline` keeps
            // the parts from being merged back into the top-level dispatcher.
            for (size_t p = 0; p < parts.size(); ++p) {
                std::ostringstream fn_ss;
                fn_ss << "define void @" << cfg.prefix << "_indirect_dispatch_part_" << p
                      << "(ptr %c, i64 %target_va) noinline nounwind {\nentry:\n"
                      << "  switch i64 %target_va, label %fallback [ ";
                for (size_t i = parts[p].begin; i < parts[p].end; ++i) {
                    uint64_t faddr = sorted_funcs[i];
                    fn_ss << "i64 " << (cfg.image_base + faddr) << ", label %call_" << hex8(faddr) << " ";
                }
                fn_ss << "]\n";
                for (size_t i = parts[p].begin; i < parts[p].end; ++i) {
                    uint64_t faddr = sorted_funcs[i];
                    fn_ss << "call_" << hex8(faddr) << ":\n  call void @" << cfg.prefix << "_sub_" << hex8(faddr) << "(ptr %c)\n  ret void\n";
                }
                fn_ss << "fallback:\n  call void @" << (cfg.is_libcpp ? "aot_unhandled_plt" : "mali_jit_dispatch") << "(ptr %c, i64 %target_va)\n  ret void\n}";
                M.extra_raw_functions.push_back(fn_ss.str());
            }

            std::ostringstream fn_ss;
            fn_ss << "define void @" << cfg.prefix << "_indirect_dispatch(ptr %c, i64 %target_va) nounwind {\n"
                  << "entry:\n"
                  << "  %is_null = icmp eq i64 %target_va, 0\n"
                  << "  br i1 %is_null, label %handle_null, label %check_malloc\n"
                  << "handle_null:\n  ret void\n"
                  << "check_malloc:\n"
                  << "  %is_malloc = icmp eq i64 %target_va, " << HLE_MALLOC_MAGIC << "\n"
                  << "  br i1 %is_malloc, label %handle_malloc, label %check_free\n"
                  << "handle_malloc:\n  call void @llvm.mali.bionic.plt64.malloc(ptr %c)\n  ret void\n"
                  << "check_free:\n"
                  << "  %is_free = icmp eq i64 %target_va, " << HLE_FREE_MAGIC << "\n"
                  << "  br i1 %is_free, label %handle_free, label %check_vk_alloc\n"
                  << "handle_free:\n  call void @llvm.mali.bionic.plt64.free(ptr %c)\n  ret void\n"
                  << "check_vk_alloc:\n"
                  << "  %is_vk_alloc = icmp eq i64 %target_va, " << HLE_VK_ALLOC_MAGIC << "\n"
                  << "  br i1 %is_vk_alloc, label %handle_vk_alloc, label %check_vk_free\n"
                  << "handle_vk_alloc:\n"
                  << "  %vk_x1_ptr = getelementptr inbounds i8, ptr %c, i64 8\n"
                  << "  %vk_sz = load i64, ptr %vk_x1_ptr, align 8\n"
                  << "  %vk_mem = call ptr @calloc(i64 %vk_sz, i64 1)\n"
                  << "  %vk_mem_i = ptrtoint ptr %vk_mem to i64\n"
                  << "  %vk_x0_ptr = getelementptr inbounds i8, ptr %c, i64 0\n"
                  << "  store i64 %vk_mem_i, ptr %vk_x0_ptr, align 8\n  ret void\n"
                  << "check_vk_free:\n"
                  << "  %is_vk_free = icmp eq i64 %target_va, " << HLE_VK_FREE_MAGIC << "\n"
                  << "  br i1 %is_vk_free, label %handle_vk_free, label %check_tlsdesc\n"
                  << "handle_vk_free:\n"
                  << "  %vkf_x1_ptr = getelementptr inbounds i8, ptr %c, i64 8\n"
                  << "  %vkf_addr = load i64, ptr %vkf_x1_ptr, align 8\n"
                  << "  %vkf_ptr = inttoptr i64 %vkf_addr to ptr\n"
                  << "  call void @free(ptr %vkf_ptr)\n  ret void\n"
                  << "check_tlsdesc:\n"
                  << "  %is_tlsdesc = icmp eq i64 %target_va, " << HLE_TLSDESC_MAGIC << "\n"
                  << "  br i1 %is_tlsdesc, label %handle_tlsdesc, label %dispatch_switch\n"
                  << "handle_tlsdesc:\n"
                  << "  %x0_ptr = getelementptr inbounds i8, ptr %c, i64 0\n"
                  << "  %desc_addr = load i64, ptr %x0_ptr, align 8\n"
                  << "  %tls_off = call i64 @llvm.mali.bionic.tlsdesc(i64 %desc_addr)\n"
                  << "  store i64 %tls_off, ptr %x0_ptr, align 8\n  ret void\n"
                  << "dispatch_switch:\n";
            for (size_t p = 0; p < parts.size(); ++p) {
                if (p != 0) fn_ss << "check_" << p << ":\n";
                fn_ss << "  %ge_" << p << " = icmp uge i64 %target_va, " << parts[p].lo << "\n"
                      << "  %le_" << p << " = icmp ule i64 %target_va, " << parts[p].hi << "\n"
                      << "  %in_" << p << " = and i1 %ge_" << p << ", %le_" << p << "\n"
                      << "  br i1 %in_" << p << ", label %call_part_" << p << ", label %check_" << (p + 1) << "\n";
            }
            if (parts.empty()) {
                fn_ss << "  br label %fallback\n";
            } else {
                fn_ss << "check_" << parts.size() << ":\n  br label %fallback\n";
            }
            for (size_t p = 0; p < parts.size(); ++p) {
                fn_ss << "call_part_" << p << ":\n  call void @" << cfg.prefix << "_indirect_dispatch_part_" << p
                      << "(ptr %c, i64 %target_va)\n  ret void\n";
            }
            fn_ss << "fallback:\n  call void @" << (cfg.is_libcpp ? "aot_unhandled_plt" : "mali_jit_dispatch") << "(ptr %c, i64 %target_va)\n  ret void\n}";
            M.extra_raw_functions.push_back(fn_ss.str());
        }

        if (!cfg.is_libcpp) {
            M.extra_raw_functions.push_back(
                "define i64 @__mali_cxa_guard_acquire(i64 %guard_addr) nounwind {\nentry:\n"
                "  %is_null = icmp eq i64 %guard_addr, 0\n"
                "  br i1 %is_null, label %ret_zero, label %check\ncheck:\n"
                "  %p = inttoptr i64 %guard_addr to ptr\n  %v = load i8, ptr %p, align 1\n"
                "  %uninit = icmp eq i8 %v, 0\n  %res = select i1 %uninit, i64 1, i64 0\n  ret i64 %res\n"
                "ret_zero:\n  ret i64 0\n}");
            M.extra_raw_functions.push_back(
                "define void @__mali_cxa_guard_release(i64 %guard_addr) nounwind {\nentry:\n"
                "  %is_null = icmp eq i64 %guard_addr, 0\n"
                "  br i1 %is_null, label %done, label %write\nwrite:\n"
                "  %p = inttoptr i64 %guard_addr to ptr\n  store i8 1, ptr %p, align 1\n  br label %done\n"
                "done:\n  ret void\n}");
            M.extra_raw_functions.push_back(
                "define i64 @__mali_next_prime(i64 %n) nounwind {\nentry:\n"
                "  %lt = icmp ult i64 %n, 17\n  %cand = select i1 %lt, i64 17, i64 %n\n"
                "  %or1 = or i64 %cand, 1\n  ret i64 %or1\n}");
            M.extra_raw_functions.push_back(
                "define i64 @__mali_sysconf_bionic(i64 %name) nounwind {\nentry:\n"
                "  %is_39 = icmp eq i64 %name, 39\n  %is_40 = icmp eq i64 %name, 40\n  %is_30 = icmp eq i64 %name, 30\n"
                "  %is_ps1 = or i1 %is_39, %is_40\n  %is_ps = or i1 %is_ps1, %is_30\n"
                "  %res = select i1 %is_ps, i64 4096, i64 8\n  ret i64 %res\n}");
            M.extra_raw_functions.push_back(
                "define i64 @__mali_ahb_stub(i64 %op, i64 %a0, i64 %a1) nounwind {\nentry:\n"
                "  %is_alloc = icmp eq i64 %op, 1\n  br i1 %is_alloc, label %do_alloc, label %chk_desc\ndo_alloc:\n"
                "  %mem = call ptr @calloc(i64 256, i64 1)\n  %mem_i = ptrtoint ptr %mem to i64\n"
                "  %has_d = icmp ne i64 %a0, 0\n  br i1 %has_d, label %copy_d, label %write_nh\ncopy_d:\n"
                "  %src_p = inttoptr i64 %a0 to ptr\n  call void @llvm.memcpy.p0.p0.i64(ptr %mem, ptr %src_p, i64 40, i1 false)\n  br label %write_nh\nwrite_nh:\n"
                "  %nh_p = getelementptr inbounds i8, ptr %mem, i64 64\n  store i32 12, ptr %nh_p, align 4\n"
                "  %nf_p = getelementptr inbounds i8, ptr %mem, i64 68\n  store i32 1, ptr %nf_p, align 4\n"
                "  %fd_p = getelementptr inbounds i8, ptr %mem, i64 76\n  store i32 100, ptr %fd_p, align 4\n"
                "  %has_out = icmp ne i64 %a1, 0\n  br i1 %has_out, label %store_out, label %ret_ok\nstore_out:\n"
                "  %out_p = inttoptr i64 %a1 to ptr\n  store i64 %mem_i, ptr %out_p, align 8\n  br label %ret_ok\nchk_desc:\n"
                "  %is_desc = icmp eq i64 %op, 2\n  br i1 %is_desc, label %do_desc, label %chk_nh\ndo_desc:\n"
                "  %ok_d1 = icmp ne i64 %a0, 0\n  %ok_d2 = icmp ne i64 %a1, 0\n  %ok_d = and i1 %ok_d1, %ok_d2\n"
                "  br i1 %ok_d, label %cp_desc, label %ret_ok\ncp_desc:\n"
                "  %dp0 = inttoptr i64 %a0 to ptr\n  %dp1 = inttoptr i64 %a1 to ptr\n"
                "  call void @llvm.memcpy.p0.p0.i64(ptr %dp1, ptr %dp0, i64 40, i1 false)\n  br label %ret_ok\nchk_nh:\n"
                "  %is_nh = icmp eq i64 %op, 3\n  br i1 %is_nh, label %do_nh, label %chk_id\ndo_nh:\n"
                "  %nh_va = add i64 %a0, 64\n  ret i64 %nh_va\nchk_id:\n"
                "  %is_id = icmp eq i64 %op, 4\n  %has_id_out = icmp ne i64 %a1, 0\n"
                "  %do_id_st = and i1 %is_id, %has_id_out\n  br i1 %do_id_st, label %st_id, label %ret_ok\nst_id:\n"
                "  %idp = inttoptr i64 %a1 to ptr\n  store i64 1095254529, ptr %idp, align 8\n  br label %ret_ok\n"
                "ret_ok:\n  ret i64 0\n}");
        }
    }

void AArch64ToLLVMIRLiftingPass::runHorizonLoweringPasses(IRModule &M) {
        ultrs::passes::ModulePassManager mpm;
        mpm.addPass(std::make_unique<ultrs::passes::AArch64SysBarrierLoweringPass>(
            ultrs::passes::LoweringMode::UserspaceBionicSo));
        mpm.addPass(std::make_unique<ultrs::passes::GuestStackAndAlignmentPass>(true));
        // mpm.addPass(std::make_unique<ultrs::passes::NZCVDeadFlagElimPass>(true));
        mpm.run(M);
    }

    // Lift `funcs` into size-bounded chunks and hand each serialized module to
    // `on_chunk`. `tag_prefix` namespaces the chunk tags so that several
    // workers can emit into the same output directory concurrently, and only
    // the worker that owns the runtime/wrapper chunk passes emit_wrappers=true.
void AArch64ToLLVMIRLiftingPass::generateChunkedModulesRange(const std::vector<uint64_t> &funcs,
                                                             size_t chunk_limit_bytes,
                                                             const std::string &tag_prefix,
                                                             bool emit_wrappers,
                                                             const ChunkCallback &on_chunk) {
        size_t chunk_idx = 0;
        size_t funcs_done = 0;
        const size_t total_funcs = loader.closure_funcs.size();
        auto cur_mod = std::make_unique<IRModule>(cfg.prefix + "_chunk", "x86_64-pc-linux-gnu");
        std::set<uint64_t> chunk_funcs;
        size_t approx_ir_bytes = 0;

        auto flush_func_chunk = [&]() {
            if (chunk_funcs.empty()) return;
            populateModuleHeader(*cur_mod, chunk_funcs, false);
            runHorizonLoweringPasses(*cur_mod);
            char tag[64];
            std::snprintf(tag, sizeof(tag), "%schunk_%02zu", tag_prefix.c_str(), chunk_idx++);
            on_chunk(tag, *cur_mod, funcs_done, total_funcs);
            chunk_funcs.clear();
            called_guest_fns.clear();
            approx_ir_bytes = 0;
            cur_mod = std::make_unique<IRModule>(cfg.prefix + "_chunk", "x86_64-pc-linux-gnu");
        };

        for (uint64_t faddr : funcs) {
            IRFunction *fn = cur_mod->create_function(cfg.prefix + "_sub_" + hex8(faddr), faddr, faddr + 4);
            liftFunction(faddr, *cur_mod, fn);
            // The lowering passes and serialize() only read the textual
            // Instruction/Value representation, so the per-function SSA name ->
            // llvm::Value* map and synthetic SSA/literal values are dead weight
            // once lifting finishes.
            fn->ssa_values.clear();
#if defined(HORIZON2LLVM_USE_SYSTEM_LLVM_HEADERS) && HORIZON2LLVM_USE_SYSTEM_LLVM_HEADERS
            for (auto &bb : fn->blocks) {
                bb->llvm_bb = nullptr;
                for (auto &inst : bb->insts) inst.llvm_inst = nullptr;
            }
            if (fn->llvm_fn) fn->llvm_fn->deleteBody();
            fn->synthetic_ssa_vals.clear();
#else
            fn->synthetic_ssa_vals.clear();
#endif
            size_t fn_est = 0;
            for (const auto &bb : fn->blocks) fn_est += bb->insts.size() * 64;
            approx_ir_bytes += fn_est;
            chunk_funcs.insert(faddr);
            funcs_done++;
            if (chunk_limit_bytes > 0 && approx_ir_bytes > chunk_limit_bytes) {
                flush_func_chunk();
            }
        }
        flush_func_chunk();

        if (emit_wrappers) {
            // Emit runtime/wrapper chunk
            std::set<uint64_t> empty_defs;
            IRModule wrap_mod(cfg.prefix + "_wrappers", "x86_64-pc-linux-gnu");
            populateModuleHeader(wrap_mod, empty_defs, true);
            buildWrappersAndRuntime(wrap_mod);
            runHorizonLoweringPasses(wrap_mod);
            on_chunk("wrappers", wrap_mod, total_funcs, total_funcs);
        }
    }

void AArch64ToLLVMIRLiftingPass::generateChunkedModules(size_t chunk_limit_bytes, const ChunkCallback &on_chunk) {
    generateChunkedModulesRange(loader.closure_funcs, chunk_limit_bytes, "", true, on_chunk);
}

} // namespace mali_bionic
