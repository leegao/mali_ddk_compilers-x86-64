#include "../ddk_profile.h"
#include "pass_hooks_mtk_r38p1.inc"

namespace mali_oracle {

const MaliDdkProfile& get_ddk_profile() {
    static const MaliDdkProfile kProfile = {
        /*ddk_tag=*/"mtk_r38p1",
        /*build_id_short=*/"2d49c1ca",
        /*oracle_name=*/"panthor_mtk_r38p1_oracle",
        /*default_so_path=*/"ddk/libGLES_mali-corat-mtk-r38p1.so",
        /*image_base=*/0x400000000ULL,
        /*default_gpu_id=*/0x1c0000U,
        /*ctx_malloc_offset=*/0x70U,
        /*ctx_free_offset=*/0x78U,
        /*ctx_gpu_id_offset=*/0x88U,
        /*ctx_spirv_flag_offset=*/0xbfU,
        /*compile_out_results_stack_offset=*/0x08U,
        /*rva_ctx_malloc=*/0ULL, // Routed via kSynthCtxMallocVA -> guest_heap_alloc
        /*rva_ctx_free=*/0ULL,   // Routed via kSynthCtxFreeVA   -> guest_heap_free
        // Auto-recovered by tools/bringup/ddk_probe.py from cmpbe_v2_deserialize_MBS2_to_C (0x017fe8c0)
        /*rva_mempool_tracker_init=*/0x01652c40ULL,
        /*rva_mempool_init=*/0x01652830ULL,
        /*rva_mempool_alloc=*/0x016529b0ULL,
        /*rva_chunk_stream_init_for_read=*/0x01939b10ULL,
        /*rva_chunk_read_MBS2=*/0x01939b50ULL,
        /*mempool_init_ok_val=*/1,
        /*has_debug_symbols=*/false,
        /*has_pass_hooks=*/true,
        /*has_r54p3_icd_bss_init=*/false,
        /*enable_5th_gen_hw_bits=*/true,
        /*aot_seeds_path=*/"build/aot_gen_mtk_r38p1/aot_seeds_mtk_r38p1.txt",
        /*unhandled_jit_path=*/"build/aot_gen_mtk_r38p1/unhandled_jit_mtk_r38p1.txt",
        /*pass_hooks=*/kPassHooks_mtk_r38p1,
        /*pass_hooks_count=*/kPassHooks_mtk_r38p1_Count,
    };
    return kProfile;
}

} // namespace mali_oracle
