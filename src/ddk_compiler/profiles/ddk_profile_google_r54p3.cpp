#include "guest_memory_map.h"
#include "../ddk_profile.hpp"
#include "pass_hooks_google_r54p3.inc"

#include <cstddef>

namespace mali_bionic::oracle {

const MaliDdkProfile& get_ddk_profile() {
    static const MaliDdkProfile kProfile = {
        /*ddk_tag=*/"google_r54p3",
        /*build_id_short=*/"6eda0781",
        /*oracle_name=*/"ddk_google_r54p3_compiler",
        /*default_so_path=*/"ddk/libGLES_mali.so",
        /*image_base=*/mali_bionic::mem::kGuestDriverBase,
        /*default_gpu_id=*/0x1c0000U,
        /*ctx_malloc_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_google_r54p3, malloc_fn)),
        /*ctx_free_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_google_r54p3, free_fn)),
        /*ctx_gpu_id_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_google_r54p3, gpu_id)),
        /*ctx_spirv_flag_offset=*/static_cast<uint32_t>(offsetof(CmpbeCtx_google_r54p3, is_spirv)),
        /*compile_out_results_stack_offset=*/static_cast<uint32_t>(offsetof(CmpbeCompileStackArgs_google_r54p3, out_results_ptr)),
        /*rva_ctx_malloc=*/0x01adf470ULL,
        /*rva_ctx_free=*/0x01adf480ULL,
        /*rva_mempool_tracker_init=*/0x01e09ea0ULL,
        /*rva_mempool_init=*/0x01e09b80ULL,
        /*rva_mempool_alloc=*/0x01e09d10ULL,
        /*rva_chunk_stream_init_for_read=*/0x02f0bf40ULL,
        /*rva_chunk_read_MBS2=*/0x02f0bf80ULL,
        /*mempool_init_ok_val=*/0,
        /*has_debug_symbols=*/true,
        /*has_pass_hooks=*/true,
        /*has_r54p3_icd_bss_init=*/true,
        /*enable_5th_gen_hw_bits=*/true,
        /*aot_seeds_path=*/"aot_seeds.txt",
        /*unhandled_jit_path=*/"unhandled_jit.txt",
        /*pass_hooks=*/nullptr,
        /*pass_hooks_count=*/0,
    };
    return kProfile;
}

} // namespace mali_bionic::oracle
