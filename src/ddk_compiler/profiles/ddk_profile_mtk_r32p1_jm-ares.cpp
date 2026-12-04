#include "guest_memory_map.h"
#include "../ddk_profile.hpp"
#include "pass_hooks_mtk_r32p1_jm-ares.inc"

#include <cstddef>

namespace mali_bionic::oracle {

const MaliDdkProfile& get_ddk_profile() {
    static const MaliDdkProfile kProfile = {
        /*ddk_tag=*/"mtk_r32p1_jm-ares",
        /*build_id_short=*/"c67a6db0",
        /*oracle_name=*/"ddk_mtk_r32p1_jm-ares_compiler",
        /*default_so_path=*/"ddk/libGLES_mali-ares-mtk-r32p1-jm.so",
        /*image_base=*/mali_bionic::mem::kGuestDriverBase,
        /*default_gpu_id=*/0x110001U,
        /*ctx_malloc_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r32p1_jm_ares, malloc_fn)),
        /*ctx_free_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r32p1_jm_ares, free_fn)),
        /*ctx_gpu_id_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r32p1_jm_ares, gpu_id)),
        /*ctx_spirv_flag_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r32p1_jm_ares, is_spirv)),
        /*compile_out_results_stack_offset=*/static_cast<uint32_t>(offsetof(CmpbeCompileStackArgs_mtk_r32p1_jm_ares, out_results_ptr)),
        /*rva_ctx_malloc=*/0ULL,
        /*rva_ctx_free=*/0ULL,
        /*rva_mempool_tracker_init=*/0x008a58f8ULL,
        /*rva_mempool_init=*/0x008a5688ULL,
        /*rva_mempool_alloc=*/0x008a57e4ULL,
        /*rva_chunk_stream_init_for_read=*/0x00b9b574ULL,
        /*rva_chunk_read_MBS2=*/0x00b9b5a8ULL,
        /*mempool_init_ok_val=*/1,
        /*has_debug_symbols=*/false,
        /*has_pass_hooks=*/true,
        /*has_r54p3_icd_bss_init=*/false,
        /*enable_5th_gen_hw_bits=*/false,
        /*aot_seeds_path=*/"build/aot_gen_mtk_r32p1_jm-ares/aot_seeds_mtk_r32p1_jm-ares.txt",
        /*unhandled_jit_path=*/"build/aot_gen_mtk_r32p1_jm-ares/unhandled_jit_mtk_r32p1_jm-ares.txt",
        /*pass_hooks=*/kPassHooks_mtk_r32p1_jm_ares,
        /*pass_hooks_count=*/kPassHooks_mtk_r32p1_jm_ares_Count,
    };
    return kProfile;
}

} // namespace mali_bionic::oracle
