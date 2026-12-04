#include "pass_hook_policy.hpp"
#include "ddk_profile.hpp"

#include <cstdio>
#include <cstring>

namespace mali_bionic::r54p3 {

PassHookState& hook_state() {
    static PassHookState s;
    return s;
}

void init_default_slots(std::vector<PassHookSlot>& out) {
    out.clear();
    const auto& prof = mali_bionic::oracle::get_ddk_profile();
    if (prof.pass_hooks && prof.pass_hooks_count > 0) {
        for (size_t i = 0; i < prof.pass_hooks_count; ++i) {
            const auto& sp = prof.pass_hooks[i];
            out.push_back({sp.name, static_cast<HookKind>(sp.kind), sp.patch_rva, sp.lir_kind, 0, false});
        }
        return;
    }

    // 40 CMPBE LIR pass descriptors (fn pointer at desc_rva + 16)
    struct LirSpec { const char* name; uint64_t desc_rva; uint32_t kind; };
    static const LirSpec kLirSpecs[] = {
        {"alloca2const",                        0x02ffdbb0ULL, 1u},
        {"conditional_select",                  0x02ffdbd0ULL, 1u},
        {"constant_fold_blocks",                0x02ffdbf0ULL, 1u},
        {"cse_nodes",                           0x02ffdc10ULL, 1u},
        {"forward_tls_const",                   0x02ffdc30ULL, 1u},
        {"geometry_static_vertex_count",        0x02ffdc50ULL, 0u},
        {"inline_functions",                    0x02ffdc70ULL, 0u},
        {"legalize_cfg",                        0x02ffdc90ULL, 1u},
        {"loop_unroll",                         0x02ffdcb0ULL, 1u},
        {"mem2reg",                             0x02ffdcd0ULL, 1u},
        {"mix_fast_path",                       0x02ffdcf0ULL, 1u},
        {"narrow_tl_wl",                        0x02ffdd10ULL, 1u},
        {"cmpbep_noperspective_interpolation",  0x02ffe660ULL, 1u},
        {"no_index_buffer_variant",             0x02ffdd30ULL, 1u},
        {"optimize_basic_block_joins",          0x02ffdd70ULL, 1u},
        {"optimize_basic_block_sequences",      0x02ffdd50ULL, 1u},
        {"optimize_memcpy",                     0x02ffdd90ULL, 0u},
        {"optimize_precision",                  0x02ffddb0ULL, 1u},
        {"pre_expand_optimize",                 0x02ffddd0ULL, 1u},
        {"program_metadata_pass",               0x02ffddf0ULL, 0u},
        {"range_analysis",                      0x02ffde10ULL, 1u},
        {"reassociate_nodes",                   0x02ffde30ULL, 1u},
        {"remove_dead_code",                    0x02ffde50ULL, 1u},
        {"remove_per_vertex_passthroughs",      0x02ffde70ULL, 1u},
        {"remove_redundant_st_tile",            0x02ffde90ULL, 1u},
        {"remove_undefs",                       0x02ffdeb0ULL, 1u},
        {"rewrite_sampler_transform_variant",   0x02ffded0ULL, 1u},
        {"shrink_phis",                         0x02ffdf10ULL, 1u},
        {"simplify_nodes",                      0x02ffdf30ULL, 1u},
        {"split_blocks",                        0x02ffdf50ULL, 1u},
        {"tls2alloca",                          0x02ffdf70ULL, 0u},
        {"transform_for_multiview",             0x02ffdf90ULL, 1u},
        {"split_vector_combine",                0x02ffdfb0ULL, 1u},
        {"varying_precision",                   0x02ffdfd0ULL, 1u},
        {"vectorizer",                          0x02ffdff0ULL, 1u},
        {"workgroup2alloca",                    0x02ffe010ULL, 1u},
        {"spirv_addr_alloc",                    0x02ffe680ULL, 0u},
        {"spirv_per_stage_caching",             0x02ffe6a0ULL, 0u},
        {"coalesce_fifo_attributes",            0x02fff288ULL, 1u},
        {"normalize_before_llvm",               0x02feed08ULL, 1u},
    };
    for (const auto& s : kLirSpecs) {
        out.push_back({s.name, HookKind::LirPass, s.desc_rva + 16ULL, s.kind, 0, false});
    }

    // DummyModulePass::runOnModule (lir2llvm entry + post-NewPM exit)
    out.push_back({"DummyModulePass", HookKind::DummyModulePass, 0x02f72f10ULL, 0, 0, false});

    // NewPM PassModel::run vtable slots
    struct NpmSpec { const char* name; uint64_t slot_rva; bool is_module; };
    static const NpmSpec kNpmSpecs[] = {
        {"ValhallOptimizeFunctionCall",      0x02f73010ULL, true},
        {"MaliIDVSVariants",                 0x02f73610ULL, true},
        {"MaliCodeGenPrepare",               0x02f74030ULL, true},
        {"MaliPilotShader",                  0x02f73590ULL, true},
        {"ValhallOptimizeFunctionCallArgs",  0x02f735d0ULL, true},
        {"MaliIndexAllocation",              0x02f73690ULL, true},
        {"mali-sink-eos-intrinsics",         0x02f736d0ULL, true},
        {"mali-expand-lib-calls",            0x02f73710ULL, true},
        {"MaliUniformAllocation",            0x02f737d0ULL, true},
        {"MaliTexGatherOptimize",            0x02f73290ULL, false},
        {"MaliOptimizeNode",                 0x02f732d0ULL, false},
        {"MaliScalarizer",                   0x02f73190ULL, false},
        {"mali-simplifycfg",                 0x02f73110ULL, false},
        {"mali-latesimplifycfg",             0x02f738d0ULL, false},
        {"MaliIC",                           0x02f73090ULL, false},
        {"mali-loop-schedule",               0x02f733d0ULL, false},
        {"MaliOptimizeDiscard",              0x02f73350ULL, false},
        {"MaliDeadVectorElementRemoval",     0x02f73650ULL, false},
        {"MaliLoadStoreVectorizer",          0x02f73810ULL, false},
        {"ValhallTexLowering",               0x02f741b0ULL, false},
        {"MaliSplitSelects",                 0x02f73950ULL, false},
        {"ValhallPreISel",                   0x02f74330ULL, false},
        {"DCEPass",                          0x02f77cb8ULL, false},
        {"GVNPass",                          0x02f7b8c0ULL, false},
        {"SLPVectorizerPass",                0x02f7c480ULL, false},
        {"LoopUnrollPass",                   0x02f7c380ULL, false},
        {"EarlyCSEPass",                     0x02f7afc0ULL, false},
        {"ADCEPass",                         0x02f7b540ULL, false},
    };
    for (const auto& s : kNpmSpecs) {
        out.push_back({s.name, s.is_module ? HookKind::NewPmModulePass : HookKind::NewPmFuncPass,
                       s.slot_rva, 0, 0, false});
    }

    // Valhall MachineFunctionPass::runOnMachineFunction vtable slots
    struct MfSpec { const char* name; uint64_t slot_rva; };
    static const MfSpec kMfSpecs[] = {
        {"ValhallDAGToDAGISel",              0x02f74660ULL},
        {"ValhallTexCombine",                0x02f74f10ULL},
        {"ValhallMachineOptimizeNode",       0x02f71830ULL},
        {"ValhallAllocateFAU",               0x02f6f8a8ULL},
        {"ValhallConstCSE",                  0x02f6fce0ULL},
        {"ValhallOptimizeRegSequence",       0x02f718f8ULL},
        {"ValhallPropagateOutputModifiers",  0x02f703e8ULL},
        {"ValhallPropagateInputModifiers",   0x02f70320ULL},
        {"ValhallPeepholeOptimizer",         0x02f719c0ULL},
        {"ValhallSmallConstantPropagation",  0x02f72300ULL},
        {"ValhallGlobalConstProp",           0x02f70258ULL},
        {"ValhallExpandBlend",               0x02f6ff38ULL},
        {"ValhallBreakLiveRange",            0x02f6fb50ULL},
        {"ValhallCreateImmSequence",         0x02f6fe70ULL},
        {"ValhallUnspiller",                 0x02f75148ULL},
        {"ValhallSIMDStateSaveRestore",      0x02f71fe0ULL},
        {"ValhallPostRALICM",                0x02f71b50ULL},
        {"ValhallInstructionPatcher",        0x02f71460ULL},
        {"ValhallPostRAOptimizeNode",        0x02f71c18ULL},
        {"ValhallConvergence",               0x02f6fda8ULL},
        {"ValhallExpandViewportTransform",   0x02f70000ULL},
        {"ValhallFinalize",                  0x02f700c8ULL},
    };
    for (const auto& s : kMfSpecs) {
        out.push_back({s.name, HookKind::MachineFuncPass, s.slot_rva, 0, 0, false});
    }
}


bool pass_is_disabled(const PassHookConfig& cfg, const char* name) {
    std::string s(name);
    if (cfg.disabled_passes.count(s)) return true;
    if (cfg.has_explicit_pass_list) {
        if (s == "DummyModulePass" || s == "ValhallDAGToDAGISel" || s == "ValhallFinalize") {
            return false;
        }
        return cfg.explicit_passes.count(s) == 0 && cfg.enabled_passes.count(s) == 0;
    }
    return false;
}

bool pass_matches_stop(const PassHookConfig& cfg, const char* name) {
    if (cfg.stop_at_pass.empty()) return false;
    return cfg.stop_at_pass == name;
}


mali_bionic::trace::CompilerLayer hook_kind_to_layer(HookKind k) {
    switch (k) {
        case HookKind::LirPass:         return mali_bionic::trace::CompilerLayer::CmpbeLir;
        case HookKind::DummyModulePass: return mali_bionic::trace::CompilerLayer::Lir2Llvm;
        case HookKind::NewPmModulePass:
        case HookKind::NewPmFuncPass:   return mali_bionic::trace::CompilerLayer::LlvmNewPm;
        case HookKind::MachineFuncPass: return mali_bionic::trace::CompilerLayer::ValhallMir;
    }
    return mali_bionic::trace::CompilerLayer::Unknown;
}

/* Collects all cmpbe_function* LIR function pointers reachable from a pass context.
 * - kind==1 (function pass): reads ctx->func (+0x28) -> +0xc8 -> *r12, falling back to
 *   cmpbe_program* traversal if ctx->func is null or empty.
 * - kind==0 (module/program pass): reads cmpbe_program* = *(ctx + 0x20), then walks the
 *   sentinel-headed intrusive function list at *(prog + 0x2a8) (node = *head, fobj = *(node+8),
 *   r12 = *(fobj+0xc8), lir_func = *r12). */

std::vector<mali_bionic::trace::PassSlotMeta> get_hooked_pass_catalog() {
    std::vector<PassHookSlot> slots;
    init_default_slots(slots);
    std::vector<mali_bionic::trace::PassSlotMeta> out;
    out.reserve(slots.size());
    for (size_t i = 0; i < slots.size(); ++i) {
        mali_bionic::trace::PassSlotMeta m{};
        m.slot_id = static_cast<uint32_t>(i);
        m.name = slots[i].name;
        m.layer = hook_kind_to_layer(slots[i].kind);
        m.entry_rva = static_cast<uint32_t>(slots[i].patch_rva);
        out.push_back(m);
    }
    return out;
}

void list_hookable_passes(FILE* out) {
    std::vector<PassHookSlot> slots;
    init_default_slots(slots);
    const char* prev_layer = "";
    for (const auto& s : slots) {
        const char* layer = "LIR";
        if (s.kind == HookKind::DummyModulePass) layer = "LIR2LLVM";
        else if (s.kind == HookKind::NewPmModulePass) layer = "NewPM(Module)";
        else if (s.kind == HookKind::NewPmFuncPass) layer = "NewPM(Function)";
        else if (s.kind == HookKind::MachineFuncPass) layer = "Valhall-MIR";
        if (std::strcmp(layer, prev_layer) != 0) {
            std::fprintf(out, "\n[%s]\n", layer);
            prev_layer = layer;
        }
        std::fprintf(out, "  %s (slot_rva=0x%08llx)\n",
                     s.name, static_cast<unsigned long long>(s.patch_rva));
    }
}


} // namespace mali_bionic::r54p3
