#include "ko_lifter_config.hpp"
#include "mali_kbase_plugins/ko_lifter_plugin.hpp"

#include "lifted_kbase_cpu.h"

#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace mali_bionic {

namespace {

constexpr uint32_t packAArch64SysReg(unsigned op0, unsigned op1, unsigned crn, unsigned crm, unsigned op2) {
    return (op0 << 14) | (op1 << 11) | (crn << 7) | (crm << 3) | op2;
}

constexpr uint32_t kSysRegSpEl0    = packAArch64SysReg(3, 0, 4, 1, 0);
constexpr uint32_t kSysRegDaif     = packAArch64SysReg(3, 3, 4, 2, 1);
constexpr uint32_t kSysRegTtbr0El1 = packAArch64SysReg(3, 0, 2, 0, 0);
constexpr uint32_t kSysRegTtbr1El1 = packAArch64SysReg(3, 0, 2, 0, 1);
constexpr uint32_t kRelaAddAbsLo12Nc = 277U;
constexpr uint32_t kRelaLdst8AbsLo12Nc = 278U;
constexpr uint32_t kRelaLdst16AbsLo12Nc = 284U;
constexpr uint32_t kRelaLdst32AbsLo12Nc = 285U;
constexpr uint32_t kRelaLdst64AbsLo12Nc = 286U;

static bool isLdstAbsLo12Nc(uint32_t r_type) {
    return r_type == kRelaLdst8AbsLo12Nc || r_type == kRelaLdst16AbsLo12Nc ||
           r_type == kRelaLdst32AbsLo12Nc || r_type == kRelaLdst64AbsLo12Nc;
}

std::string formatEscapedIrString(const std::string &val) {
    std::ostringstream os;
    for (unsigned char c : val) {
        if (c >= 32 && c < 127 && c != '"' && c != '\\') {
            os << static_cast<char>(c);
        } else {
            char b[8];
            std::snprintf(b, sizeof(b), "\\%02X", static_cast<unsigned>(c));
            os << b;
        }
    }
    return os.str();
}

} // namespace

std::string KoStringPool::intern(const std::string &s) {
    auto it = pool_.find(s);
    if (it != pool_.end()) return it->second;
    std::string sym = "@.ko_str." + std::to_string(ordered_.size());
    pool_[s] = sym;
    ordered_.emplace_back(sym, s);
    return sym;
}

void KoStringPool::appendGlobalDefs(std::vector<std::string> &global_defs) const {
    for (const auto &[sym, val] : ordered_) {
        std::ostringstream os;
        os << sym << " = private unnamed_addr constant [" << (val.size() + 1) << " x i8] c\""
           << formatEscapedIrString(val) << "\\00\", align 1";
        global_defs.push_back(os.str());
    }
}

void KoStringPool::emitGlobals(std::ostream &os) const {
    for (const auto &[sym, val] : ordered_) {
        os << sym << " = private unnamed_addr constant [" << (val.size() + 1) << " x i8] c\""
           << formatEscapedIrString(val) << "\\00\", align 1\n";
    }
}

