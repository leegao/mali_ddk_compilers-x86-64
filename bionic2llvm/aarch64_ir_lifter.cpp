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
                    if (st.w_add == 0 && d_up.kind == AArch64OpcodeKind::Adr && d_up.rd == st.cur_reg) {
                        tbl_addr = d_up.adrTargetRva();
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
            bool has_lin_add = false;
            uint64_t lin_add_off = 0;
            unsigned lin_reg = tbl_reg;
            for (int64_t p = static_cast<int64_t>(ldrb_pc) - 4; p >= static_cast<int64_t>(faddr); p -= 4) {
                const uint64_t up = static_cast<uint64_t>(p);
                const auto d_up = mc_dec.decode(up, readU32(loader.elf, up));
                if (!has_lin_add && d_up.kind == AArch64OpcodeKind::AddSubImm &&
                    d_up.is_64bit && !d_up.is_sub && !d_up.sets_flags && d_up.rd == lin_reg) {
                    has_lin_add = true;
                    lin_add_off = d_up.addSubImmValue();
                    lin_reg = d_up.rn;
                    continue;
                }
                if (d_up.kind == AArch64OpcodeKind::Adrp && d_up.rd == lin_reg) {
                    tbl_addr = d_up.adrpTargetRva() + (has_lin_add ? lin_add_off : 0ULL);
                    found_tbl = true;
                    break;
                }
                if (!has_lin_add && d_up.kind == AArch64OpcodeKind::Adr && d_up.rd == lin_reg) {
                    tbl_addr = d_up.adrTargetRva();
                    found_tbl = true;
                    break;
                }
            }
        }
        if (!found_tbl) return targets;

        int max_idx = -1;
        unsigned cur_idx_reg = idx_reg;
        for (int64_t p = static_cast<int64_t>(ldrb_pc) - 4; p >= static_cast<int64_t>(faddr) && p >= static_cast<int64_t>(ldrb_pc) - 128; p -= 4) {
            const uint64_t up = static_cast<uint64_t>(p);
            const auto d_up = mc_dec.decode(up, readU32(loader.elf, up));
            // Match CMP W_idx/X_idx, #imm (SUBS WZR/XZR, Rn, #imm)
            if (d_up.kind == AArch64OpcodeKind::AddSubImm && d_up.is_sub && d_up.sets_flags &&
                d_up.rd == 31U && d_up.rn == cur_idx_reg) {
                max_idx = static_cast<int>(d_up.addSubImmValue());
                break;
            }
            // Match AND W_idx/X_idx, src, #mask (logical immediate with immr == 0 and imms < 8)
            if (d_up.kind == AArch64OpcodeKind::LogicalImm && d_up.sub_op == 0U &&
                d_up.rd == cur_idx_reg && d_up.bitfield_r == 0U && d_up.bitfield_s < 8U) {
                max_idx = (1 << (d_up.bitfield_s + 1U)) - 1;
                break;
            }
            // Follow register copy MOV Wd/Xd, Wm/Xm (ORR Wd/Xd, WZR/XZR, Wm/Xm) or ADD Wd/Xd, Wn/Xn, #0
            if (d_up.kind == AArch64OpcodeKind::LogicalShift && d_up.sub_op == 1U && !d_up.invert_rhs &&
                d_up.rn == 31U && d_up.shift_type == 0U && d_up.shift_amount == 0U && d_up.rd == cur_idx_reg) {
                cur_idx_reg = d_up.rm;
                continue;
            }
            if (d_up.kind == AArch64OpcodeKind::AddSubImm && !d_up.is_sub && !d_up.sets_flags &&
                d_up.addSubImmValue() == 0ULL && d_up.rd == cur_idx_reg) {
                cur_idx_reg = d_up.rn;
                continue;
            }
            // Stop scanning if cur_idx_reg is overwritten by an unrelated instruction.
            if (d_up.writesGpr(cur_idx_reg)) {
                break;
            }
        }
        const uint64_t base_addr = d_adr.adrTargetRva();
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
        const auto &mc_dec = AArch64MCDecoder::instance();
        for (uint64_t pc = faddr; pc < end_addr; pc += 4) {
            const auto d = mc_dec.decode(pc, readU32(loader.elf, pc));
            if (d.kind == AArch64OpcodeKind::BranchUncond && d.has_branch_target) {
                if (d.branch_target >= faddr && d.branch_target < end_addr) leaders.insert(d.branch_target);
                if (pc + 4 < end_addr) leaders.insert(pc + 4);
            } else if (d.is_conditional_branch && d.has_branch_target) {
                if (d.branch_target >= faddr && d.branch_target < end_addr) leaders.insert(d.branch_target);
                if (pc + 4 < end_addr) leaders.insert(pc + 4);
            } else if (d.kind == AArch64OpcodeKind::IndirectBranch || d.kind == AArch64OpcodeKind::Return) {
                if (d.kind == AArch64OpcodeKind::IndirectBranch) br_pcs.push_back(pc);
                if (pc + 4 < end_addr) leaders.insert(pc + 4);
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
            const auto d = mc_dec.decode(last_pc, readU32(loader.elf, last_pc));
            bool falls_through = true;
            if (d.kind == AArch64OpcodeKind::BranchUncond && d.has_branch_target) {
                if (d.branch_target >= faddr && d.branch_target < end_addr) preds[d.branch_target].push_back(bstart);
                falls_through = false;
            } else if (d.is_conditional_branch && d.has_branch_target) {
                if (d.branch_target >= faddr && d.branch_target < end_addr) preds[d.branch_target].push_back(bstart);
            } else if (d.kind == AArch64OpcodeKind::IndirectBranch || d.kind == AArch64OpcodeKind::Return) {
                falls_through = false;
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
                const unsigned br_reg = mc_dec.decode(pc, readU32(loader.elf, pc)).rn;
                bool saw_ldr = false, saw_adr = false;
                for (uint64_t back = 4; back <= 128 && pc >= faddr + back; back += 4) {
                    const auto d_back = mc_dec.decode(pc - back, readU32(loader.elf, pc - back));
                    if (d_back.kind == AArch64OpcodeKind::LoadRegOffset &&
                        (d_back.mem_access_bytes == 1U || d_back.mem_access_bytes == 2U || d_back.mem_access_bytes == 4U)) {
                        saw_ldr = true;
                    }
                    if (d_back.kind == AArch64OpcodeKind::Adr && d_back.rd == br_reg) saw_adr = true;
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

void AArch64ToLLVMIRLiftingPass::flushState(IRBuilder &builder, uint32_t gpr_mask,
                                            bool include_sp, unsigned vec_count,
                                            uint32_t used_gpr_mask) {
    const IRValue cpu = IRValue::cpu_ptr();
    for (int i = 0; i < 31; ++i) {
        if ((used_gpr_mask & (1U << i)) && (gpr_mask & (1U << i))) {
            const IRValue v = builder.CreateLoad(IRType::Int64, reg_x_alloca[i], 8, IROpTag::RawIR, "fv_x");
            const IRValue p = builder.CreateGEP_i8(cpu, static_cast<int64_t>(i * 8), "fl_x");
            builder.CreateStore(v, p, 8, IROpTag::CpuRegWrite, {}, 0, i);
        }
    }
    if (include_sp) {
        const IRValue v = builder.CreateLoad(IRType::Int64, reg_sp_alloca, 8, IROpTag::RawIR, "fv_sp");
        const IRValue p = builder.CreateGEP_i8(cpu, 248, "fl_sp");
        builder.CreateStore(v, p, 8, IROpTag::CpuRegWrite, {}, 0, 31);
    }
    if (cur_uses_vec) {
        for (unsigned i = 0; i < vec_count; ++i) {
            const IRValue v = builder.CreateLoad(IRType::Int128, reg_v_alloca[i], 16, IROpTag::RawIR, "fv_v");
            const IRValue p = builder.CreateGEP_i8(cpu, static_cast<int64_t>(272 + i * 16), "fl_v");
            builder.CreateStore(v, p, 16, IROpTag::CpuRegWrite, {}, 0, 64 + static_cast<int>(i));
        }
    }
}

void AArch64ToLLVMIRLiftingPass::reloadState(IRBuilder &builder, uint32_t gpr_mask,
                                             bool include_sp, unsigned vec_count,
                                             uint32_t used_gpr_mask) {
    const IRValue cpu = IRValue::cpu_ptr();
    for (int i = 0; i < 31; ++i) {
        if ((used_gpr_mask & (1U << i)) && (gpr_mask & (1U << i))) {
            const IRValue p = builder.CreateGEP_i8(cpu, static_cast<int64_t>(i * 8), "rl_x");
            const IRValue v = builder.CreateLoad(IRType::Int64, p, 8, IROpTag::CpuRegRead, "rv_x", {}, 0, i);
            builder.CreateStore(v, reg_x_alloca[i], 8);
        }
    }
    if (include_sp) {
        const IRValue p = builder.CreateGEP_i8(cpu, 248, "rl_sp");
        const IRValue v = builder.CreateLoad(IRType::Int64, p, 8, IROpTag::CpuRegRead, "rv_sp", {}, 0, 31);
        builder.CreateStore(v, reg_sp_alloca, 8);
    }
    if (cur_uses_vec) {
        for (unsigned i = 0; i < vec_count; ++i) {
            const IRValue p = builder.CreateGEP_i8(cpu, static_cast<int64_t>(272 + i * 16), "rl_v");
            const IRValue v = builder.CreateLoad(IRType::Int128, p, 16, IROpTag::CpuRegRead, "rv_v", {}, 0, 64 + static_cast<int>(i));
            builder.CreateStore(v, reg_v_alloca[i], 16);
        }
    }
}

bool AArch64ToLLVMIRLiftingPass::lift_instruction(IRBuilder &builder, const DecodedAArch64Insn &inst,
                                                  const FunctionLiftContext &ctx, bool &terminated) {
    switch (inst.group) {
        case AArch64InsnGroup::DataProcImm:
            return lift_dp_imm(builder, inst);
        case AArch64InsnGroup::BranchSystem:
            return lift_branch_sys(builder, inst, ctx, terminated);
        case AArch64InsnGroup::LoadStoreAtomic:
            return lift_ldst(builder, inst);
        case AArch64InsnGroup::DataProcReg:
            return lift_dp_reg(builder, inst);
        case AArch64InsnGroup::FpSimd:
            return lift_fp_simd(builder, inst);
        default:
            return false;
    }
}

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
            const uint64_t val = cfg.image_base + static_cast<uint64_t>(inst.imm);
            storeGpr(rd, IRValue::imm_u64(val), true);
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

bool AArch64ToLLVMIRLiftingPass::lift_system(IRBuilder &builder, const DecodedAArch64Insn &inst) {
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
    namespace abi = ultrs::aarch64::abi;
    const uint64_t pc = inst.pc;
    const IRValue cpu = IRValue::cpu_ptr();

    if ((inst.kind == AArch64OpcodeKind::BranchUncond || inst.kind == AArch64OpcodeKind::BranchLink) &&
        inst.has_branch_target) {
        const uint64_t target = inst.branch_target;
        if (inst.kind == AArch64OpcodeKind::BranchLink) {
            storeGpr(ultrs::aarch64::regs::LR, IRValue::imm_u64(cfg.image_base + pc + 4), true);
            if (loader.closure_plts.count(target)) {
                emitCallToTarget(target, pc);
            } else {
                flushState(builder, abi::kCallFlushGprMask, true, abi::kArgFprCount, ctx.used_gpr_mask);
                emitCallToTarget(target, pc);
                reloadState(builder, abi::kArgGprMask, false, abi::kArgFprCount, ctx.used_gpr_mask);
            }
            return true;
        }
        if (target >= ctx.faddr && target < ctx.end_addr) {
            builder.CreateBr("bb_" + hex8(target), target);
        } else {
            if (loader.closure_plts.count(target)) {
                emitCallToTarget(target, pc);
            } else {
                flushState(builder, abi::kTailCallFlushGprMask, true, abi::kPreservedAndArgFprCount, ctx.used_gpr_mask);
                emitCallToTarget(target, pc);
                reloadState(builder, abi::kArgGprMask, false, abi::kArgFprCount, ctx.used_gpr_mask);
            }
            builder.CreateBr("exit_ret", ctx.end_addr);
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
        const std::string fallthrough_lbl = (pc + 4 < ctx.end_addr) ? ("bb_" + hex8(pc + 4)) : "exit_ret";
        if (target >= ctx.faddr && target < ctx.end_addr) {
            builder.CreateCondBr(cval, "bb_" + hex8(target), fallthrough_lbl, target, pc + 4);
        } else {
            const std::string tc_lbl = "tailcall_" + hex8(pc) + "_" + std::to_string(++tmp_id);
            builder.CreateCondBr(cval, tc_lbl, fallthrough_lbl, target, pc + 4);
            IRBasicBlock *tc_bb = ctx.fn->create_block(tc_lbl, pc);
            builder.set_insert_point(tc_bb);
            if (loader.closure_plts.count(target)) {
                emitCallToTarget(target, pc);
            } else {
                flushState(builder, abi::kTailCallFlushGprMask, true, abi::kPreservedAndArgFprCount, ctx.used_gpr_mask);
                emitCallToTarget(target, pc);
                reloadState(builder, abi::kArgGprMask, false, abi::kArgFprCount, ctx.used_gpr_mask);
            }
            builder.CreateBr("exit_ret", ctx.end_addr);
        }
        terminated = true;
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::Return) {
        if (inst.is_retaa) {
            builder.CreateVoidCall("llvm.mali.arm64.retaa", {});
        }
        builder.CreateBr("exit_ret", ctx.end_addr);
        terminated = true;
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::IndirectCall) {
        const IRValue tgt = loadGpr(inst.rn, true);
        storeGpr(ultrs::aarch64::regs::LR, IRValue::imm_u64(cfg.image_base + pc + 4), true);
        flushState(builder, abi::kCallFlushGprMask, true, abi::kArgFprCount, ctx.used_gpr_mask);
        builder.CreateVoidCall(cfg.prefix + "_indirect_dispatch", {cpu, tgt}, IROpTag::IndirectCall);
        reloadState(builder, abi::kArgGprMask, false, abi::kArgFprCount, ctx.used_gpr_mask);
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::IndirectBranch) {
        const auto jtit = ctx.jtables ? ctx.jtables->find(pc) : std::map<uint64_t, std::vector<uint64_t>>::const_iterator{};
        if (ctx.jtables && jtit != ctx.jtables->end()) {
            stats.jump_tables_lowered++;
            const IRValue tgt = loadGpr(inst.rn, true);
            std::vector<std::pair<uint64_t, std::string>> cases;
            std::set<uint64_t> seen;
            for (uint64_t t_rva : jtit->second) {
                if (seen.insert(t_rva).second) {
                    cases.emplace_back(cfg.image_base + t_rva, "bb_" + hex8(t_rva));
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

    return lift_system(builder, inst);
}

bool AArch64ToLLVMIRLiftingPass::lift_ldst(IRBuilder &builder, const DecodedAArch64Insn &inst) {
    switch (inst.kind) {
        case AArch64OpcodeKind::AtomicCas:
        case AArch64OpcodeKind::AtomicLse:
        case AArch64OpcodeKind::AtomicRcpc:
        case AArch64OpcodeKind::AtomicExcl:
            return lift_ldst_atomic(builder, inst);
        case AArch64OpcodeKind::LoadStorePair:
            return lift_ldst_pair(builder, inst);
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
            builder.CreateAtomicStore(mty_t, val, ptr_v, bytes, ultrs::llvm_ir::AtomicOrdering::Release);
        } else if (inst.sub_op == 1U) {
            IRValue lv = builder.CreateAtomicLoad(mty_t, ptr_v, bytes, ultrs::llvm_ir::AtomicOrdering::Acquire);
            if (bytes < 4U) lv = builder.cast("zext", lv, IRType::Int32, "ldapur_zx");
            storeGpr(inst.rd, lv, bytes == 8U);
        } else if (inst.sub_op == 2U && bytes < 8U) {
            const IRValue lv = builder.CreateAtomicLoad(mty_t, ptr_v, bytes, ultrs::llvm_ir::AtomicOrdering::Acquire);
            storeGpr(inst.rd, builder.cast("sext", lv, IRType::Int64, "ldapurs_sx"), true);
        } else if (inst.sub_op == 3U && bytes < 4U) {
            const IRValue lv = builder.CreateAtomicLoad(mty_t, ptr_v, bytes, ultrs::llvm_ir::AtomicOrdering::Acquire);
            storeGpr(inst.rd, builder.cast("sext", lv, IRType::Int32, "ldapursw_sx"), false);
        }
        return true;
    }

    // AtomicExcl: LDAR / STLR / LDAXR / STLXR / LDXR / STXR / LDAPR
    const IRValue addr_val = loadGprOrSp(inst.rn, true);
    const IRValue ptr_v = builder.CreateIntToPtr(addr_val, "at_ptr");
    if (inst.is_load) {
        IRValue lv = builder.CreateAtomicLoad(mty_t, ptr_v, bytes, ultrs::llvm_ir::AtomicOrdering::Acquire);
        if (bytes < 4U) lv = builder.cast("zext", lv, IRType::Int32, "ldar_zx");
        storeGpr(inst.rd, lv, bytes == 8U);
    } else {
        IRValue val = loadGpr(inst.rd, bytes == 8U);
        if (bytes < 4U) val = builder.cast("trunc", val, mty_t, "stlr_tr");
        builder.CreateAtomicStore(mty_t, val, ptr_v, bytes, ultrs::llvm_ir::AtomicOrdering::Release);
        if (inst.sub_op == 0U) { // exclusive store status register = 0 (success)
            storeGpr(inst.rm, IRValue::imm(IRType::Int32, 0), false);
        }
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
        // Single-lane LD1 {vT}[lane]
        const IRType vty_t = vecIntTypeFor(16U / esz, esz * 8U);
        const IRType ety_t = intTypeForBytes(esz);
        const IRValue elem = emitGuestLoad(ety_t, addr_val, inst.pc, 1);
        const IRValue cur_v = loadVec(inst.rd, vty_t);
        storeVec(inst.rd, builder.CreateInsertElement(vty_t, cur_v, elem, inst.vec_lane_idx, "ld1_v"), false);
        if (inst.is_post_index) {
            const IRValue delta = (inst.rm == 31U) ? IRValue::imm_u64(esz) : loadGpr(inst.rm, true);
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
                res = builder.binop("add", ty_t, n, IRValue::imm(ty_t, 0), "dp1");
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
            }
            return true;
        }
        default:
            return false;
    }
}

void AArch64ToLLVMIRLiftingPass::liftFunction(uint64_t faddr, IRModule &M, IRFunction *fn) {
        (void)M;
        namespace abi = ultrs::aarch64::abi;
        stats.total_functions++;
        uint64_t fsize = loader.getFuncExtent(faddr);
        if (fsize == 0) fsize = 4;
        const uint64_t end_addr = faddr + fsize;

        const auto &mc_dec = AArch64MCDecoder::instance();
        const size_t num_insns = static_cast<size_t>((end_addr - faddr) / 4);
        std::vector<DecodedAArch64Insn> decoded_insns;
        decoded_insns.reserve(num_insns);

        std::set<uint64_t> leaders = {faddr};
        std::vector<uint64_t> br_pcs;
        bool uses_vec = false;
        uint32_t used_gpr_mask = (1U << ultrs::aarch64::regs::X0) | (1U << ultrs::aarch64::regs::LR);

        for (uint64_t pc = faddr; pc < end_addr; pc += 4) {
            const uint32_t insn = readInsnResolveVeneer(pc);
            decoded_insns.push_back(mc_dec.decode(pc, insn));
            const auto &d = decoded_insns.back();

            if (d.uses_vec_or_fp) {
                uses_vec = true;
            }
            used_gpr_mask |= (d.gpr_def_mask | d.gpr_use_mask) & 0x7FFFFFFFU;

            if (d.kind == AArch64OpcodeKind::BranchLink || d.kind == AArch64OpcodeKind::BranchUncond) {
                if (d.has_branch_target && loader.closure_plts.count(d.branch_target)) {
                    used_gpr_mask |= abi::kArgGprMask;
                }
            }

            if (d.kind == AArch64OpcodeKind::BranchUncond && d.has_branch_target) {
                if (d.branch_target >= faddr && d.branch_target < end_addr) leaders.insert(d.branch_target);
                if (pc + 4 < end_addr) leaders.insert(pc + 4);
            } else if (d.is_conditional_branch && d.has_branch_target) {
                if (d.branch_target >= faddr && d.branch_target < end_addr) leaders.insert(d.branch_target);
                if (pc + 4 < end_addr) leaders.insert(pc + 4);
            } else if (d.kind == AArch64OpcodeKind::IndirectBranch || d.kind == AArch64OpcodeKind::Return) {
                if (d.kind == AArch64OpcodeKind::IndirectBranch) br_pcs.push_back(pc);
                if (pc + 4 < end_addr) leaders.insert(pc + 4);
            }
        }
        cur_uses_vec = uses_vec;

        // Build CFG predecessor map for multi-BB jump table recovery.
        std::vector<uint64_t> cfg_leaders(leaders.begin(), leaders.end());
        std::map<uint64_t, std::vector<uint64_t>> preds;
        if (!br_pcs.empty()) {
            for (size_t i = 0; i < cfg_leaders.size(); ++i) {
                const uint64_t bstart = cfg_leaders[i];
                const uint64_t bend = (i + 1 < cfg_leaders.size()) ? cfg_leaders[i + 1] : end_addr;
                if (bend <= bstart) continue;
                const uint64_t last_pc = bend - 4;
                const auto &d = decoded_insns[static_cast<size_t>((last_pc - faddr) / 4)];
                bool falls_through = true;
                if (d.kind == AArch64OpcodeKind::BranchUncond && d.has_branch_target) {
                    if (d.branch_target >= faddr && d.branch_target < end_addr) preds[d.branch_target].push_back(bstart);
                    falls_through = false;
                } else if (d.is_conditional_branch && d.has_branch_target) {
                    if (d.branch_target >= faddr && d.branch_target < end_addr) preds[d.branch_target].push_back(bstart);
                } else if (d.kind == AArch64OpcodeKind::IndirectBranch || d.kind == AArch64OpcodeKind::Return) {
                    falls_through = false;
                }
                if (falls_through && bend < end_addr) {
                    preds[bend].push_back(bstart);
                }
            }
        }

        std::map<uint64_t, std::vector<uint64_t>> jtables;
        for (uint64_t bpc : br_pcs) {
            auto tgts = detectPicJumpTable(faddr, end_addr, bpc, cfg_leaders, preds);
            if (!tgts.empty()) {
                jtables[bpc] = tgts;
                for (uint64_t t : tgts) leaders.insert(t);
            }
        }

        const std::vector<uint64_t> sorted_leaders(leaders.begin(), leaders.end());
        IRBasicBlock *entry_bb = fn->create_block("entry", faddr);
        B = std::make_unique<IRBuilder>(fn, entry_bb);

        for (int i = 0; i < 31; ++i) {
            if (used_gpr_mask & (1U << i)) {
                reg_x_alloca[i] = B->CreateNamedAlloca(IRType::Int64, "reg_x" + std::to_string(i), 8);
            } else {
                reg_x_alloca[i] = IRValue();
            }
        }
        reg_sp_alloca = B->CreateNamedAlloca(IRType::Int64, "reg_sp", 8);
        if (uses_vec) {
            for (int i = 0; i < 32; ++i) {
                reg_v_alloca[i] = B->CreateNamedAlloca(IRType::Int128, "reg_v" + std::to_string(i), 16);
            }
        } else {
            for (int i = 0; i < 32; ++i) reg_v_alloca[i] = IRValue();
        }
        flag_n_alloca = B->CreateNamedAlloca(IRType::Int1, "flag_n", 1);
        flag_z_alloca = B->CreateNamedAlloca(IRType::Int1, "flag_z", 1);
        flag_c_alloca = B->CreateNamedAlloca(IRType::Int1, "flag_c", 1);
        flag_v_alloca = B->CreateNamedAlloca(IRType::Int1, "flag_v", 1);
        B->CreateStore(IRValue::imm(IRType::Int1, 0), flag_n_alloca, 1);
        B->CreateStore(IRValue::imm(IRType::Int1, 0), flag_z_alloca, 1);
        B->CreateStore(IRValue::imm(IRType::Int1, 0), flag_c_alloca, 1);
        B->CreateStore(IRValue::imm(IRType::Int1, 0), flag_v_alloca, 1);

        reloadState(*B, abi::kTailCallFlushGprMask, true, abi::kPreservedAndArgFprCount, used_gpr_mask);

        const IRValue cpu = IRValue::cpu_ptr();
        if (cfg.is_jit_module) {
            B->CreateVoidCall("mali_jit_on_enter", {cpu, IRValue::imm_u64(faddr)});
        }
        std::string bb_trace_flag_reg;
        if (instrument_calls) {
            B->CreateVoidCall("aot_so_trace_fn_enter",
                              {cpu, IRValue::imm_u64(cfg.image_base + faddr),
                               IRValue::global_sym("@." + cfg.prefix + "_fn_str_" + hex8(faddr))});
            const std::string tr_val = fn->next_reg("bb_tr_v");
            const std::string tr_eq  = fn->next_reg("bb_tr_eq");
            const std::string tr_all = fn->next_reg("bb_tr_all");
            bb_trace_flag_reg  = fn->next_reg("bb_tr_on");
            B->emit_raw(tr_val + " = load i64, ptr @g_aot_so_trace_bb_target, align 8");
            B->emit_raw(tr_eq + " = icmp eq i64 " + tr_val + ", " + std::to_string(cfg.image_base + faddr));
            B->emit_raw(tr_all + " = icmp eq i64 " + tr_val + ", -1");
            B->emit_raw(bb_trace_flag_reg + " = or i1 " + tr_eq + ", " + tr_all);
        }
        B->CreateBr("bb_" + hex8(faddr), faddr);

        FunctionLiftContext ctx;
        ctx.fn = fn;
        ctx.faddr = faddr;
        ctx.end_addr = end_addr;
        ctx.used_gpr_mask = used_gpr_mask;
        ctx.jtables = &jtables;

        for (size_t bi = 0; bi < sorted_leaders.size(); ++bi) {
            const uint64_t b_start = sorted_leaders[bi];
            const uint64_t b_stop = (bi + 1 < sorted_leaders.size()) ? sorted_leaders[bi + 1] : end_addr;
            ctx.b_stop = b_stop;
            IRBasicBlock *cur_bb = fn->create_block("bb_" + hex8(b_start), b_start);
            B->set_insert_point(cur_bb);
            if (instrument_calls) {
                const std::string tr_lbl = "bb_" + hex8(b_start) + "_tr";
                const std::string body_lbl = "bb_" + hex8(b_start) + "_body";
                B->emit_raw("br i1 " + bb_trace_flag_reg + ", label %" + tr_lbl + ", label %" + body_lbl, IROpTag::CondBranch);
                IRBasicBlock *tr_bb = fn->create_block(tr_lbl, b_start);
                B->set_insert_point(tr_bb);
                flushState(*B, abi::kTraceGprMask, true, 0, used_gpr_mask);
                B->CreateVoidCall("aot_so_trace_bb",
                                  {cpu, IRValue::imm_u64(cfg.image_base + faddr),
                                   IRValue::imm_u64(cfg.image_base + b_start)});
                B->CreateBr(body_lbl, b_start);
                cur_bb = fn->create_block(body_lbl, b_start);
                B->set_insert_point(cur_bb);
            }

            bool terminated = false;
            for (uint64_t pc = b_start; pc < b_stop; pc += 4) {
                stats.total_instructions++;
                const auto &d = decoded_insns[static_cast<size_t>((pc - faddr) / 4)];
                lift_instruction(*B, d, ctx, terminated);
                if (terminated) break;
            }

            if (!terminated) {
                if (b_stop < end_addr) B->CreateBr("bb_" + hex8(b_stop), b_stop);
                else B->CreateBr("exit_ret", end_addr);
            }
        }

        IRBasicBlock *exit_bb = fn->create_block("exit_ret", end_addr);
        B->set_insert_point(exit_bb);
        flushState(*B, abi::kArgGprMask, true, abi::kArgFprCount, used_gpr_mask);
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
            "declare <8 x i8> @llvm.sadd.sat.v8i8(<8 x i8>, <8 x i8>)",
            "declare <16 x i8> @llvm.sadd.sat.v16i8(<16 x i8>, <16 x i8>)",
            "declare <4 x i16> @llvm.sadd.sat.v4i16(<4 x i16>, <4 x i16>)",
            "declare <8 x i16> @llvm.sadd.sat.v8i16(<8 x i16>, <8 x i16>)",
            "declare <2 x i32> @llvm.sadd.sat.v2i32(<2 x i32>, <2 x i32>)",
            "declare <4 x i32> @llvm.sadd.sat.v4i32(<4 x i32>, <4 x i32>)",
            "declare <2 x i64> @llvm.sadd.sat.v2i64(<2 x i64>, <2 x i64>)",
            "declare <8 x i8> @llvm.uadd.sat.v8i8(<8 x i8>, <8 x i8>)",
            "declare <16 x i8> @llvm.uadd.sat.v16i8(<16 x i8>, <16 x i8>)",
            "declare <4 x i16> @llvm.uadd.sat.v4i16(<4 x i16>, <4 x i16>)",
            "declare <8 x i16> @llvm.uadd.sat.v8i16(<8 x i16>, <8 x i16>)",
            "declare <2 x i32> @llvm.uadd.sat.v2i32(<2 x i32>, <2 x i32>)",
            "declare <4 x i32> @llvm.uadd.sat.v4i32(<4 x i32>, <4 x i32>)",
            "declare <2 x i64> @llvm.uadd.sat.v2i64(<2 x i64>, <2 x i64>)",
            "declare <8 x i8> @llvm.ssub.sat.v8i8(<8 x i8>, <8 x i8>)",
            "declare <16 x i8> @llvm.ssub.sat.v16i8(<16 x i8>, <16 x i8>)",
            "declare <4 x i16> @llvm.ssub.sat.v4i16(<4 x i16>, <4 x i16>)",
            "declare <8 x i16> @llvm.ssub.sat.v8i16(<8 x i16>, <8 x i16>)",
            "declare <2 x i32> @llvm.ssub.sat.v2i32(<2 x i32>, <2 x i32>)",
            "declare <4 x i32> @llvm.ssub.sat.v4i32(<4 x i32>, <4 x i32>)",
            "declare <2 x i64> @llvm.ssub.sat.v2i64(<2 x i64>, <2 x i64>)",
            "declare <8 x i8> @llvm.usub.sat.v8i8(<8 x i8>, <8 x i8>)",
            "declare <16 x i8> @llvm.usub.sat.v16i8(<16 x i8>, <16 x i8>)",
            "declare <4 x i16> @llvm.usub.sat.v4i16(<4 x i16>, <4 x i16>)",
            "declare <8 x i16> @llvm.usub.sat.v8i16(<8 x i16>, <8 x i16>)",
            "declare <2 x i32> @llvm.usub.sat.v2i32(<2 x i32>, <2 x i32>)",
            "declare <4 x i32> @llvm.usub.sat.v4i32(<4 x i32>, <4 x i32>)",
            "declare <2 x i64> @llvm.usub.sat.v2i64(<2 x i64>, <2 x i64>)",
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
