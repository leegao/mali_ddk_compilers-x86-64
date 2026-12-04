#include "guest_memory_map.h"
#include "../ddk_profile.hpp"
#include "pass_hooks_mtk-r54p1-X6871.inc"

#include <cstddef>

namespace mali_bionic::oracle {

const MaliDdkProfile& get_ddk_profile() {
    static const MaliDdkProfile kProfile = {
        /*ddk_tag=*/"mtk-r54p1-X6871",
        /*build_id_short=*/"e211b92d",
        /*oracle_name=*/"ddk_mtk-r54p1-X6871_compiler",
        /*default_so_path=*/"ddk/libGLES_mali-X6871-mtk-r54p1.so",
        /*image_base=*/mali_bionic::mem::kGuestDriverBase,
        /*default_gpu_id=*/0x1c0000U,
        /*ctx_malloc_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r54p1_X6871, malloc_fn)),
        /*ctx_free_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r54p1_X6871, free_fn)),
        /*ctx_gpu_id_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r54p1_X6871, gpu_id)),
        /*ctx_spirv_flag_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r54p1_X6871, is_spirv)),
        /*compile_out_results_stack_offset=*/static_cast<uint32_t>(offsetof(CmpbeCompileStackArgs_mtk_r54p1_X6871, out_results_ptr)),
        /*rva_ctx_malloc=*/0ULL,
        /*rva_ctx_free=*/0ULL,
        /*rva_mempool_tracker_init=*/0x01b274f0ULL,
        /*rva_mempool_init=*/0x01b271e0ULL,
        /*rva_mempool_alloc=*/0x01b27380ULL,
        /*rva_chunk_stream_init_for_read=*/0x01e648d0ULL,
        /*rva_chunk_read_MBS2=*/0x01e64910ULL,
        /*mempool_init_ok_val=*/0,
        /*has_debug_symbols=*/false,
        /*has_pass_hooks=*/true,
        /*has_r54p3_icd_bss_init=*/false,
        /*enable_5th_gen_hw_bits=*/true,
        /*aot_seeds_path=*/"build/aot_gen_mtk-r54p1-X6871/aot_seeds_mtk-r54p1-X6871.txt",
        /*unhandled_jit_path=*/"build/aot_gen_mtk-r54p1-X6871/unhandled_jit_mtk-r54p1-X6871.txt",
        /*pass_hooks=*/kPassHooks_mtk_r54p1_X6871,
        /*pass_hooks_count=*/kPassHooks_mtk_r54p1_X6871_Count,
    };
    return kProfile;
}

} // namespace mali_bionic::oracle