ForeignFunctionRegistry buildLinuxKernelForeignRegistry(
    const ELF64KoLoaderPass &loader,
    const std::set<std::string> &direct_callees) {
    ForeignFunctionRegistry reg;

    // Register exact kernel shim IDs matching `lifted_kernel_shim_dispatch_id`.
    reg.registerKernelShim("__indirect_blr", KO_SHIM_INDIRECT_BLR);
    reg.registerKernelShim("__kmalloc", KO_SHIM_KMALLOC);
    reg.registerKernelShim("vzalloc", KO_SHIM_KMALLOC);
    reg.registerKernelShim("kmalloc_trace", KO_SHIM_KMALLOC_TRACE);
    reg.registerKernelShim("kmem_cache_alloc_trace", KO_SHIM_KMALLOC_TRACE);
    reg.registerKernelShim("kfree", KO_SHIM_KFREE);
    reg.registerKernelShim("vfree", KO_SHIM_KFREE);
    reg.registerKernelShim("memset", KO_SHIM_MEMSET);
    reg.registerKernelShim("memcpy", KO_SHIM_MEMCPY);
    reg.registerKernelShim("__arch_copy_from_user", KO_SHIM_COPY_FROM_USER);
    reg.registerKernelShim("__arch_copy_to_user", KO_SHIM_COPY_TO_USER);
    reg.registerKernelShim("__check_object_size", KO_SHIM_CHECK_OBJECT_SIZE);
    reg.registerKernelShim("__sw_hweight64", KO_SHIM_SW_HWEIGHT64);
    reg.registerKernelShim("kbase_has_exec_va_zone", KO_SHIM_KBASE_HAS_EXEC_VA_ZONE);
    reg.registerKernelShim("scnprintf", KO_SHIM_SCNPRINTF);
    reg.registerKernelShim("kbase_device_get_list", KO_SHIM_KBASE_DEVICE_GET_LIST);
    reg.registerKernelShim("kbase_create_context", KO_SHIM_KBASE_CREATE_CONTEXT);
    reg.registerKernelShim("kbase_destroy_context", KO_SHIM_KBASE_DESTROY_CONTEXT);
    reg.registerKernelShim("kbase_mem_pool_alloc_pages", KO_SHIM_KBASE_MEM_POOL_ALLOC_PAGES);
    reg.registerKernelShim("kernel_map_user_io_pages", KO_SHIM_KERNEL_MAP_USER_IO_PAGES);
    reg.registerKernelShim("kernel_alloc_user_io_pages", KO_SHIM_KERNEL_MAP_USER_IO_PAGES);
    reg.registerKernelShim("kbase_mem_alloc", KO_SHIM_KBASE_MEM_ALLOC);
    reg.registerKernelShim("kbase_mem_alias", KO_SHIM_KBASE_MEM_ALIAS);
    reg.registerKernelShim("kbase_csf_firmware_get_glb_iface", KO_SHIM_KBASE_CSF_FIRMWARE_GET_GLB_IFACE);
    reg.registerKernelShim("csf_queue_register_internal", KO_SHIM_CSF_QUEUE_REGISTER_INTERNAL);
    reg.registerKernelShim("create_queue_group", KO_SHIM_CREATE_QUEUE_GROUP);
    reg.registerKernelShim("kbase_region_tracker_find_region_enclosing_address", KO_SHIM_REGION_FIND_ENCLOSING);
    reg.registerKernelShim("__list_add_valid", KO_SHIM_LIST_ADD_VALID);
    reg.registerKernelShim("__list_del_entry_valid", KO_SHIM_LIST_DEL_ENTRY_VALID);
    reg.registerKernelShim("kbase_csf_queue_group_create", KO_SHIM_CREATE_QUEUE_GROUP);
    reg.registerKernelShim("kbase_csf_tiler_heap_init", KO_SHIM_KBASE_CSF_TILER_HEAP_INIT);
    reg.registerKernelShim("jd_submit_atom", KO_SHIM_JD_SUBMIT_ATOM);
    reg.registerKernelShim("jd_run_atom", KO_SHIM_JD_RUN_ATOM);

    reg.registerKernelShimPrefix("_copy_from_user", KO_SHIM_COPY_FROM_USER);
    reg.registerKernelShimPrefix("_copy_to_user", KO_SHIM_COPY_TO_USER);
    reg.setDefaultKernelShim(KO_SHIM_NOOP_EXTERNAL);

    // Direct intra-module lifted callees take precedence over shim entries when
    // the symbol is defined in this `.ko` binary.
    for (const std::string &fn : direct_callees) {
        if (loader.sym_by_name.count(fn)) {
            reg.registerDirectCallee(fn, "lifted_" + loader.label + "_" + fn);
        }
    }

    return reg;
}

