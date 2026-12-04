#include "../../src/ddk_compiler/ddk_profile.hpp"
#include "pass_hooks_exynos_r38p1_bifrost-starlte.inc"

#include <cstddef>

namespace mali_bionic::oracle {

const MaliDdkProfile& get_ddk_profile() {
    static const MaliDdkProfile kProfile = {
        /*ddk_tag=*/"exynos_r38p1_bifrost-starlte",
        /*build_id_short=*/"d740ab26",
        /*oracle_name=*/"ddk_exynos_r38p1_bifrost-starlte_compiler",
        /*default_so_path=*/"ddk/libGLES_mali-exynos9810-exynose-r38p1-bifrost.so",
        /*image_base=*/0x400000000ULL,
        /*default_gpu_id=*/0xe0001U,
        /*ctx_malloc_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_exynos_r38p1_bifrost_starlte, malloc_fn)),
        /*ctx_free_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_exynos_r38p1_bifrost_starlte, free_fn)),
        /*ctx_gpu_id_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_exynos_r38p1_bifrost_starlte, gpu_id)),
        /*ctx_spirv_flag_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_exynos_r38p1_bifrost_starlte, is_spirv)),
        /*compile_out_results_stack_offset=*/static_cast<uint32_t>(offsetof(CmpbeCompileStackArgs_exynos_r38p1_bifrost_starlte, out_results_ptr)),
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
        /*aot_seeds_path=*/"build/aot_gen_exynos_r38p1_bifrost-starlte/aot_seeds_exynos_r38p1_bifrost-starlte.txt",
        /*unhandled_jit_path=*/"build/aot_gen_exynos_r38p1_bifrost-starlte/unhandled_jit_exynos_r38p1_bifrost-starlte.txt",
        /*pass_hooks=*/kPassHooks_exynos_r38p1_bifrost_starlte,
        /*pass_hooks_count=*/kPassHooks_exynos_r38p1_bifrost_starlte_Count,
    };
    return kProfile;
}

} // namespace mali_bionic::oracle
