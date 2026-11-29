#include "../../oracle_runtime/ddk_profile.h"
#include "pass_hooks_exynos9810_r38p1_bifrost.inc"

#include <cstddef>

namespace mali_oracle {

const MaliDdkProfile& get_ddk_profile() {
    static const MaliDdkProfile kProfile = {
        /*ddk_tag=*/"exynos9810_r38p1_bifrost",
        /*build_id_short=*/"d740ab26",
        /*oracle_name=*/"ddk_exynos9810_r38p1_bifrost_compiler",
        /*default_so_path=*/"ddk/libGLES_mali-exynos9810-exynose-r38p1-bifrost.so",
        /*image_base=*/0x400000000ULL,
        /*default_gpu_id=*/0xe0001U,
        /*ctx_malloc_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_exynos9810_r38p1_bifrost, malloc_fn)),
        /*ctx_free_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_exynos9810_r38p1_bifrost, free_fn)),
        /*ctx_gpu_id_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_exynos9810_r38p1_bifrost, gpu_id)),
        /*ctx_spirv_flag_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_exynos9810_r38p1_bifrost, is_spirv)),
        /*compile_out_results_stack_offset=*/static_cast<uint32_t>(offsetof(CmpbeCompileStackArgs_exynos9810_r38p1_bifrost, out_results_ptr)),
        /*rva_ctx_malloc=*/0ULL,
        /*rva_ctx_free=*/0ULL,
        /*rva_mempool_tracker_init=*/0x01889ff0ULL,
        /*rva_mempool_init=*/0x01889ba0ULL,
        /*rva_mempool_alloc=*/0x01889d50ULL,
        /*rva_chunk_stream_init_for_read=*/0x01ba5610ULL,
        /*rva_chunk_read_MBS2=*/0x01ba5660ULL,
        /*mempool_init_ok_val=*/1,
        /*has_debug_symbols=*/true,
        /*has_pass_hooks=*/true,
        /*has_r54p3_icd_bss_init=*/false,
        /*enable_5th_gen_hw_bits=*/false,
        /*aot_seeds_path=*/"build/aot_gen_exynos9810_r38p1_bifrost/aot_seeds_exynos9810_r38p1_bifrost.txt",
        /*unhandled_jit_path=*/"build/aot_gen_exynos9810_r38p1_bifrost/unhandled_jit_exynos9810_r38p1_bifrost.txt",
        /*pass_hooks=*/kPassHooks_exynos9810_r38p1_bifrost,
        /*pass_hooks_count=*/kPassHooks_exynos9810_r38p1_bifrost_Count,
    };
    return kProfile;
}

} // namespace mali_oracle