KoLifterPlugin::KoLifterPlugin(const ELF64KoLoaderPass &loader,
                               KoStringPool &str_pool,
                               bool full_indirect_dispatch,
                               bool count_insns,
                               bool instrument_calls)
    : loader_(loader),
      str_pool_(str_pool),
      full_indirect_dispatch_(full_indirect_dispatch),
      count_insns_(count_insns),
      instrument_calls_(instrument_calls) {
    verbose_ = mali_bionic::ko_lifter::KoLifterConfig::fromEnvironment().verbose;
}

std::string KoLifterPlugin::formatBlockLabel(uint64_t pc) const {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "bb_%06llx", static_cast<unsigned long long>(pc));
    return buf;
}

void KoLifterPlugin::emitAddCpuI64At(LifterEmitContext &ctx, int64_t byte_off, int64_t delta) {
    using IRType = LifterEmitContext::IRType;
    using IRValue = LifterEmitContext::IRValue;
    auto &B = *ctx.builder;
    const IRValue ptr = B.CreateGEP_i8(IRValue::cpu_ptr(), byte_off, "ko_cp");
    const IRValue cur = B.CreateLoad(IRType::Int64, ptr, 8, mali_bionic::lifter::OpTag::RawIR, "ko_cv");
    const IRValue nxt = B.binop("add", IRType::Int64, cur, IRValue::imm(IRType::Int64, static_cast<uint64_t>(delta)), "ko_cn");
    B.CreateStore(nxt, ptr, 8, mali_bionic::lifter::OpTag::RawIR);
}

mali_bionic::lifter::Value KoLifterPlugin::emitLoadCpuI64At(LifterEmitContext &ctx, int64_t byte_off, const char *hint) {
    using IRType = LifterEmitContext::IRType;
    using IRValue = LifterEmitContext::IRValue;
    auto &B = *ctx.builder;
    const IRValue ptr = B.CreateGEP_i8(IRValue::cpu_ptr(), byte_off, "ko_sp");
    return B.CreateLoad(IRType::Int64, ptr, 8, mali_bionic::lifter::OpTag::RawIR, hint);
}

void KoLifterPlugin::flushPendingInsnCount(LifterEmitContext &ctx) {
    if (count_insns_ && bb_pending_insns_ > 0) {
        emitAddCpuI64At(ctx, static_cast<int64_t>(LIFTED_KBASE_OFF_INSNS_EXECUTED), bb_pending_insns_);
        bb_pending_insns_ = 0;
    }
}

void KoLifterPlugin::onFunctionEntry(LifterEmitContext &ctx, uint64_t faddr, const std::string &fn_name) {
    using IRValue = LifterEmitContext::IRValue;
    const std::string sym_name = fn_name.empty() ? ("sub_" + std::to_string(faddr)) : fn_name;
    cur_fn_str_sym_ = str_pool_.intern(sym_name);
    bb_pending_insns_ = 0;

    if (instrument_calls_) {
        ctx.builder->CreateVoidCall(
            "lifted_ko_trace_fn_enter",
            {IRValue::cpu_ptr(),
             IRValue::imm_i32(static_cast<int64_t>(loader_.profile_id)),
             IRValue::global_sym(cur_fn_str_sym_),
             IRValue::imm_u64(faddr)},
            mali_bionic::lifter::OpTag::RawIR);
    }
}

void KoLifterPlugin::onBasicBlockStart(LifterEmitContext &ctx, uint64_t b_start) {
    (void)ctx;
    (void)b_start;
    bb_pending_insns_ = 0;
}

