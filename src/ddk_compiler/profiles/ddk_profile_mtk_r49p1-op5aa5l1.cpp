#include "guest_memory_map.h"
#include "../ddk_profile.hpp"
#include "pass_hooks_mtk_r49p1-op5aa5l1.inc"

#include <cstddef>

namespace mali_bionic::oracle {

const MaliDdkProfile& get_ddk_profile() {
    static const MaliDdkProfile kProfile = {
        /*ddk_tag=*/"mtk_r49p1-op5aa5l1",
        /*build_id_short=*/"c489346d",
        /*oracle_name=*/"ddk_mtk_r49p1-op5aa5l1_compiler",
        /*default_so_path=*/"ddk/libGLES_mali-OP5AA5L1-mtk-r49p1.so",
        /*image_base=*/mali_bionic::mem::kGuestDriverBase,
        /*default_gpu_id=*/0x1c0000U,
        /*ctx_malloc_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r49p1_op5aa5l1, malloc_fn)),
        /*ctx_free_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r49p1_op5aa5l1, free_fn)),
        /*ctx_gpu_id_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r49p1_op5aa5l1, gpu_id)),
        /*ctx_spirv_flag_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_mtk_r49p1_op5aa5l1, is_spirv)),
        /*compile_out_results_stack_offset=*/static_cast<uint32_t>(offsetof(CmpbeCompileStackArgs_mtk_r49p1_op5aa5l1, out_results_ptr)),
        /*rva_ctx_malloc=*/0ULL,
        /*rva_ctx_free=*/0ULL,
        /*rva_mempool_tracker_init=*/0x01c1e270ULL,
        /*rva_mempool_init=*/0x01c1df80ULL,
        /*rva_mempool_alloc=*/0x01c1e100ULL,
        /*rva_chunk_stream_init_for_read=*/0x01f6cbe0ULL,
        /*rva_chunk_read_MBS2=*/0x01f6cc20ULL,
        /*mempool_init_ok_val=*/1,
        /*has_debug_symbols=*/false,
        /*has_pass_hooks=*/true,
        /*has_r54p3_icd_bss_init=*/false,
        /*enable_5th_gen_hw_bits=*/true,
        /*aot_seeds_path=*/"build/aot_gen_mtk_r49p1-op5aa5l1/aot_seeds_mtk_r49p1-op5aa5l1.txt",
        /*unhandled_jit_path=*/"build/aot_gen_mtk_r49p1-op5aa5l1/unhandled_jit_mtk_r49p1-op5aa5l1.txt",
        /*pass_hooks=*/kPassHooks_mtk_r49p1_op5aa5l1,
        /*pass_hooks_count=*/kPassHooks_mtk_r49p1_op5aa5l1_Count,
    };
    return kProfile;
}

} // namespace mali_bionic::oracle
