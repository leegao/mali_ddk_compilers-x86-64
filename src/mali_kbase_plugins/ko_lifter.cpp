#include "mali_kbase_plugins/ko_lifter.hpp"

#include "lifting/aarch64_ir_lifter.hpp"
#include "lifting/foreign_function_registry.hpp"
#include "mali_kbase_plugins/ko_lifter_plugin.h"
#include "llvm_backend.hpp"
#include "ir/lifted_ir.hpp"
#include "lowering/passes.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace mali_bionic::ko_lifter {

namespace {

const std::vector<std::string> kTargetFunctions = {
    "kbase_check_flags",
    "mali_kbase_supports_cap",
    "kbase_check_alloc_flags",
    "kbase_check_import_flags",
    "kbase_check_alloc_sizes",
    "kbase_gpuprops_parse_gpu_id",
    "kbase_gpuprops_get_curr_config_props",
    "kbase_gpuprops_populate_user_buffer",
    "kbase_file_create_kctx",
    "kbase_file_delete",
    "kbase_api_set_flags",
    "kbase_api_mem_jit_init",
    "kbase_api_mem_alloc_ex",
    "kbase_api_mem_alloc",
    "kbase_api_mem_alias",
    "kbase_api_mem_import",
    "kbase_api_get_cpu_gpu_timeinfo",
    "kbase_ioctl_cs_get_glb_iface",
    "kbase_ioctl_read_user_page",
    "kbase_mem_flags_change",
    "kbase_csf_queue_register",
    "kbase_csf_queue_register_ex",
    "kbase_csf_alloc_command_stream_user_pages",
    "kbase_csf_queue_bind",
    "kbase_csf_queue_group_create",
    "kbasep_cs_queue_group_create",
    "kbasep_cs_queue_group_create_1_6",
    "kbasep_cs_queue_group_create_1_18",
    "kbasep_cs_queue_group_create_1_35",
    "kbasep_cs_tiler_heap_init",
    "kbasep_cs_tiler_heap_init_1_13",
    "kbase_jd_submit",
    "jd_submit_atom",
    "kbase_open",
    "kbase_release",
    "kbase_mmap",
    "kbase_poll",
    "kbase_kfile_ioctl",
    "kbase_ioctl",
};

const std::set<std::string> kDirectLiftedCallees = {
    "mali_kbase_supports_cap",
    "kbase_file_create_kctx",
    "kbase_file_delete",
    "kbase_api_set_flags",
    "kbase_api_mem_jit_init",
    "kbase_api_mem_alloc",
    "kbase_api_mem_alloc_ex",
    "kbase_api_mem_alias",
    "kbase_api_mem_import",
    "kbase_api_get_cpu_gpu_timeinfo",
    "kbase_ioctl_cs_get_glb_iface",
    "kbase_ioctl_read_user_page",
    "kbasep_cs_queue_group_create",
    "kbasep_cs_queue_group_create_1_6",
    "kbasep_cs_queue_group_create_1_18",
    "kbasep_cs_queue_group_create_1_35",
    "kbase_csf_queue_group_create",
    "kbasep_cs_tiler_heap_init",
    "kbasep_cs_tiler_heap_init_1_13",
    "kbase_csf_queue_register",
    "kbase_csf_queue_register_ex",
    "kbase_jd_submit",
    "jd_submit_atom",
    "kbase_kfile_ioctl",
};

void configureKoIrModule(mali_bionic::lifter::Module &ir_mod) {
    ir_mod.emit_debug_info = false;
    ir_mod.needs_noalias_md = false;
    ir_mod.target_triple = "x86_64-pc-linux-gnu";

    static const char *const kKoDecls[] = {
        "declare dso_local ptr @lifted_ko_rodata_ptr_id(ptr, i32, i32, ptr) nounwind",
        "declare dso_local void @lifted_kernel_shim_dispatch_id(ptr, i32, i32) nounwind",
        "declare dso_local void @lifted_ko_trace_fn_enter(ptr, i32, ptr, i64) nounwind",
        "declare dso_local void @lifted_ko_trace_fn_exit(ptr, i32, ptr, i64, i64) nounwind",
        "declare i32 @llvm.fshr.i32(i32, i32, i32)",
        "declare i64 @llvm.fshr.i64(i64, i64, i64)",
        "declare i32 @llvm.bitreverse.i32(i32)",
        "declare i64 @llvm.bitreverse.i64(i64)",
        "declare i32 @llvm.bswap.i32(i32)",
        "declare i64 @llvm.bswap.i64(i64)",
        "declare i32 @llvm.ctlz.i32(i32, i1 immarg)",
        "declare i64 @llvm.ctlz.i64(i64, i1 immarg)",
        "declare void @llvm.memset.p0.i64(ptr nocapture writeonly, i8, i64, i1 immarg)",
    };
    for (const char *decl : kKoDecls) {
        ir_mod.extra_decls.emplace_back(decl);
    }
}

void appendRodataGlobals(mali_bionic::lifter::Module &ir_mod,
                         const ParsedKoModule &mod,
                         bool embed_bytes_in_ir) {
    for (const auto &[off_ro, desc] : mod.ro_tables) {
        (void)off_ro;
        std::ostringstream gs;
        if (embed_bytes_in_ir) {
            gs << "@" << desc.fallback_symbol << " = private unnamed_addr constant ["
               << desc.size << " x i8] c\"";
            for (uint32_t i = 0; i < desc.size; ++i) {
                char b[8];
                std::snprintf(b, sizeof(b), "\\%02X", static_cast<unsigned>(mod.rodata[desc.offset + i]));
                gs << b;
            }
            gs << "\", align 16";
        } else {
            gs << "@" << desc.fallback_symbol << " = external hidden constant ["
               << desc.size << " x i8], align 16";
        }
        ir_mod.global_defs.push_back(gs.str());
    }
}

void liftParsedModuleViaUnifiedLifter(
    const ParsedKoModule &mod,
    mali_bionic::lifter::Module &ir_mod,
    mali_bionic::KoStringPool &str_pool,
    bool full_indirect_dispatch,
    bool count_insns,
    bool instrument_calls) {
    mali_bionic::LifterConfig cfg;
    cfg.prefix = "lifted_" + mod.label;
    cfg.image_base = 0ULL;
    cfg.emit_debug_info = false;

    const mali_bionic::ForeignFunctionRegistry foreign_reg =
        mali_bionic::buildLinuxKernelForeignRegistry(mod, kDirectLiftedCallees);

    mali_bionic::KoLifterPlugin ko_plugin(
        mod, str_pool, full_indirect_dispatch, count_insns, instrument_calls);

    mali_bionic::AArch64ToLLVMIRLiftingPass lifter(
        mod, cfg, foreign_reg, &ko_plugin, instrument_calls);

    for (const std::string &fn : kTargetFunctions) {
        auto it = mod.sym_by_name.find(fn);
        if (it == mod.sym_by_name.end()) continue;
        const uint64_t faddr = it->second.st_value;
        const uint64_t fsize = it->second.st_size;
        const std::string full_fn_name = "lifted_" + mod.label + "_" + fn;

        mali_bionic::lifter::Function *ir_fn = ir_mod.create_function(
            full_fn_name, faddr, faddr + fsize,
            ko_plugin.functionReturnType(), ko_plugin.cpuParamNoAlias());
        lifter.liftFunction(faddr, ir_mod, ir_fn);
    }

    if (const char *v = std::getenv("BIONIC2LLVM_KO_VERBOSE")) {
        if (v[0] != '\0' && std::string(v) != "0" && std::string(v) != "false") {
            const auto &ks = ko_plugin.stats();
            std::fprintf(stderr,
                         "[ko_lifter] [%s] unified lift: fns=%d insns=%d rodata_relocs=%llu "
                         "global_relocs=%llu lo12=%llu mrs=%llu direct_calls=%llu shim_calls=%llu "
                         "blr=%llu br_switches=%llu atomics=%d\n",
                         mod.label.c_str(), lifter.stats.total_functions, lifter.stats.total_instructions,
                         static_cast<unsigned long long>(ks.adrp_rodata_relocs),
                         static_cast<unsigned long long>(ks.adrp_global_relocs),
                         static_cast<unsigned long long>(ks.add_lo12_relocs),
                         static_cast<unsigned long long>(ks.mrs_kernel_sysregs),
                         static_cast<unsigned long long>(ks.direct_callee_calls),
                         static_cast<unsigned long long>(ks.foreign_shim_calls),
                         static_cast<unsigned long long>(ks.indirect_blr_calls),
                         static_cast<unsigned long long>(ks.indirect_br_switches),
                         lifter.stats.atomic_ops_lifted);
        }
    }
}

void runKoLoweringPasses(mali_bionic::lifter::Module &ir_mod) {
    mali_bionic::lifter::ModulePassManager mpm;
    mpm.addPass(std::make_unique<mali_bionic::lifter::AArch64SysBarrierLoweringPass>(
        mali_bionic::lifter::LoweringMode::KernelModuleKo));
    mpm.addPass(std::make_unique<mali_bionic::lifter::GuestStackAndAlignmentPass>(true));
    mpm.run(ir_mod);
}

void emitAliasWrapper(mali_bionic::lifter::Module &ir_mod,
                      const std::string &alias_name,
                      const std::string &target_name) {
    mali_bionic::lifter::Function *fn = ir_mod.create_function(
        alias_name, 0, 0, mali_bionic::lifter::TypeKind::Int64, false);
    mali_bionic::lifter::BasicBlock *entry = fn->create_block("entry", 0);
    mali_bionic::lifter::IRBuilder builder(fn, entry);
    const auto ret = builder.CreateCall(
        mali_bionic::lifter::TypeKind::Int64, target_name,
        {mali_bionic::lifter::Value::cpu_ptr()}, "r", mali_bionic::lifter::OpTag::DirectCall);
    builder.CreateRet(ret, 0);
}

} // namespace