bool KoLifterPlugin::tryLiftInstruction(LifterEmitContext &ctx, const DecodedAArch64Insn &inst, bool &terminated) {
    using IRType = LifterEmitContext::IRType;
    using IRValue = LifterEmitContext::IRValue;
    auto &B = *ctx.builder;
    const KoRelaEntry *rel = loader_.relocAt(inst.pc);

    if (inst.kind == AArch64OpcodeKind::Adrp) {
        if (rel) {
            if (rel->sym_shndx == loader_.ro_idx) {
                const uint64_t off_ro = static_cast<uint64_t>(
                    static_cast<int64_t>(rel->sym_val) + rel->r_addend);
                auto it = loader_.ro_tables.find(off_ro);
                if (it != loader_.ro_tables.end()) {
                    const IRValue ro_p = B.CreateCall(
                        IRType::Pointer,
                        "lifted_ko_rodata_ptr_id",
                        {IRValue::cpu_ptr(),
                         IRValue::imm_i32(static_cast<int64_t>(loader_.profile_id)),
                         IRValue::imm_i32(static_cast<int64_t>(off_ro)),
                         IRValue::global_sym(it->second.fallback_symbol)},
                        "rop",
                        mali_bionic::lifter::OpTag::RawIR);
                    const IRValue ro_i = B.CreatePtrToInt(ro_p, "roi");
                    ctx.store_gpr(inst.rd, ro_i, true);
                    stats_.adrp_rodata_relocs++;
                    return true;
                }
            }

            int64_t field_off = static_cast<int64_t>(LIFTED_KBASE_OFF_DUMMY_GLOBAL);
            if (rel->sym_name == "_totalram_pages") {
                field_off = static_cast<int64_t>(LIFTED_KBASE_OFF_TOTALRAM_PAGES);
            } else if (rel->sym_name == "kmalloc_caches") {
                field_off = static_cast<int64_t>(LIFTED_KBASE_OFF_KMALLOC_CACHE);
            } else if (rel->sym_name == "cpu_hwcaps") {
                field_off = static_cast<int64_t>(LIFTED_KBASE_OFF_CPU_HWCAPS);
            } else {
                auto dl_it = loader_.sym_by_name.find("kbase_dev_list");
                const uint64_t target_off = static_cast<uint64_t>(
                    static_cast<int64_t>(rel->sym_val) + rel->r_addend);
                if (dl_it != loader_.sym_by_name.end() &&
                    rel->sym_shndx == dl_it->second.st_shndx &&
                    target_off == dl_it->second.st_value) {
                    field_off = static_cast<int64_t>(LIFTED_KBASE_OFF_DEV_LIST_HEAD);
                }
            }
            const IRValue gp = B.CreateGEP_i8(IRValue::cpu_ptr(), field_off, "ko_gp");
            const IRValue gi = B.CreatePtrToInt(gp, "ko_gi");
            ctx.store_gpr(inst.rd, gi, true);
            stats_.adrp_global_relocs++;
            return true;
        }
        ctx.store_gpr(inst.rd, IRValue::imm_u64(0), true);
        return true;
    }

    // R_AARCH64_ADD_ABS_LO12_NC: the full symbol offset was already folded into
    // the runtime pointer returned by the paired ADRP relocation above.
    if (inst.kind == AArch64OpcodeKind::AddSubImm &&
        !inst.is_sub && !inst.sets_flags &&
        rel && rel->r_type == kRelaAddAbsLo12Nc) {
        ctx.store_gpr_or_sp(inst.rd, ctx.load_gpr_or_sp(inst.rn, true), true);
        stats_.add_lo12_relocs++;
        return true;
    }

    // R_AARCH64_LDST{8,16,32,64}_ABS_LO12_NC: the paired ADRP already materialized
    // the full symbol+addend address into Rn, so access [Rn + 0] directly without
    // adding any stale raw immediate offset from the unlinked .text word.
    if (rel && isLdstAbsLo12Nc(rel->r_type) &&
        !inst.is_vec_mem &&
        (inst.kind == AArch64OpcodeKind::LoadImmUnsigned ||
         inst.kind == AArch64OpcodeKind::StoreImmUnsigned ||
         inst.kind == AArch64OpcodeKind::LoadStoreReg)) {
        const unsigned bytes = inst.mem_access_bytes;
        const IRType mty = (bytes == 1U) ? IRType::Int8
                         : (bytes == 2U) ? IRType::Int16
                         : (bytes == 4U) ? IRType::Int32
                                         : IRType::Int64;
        const IRValue addr = ctx.load_gpr_or_sp(inst.rn, true);
        const IRValue ptr = B.CreateIntToPtr(addr, "lo12_p");
        if (inst.is_store) {
            IRValue val = ctx.load_gpr(inst.rd, bytes == 8U);
            if (bytes < 4U) val = B.cast("trunc", val, mty, "lo12_tr");
            B.CreateStore(val, ptr, bytes);
        } else {
            IRValue lv = B.CreateLoad(mty, ptr, bytes, mali_bionic::lifter::OpTag::RawIR, "lo12_ld");
            if (inst.is_signed_load && inst.is_64bit && bytes < 8U) {
                ctx.store_gpr(inst.rd, B.cast("sext", lv, IRType::Int64, "lo12_sx64"), true);
            } else if (inst.is_signed_load && !inst.is_64bit && bytes < 4U) {
                ctx.store_gpr(inst.rd, B.cast("sext", lv, IRType::Int32, "lo12_sx32"), false);
            } else {
                if (bytes < 4U) lv = B.cast("zext", lv, IRType::Int32, "lo12_zx");
                ctx.store_gpr(inst.rd, lv, bytes == 8U);
            }
        }
        stats_.add_lo12_relocs++;
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::Mrs) {
        IRValue val = IRValue::imm_u64(0);
        if (inst.sys_reg == kSysRegSpEl0) {
            val = emitLoadCpuI64At(ctx, static_cast<int64_t>(LIFTED_KBASE_OFF_SP_EL0), "sp_el0");
        } else if (inst.sys_reg == kSysRegDaif) {
            val = emitLoadCpuI64At(ctx, static_cast<int64_t>(LIFTED_KBASE_OFF_DAIF), "daif");
        } else if (inst.sys_reg == kSysRegTtbr0El1) {
            val = emitLoadCpuI64At(ctx, static_cast<int64_t>(LIFTED_KBASE_OFF_TTBR0_EL1), "ttbr0");
        } else if (inst.sys_reg == kSysRegTtbr1El1) {
            val = emitLoadCpuI64At(ctx, static_cast<int64_t>(LIFTED_KBASE_OFF_TTBR1_EL1), "ttbr1");
        } else if (verbose_) {
            std::fprintf(stderr, "[ko_lifter] [%s] unmapped MRS sys_reg=0x%x at pc=0x%llx -> 0\n",
                         loader_.label.c_str(), inst.sys_reg, static_cast<unsigned long long>(inst.pc));
        }
        ctx.store_gpr(inst.rd, val, true);
        stats_.mrs_kernel_sysregs++;
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::Hint) {
        // PAC/BTI/NOP hints are architectural no-ops in lifted kernel modules.
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::Return) {
        // Strip PAC return authentication (RETAA/RETAB) cleanly without emitting
        // Bionic-only @llvm.mali.arm64.retaa intrinsics.
        flushPendingInsnCount(ctx);
        B.CreateBr("exit_ret", ctx.end_addr);
        terminated = true;
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::DcZva) {
        const IRValue addr = ctx.load_gpr(inst.rd, true);
        const IRValue aligned = B.binop("and", IRType::Int64, addr, IRValue::imm(IRType::Int64, ~63ULL), "zva_a");
        const IRValue ptr = B.CreateIntToPtr(aligned, "zva_p");
        B.CreateVoidCall("llvm.memset.p0.i64",
                         {ptr, IRValue::imm(IRType::Int8, 0), IRValue::imm_u64(64), IRValue::imm(IRType::Int1, 0)},
                         mali_bionic::lifter::OpTag::RawIR);
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::Barrier) {
        B.CreateFence(mali_bionic::lifter::AtomicOrdering::SequentiallyConsistent);
        return true;
    }

    if (inst.kind == AArch64OpcodeKind::Brk) {
        stats_.brk_traps++;
        // On ARM64 Linux, WARN_ON() emits `brk #0x800` (BUG_BRK_IMM) followed
        // by continuation instructions (`b ...`) inside the same function; the
        // kernel trap handler advances PC+4 and continues execution.
        if ((inst.pc + 4) < ctx.end_addr) {
            return true;
        }
        flushPendingInsnCount(ctx);
        B.CreateBr("exit_ret", ctx.end_addr);
        terminated = true;
        return true;
    }

    return false;
}

