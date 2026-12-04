#include "guest_memory_map.h"
#include "../ddk_profile.hpp"
#include "pass_hooks_mtk_r38p1-corat.inc"

#include <cstddef>

namespace mali_bionic::oracle {

const MaliDdkProfile& get_ddk_profile() {
    static const MaliDdkProfile kProfile = {
        /*ddk_tag=*/"mtk_r38p1-corat",
        /*build_id_short=*/"2d49c1ca",
        /*oracle_name=*/"ddk_mtk_r38p1-corat_compiler",
        /*default_so_path=*/"ddk/libGLES_mali-corat-mtk-r38p1.so",
        /*image_base=*/mali_bionic::mem::kGuestDriverBase,
        /*default_gpu_id=*/0x1c0000U,
        /*ctx_malloc_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r38p1_corat, malloc_fn)),
        /*ctx_free_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r38p1_corat, free_fn)),
        /*ctx_gpu_id_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r38p1_corat, gpu_id)),
        /*ctx_spirv_flag_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r38p1_corat, is_spirv)),
        /*compile_out_results_stack_offset=*/static_cast<uint32_t>(offsetof(CmpbeCompileStackArgs_mtk_r38p1_corat, out_results_ptr)),
        /*rva_ctx_malloc=*/0ULL,
        /*rva_ctx_free=*/0ULL,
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
        /*aot_seeds_path=*/"build/aot_gen_mtk_r38p1-corat/aot_seeds_mtk_r38p1-corat.txt",
        /*unhandled_jit_path=*/"build/aot_gen_mtk_r38p1-corat/unhandled_jit_mtk_r38p1-corat.txt",
        /*pass_hooks=*/kPassHooks_mtk_r38p1_corat,
        /*pass_hooks_count=*/kPassHooks_mtk_r38p1_corat_Count,
    };
    return kProfile;
}

} // namespace mali_bionic::oracle
