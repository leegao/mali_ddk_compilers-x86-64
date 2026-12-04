#include "guest_memory_map.h"
#include "../ddk_profile.hpp"
#include "pass_hooks_mtk_r44p1-rothko.inc"

#include <cstddef>

namespace mali_bionic::oracle {

const MaliDdkProfile& get_ddk_profile() {
    static const MaliDdkProfile kProfile = {
        /*ddk_tag=*/"mtk_r44p1-rothko",
        /*build_id_short=*/"23571731",
        /*oracle_name=*/"ddk_mtk_r44p1-rothko_compiler",
        /*default_so_path=*/"ddk/libGLES_mali-rothko-mtk-r44p1.so",
        /*image_base=*/mali_bionic::mem::kGuestDriverBase,
        /*default_gpu_id=*/0x1c0000U,
        /*ctx_malloc_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r44p1_rothko, malloc_fn)),
        /*ctx_free_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r44p1_rothko, free_fn)),
        /*ctx_gpu_id_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r44p1_rothko, gpu_id)),
        /*ctx_spirv_flag_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r44p1_rothko, is_spirv)),
        /*compile_out_results_stack_offset=*/static_cast<uint32_t>(offsetof(CmpbeCompileStackArgs_mtk_r44p1_rothko, out_results_ptr)),
        /*rva_ctx_malloc=*/0ULL,
        /*rva_ctx_free=*/0ULL,
        /*rva_mempool_tracker_init=*/0x018c0390ULL,
        /*rva_mempool_init=*/0x018c0020ULL,
        /*rva_mempool_alloc=*/0x018c01e0ULL,
        /*rva_chunk_stream_init_for_read=*/0x01bfd980ULL,
        /*rva_chunk_read_MBS2=*/0x01bfd9c0ULL,
        /*mempool_init_ok_val=*/1,
        /*has_debug_symbols=*/false,
        /*has_pass_hooks=*/true,
        /*has_r54p3_icd_bss_init=*/false,
        /*enable_5th_gen_hw_bits=*/true,
        /*aot_seeds_path=*/"build/aot_gen_mtk_r44p1-rothko/aot_seeds_mtk_r44p1-rothko.txt",
        /*unhandled_jit_path=*/"build/aot_gen_mtk_r44p1-rothko/unhandled_jit_mtk_r44p1-rothko.txt",
        /*pass_hooks=*/kPassHooks_mtk_r44p1_rothko,
        /*pass_hooks_count=*/kPassHooks_mtk_r44p1_rothko_Count,
    };
    return kProfile;
}

} // namespace mali_bionic::oracle