void KoLifterPlugin::onInstructionLifted(LifterEmitContext &ctx, const DecodedAArch64Insn &inst) {
    (void)ctx;
    (void)inst;
    if (count_insns_) {
        bb_pending_insns_++;
    }
}

void KoLifterPlugin::onBeforeBlockTerminator(LifterEmitContext &ctx) {
    flushPendingInsnCount(ctx);
}

bool KoLifterPlugin::tryEmitCall(LifterEmitContext &ctx, const DecodedAArch64Insn &inst, bool is_tail_call) {
    using IRType = LifterEmitContext::IRType;
    using IRValue = LifterEmitContext::IRValue;
    auto &B = *ctx.builder;

    flushPendingInsnCount(ctx);
    if (count_insns_) {
        emitAddCpuI64At(ctx, static_cast<int64_t>(LIFTED_KBASE_OFF_CALLS_EXECUTED), 1);
    }

    const std::string target_name = loader_.resolveCallTargetName(inst.pc, inst);
    const ForeignCallTarget resolved = ctx.foreign_reg
        ? ctx.foreign_reg->lookupByName(target_name)
        : ForeignCallTarget{};

    // Commit live registers (including X18 SCS, X29 FP, X30 LR, SP) so kernel
    // shims and lifted callees observe an exact architectural LiftedKbaseCPU.
    ctx.flush_state(ctx.used_gpr_mask, true, ctx.cur_uses_vec ? 32U : 0U);

    if (resolved.kind == ForeignCallKind::DirectLiftedCallee) {
        B.CreateCall(IRType::Int64, resolved.ir_symbol, {IRValue::cpu_ptr()},
                     "ko_call", mali_bionic::lifter::OpTag::DirectCall);
        stats_.direct_callee_calls++;
    } else {
        const uint32_t shim_id = (resolved.kind == ForeignCallKind::KernelShimId)
            ? resolved.shim_id
            : static_cast<uint32_t>(KO_SHIM_NOOP_EXTERNAL);
        B.CreateVoidCall(
            "lifted_kernel_shim_dispatch_id",
            {IRValue::cpu_ptr(),
             IRValue::imm_i32(static_cast<int64_t>(loader_.profile_id)),
             IRValue::imm_i32(static_cast<int64_t>(shim_id))},
            mali_bionic::lifter::OpTag::DirectCall);
        stats_.foreign_shim_calls++;
        if (verbose_ && shim_id == KO_SHIM_NOOP_EXTERNAL) {
            std::fprintf(stderr, "[ko_lifter] [%s] external call '%s' at pc=0x%llx -> KO_SHIM_NOOP_EXTERNAL\n",
                         loader_.label.c_str(), target_name.c_str(),
                         static_cast<unsigned long long>(inst.pc));
        }
    }

    ctx.reload_state(ctx.used_gpr_mask, true, ctx.cur_uses_vec ? 32U : 0U);
    if (is_tail_call) {
        B.CreateBr("exit_ret", ctx.end_addr);
    }
    return true;
}