uint32_t infer_rodata_slice_size(const ParsedKoModule &m, uint64_t off_ro) {
    return m.inferRodataSliceSize(off_ro);
}

bool parse_elf64_ko(const std::string &label, const std::string &path,
                    ParsedKoModule &out_mod, std::string &err) {
    return out_mod.parse(label, path, err);
}

bool lift_single_ko_module_to_ir(
    const std::string &ko_path,
    const std::string &label,
    const std::string &out_ll_path,
    std::string &err,
    const std::string &out_obj_path,
    bool full_indirect_dispatch,
    bool count_insns,
    bool instrument_calls) {
    ParsedKoModule mod;
    if (!parse_elf64_ko(label, ko_path, mod, err)) return false;
    mod.discoverRodataTables(kTargetFunctions);

    mali_bionic::lifter::Module ir_mod("unified_bionic2llvm_" + label, "x86_64-pc-linux-gnu");
    configureKoIrModule(ir_mod);

    mali_bionic::KoStringPool str_pool;
    liftParsedModuleViaUnifiedLifter(
        mod, ir_mod, str_pool, full_indirect_dispatch, count_insns, instrument_calls);

    appendRodataGlobals(ir_mod, mod, /*embed_bytes_in_ir=*/true);
    str_pool.appendGlobalDefs(ir_mod.global_defs);
    runKoLoweringPasses(ir_mod);

    std::ostringstream ll_ss;
    ir_mod.serialize_to(ll_ss);
    const std::string final_ir = ll_ss.str();

    if (!out_ll_path.empty()) {
        std::ofstream lf(out_ll_path, std::ios::binary);
        if (!lf) {
            err = "Cannot open output LLVM IR file: " + out_ll_path;
            return false;
        }
        lf.write(final_ir.data(), static_cast<std::streamsize>(final_ir.size()));
    }
    if (!out_obj_path.empty()) {
        auto res = mali_bionic::lifter::process_module(
            final_ir, "x86_64-pc-linux-gnu", true, "default<O2>", "", "", out_obj_path);
        if (!res.ok) {
            err = "x86_64 LLVM IR compilation failed: " + res.error_message;
            return false;
        }
    }
    return true;
}

