# r54p3_cmpbe_v2_compile_lifted
AOT lifted cmpbe / llvm compiler passes from the Pixel 8 libGLES_mali.so

Example for nop.spv:

```
# mali-trace Flat Timeline | shader=nop.spv | stage=fragment | gpu=0x1c0000
# Seq  Layer        Pass / Subpass / Major Function                Calls   Incl(us)  Excl(us)  IR Delta
#01    SPIR2LIR     SPIR2LIR::convert_module                         1    22136.1      16.3
  ├─   [subpass]      sub_01ca15a0                               1       17.1      14.4
  ├─   [subpass]      sub_01ca18f0                               2        9.4       8.2
#02    CMPBE-LIR    legalize_cfg                                     1       37.0      24.5  BB=3->3 N=8->8
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.2       0.2
#04    CMPBE-LIR    split_blocks                                     1       12.6       7.7
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
  ├─   [subpass]      run_if_builtin_gen.llvm.6413668957663826393       1        0.1       0.1
#06    CMPBE-LIR    optimize_memcpy                                  1       18.9       2.5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#08    CMPBE-LIR    inline_functions                                 1       20.6      12.5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#10    CMPBE-LIR    tls2alloca                                       1       31.5       8.6
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
  ├─   [subpass]      cmpbep_run_if_large_shader                 1        1.6       1.2
#12    CMPBE-LIR    mem2reg                                          1      173.7      26.8  BB=3->3 N=8->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
  ├─   [subpass]      run_if_shading_multiple_views_at_once.llvm.6413668957...       1        1.8       1.8
#14    CMPBE-LIR    shrink_phis                                      1       34.8      28.8  BB=3->3 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#16    CMPBE-LIR    pre_expand_optimize                              1       18.0       7.3
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#18    CMPBE-LIR    simplify_nodes                                   1       86.7      15.5  BB=3->3 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
  ├─   [subpass]      run_if_yuv_samplers.llvm.6413668957663826393       1        0.6       0.5
  ├─   [subpass]      run_if_subsampled_images.llvm.6413668957663826393       1        0.6       0.4
#20    CMPBE-LIR    split_vector_combine                             1       31.4      15.7  BB=3->3 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#22    CMPBE-LIR    narrow_tl_wl                                     1       25.6      16.3  BB=3->3 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#24    CMPBE-LIR    alloca2const                                     1       25.6      24.2  BB=3->3 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#26    CMPBE-LIR    constant_fold_blocks                             1       47.2      19.7  BB=3->3 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#28    CMPBE-LIR    optimize_basic_block_sequences                   1       59.8      15.1  BB=3->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#30    CMPBE-LIR    optimize_basic_block_joins                       1       12.8       2.2
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#32    CMPBE-LIR    forward_tls_const                                1       10.5       2.9
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#34    CMPBE-LIR    loop_unroll                                      1       23.1      22.2  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#36    CMPBE-LIR    constant_fold_blocks                             1       12.2      11.9  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#38    CMPBE-LIR    optimize_basic_block_sequences                   1       12.3      11.9  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#40    CMPBE-LIR    optimize_basic_block_joins                       1        2.0       1.7
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#42    CMPBE-LIR    cse_nodes                                        1       44.7      12.9  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#44    CMPBE-LIR    simplify_nodes                                   1       24.1      12.6  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#46    CMPBE-LIR    mem2reg                                          1       26.5      12.0  BB=1->1 N=5->5
  ├─   [subpass]      mem2reg.llvm.8017625339375853227           1       13.7       8.6
  ├─   [subpass]      sub_000ba900 [folded +1]                   1        0.5       0.5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#48    CMPBE-LIR    remove_dead_code                                 1       66.1      13.8  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#50    CMPBE-LIR    shrink_phis                                      1       16.0      12.2  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#52    CMPBE-LIR    narrow_tl_wl                                     1       14.0      12.2  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#54    CMPBE-LIR    simplify_nodes                                   1       27.9      12.6  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#56    CMPBE-LIR    reassociate_nodes                                1       27.3      14.1  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
  ├─   [subpass]      run_if_fragment_shader.llvm.6413668957663826393       1        0.6       0.6
#58    CMPBE-LIR    varying_precision                                1       21.4      18.5  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#60    CMPBE-LIR    remove_undefs                                    1       21.0      12.4  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
  ├─   [subpass]      run_if_geometry_shader.llvm.6413668957663826393       1        0.6       0.6
  ├─   [subpass]      run_if_valhall.llvm.6413668957663826393       1        0.4       0.3
#62    CMPBE-LIR    coalesce_fifo_attributes                         1       23.6      12.7  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
  ├─   [subpass]      cmpbe_destroy_gles_shader                  1        0.6       0.6
  ├─   [subpass]      cmpbep_attr_get_bool                       6        2.9       1.8
  ├─   [subpass]      cmpbep_attr_set_bool                       1        0.5       0.4
  ├─   [subpass]      cmpbep_attr_set_uint64                     1        0.7       0.4
  ├─   [subpass]      cmpbep_variant_targets_set                 1        5.6       1.3
#64    CMPBE-LIR    cmpbep_noperspective_interpolation               1        3.9       2.4
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#66    CMPBE-LIR    program_metadata_pass                            1       10.5       2.7
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
  ├─   [subpass]      run_if_inlining_blend_shaders.llvm.6413668957663826393       1        0.1       0.1
#68    CMPBE-LIR    inline_functions                                 1       12.8       2.5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#70    CMPBE-LIR    conditional_select                               1       31.3      30.5  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#72    CMPBE-LIR    constant_fold_blocks                             1       12.3      12.0  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#74    CMPBE-LIR    range_analysis                                   1       15.5      12.5  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#76    CMPBE-LIR    optimize_precision                               1       24.1       0.0  BB=1->1 N=5->5
  ├─   [subpass]      optimize_precision.llvm.2779143023505728596       1        9.6       7.9
  ├─   [subpass]      gles_dispatch_init [folded +293]         293       13.1      13.1
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#78    CMPBE-LIR    remove_dead_code                                 1       59.6      16.2  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
  ├─   [subpass]      run_if_srt_and_vulkan.llvm.6413668957663826393       1        0.9       0.6
#80    CMPBE-LIR    shrink_phis                                      1       15.8      12.3  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#82    CMPBE-LIR    simplify_nodes                                   1       28.5      12.7  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#84    CMPBE-LIR    reassociate_nodes                                1       22.8      13.6  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
  ├─   [subpass]      run_if_sample_mask_written.llvm.6413668957663826393       1        5.8       0.2
  ├─   [subpass]      cmpbep_should_run_coalesce_ray_tracing_builtin       1        0.2       0.2
  ├─   [subpass]      cmpbep_run_pass                            2       36.9      24.1
#86    CMPBE-LIR    normalize_before_llvm                            1       19.3      12.7
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
#88    CMPBE-LIR    spirv_addr_alloc                                 1       23.1       2.8
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
  ├─   [subpass]      cmpbep_should_run_texture_index_masking       1        0.4       0.4
#90    CMPBE-LIR    vectorizer                                       1       16.4      12.5  BB=1->1 N=5->5
  ├─   [subpass]      cmpbep_compute_dominance_information       1        0.1       0.1
  ├─   [subpass]      cmpbep_should_run_per_stage_caching        1        0.2       0.2
  ├─   [subpass]      cmpbep_run_pass                            1      927.8      13.5
#92    LIR2LLVM     DummyModulePass                                  1     3880.3       1.7
#93    LLVM-NewPM   mali-simplifycfg                                 1      198.2       1.8
#94    LLVM-NewPM   MaliScalarizer                                   1       73.7       9.8
#95    LLVM-NewPM   DCEPass                                          1       38.5       1.6
#96    LLVM-NewPM   GVNPass                                          1      288.8       0.0
  ├─   [subpass]      GVNPass::run                               1      286.6      74.9
  ├─   [subpass]      Valhall::XMLInstrInfo::get [folded +5]       5        0.4       0.4
#97    LLVM-NewPM   MaliTexGatherOptimize                            1       14.3       1.4
#98    LLVM-NewPM   MaliOptimizeNode                                 1       34.8      11.5
#99    LLVM-NewPM   MaliIC                                           1      283.6       3.0
#100    LLVM-NewPM   mali-simplifycfg                                 1       13.9       1.1
#101    LLVM-NewPM   MaliOptimizeDiscard                              1        2.0       1.2
#102    LLVM-NewPM   SLPVectorizerPass                                1      109.8       7.3
#103    LLVM-NewPM   GVNPass                                          1       54.0       1.1
#104    LLVM-NewPM   mali-loop-schedule                               1       73.8       5.9
#105    LLVM-NewPM   LoopUnrollPass                                   1       13.7       1.5
#106    LLVM-NewPM   MaliOptimizeNode                                 1       11.9       0.8
#107    LLVM-NewPM   MaliIC                                           1       58.1       1.7
#108    LLVM-NewPM   MaliPilotShader                                  1      130.4      12.9
#109    LLVM-NewPM   mali-simplifycfg                                 1       12.3       0.9
#110    LLVM-NewPM   ADCEPass                                         1       57.0       1.3
#111    LLVM-NewPM   MaliIndexAllocation                              1      215.1      11.6
#112    LLVM-NewPM   mali-sink-eos-intrinsics                         1       16.1       1.1
#113    LLVM-NewPM   mali-expand-lib-calls                            1       42.8       1.2
#114    LLVM-NewPM   mali-simplifycfg                                 1       11.7       0.6
#115    LLVM-NewPM   MaliUniformAllocation                            1       45.6       1.3
#116    LLVM-NewPM   MaliLoadStoreVectorizer                          1      188.1       1.9
#117    LLVM-NewPM   MaliIC                                           1       61.3       3.0
#118    LLVM-NewPM   MaliOptimizeNode                                 1        6.2       0.8
#119    LLVM-NewPM   mali-latesimplifycfg                             1       14.5       2.3
#120    LLVM-NewPM   DCEPass                                          1        5.4       0.9
#121    LLVM-NewPM   MaliSplitSelects                                 1       13.1       0.9
  ├─   [subpass]      MaliTimeRegion::~MaliTimeRegion            8        0.6       0.6
  ├─   [subpass]      PassManagerImpl<...>::invalidateAnalyses       8        8.4       3.6
  ├─   [subpass]      CallAnalyzer::onAnalysisStart             15        1.0       1.0
  ├─   [subpass]      TimingInfo::getPassTimer                   8        0.6       0.6
  ├─   [subpass]      MaliFunctionPassManager::runOnModule       3    10018.4       1.5
  ├─   [subpass]      MaliSinkEOSIntrinsicsLegacy::runOnModule       1        4.0       0.2
  ├─   [subpass]      MaliFunctionOrderLegacy::runOnModule       1        3.3       0.4
  ├─   [subpass]      MaliCodeGenPrepareLegacy::runOnModule       1       59.3      19.7
  ├─   [subpass]      MaliFeaturePresenceLegacy::runOnModule       1       77.8       1.4
#123    Valhall-MIR  ValhallDAGToDAGISel                              1     2065.6      19.4
  ├─   [subpass]      releaseMemory                             29       40.0      30.8
  ├─   [subpass]      CallAnalyzer::onAnalysisStart             64        7.6       7.6
  ├─   [subpass]      TimingInfo::getPassTimer                  27        2.4       2.4
  ├─   [subpass]      MaliAnalysisResolver::findImplPass        33        2.7       2.7
  ├─   [subpass]      ProcessInfo::~ProcessInfo                 33        2.8       2.8
  ├─   [subpass]      FinalizeISel::runOnMachineFunction         1      141.5       3.6
  ├─   [subpass]      ValhallPilotOffset::runOnMachineFunction       1        0.4       0.4
  ├─   [subpass]      ValhallQuadDivergentTex::runOnMachineFunction       1       12.0       8.6
  ├─   [subpass]      sub_000ba900                               5        4.1       2.5
  ├─   [subpass]      MachineBlockPlacement::runOnMachineFunction       1        7.0       7.0
  ├─   [subpass]      TailDuplicateBase::runOnMachineFunction       1       10.7       5.2
  ├─   [subpass]      OptimizePHIs::runOnMachineFunction         1        1.5       1.4
  ├─   [subpass]      StackColoring::runOnMachineFunction        1        6.5       6.3
  ├─   [subpass]      LocalStackSlotPass::runOnMachineFunction       1        0.8       0.7
  ├─   [subpass]      DeadMachineInstructionElim::runOnMachineFunction       2       52.9      11.6
  ├─   [subpass]      MaliVRegLiveOverLoops::runOnMachineFunction       1        1.6       1.4
  ├─   [subpass]      MachineLICMBase::runOnMachineFunction       1       20.4      18.9
  ├─   [subpass]      ValhallTruncateImmediates::runOnMachineFunction       1       27.1      12.0
  ├─   [subpass]      PeepholeOptimizer::runOnMachineFunction       1       62.3      28.8
  ├─   [subpass]      MaliRemoveKillFlag::runOnMachineFunction       1       48.9      48.8
#125    Valhall-MIR  ValhallTexCombine                                1       53.2      17.6
  ├─   [subpass]      releaseMemory                              1        1.0       0.7
  ├─   [subpass]      CallAnalyzer::onAnalysisStart              5        0.5       0.5
  ├─   [subpass]      TimingInfo::getPassTimer                   1        0.1       0.1
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         1        0.1       0.1
#127    Valhall-MIR  ValhallMachineOptimizeNode                       1      101.5      11.9
  ├─   [subpass]      releaseMemory                              5       18.2      15.8
  ├─   [subpass]      CallAnalyzer::onAnalysisStart             23        2.3       2.3
  ├─   [subpass]      TimingInfo::getPassTimer                   4        0.3       0.3
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         6        0.6       0.6
  ├─   [subpass]      ProcessInfo::~ProcessInfo                  6        0.5       0.5
  ├─   [subpass]      sub_000ba900                               2        0.8       0.4
#129    Valhall-MIR  ValhallAllocateFAU                               1       62.0       2.0
  ├─   [subpass]      releaseMemory                              1        0.7       0.5
  ├─   [subpass]      CallAnalyzer::onAnalysisStart             10        0.8       0.8
  ├─   [subpass]      TimingInfo::getPassTimer                   2        0.2       0.2
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         2        0.2       0.2
  ├─   [subpass]      ProcessInfo::~ProcessInfo                  2        0.1       0.1
#131    Valhall-MIR  ValhallConstCSE                                  1       44.5       8.5
  ├─   [subpass]      releaseMemory                              1        0.7       0.5
  ├─   [subpass]      CallAnalyzer::onAnalysisStart              5        0.3       0.3
  ├─   [subpass]      TimingInfo::getPassTimer                   1        0.1       0.1
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         1        0.1       0.1
#133    Valhall-MIR  ValhallOptimizeRegSequence                       1        5.2       1.0
  ├─   [subpass]      releaseMemory                              1        0.7       0.5
  ├─   [subpass]      CallAnalyzer::onAnalysisStart              5        0.3       0.3
  ├─   [subpass]      TimingInfo::getPassTimer                   1        0.1       0.1
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         1        0.1       0.1
#135    Valhall-MIR  ValhallPropagateOutputModifiers                  1       20.1       6.4
  ├─   [subpass]      releaseMemory                              1        0.6       0.4
  ├─   [subpass]      CallAnalyzer::onAnalysisStart              5        0.4       0.4
  ├─   [subpass]      TimingInfo::getPassTimer                   1        0.1       0.1
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         1        0.1       0.1
#137    Valhall-MIR  ValhallPropagateInputModifiers                   1       75.7       8.9
  ├─   [subpass]      releaseMemory                              1        0.7       0.5
  ├─   [subpass]      CallAnalyzer::onAnalysisStart              5        0.3       0.3
  ├─   [subpass]      TimingInfo::getPassTimer                   1        0.1       0.1
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         1        0.1       0.1
#139    Valhall-MIR  ValhallPeepholeOptimizer                         1       42.1       1.2
  ├─   [subpass]      releaseMemory                              4        3.9       2.1
  ├─   [subpass]      CallAnalyzer::onAnalysisStart             20        1.9       1.9
  ├─   [subpass]      TimingInfo::getPassTimer                   4        0.3       0.3
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         4        0.3       0.3
  ├─   [subpass]      ProcessInfo::~ProcessInfo                  4        0.2       0.2
  ├─   [subpass]      MaliPreRegAlloc::runOnMachineFunction       1        2.8       1.6
  ├─   [subpass]      ValhallUpdateMode::runOnMachineFunction       1       91.7      74.1
#141    Valhall-MIR  ValhallSmallConstantPropagation                  1       29.0      11.2
  ├─   [subpass]      releaseMemory                              1        0.6       0.5
  ├─   [subpass]      CallAnalyzer::onAnalysisStart              5        0.5       0.5
  ├─   [subpass]      TimingInfo::getPassTimer                   1        0.1       0.1
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         1        0.1       0.1
#143    Valhall-MIR  ValhallGlobalConstProp                           1      252.3      10.5
  ├─   [subpass]      releaseMemory                              2        2.5       1.7
  ├─   [subpass]      CallAnalyzer::onAnalysisStart             10        0.8       0.8
  ├─   [subpass]      TimingInfo::getPassTimer                   2        0.1       0.1
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         2        0.2       0.2
  ├─   [subpass]      ProcessInfo::~ProcessInfo                  2        0.2       0.2
#145    Valhall-MIR  ValhallConstCSE                                  1       19.7       0.8
  ├─   [subpass]      releaseMemory                              2        1.3       0.9
  ├─   [subpass]      CallAnalyzer::onAnalysisStart             10        1.4       1.4
  ├─   [subpass]      TimingInfo::getPassTimer                   2        0.1       0.1
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         2        0.2       0.2
  ├─   [subpass]      ProcessInfo::~ProcessInfo                  2        0.1       0.1
#147    Valhall-MIR  ValhallExpandBlend                               1       70.7       2.4
  ├─   [subpass]      releaseMemory                              2        2.0       1.6
  ├─   [subpass]      CallAnalyzer::onAnalysisStart              6        0.5       0.5
  ├─   [subpass]      TimingInfo::getPassTimer                   1        0.1       0.1
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         1        0.1       0.1
#149    Valhall-MIR  ValhallBreakLiveRange                            1        4.5       1.8
  ├─   [subpass]      releaseMemory                              1        0.6       0.4
  ├─   [subpass]      CallAnalyzer::onAnalysisStart              5        0.4       0.4
  ├─   [subpass]      TimingInfo::getPassTimer                   1        0.1       0.1
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         1        0.1       0.1
#151    Valhall-MIR  ValhallCreateImmSequence                         1       10.2       1.4
  ├─   [subpass]      releaseMemory                             18       22.2      15.1
  ├─   [subpass]      CallAnalyzer::onAnalysisStart             64        5.8       5.8
  ├─   [subpass]      TimingInfo::getPassTimer                  25        2.1       2.1
  ├─   [subpass]      MaliAnalysisResolver::findImplPass        29        2.4       2.4
  ├─   [subpass]      ProcessInfo::~ProcessInfo                 20        1.3       1.3
  ├─   [subpass]      DetectDeadLanes::runOnMachineFunction       1       10.0       9.8
  ├─   [subpass]      ProcessImplicitDefs::runOnMachineFunction       1        1.2       1.0
  ├─   [subpass]      UnreachableMachineBlockElim::runOnMachineFunction       1        8.2       7.8
  ├─   [subpass]      PHIElimination::runOnMachineFunction       1       22.1      21.7
  ├─   [subpass]      TwoAddressInstructionPass::runOnMachineFunction       1       70.7      47.8
  ├─   [subpass]      LiveIntervals::runOnMachineFunction        1      124.6      64.7
  ├─   [subpass]      RegisterCoalescer::runOnMachineFunction       1      131.3      28.6
  ├─   [subpass]      RenameIndependentSubregs::runOnMachineFunction       1        1.6       1.3
  ├─   [subpass]      non-virtual thunk to                       1      440.4       0.5
  ├─   [subpass]      ValhallSubtarget::getRegisterInfo          3        0.2       0.2
  ├─   [subpass]      ValhallSubtarget::getInstrInfo             1        0.1       0.1
  ├─   [subpass]      RAGreedy::runOnMachineFunction             1      410.4      99.0
  ├─   [subpass]      VirtRegRewriter::runOnMachineFunction       1       41.3      28.0
  ├─   [subpass]      gles_dispatch_init                         1        0.1       0.1
#153    Valhall-MIR  ValhallUnspiller                                 1        7.3       6.8
  ├─   [subpass]      releaseMemory                              3        2.9       2.3
  ├─   [subpass]      CallAnalyzer::onAnalysisStart             11        1.3       1.3
  ├─   [subpass]      TimingInfo::getPassTimer                   2        0.2       0.2
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         2        0.2       0.2
  ├─   [subpass]      ProcessInfo::~ProcessInfo                  2        0.2       0.2
#155    Valhall-MIR  ValhallPostRALICM                                1        1.9       0.8
  ├─   [subpass]      releaseMemory                             16       24.9      13.4
  ├─   [subpass]      CallAnalyzer::onAnalysisStart             53        7.7       7.7
  ├─   [subpass]      TimingInfo::getPassTimer                   9        0.7       0.7
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         9        0.7       0.7
  ├─   [subpass]      ProcessInfo::~ProcessInfo                  9        0.6       0.6
  ├─   [subpass]      sub_000ba900                               2        2.0       0.4
  ├─   [subpass]      ShrinkWrap::runOnMachineFunction           1        2.0       1.8
  ├─   [subpass]      PEI::runOnMachineFunction                  1       93.1      44.2
  ├─   [subpass]      ValhallSpillVectorizer::runOnMachineFunction       1        6.4       3.7
  ├─   [subpass]      TailDuplicateBase::runOnMachineFunction       1       66.0      61.6
  ├─   [subpass]      MachineCopyPropagation::runOnMachineFunction       1       68.6      39.8
  ├─   [subpass]      ExpandPostRA::runOnMachineFunction         1       27.1      16.8
#157    Valhall-MIR  ValhallInstructionPatcher                        1      102.4       1.2
  ├─   [subpass]      releaseMemory                              1        0.6       0.4
  ├─   [subpass]      CallAnalyzer::onAnalysisStart              5        0.4       0.4
  ├─   [subpass]      TimingInfo::getPassTimer                   1        0.1       0.1
  ├─   [subpass]      MaliAnalysisResolver::findImplPass         1        0.1       0.1
#159    Valhall-MIR  ValhallPostRAOptimizeNode                        1        6.7       1.0
  ├─   [subpass]      releaseMemory                              8       14.5       6.6
  ├─   [subpass]      CallAnalyzer::onAnalysisStart             55        5.8       5.8
  ├─   [subpass]      TimingInfo::getPassTimer                  10        0.8       0.8
  ├─   [subpass]      MaliAnalysisResolver::findImplPass        15        1.2       1.2
  ├─   [subpass]      ProcessInfo::~ProcessInfo                 15        1.0       1.0
  ├─   [subpass]      sub_000ba900                               3        1.1       0.7
  ├─   [subpass]      BranchFolderPass::runOnMachineFunction       1       59.4       6.8
#161    Valhall-MIR  ValhallConvergence                               1       27.1       6.9
  ├─   [subpass]      releaseMemory                             14       13.2      10.0
  ├─   [subpass]      CallAnalyzer::onAnalysisStart             64        5.0       5.0
  ├─   [subpass]      TimingInfo::getPassTimer                  17        1.5       1.5
  ├─   [subpass]      MaliAnalysisResolver::findImplPass        19        1.4       1.4
  ├─   [subpass]      ProcessInfo::~ProcessInfo                  6        0.4       0.4
  ├─   [subpass]      ValhallLegalizeEmptyBlocks::runOnMachineFunction       2        2.4       2.3
  ├─   [subpass]      ValhallPreAntiDepSched::runOnMachineFunction       1        8.1       2.2
  ├─   [subpass]      sub_000ba900                               2        0.6       0.3
  ├─   [subpass]      non-virtual thunk to                       1      994.1       0.6
  ├─   [subpass]      ValhallSpillVectorizer::runOnMachineFunction       1        5.5       2.9
  ├─   [subpass]      MaliFIElimination::runOnMachineFunction       1       10.9       3.7
  ├─   [subpass]      ValhallFixupBlendComponents::runOnMachineFunction       1        0.5       0.5
  ├─   [subpass]      Valhall::ValhallFixedWaits::runOnMachineFunction       1       71.9      57.0
#163    Valhall-MIR  ValhallFinalize                                  1      343.4       9.7
```