bool KoLifterPlugin::tryEmitIndirectCall(LifterEmitContext &ctx, const DecodedAArch64Insn &inst) {
    using IRValue = LifterEmitContext::IRValue;
    auto &B = *ctx.builder;

    flushPendingInsnCount(ctx);
    if (count_insns_) {
        emitAddCpuI64At(ctx, static_cast<int64_t>(LIFTED_KBASE_OFF_CALLS_EXECUTED), 1);
    }

    // AAPCS64 BLR Xn sets X30 (LR) = pc + 4 and branches to Xn; record target in cpu->cpu.pc
    // so the runtime shim can inspect both the return address and the indirect target VA.
    ctx.store_gpr(30, IRValue::imm_u64(inst.pc + 4ULL), true);
    const IRValue tgt = ctx.load_gpr(inst.rn, true);
    const IRValue pc_ptr = B.CreateGEP_i8(IRValue::cpu_ptr(), static_cast<int64_t>(AOT_CPU_PC_OFFSET), "blr_pc_p");
    B.CreateStore(tgt, pc_ptr, 8);

    ctx.flush_state(ctx.used_gpr_mask | (1U << 30), true, ctx.cur_uses_vec ? 32U : 0U);
    B.CreateVoidCall(
        "lifted_kernel_shim_dispatch_id",
        {IRValue::cpu_ptr(),
         IRValue::imm_i32(static_cast<int64_t>(loader_.profile_id)),
         IRValue::imm_i32(static_cast<int64_t>(KO_SHIM_INDIRECT_BLR))},
        mali_bionic::lifter::OpTag::IndirectCall);
    ctx.reload_state(ctx.used_gpr_mask, true, ctx.cur_uses_vec ? 32U : 0U);
    stats_.indirect_blr_calls++;
    return true;
}

