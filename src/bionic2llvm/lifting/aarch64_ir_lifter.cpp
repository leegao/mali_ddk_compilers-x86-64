#include "lifting/aarch64_ir_lifter.hpp"
#include "aot_cpu_state.h"
#include <cstddef>

#include "aarch64_mc_decoder.hpp"
#include "lowering/passes.hpp"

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

namespace {

// Adapts ELF64LoaderAndCallGraphPass (ET_DYN .so) to AArch64GuestImageView,
// transparently inlining Cortex-A53 Erratum 843419 2-instruction veneers.
class SoGuestImageView final : public AArch64GuestImageView {
public:
    explicit SoGuestImageView(const ELF64LoaderAndCallGraphPass &ld) : ld_(ld) {}

    bool readLiteralBytes(uint64_t va, void *out, size_t size) const override {
        if (!out || size == 0 || va > ld_.elf.size() || size > ld_.elf.size() - va) return false;
        std::memcpy(out, ld_.elf.data() + va, size);
        return true;
    }

    uint32_t readInsn(uint64_t pc) const override {
        const uint32_t insn = readU32(ld_.elf, pc);
        const auto &mc_dec = AArch64MCDecoder::instance();
        const auto d = mc_dec.decode(pc, insn);
        if (d.kind == AArch64OpcodeKind::BranchUncond && d.has_branch_target) {
            const uint64_t tgt = d.branch_target;
            if (tgt != pc && tgt + 8 <= ld_.elf.size()) {
                const auto d1 = mc_dec.decode(tgt + 4, readU32(ld_.elf, tgt + 4));
                if (d1.kind == AArch64OpcodeKind::BranchUncond && d1.has_branch_target && d1.branch_target == pc + 4) {
                    const uint32_t v0 = readU32(ld_.elf, tgt);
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

    uint64_t getFuncExtent(uint64_t faddr) const override {
        return ld_.getFuncExtent(faddr);
    }

    uint64_t findFuncStart(uint64_t addr) const override {
        return ld_.findFuncStart(addr);
    }

    std::string getFuncName(uint64_t faddr) const override {
        auto it = ld_.func_by_addr.find(faddr);
        return (it != ld_.func_by_addr.end()) ? it->second.first : "";
    }

    std::vector<uint64_t> detectJumpTable(
        uint64_t faddr, uint64_t end_addr, uint64_t pc,
        const std::vector<uint64_t> &sorted_leaders,
        const std::map<uint64_t, std::vector<uint64_t>> &preds) const override {
        return mali_bionic::detectPicJumpTable(ld_, faddr, end_addr, pc, sorted_leaders, preds);
    }

private:
    const ELF64LoaderAndCallGraphPass &ld_;
};

} // namespace

AArch64ToLLVMIRLiftingPass::AArch64ToLLVMIRLiftingPass(const ELF64LoaderAndCallGraphPass &ld,
                                                       const LifterConfig &config,
                                                       const std::map<std::string, size_t> &plt_idx,
                                                       bool inst_calls)
        : so_loader(&ld),
          cfg(config),
          plt_index_map(&plt_idx),
          func_set(ld.closure_funcs.begin(), ld.closure_funcs.end()),
          instrument_calls(inst_calls),
          owned_image_view_(std::make_unique<SoGuestImageView>(ld)),
          owned_foreign_reg_(std::make_unique<ForeignFunctionRegistry>(
              ForeignFunctionRegistry::forBionicSo(ld.closure_plts, plt_idx, &config.plt_symbol_overrides))) {
        image_view = owned_image_view_.get();
        foreign_reg = owned_foreign_reg_.get();
        stats.total_functions = static_cast<int>(ld.closure_funcs.size());
    }

AArch64ToLLVMIRLiftingPass::AArch64ToLLVMIRLiftingPass(const AArch64GuestImageView &img,
                                                       const LifterConfig &config,
                                                       const ForeignFunctionRegistry &foreign,
                                                       AArch64LifterPlugin *lifter_plugin,
                                                       bool inst_calls)
        : so_loader(nullptr),
          image_view(&img),
          foreign_reg(&foreign),
          plugin(lifter_plugin),
          cfg(config),
          plt_index_map(nullptr),
          instrument_calls(inst_calls) {}

AArch64ToLLVMIRLiftingPass::~AArch64ToLLVMIRLiftingPass() = default;

std::string AArch64ToLLVMIRLiftingPass::bbLabel(uint64_t pc) const {
    return plugin ? plugin->formatBlockLabel(pc) : ("bb_" + hex8(pc));
}

LifterEmitContext AArch64ToLLVMIRLiftingPass::makeEmitContext(const FunctionLiftContext &ctx) {
    LifterEmitContext ec;
    ec.builder = B.get();
    ec.fn = ctx.fn;
    ec.cfg = &cfg;
    ec.foreign_reg = foreign_reg;
    ec.faddr = ctx.faddr;
    ec.end_addr = ctx.end_addr;
    ec.b_stop = ctx.b_stop;
    ec.used_gpr_mask = ctx.used_gpr_mask;
    ec.cur_uses_vec = cur_uses_vec;
    ec.instrument_calls = instrument_calls;
    ec.jtables = ctx.jtables;
    ec.valid_pcs = ctx.valid_pcs;
    ec.load_gpr = [this](unsigned r, bool is64) { return loadGpr(r, is64); };
    ec.load_gpr_or_sp = [this](unsigned r, bool is64) { return loadGprOrSp(r, is64); };
    ec.store_gpr = [this](unsigned r, const IRValue &v, bool is64) { storeGpr(r, v, is64); };
    ec.store_gpr_or_sp = [this](unsigned r, const IRValue &v, bool is64) { storeGprOrSp(r, v, is64); };
    ec.flush_state = [this, mask = ctx.used_gpr_mask](uint32_t gpr_mask, bool include_sp, unsigned vec_count) {
        flushState(*B, gpr_mask, include_sp, vec_count, mask);
    };
    ec.reload_state = [this, mask = ctx.used_gpr_mask](uint32_t gpr_mask, bool include_sp, unsigned vec_count) {
        reloadState(*B, gpr_mask, include_sp, vec_count, mask);
    };
    ec.bb_label_for_pc = [this](uint64_t pc) { return bbLabel(pc); };
    return ec;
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

void AArch64ToLLVMIRLiftingPass::emitBionicPltCall(const ForeignCallTarget &target) {
        IRValue cpu = IRValue::cpu_ptr();
        for (unsigned r = 0; r <= 8; ++r) {
            IRValue rv = loadGpr(r, true);
            IRValue rp = B->CreateGEP_i8(cpu, static_cast<int64_t>(offsetof(AOTCPUState, x) + r * sizeof(AOTCPUState::x[0])), "plt_in");
            B->CreateStore(rv, rp, 8);
        }
        {
            IRValue lr_v = loadGpr(30, true);
            IRValue lr_p = B->CreateGEP_i8(cpu, static_cast<int64_t>(offsetof(AOTCPUState, x) + 30U * sizeof(AOTCPUState::x[0])), "plt_lr");
            B->CreateStore(lr_v, lr_p, 8);
            IRValue sp_v = B->CreateLoad(IRType::Int64, reg_sp_alloca, 8, IROpTag::CpuRegRead, "plt_spv", {}, 0, 31);
            IRValue sp_p = B->CreateGEP_i8(cpu, static_cast<int64_t>(offsetof(AOTCPUState, sp)), "plt_spp");
            B->CreateStore(sp_v, sp_p, 8);
        }
        if (cur_uses_vec) {
            for (unsigned r = 0; r < 8; ++r) {
                IRValue vv = B->CreateLoad(IRType::Int128, reg_v_alloca[r], 16, IROpTag::CpuRegRead, "plt_vin", {}, 0, 64 + static_cast<int>(r));
                IRValue pv = B->CreateGEP_i8(cpu, static_cast<int64_t>(offsetof(AOTCPUState, v) + r * sizeof(AOTCPUState::v[0])), "plt_vptr");
                B->CreateStore(vv, pv, 16);
            }
        }
        if (target.kind == ForeignCallKind::BionicIndexedPlt) {
            IRValue slot_p = B->CreateGEP_ptr(IRValue::global_sym(cfg.plt_table_name), IRValue::imm_u64(target.table_index), "plt_slot");
            IRValue fn_p = B->CreateLoad(IRType::Pointer, slot_p, 8, IROpTag::RawIR, "plt_fn");
            B->CreateVoidCallPtr(fn_p, {cpu}, IROpTag::IndirectCall);
        } else {
            B->CreateVoidCall(target.ir_symbol, {cpu}, IROpTag::IndirectCall);
        }
        if (cur_uses_vec) {
            IRValue pv0 = B->CreateGEP_i8(cpu, static_cast<int64_t>(offsetof(AOTCPUState, v)), "plt_vout");
            IRValue vv0 = B->CreateLoad(IRType::Int128, pv0, 16, IROpTag::RawIR, "plt_vres");
            B->CreateStore(vv0, reg_v_alloca[0], 16, IROpTag::CpuRegWrite, {}, 0, 64);
        }
        for (unsigned r = 0; r < 2; ++r) {
            IRValue ro_p = B->CreateGEP_i8(cpu, static_cast<int64_t>(offsetof(AOTCPUState, x) + r * sizeof(AOTCPUState::x[0])), "plt_out");
            IRValue ro_v = B->CreateLoad(IRType::Int64, ro_p, 8, IROpTag::RawIR, "plt_res");
            storeGpr(r, ro_v, true);
        }
    }

void AArch64ToLLVMIRLiftingPass::emitCallToTarget(uint64_t target_rva, uint64_t pc) {
        if (const ForeignCallTarget *ft = foreign_reg ? foreign_reg->lookupByRva(target_rva) : nullptr) {
            emitBionicPltCall(*ft);
        } else if (func_set.count(target_rva) || (cfg.is_jit_module && cfg.aot_known_funcs.count(target_rva))) {
            called_guest_fns.insert(target_rva);
            B->CreateDirectCall(cfg.prefix + "_sub_" + hex8(target_rva), pc, target_rva);
        } else {
            uint64_t fst = image_view ? image_view->findFuncStart(target_rva) : 0ULL;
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

std::vector<uint64_t> AArch64ToLLVMIRLiftingPass::detectPicJumpTable(
        uint64_t faddr, uint64_t end_addr, uint64_t pc,
        const std::vector<uint64_t> &sorted_leaders,
        const std::map<uint64_t, std::vector<uint64_t>> &preds) {
    return image_view ? image_view->detectJumpTable(faddr, end_addr, pc, sorted_leaders, preds)
                      : std::vector<uint64_t>{};
}

std::vector<AArch64ToLLVMIRLiftingPass::JtVerifyFinding>
AArch64ToLLVMIRLiftingPass::verifyJumpTablesInFunction(uint64_t faddr) {
    return so_loader ? mali_bionic::verifyJumpTablesInFunction(*so_loader, faddr)
                     : std::vector<JtVerifyFinding>{};
}

uint32_t AArch64ToLLVMIRLiftingPass::readInsnResolveVeneer(uint64_t pc) const {
    return image_view ? image_view->readInsn(pc) : 0xD503201FU;
}

void AArch64ToLLVMIRLiftingPass::flushState(IRBuilder &builder, uint32_t gpr_mask,
                                            bool include_sp, unsigned vec_count,
                                            uint32_t used_gpr_mask) {
    const IRValue cpu = IRValue::cpu_ptr();
    for (int i = 0; i < 31; ++i) {
        if ((used_gpr_mask & (1U << i)) && (gpr_mask & (1U << i))) {
            const IRValue v = builder.CreateLoad(IRType::Int64, reg_x_alloca[i], 8, IROpTag::RawIR, "fv_x");
            const IRValue p = builder.CreateGEP_i8(cpu, static_cast<int64_t>(offsetof(AOTCPUState, x) + i * sizeof(AOTCPUState::x[0])), "fl_x");
            builder.CreateStore(v, p, 8, IROpTag::CpuRegWrite, {}, 0, i);
        }
    }
    if (include_sp) {
        const IRValue v = builder.CreateLoad(IRType::Int64, reg_sp_alloca, 8, IROpTag::RawIR, "fv_sp");
        const IRValue p = builder.CreateGEP_i8(cpu, static_cast<int64_t>(offsetof(AOTCPUState, sp)), "fl_sp");
        builder.CreateStore(v, p, 8, IROpTag::CpuRegWrite, {}, 0, 31);
    }
    if (cur_uses_vec) {
        for (unsigned i = 0; i < vec_count; ++i) {
            const IRValue v = builder.CreateLoad(IRType::Int128, reg_v_alloca[i], 16, IROpTag::RawIR, "fv_v");
            const IRValue p = builder.CreateGEP_i8(cpu, static_cast<int64_t>(offsetof(AOTCPUState, v) + i * sizeof(AOTCPUState::v[0])), "fl_v");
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
            const IRValue p = builder.CreateGEP_i8(cpu, static_cast<int64_t>(offsetof(AOTCPUState, x) + i * sizeof(AOTCPUState::x[0])), "rl_x");
            const IRValue v = builder.CreateLoad(IRType::Int64, p, 8, IROpTag::CpuRegRead, "rv_x", {}, 0, i);
            builder.CreateStore(v, reg_x_alloca[i], 8);
        }
    }
    if (include_sp) {
        const IRValue p = builder.CreateGEP_i8(cpu, static_cast<int64_t>(offsetof(AOTCPUState, sp)), "rl_sp");
        const IRValue v = builder.CreateLoad(IRType::Int64, p, 8, IROpTag::CpuRegRead, "rv_sp", {}, 0, 31);
        builder.CreateStore(v, reg_sp_alloca, 8);
    }
    if (cur_uses_vec) {
        for (unsigned i = 0; i < vec_count; ++i) {
            const IRValue p = builder.CreateGEP_i8(cpu, static_cast<int64_t>(offsetof(AOTCPUState, v) + i * sizeof(AOTCPUState::v[0])), "rl_v");
            const IRValue v = builder.CreateLoad(IRType::Int128, p, 16, IROpTag::CpuRegRead, "rv_v", {}, 0, 64 + static_cast<int>(i));
            builder.CreateStore(v, reg_v_alloca[i], 16);
        }
    }
}

bool AArch64ToLLVMIRLiftingPass::lift_instruction(IRBuilder &builder, const DecodedAArch64Insn &inst,
                                                  const FunctionLiftContext &ctx, bool &terminated) {
    if (plugin) {
        LifterEmitContext ec = makeEmitContext(ctx);
        if (plugin->tryLiftInstruction(ec, inst, terminated)) {
            return true;
        }
    }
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

void AArch64ToLLVMIRLiftingPass::liftFunction(uint64_t faddr, IRModule &M, IRFunction *fn) {
        (void)M;
        namespace abi = mali_bionic::lifter::abi;
        stats.total_functions++;
        uint64_t fsize = image_view ? image_view->getFuncExtent(faddr) : 4ULL;
        if (fsize == 0) fsize = 4;
        const uint64_t end_addr = faddr + fsize;

        const auto &mc_dec = AArch64MCDecoder::instance();
        const size_t num_insns = static_cast<size_t>((end_addr - faddr) / 4);
        std::vector<DecodedAArch64Insn> decoded_insns;
        decoded_insns.reserve(num_insns);

        std::set<uint64_t> valid_pcs;
        std::set<uint64_t> leaders = {faddr};
        std::vector<uint64_t> br_pcs;
        bool uses_vec = false;
        uint32_t used_gpr_mask = (1U << mali_bionic::lifter::regs::X0) | (1U << mali_bionic::lifter::regs::LR);

        for (uint64_t pc = faddr; pc < end_addr; pc += 4) {
            valid_pcs.insert(pc);
            const uint32_t insn = readInsnResolveVeneer(pc);
            decoded_insns.push_back(mc_dec.decode(pc, insn));
            const auto &d = decoded_insns.back();

            if (d.uses_vec_or_fp) {
                uses_vec = true;
            }
            used_gpr_mask |= (d.gpr_def_mask | d.gpr_use_mask) & 0x7FFFFFFFU;

            if (d.kind == AArch64OpcodeKind::BranchLink || d.kind == AArch64OpcodeKind::BranchUncond) {
                if (d.has_branch_target && foreign_reg && foreign_reg->hasRva(d.branch_target)) {
                    used_gpr_mask |= abi::kArgGprMask;
                }
            }

            if (d.kind == AArch64OpcodeKind::BranchUncond && d.has_branch_target) {
                if (d.branch_target >= faddr && d.branch_target < end_addr) leaders.insert(d.branch_target);
                if (pc + 4 < end_addr) leaders.insert(pc + 4);
            } else if (d.is_conditional_branch && d.has_branch_target) {
                if (d.branch_target >= faddr && d.branch_target < end_addr) leaders.insert(d.branch_target);
                if (pc + 4 < end_addr) leaders.insert(pc + 4);
            } else if (d.kind == AArch64OpcodeKind::IndirectBranch || d.kind == AArch64OpcodeKind::Return ||
                       (plugin && d.kind == AArch64OpcodeKind::Brk)) {
                if (d.kind == AArch64OpcodeKind::IndirectBranch) br_pcs.push_back(pc);
                if (pc + 4 < end_addr) leaders.insert(pc + 4);
            }
        }
        cur_uses_vec = uses_vec;

        if (plugin && plugin->forceFullIndirectDispatch()) {
            leaders = valid_pcs;
        }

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
            } else if (plugin) {
                // Fallback for unresolved indirect branches in kernel modules: allow
                // dispatching to any known block leader in the function.
                jtables[bpc].assign(leaders.begin(), leaders.end());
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

        const uint32_t entry_mask = plugin ? plugin->entryReloadGprMask() : abi::kTailCallFlushGprMask;
        reloadState(*B, entry_mask, true, abi::kPreservedAndArgFprCount, used_gpr_mask);

        FunctionLiftContext ctx;
        ctx.fn = fn;
        ctx.faddr = faddr;
        ctx.end_addr = end_addr;
        ctx.used_gpr_mask = used_gpr_mask;
        ctx.jtables = &jtables;
        ctx.valid_pcs = &valid_pcs;

        const IRValue cpu = IRValue::cpu_ptr();
        IRValue bb_trace_flag;
        const bool emit_so_instrument = instrument_calls && (!plugin || !plugin->handlesCallInstrumentation());
        if (plugin) {
            LifterEmitContext ec = makeEmitContext(ctx);
            plugin->onFunctionEntry(ec, faddr, image_view ? image_view->getFuncName(faddr) : "");
        } else if (cfg.is_jit_module) {
            B->CreateVoidCall("mali_jit_on_enter", {cpu, IRValue::imm_u64(faddr)});
        }
        if (emit_so_instrument) {
            B->CreateVoidCall("aot_so_trace_fn_enter",
                              {cpu, IRValue::imm_u64(cfg.image_base + faddr),
                               IRValue::global_sym("@." + cfg.prefix + "_fn_str_" + hex8(faddr))});
            const IRValue tr_val = B->CreateLoad(
                IRType::Int64, IRValue::global_sym("@g_aot_so_trace_bb_target"), 8, IROpTag::RawIR, "bb_tr_v");
            const IRValue tr_eq = B->CreateICmpEQ(
                IRType::Int64, tr_val, IRValue::imm_u64(cfg.image_base + faddr), "bb_tr_eq");
            const IRValue tr_all = B->CreateICmpEQ(
                IRType::Int64, tr_val, IRValue::imm(IRType::Int64, -1), "bb_tr_all");
            bb_trace_flag = B->CreateOr(IRType::Int1, tr_eq, tr_all);
        }
        B->CreateBr(bbLabel(faddr), faddr);

        for (size_t bi = 0; bi < sorted_leaders.size(); ++bi) {
            const uint64_t b_start = sorted_leaders[bi];
            const uint64_t b_stop = (bi + 1 < sorted_leaders.size()) ? sorted_leaders[bi + 1] : end_addr;
            ctx.b_stop = b_stop;
            IRBasicBlock *cur_bb = fn->create_block(bbLabel(b_start), b_start);
            B->set_insert_point(cur_bb);
            if (plugin) {
                LifterEmitContext ec = makeEmitContext(ctx);
                plugin->onBasicBlockStart(ec, b_start);
            }
            if (emit_so_instrument) {
                const std::string tr_lbl = bbLabel(b_start) + "_tr";
                const std::string body_lbl = bbLabel(b_start) + "_body";
                B->CreateCondBr(bb_trace_flag, tr_lbl, body_lbl);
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
                if (plugin) {
                    LifterEmitContext ec = makeEmitContext(ctx);
                    plugin->onInstructionLifted(ec, d);
                }
                lift_instruction(*B, d, ctx, terminated);
                if (terminated) break;
            }

            if (!terminated) {
                if (plugin) {
                    LifterEmitContext ec = makeEmitContext(ctx);
                    plugin->onBeforeBlockTerminator(ec);
                }
                if (b_stop < end_addr) B->CreateBr(bbLabel(b_stop), b_stop);
                else B->CreateBr("exit_ret", end_addr);
            }
        }

        IRBasicBlock *exit_bb = fn->create_block("exit_ret", end_addr);
        B->set_insert_point(exit_bb);
        bool exit_handled = false;
        if (plugin) {
            LifterEmitContext ec = makeEmitContext(ctx);
            exit_handled = plugin->tryEmitFunctionExit(ec, faddr, end_addr);
        }
        if (!exit_handled) {
            flushState(*B, abi::kArgGprMask, true, abi::kArgFprCount, used_gpr_mask);
            if (instrument_calls) {
                B->CreateVoidCall("aot_so_trace_fn_exit",
                                  {cpu, IRValue::imm_u64(cfg.image_base + faddr),
                                   IRValue::global_sym("@." + cfg.prefix + "_fn_str_" + hex8(faddr))});
            }
            B->CreateRetVoid(end_addr);
        }
    }

void AArch64ToLLVMIRLiftingPass::populateModuleHeader(IRModule &M, const std::set<uint64_t> &defined_funcs, bool is_runtime_chunk) {
        M.emit_debug_info = !is_runtime_chunk && cfg.emit_debug_info;
        M.debug_default_file = cfg.is_libcpp ? "libc++_shared.so" : "libGLES_mali.so";
        if (so_loader && so_loader->has_dwarf_lines) {
            M.debug_line_map = so_loader->dwarf_lines;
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
            "declare i32 @llvm.fptosi.sat.i32.f32(float)",
            "declare i32 @llvm.fptosi.sat.i32.f64(double)",
            "declare i64 @llvm.fptosi.sat.i64.f32(float)",
            "declare i64 @llvm.fptosi.sat.i64.f64(double)",
            "declare i32 @llvm.fptoui.sat.i32.f32(float)",
            "declare i32 @llvm.fptoui.sat.i32.f64(double)",
            "declare i64 @llvm.fptoui.sat.i64.f32(float)",
            "declare i64 @llvm.fptoui.sat.i64.f64(double)",
            "declare <2 x i32> @llvm.fptosi.sat.v2i32.v2f32(<2 x float>)",
            "declare <4 x i32> @llvm.fptosi.sat.v4i32.v4f32(<4 x float>)",
            "declare <2 x i64> @llvm.fptosi.sat.v2i64.v2f64(<2 x double>)",
            "declare <2 x i32> @llvm.fptoui.sat.v2i32.v2f32(<2 x float>)",
            "declare <4 x i32> @llvm.fptoui.sat.v4i32.v4f32(<4 x float>)",
            "declare <2 x i64> @llvm.fptoui.sat.v2i64.v2f64(<2 x double>)",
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
        if (so_loader) for (const auto &kv : so_loader->closure_plts) {
            if (isHotInlinePltSym(kv.second)) plt_syms.insert(kv.second);
        }
        for (const auto &sym : plt_syms) {
            M.extra_decls.push_back("declare void @llvm.mali.bionic.plt64." + sym + "(ptr)");
        }
        std::set<std::string> direct_host_syms;
        for (const auto &ov : cfg.plt_symbol_overrides) {
            if (direct_host_syms.insert(ov.second).second) {
                M.extra_decls.push_back("declare void @llvm.bionic2llvm.direct_host." + ov.second + "(ptr)");
            }
        }
        if (plt_index_map && !plt_index_map->empty()) {
            M.global_defs.push_back("@" + cfg.plt_table_name + " = external global ptr, align 8");
        }
        if (!is_runtime_chunk) {
            M.extra_decls.push_back("declare void @" + cfg.prefix + "_indirect_dispatch(ptr, i64)");
        }
        const std::set<uint64_t> &needed_decls = is_runtime_chunk
            ? (so_loader ? std::set<uint64_t>(so_loader->closure_funcs.begin(), so_loader->closure_funcs.end()) : std::set<uint64_t>{})
            : called_guest_fns;
        for (uint64_t faddr : needed_decls) {
            if (!defined_funcs.count(faddr)) {
                M.external_guest_fns.insert(cfg.prefix + "_sub_" + hex8(faddr));
            }
        }
        if (instrument_calls && !defined_funcs.empty()) {
            for (uint64_t faddr : defined_funcs) {
                auto fname_sz = (so_loader && so_loader->func_by_addr.count(faddr)) ? so_loader->func_by_addr.at(faddr) : std::make_pair("sub_" + hex8(faddr), uint64_t(4));
                std::string fn_label = fname_sz.first.empty() ? ("sub_" + hex8(faddr)) : fname_sz.first;
                M.global_defs.push_back("@." + cfg.prefix + "_fn_str_" + hex8(faddr) + " = private unnamed_addr constant [" +
                                        std::to_string(fn_label.size() + 1) + " x i8] c\"" + escapeIrString(fn_label) + "\\00\", align 1");
            }
        }
    }

void AArch64ToLLVMIRLiftingPass::buildWrappersAndRuntime(IRModule &M) {
    if (so_loader) mali_bionic::buildWrappersAndRuntime(M, *so_loader, cfg, func_set);
}

void AArch64ToLLVMIRLiftingPass::runLifterLoweringPasses(IRModule &M) {
        mali_bionic::lifter::ModulePassManager mpm;
        mpm.addPass(std::make_unique<mali_bionic::lifter::AArch64SysBarrierLoweringPass>(
            mali_bionic::lifter::LoweringMode::UserspaceBionicSo));
        mpm.addPass(std::make_unique<mali_bionic::lifter::GuestStackAndAlignmentPass>(true));
        // mpm.addPass(std::make_unique<mali_bionic::lifter::NZCVDeadFlagElimPass>(true));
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
        const size_t total_funcs = so_loader ? so_loader->closure_funcs.size() : funcs.size();
        auto cur_mod = std::make_unique<IRModule>(cfg.prefix + "_chunk", "x86_64-pc-linux-gnu");
        std::set<uint64_t> chunk_funcs;
        size_t approx_ir_bytes = 0;

        auto flush_func_chunk = [&]() {
            if (chunk_funcs.empty()) return;
            populateModuleHeader(*cur_mod, chunk_funcs, false);
            runLifterLoweringPasses(*cur_mod);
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
            for (auto &bb : fn->blocks) {
                bb->llvm_bb = nullptr;
                for (auto &inst : bb->insts) inst.llvm_inst = nullptr;
            }
            if (fn->llvm_fn) fn->llvm_fn->deleteBody();
            fn->synthetic_ssa_vals.clear();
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
            runLifterLoweringPasses(wrap_mod);
            on_chunk("wrappers", wrap_mod, total_funcs, total_funcs);
        }
    }

void AArch64ToLLVMIRLiftingPass::generateChunkedModules(size_t chunk_limit_bytes, const ChunkCallback &on_chunk) {
    if (so_loader) generateChunkedModulesRange(so_loader->closure_funcs, chunk_limit_bytes, "", true, on_chunk);
}

} // namespace mali_bionic
