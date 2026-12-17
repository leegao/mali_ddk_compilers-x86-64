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
    struct NpmSpec { const char* name; uint64_t slot_rva; HookKind kind; };
    static const NpmSpec kNpmSpecs[] = {
        {"ValhallOptimizeFunctionCall",      0x02f73010ULL, HookKind::NewPmModulePass},
        {"MaliIDVSVariants",                 0x02f73610ULL, HookKind::NewPmModulePass},
        {"MaliCodeGenPrepare",               0x02f74030ULL, HookKind::NewPmModulePass},
        {"MaliPilotShader",                  0x02f73590ULL, HookKind::NewPmModulePass},
        {"ValhallOptimizeFunctionCallArgs",  0x02f735d0ULL, HookKind::NewPmModulePass},
        {"MaliIndexAllocation",              0x02f73690ULL, HookKind::NewPmModulePass},
        {"mali-sink-eos-intrinsics",         0x02f736d0ULL, HookKind::NewPmModulePass},
        {"mali-expand-lib-calls",            0x02f73710ULL, HookKind::NewPmModulePass},
        {"MaliUniformAllocation",            0x02f737d0ULL, HookKind::NewPmModulePass},
        {"MaliExpandLibCallsEarly",          0x02f72f90ULL, HookKind::NewPmModulePass},
        {"MaliMemDeps",                      0x02f72fd0ULL, HookKind::NewPmModulePass},
        {"MaliOptimizeBarrier",              0x02f73890ULL, HookKind::NewPmModulePass},
        {"MaliTexGatherOptimize",            0x02f73290ULL, HookKind::NewPmFuncPass},
        {"MaliOptimizeNode",                 0x02f732d0ULL, HookKind::NewPmFuncPass},
        {"MaliScalarizer",                   0x02f73190ULL, HookKind::NewPmFuncPass},
        {"mali-simplifycfg",                 0x02f73110ULL, HookKind::NewPmFuncPass},
        {"mali-latesimplifycfg",             0x02f738d0ULL, HookKind::NewPmFuncPass},
        {"MaliIC",                           0x02f73090ULL, HookKind::NewPmFuncPass},
        {"mali-loop-schedule",               0x02f733d0ULL, HookKind::NewPmFuncPass},
        {"MaliOptimizeDiscard",              0x02f73350ULL, HookKind::NewPmFuncPass},
        {"MaliDeadVectorElementRemoval",     0x02f73650ULL, HookKind::NewPmFuncPass},
        {"MaliLoadStoreVectorizer",          0x02f73810ULL, HookKind::NewPmFuncPass},
        {"ValhallTexLowering",               0x02f741b0ULL, HookKind::NewPmFuncPass},
        {"MaliSplitSelects",                 0x02f73950ULL, HookKind::NewPmFuncPass},
        {"ValhallPreISel",                   0x02f74330ULL, HookKind::NewPmFuncPass},
        {"MaliRemoveFastMathFlags",          0x02f73250ULL, HookKind::NewPmFuncPass},
        {"MaliRangeOptimize",                0x02f73550ULL, HookKind::NewPmFuncPass},
        {"MaliIncreaseAlignment",            0x02f73850ULL, HookKind::NewPmFuncPass},
        {"ValhallSIMDConv",                  0x02f73910ULL, HookKind::NewPmFuncPass},
        {"MaliInvariantContract",            0x02f73210ULL, HookKind::NewPmFuncPass},
        {"MaliFindBestBlock",                0x02f73790ULL, HookKind::NewPmFuncPass},
        {"MaliFindBestBlockFragment",        0x02f73750ULL, HookKind::NewPmFuncPass},
        {"JumpThreadingPass",                0x02f7b6c0ULL, HookKind::NewPmFuncPass},
        {"SinkingPass",                      0x02f78c38ULL, HookKind::NewPmFuncPass},
        {"SimplifyCFGPass",                  0x02f7b000ULL, HookKind::NewPmFuncPass},
        {"MaliPRE",                          0x02f731d0ULL, HookKind::NewPmFuncPass},
        {"SeparateConstOffsetFromGEPPass",   0x02f78bf8ULL, HookKind::NewPmFuncPass},
        {"MaliTripcountTracking",            0x02f734d0ULL, HookKind::NewPmFuncPass},
        {"SROAPass",                         0x02f7af80ULL, HookKind::NewPmFuncPass},
        {"DSEPass",                          0x02f7b940ULL, HookKind::NewPmFuncPass},
        {"DCEPass",                          0x02f77cb8ULL, HookKind::NewPmFuncPass},
        {"GVNPass",                          0x02f7b8c0ULL, HookKind::NewPmFuncPass},
        {"SLPVectorizerPass",                0x02f7c480ULL, HookKind::NewPmFuncPass},
        {"LoopUnrollPass",                   0x02f7c380ULL, HookKind::NewPmFuncPass},
        {"EarlyCSEPass",                     0x02f7afc0ULL, HookKind::NewPmFuncPass},
        {"ADCEPass",                         0x02f7b540ULL, HookKind::NewPmFuncPass},
        {"IndVarSimplifyPass",               0x02f7b2c0ULL, HookKind::NewPmLoopPass},
        {"LICMPass",                         0x02f7b180ULL, HookKind::NewPmLoopPass},
        {"LoopDeletionPass",                 0x02f7b300ULL, HookKind::NewPmLoopPass},
    };
    for (const auto& s : kNpmSpecs) {
        out.push_back({s.name, s.kind, s.slot_rva, 0, 0, false});
    }

    // Valhall MachineFunctionPass::runOnMachineFunction vtable slots
    struct MfSpec { const char* name; uint64_t slot_rva; };
    static const MfSpec kMfSpecs[] = {
        {"ValhallDAGToDAGISel",              0x02f74660ULL},
        {"FinalizeISel",                     0x02f8a8c0ULL},
        {"ValhallPilotOffset",               0x02f71a88ULL},
        {"ValhallQuadDivergentTex",          0x02f71f18ULL},
        {"MachineBlockPlacement",            0x02f8b958ULL},
        {"TailDuplicateBase",                0x02f8e250ULL},
        {"TailDuplicateBase",                0x02f8e318ULL},
        {"OptimizePHIs",                     0x02f8cf28ULL},
        {"StackColoring",                    0x02f8e0c0ULL},
        {"LocalStackSlotPass",               0x02f8b658ULL},
        {"DeadMachineInstructionElim",       0x02f8a5a0ULL},
        {"MaliVRegLiveOverLoops",            0x02f8cd98ULL},
        {"MachineLICMBase",                  0x02f8be88ULL},
        {"ValhallTruncateImmediates",        0x02f75080ULL},
        {"MachineCSE",                       0x02f8bad8ULL},
        {"PeepholeOptimizer",                0x02f8d0b8ULL},
        {"MaliRemoveKillFlag",               0x02f86a40ULL},
        {"ValhallTexCombine",                0x02f74f10ULL},
        {"ValhallMachineOptimizeNode",       0x02f71830ULL},
        {"MachineSinking",                   0x02f8cc08ULL},
        {"ValhallAllocateFAU",               0x02f6f8a8ULL},
        {"ValhallConstCSE",                  0x02f6fce0ULL},
        {"ValhallOptimizeRegSequence",       0x02f718f8ULL},
        {"ValhallPropagateOutputModifiers",  0x02f703e8ULL},
        {"ValhallPropagateInputModifiers",   0x02f70320ULL},
        {"ValhallPeepholeOptimizer",         0x02f719c0ULL},
        {"MaliPreRegAlloc",                  0x02f87088ULL},
        {"ValhallSmallConstantPropagation",  0x02f72300ULL},
        {"ValhallProcessImplicitDefs",       0x02f71e50ULL},
        {"ValhallGlobalConstProp",           0x02f70258ULL},
        {"ValhallExpandBlend",               0x02f6ff38ULL},
        {"ValhallUpdateMode",                0x02f75210ULL},
        {"ValhallBreakLiveRange",            0x02f6fb50ULL},
        {"ValhallCreateImmSequence",         0x02f6fe70ULL},
        {"DetectDeadLanes",                  0x02f8a668ULL},
        {"ProcessImplicitDefs",              0x02f8d318ULL},
        {"UnreachableMachineBlockElim",      0x02f90080ULL},
        {"PHIElimination",                   0x02f8cff0ULL},
        {"TwoAddressInstructionPass",        0x02f8ff10ULL},
        {"LiveIntervals",                    0x02f8b2a8ULL},
        {"RegisterCoalescer",                0x02f8d9e8ULL},
        {"RenameIndependentSubregs",         0x02f8dbd8ULL},
        {"MachineScheduler",                 0x02f8c698ULL},
        {"MachineScheduler",                 0x02f8c7a0ULL},
        {"RAGreedy",                         0x02f8d730ULL},
        {"VirtRegRewriter",                  0x02f90210ULL},
        {"StackSlotColoring",                0x02f8e188ULL},
        {"ValhallUnspiller",                 0x02f75148ULL},
        {"ValhallSIMDStateSaveRestore",      0x02f71fe0ULL},
        {"PostRAMachineSinking",             0x02f8ccd0ULL},
        {"ValhallPostRALICM",                0x02f71b50ULL},
        {"ShrinkWrap",                       0x02f8de20ULL},
        {"PEI",                              0x02f8d4b0ULL},
        {"ValhallSpillVectorizer",           0x02f723c8ULL},
        {"TailDuplicateBase",                0x02f8e250ULL},
        {"TailDuplicateBase",                0x02f8e318ULL},
        {"MachineCopyPropagation",           0x02f8bba0ULL},
        {"ExpandPostRA",                     0x02f8a7f8ULL},
        {"ValhallInstructionPatcher",        0x02f71460ULL},
        {"ValhallPostRAOptimizeNode",        0x02f71c18ULL},
        {"BranchFolderPass",                 0x02f8a228ULL},
        {"ValhallSingleBackEdge",            0x02f72170ULL},
        {"ValhallConvergence",               0x02f6fda8ULL},
        {"ValhallLegalizeEmptyBlocks",       0x02f71768ULL},
        {"ValhallPreAntiDepSched",           0x02f71ce0ULL},
        {"PostMachineScheduler",             0x02f8c8a0ULL},
        {"MaliFIElimination",                0x02f8d3e0ULL},
        {"ValhallExpandViewportTransform",   0x02f70000ULL},
        {"ValhallFixedWaits",                0x02f752d8ULL},
        {"ValhallClauseDepAnalysis",         0x02f6fc18ULL},
        {"ValhallFinalize",                  0x02f700c8ULL},
        {"ValhallStaticInstrCount",          0x02f72558ULL},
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
        case HookKind::NewPmFuncPass:
        case HookKind::NewPmLoopPass:   return mali_bionic::trace::CompilerLayer::LlvmNewPm;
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
        else if (s.kind == HookKind::NewPmLoopPass) layer = "NewPM(Loop)";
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