bool lift_ko_modules_to_c_and_ir(
    const std::string &r44_ko_path,
    const std::string &husky_ko_path,
    const std::string &out_hdr_path,
    const std::string &out_c_path,
    const std::string &out_ll_path,
    std::string &err,
    const std::string &out_obj_x86_path,
    const std::string &out_obj_arm64_path,
    bool full_indirect_dispatch,
    bool count_insns,
    bool instrument_calls) {
    if (const char *env_full = std::getenv("BIONIC2LLVM_KO_FULL_INDIRECT_DISPATCH")) {
        if (std::string(env_full) == "1" || std::string(env_full) == "true") {
            full_indirect_dispatch = true;
        }
    }
    if (const char *env_inst = std::getenv("BIONIC2LLVM_KO_INSTRUMENT_CALLS")) {
        if (std::string(env_inst) == "0" || std::string(env_inst) == "false") {
            instrument_calls = false;
        } else if (std::string(env_inst) == "1" || std::string(env_inst) == "true") {
            instrument_calls = true;
        }
    }

    std::vector<ParsedKoModule> parsed_mods;
    parsed_mods.reserve(4);

    {
        ParsedKoModule r44_mod;
        if (!parse_elf64_ko("r44p1", r44_ko_path, r44_mod, err)) return false;
        r44_mod.discoverRodataTables(kTargetFunctions);
        parsed_mods.push_back(std::move(r44_mod));
    }
    {
        ParsedKoModule husky_mod;
        if (!parse_elf64_ko("husky_r54p1", husky_ko_path, husky_mod, err)) return false;
        husky_mod.discoverRodataTables(kTargetFunctions);
        parsed_mods.push_back(std::move(husky_mod));
    }

    // Automatically discover additional kernel/*.ko variants if present on disk.
    const std::pair<const char *, const char *> kExtraKoCandidates[] = {
        {"gs201_r47p0", "kernel/mali_kbase_gs201_r47p0_csf_5_10_198.ko"},
        {"gs101_r47p0_jm", "kernel/mali_kbase_gs101_r47p0_jm_5_10_198.ko"},
    };
    for (const auto &[extra_lbl, extra_path] : kExtraKoCandidates) {
        std::ifstream test_f(extra_path, std::ios::binary);
        if (test_f.good()) {
            test_f.close();
            ParsedKoModule extra_mod;
            std::string extra_err;
            if (parse_elf64_ko(extra_lbl, extra_path, extra_mod, extra_err)) {
                extra_mod.discoverRodataTables(kTargetFunctions);
                parsed_mods.push_back(std::move(extra_mod));
            }
        }
    }

    const ParsedKoModule &r44_mod = parsed_mods[0];

    // Emit lifted_kbase_ko.h
    {
        std::ofstream hf(out_hdr_path, std::ios::binary);
        if (!hf) {
            err = "Cannot open output header: " + out_hdr_path;
            return false;
        }
        hf << "/* Auto-generated by bionic2llvm_ko (--lift-ko) — DO NOT EDIT MANUALLY */\n"
           << "#ifndef LIFTED_KBASE_KO_H\n"
           << "#define LIFTED_KBASE_KO_H\n\n"
           << "#include \"lifted_kbase_cpu.h\"\n\n"
           << "#ifdef __cplusplus\n"
           << "extern \"C\" {\n"
           << "#endif\n\n";

        for (const ParsedKoModule &m : parsed_mods) {
            for (const std::string &fn : kTargetFunctions) {
                if (m.sym_by_name.count(fn)) {
                    hf << "int64_t lifted_" << m.label << "_" << fn << "(LiftedKbaseCPU *cpu);\n";
                }
            }
        }
        hf << "\n/* Single-.ko unified entrypoints (defaulting to active specialized .ko profile) */\n";
        for (const std::string &fn : kTargetFunctions) {
            if (r44_mod.sym_by_name.count(fn)) {
                hf << "int64_t lifted_kbase_" << fn << "(LiftedKbaseCPU *cpu);\n";
            }
        }
        hf << "\n#ifdef __cplusplus\n"
           << "}\n"
           << "#endif\n\n"
           << "#endif /* LIFTED_KBASE_KO_H */\n";
    }

    // Emit lifted_kbase_ko.c (.rodata fallback slices only; core runtime lives in liblifted_kbase_abi.a)
    {
        std::ofstream cf(out_c_path, std::ios::binary);
        if (!cf) {
            err = "Cannot open output C runtime support source: " + out_c_path;
            return false;
        }
        cf << "/* Auto-generated by bionic2llvm_ko (--lift-ko) — .rodata fallback slices for lifted_kbase_ko.ll.\n"
           << " * Core CPU context and runtime hooks are provided by `liblifted_kbase_abi.a` (`lifted_kbase_runtime.c`).\n"
           << " */\n"
           << "#include \"lifted_kbase_ko.h\"\n";

        for (const ParsedKoModule &m : parsed_mods) {
            for (const auto &[off_ro, desc] : m.ro_tables) {
                (void)off_ro;
                cf << "\n__attribute__((visibility(\"hidden\"), aligned(16))) const uint8_t "
                   << desc.fallback_symbol << "[" << desc.size << "] = {\n";
                for (uint32_t i = 0; i < desc.size; i += 16) {
                    cf << "    ";
                    const uint32_t lim = std::min(desc.size, i + 16U);
                    for (uint32_t j = i; j < lim; ++j) {
                        char b[16];
                        std::snprintf(b, sizeof(b), "0x%02x", m.rodata[desc.offset + j]);
                        cf << b << (j + 1 < lim ? ", " : ",");
                    }
                    cf << "\n";
                }
                cf << "};\n";
            }
        }
    }

    // Lift all discovered .ko modules into a single SSA LLVM IR module
    mali_bionic::lifter::Module ir_mod("unified_bionic2llvm_kbase_ko", "x86_64-pc-linux-gnu");
    configureKoIrModule(ir_mod);

    mali_bionic::KoStringPool str_pool;
    for (const ParsedKoModule &m : parsed_mods) {
        liftParsedModuleViaUnifiedLifter(
            m, ir_mod, str_pool, full_indirect_dispatch, count_insns, instrument_calls);
        appendRodataGlobals(ir_mod, m, /*embed_bytes_in_ir=*/false);
    }
    str_pool.appendGlobalDefs(ir_mod.global_defs);

    for (const std::string &fn : kTargetFunctions) {
        if (r44_mod.sym_by_name.count(fn)) {
            emitAliasWrapper(ir_mod, "lifted_kbase_" + fn, "lifted_r44p1_" + fn);
        }
    }

    runKoLoweringPasses(ir_mod);

    std::ostringstream ll_ss;
    ir_mod.serialize_to(ll_ss);
    const std::string final_ir = ll_ss.str();

    if (!out_ll_path.empty()) {
        std::ofstream lf(out_ll_path, std::ios::binary);
        if (!lf) {
            err = "Cannot open output LLVM IR file: " + out_ll_path;
            return false;
        }
        lf.write(final_ir.data(), static_cast<std::streamsize>(final_ir.size()));
    }

    if (!out_obj_x86_path.empty()) {
        auto res = mali_bionic::lifter::process_module(
            final_ir, "x86_64-pc-linux-gnu", true, "default<O2>", "", "", out_obj_x86_path);
        if (!res.ok) {
            err = "x86_64 LLVM IR compilation failed: " + res.error_message;
            return false;
        }
    }
    if (!out_obj_arm64_path.empty()) {
        auto res = mali_bionic::lifter::process_module(
            final_ir, "aarch64-unknown-linux-gnu", true, "default<O2>", "", "", out_obj_arm64_path);
        if (!res.ok) {
            err = "aarch64 LLVM IR compilation failed: " + res.error_message;
            return false;
        }
    }

    return true;
}

} // namespace mali_bionic::ko_lifter