bool KoLifterPlugin::tryEmitIndirectBranch(LifterEmitContext &ctx, const DecodedAArch64Insn &inst, bool &terminated) {
    using IRType = LifterEmitContext::IRType;
    using IRValue = LifterEmitContext::IRValue;
    auto &B = *ctx.builder;

    flushPendingInsnCount(ctx);
    const IRValue raw_tgt = ctx.load_gpr(inst.rn, true);
    const IRValue masked = B.binop("and", IRType::Int64, raw_tgt, IRValue::imm_u64(0xFFFFFFFFULL), "brm");

    std::vector<std::pair<uint64_t, std::string>> cases;
    std::set<uint64_t> seen;
    if (full_indirect_dispatch_ && ctx.valid_pcs) {
        for (uint64_t pc_v : *ctx.valid_pcs) {
            if (seen.insert(pc_v).second) {
                cases.emplace_back(pc_v, ctx.bb_label_for_pc(pc_v));
            }
        }
    } else if (ctx.jtables) {
        auto it = ctx.jtables->find(inst.pc);
        if (it != ctx.jtables->end()) {
            for (uint64_t pc_v : it->second) {
                if (seen.insert(pc_v).second) {
                    cases.emplace_back(pc_v, ctx.bb_label_for_pc(pc_v));
                }
            }
        }
    }

    B.CreateSwitch(masked, "exit_ret", cases);
    terminated = true;
    stats_.indirect_br_switches++;
    return true;
}

bool KoLifterPlugin::tryEmitFunctionExit(LifterEmitContext &ctx, uint64_t faddr, uint64_t end_addr) {
    using IRType = LifterEmitContext::IRType;
    using IRValue = LifterEmitContext::IRValue;
    auto &B = *ctx.builder;

    ctx.flush_state(ctx.used_gpr_mask, true, ctx.cur_uses_vec ? 32U : 0U);

    // Return the full 64-bit architectural x0 value so 64-bit pointers, size_t,
    // and 64-bit masks are never corrupted by 32-bit truncation.
    const IRValue x0_val = ctx.load_gpr(0, true);

    if (instrument_calls_) {
        B.CreateVoidCall(
            "lifted_ko_trace_fn_exit",
            {IRValue::cpu_ptr(),
             IRValue::imm_i32(static_cast<int64_t>(loader_.profile_id)),
             IRValue::global_sym(cur_fn_str_sym_),
             IRValue::imm_u64(faddr),
             x0_val},
            mali_bionic::lifter::OpTag::RawIR);
    }

    B.CreateRet(x0_val, end_addr);
    return true;
}

} // namespace mali_bionic
