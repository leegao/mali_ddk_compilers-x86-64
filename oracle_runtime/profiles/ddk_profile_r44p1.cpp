#include "../ddk_profile.h"

namespace mali_oracle {

const MaliDdkProfile& get_ddk_profile() {
    static const MaliDdkProfile kProfile = {
        /*ddk_tag=*/"r44p1",
        /*oracle_name=*/"panthor_r44p1_oracle",
        /*default_so_path=*/"ddk/libGLES_mali.r44p1.so",
        /*image_base=*/0x400000000ULL,
        /*default_gpu_id=*/0x1c0000U,
        /*ctx_malloc_offset=*/0x78U,
        /*ctx_free_offset=*/0x80U,
        /*ctx_gpu_id_offset=*/0x98U,
        /*ctx_spirv_flag_offset=*/0xd8U,
        /*rva_ctx_malloc=*/0ULL, // Routed via kSynthCtxMallocVA -> guest_heap_alloc
        /*rva_ctx_free=*/0ULL,   // Routed via kSynthCtxFreeVA   -> guest_heap_free
        // Recovered via 1-to-1 structural isomorphism of exported cmpbe_v2_deserialize_MBS2_to_C (0x01aa6200)
        /*rva_mempool_tracker_init=*/0x018befb0ULL,
        /*rva_mempool_init=*/0x018bec40ULL,
        /*rva_mempool_alloc=*/0x018bee00ULL,
        /*rva_chunk_stream_init_for_read=*/0x01bf7280ULL,
        /*rva_chunk_read_MBS2=*/0x01bf72c0ULL,
        /*mempool_init_ok_val=*/1,
        /*has_debug_symbols=*/false,
        /*has_pass_hooks=*/false,
        /*has_r54p3_icd_bss_init=*/false,
        /*enable_5th_gen_hw_bits=*/true,
    };
    return kProfile;
}

} // namespace mali_oracle
