#pragma once

#include <cstddef>
#include <cstdint>

namespace mali_oracle {

/// Synthetic guest VAs for DDK-agnostic ctx->malloc and ctx->free callbacks.
/// Intercepted by aot_unhandled_plt / aot_indirect_dispatch and routed directly
/// to guest_heap_alloc / guest_heap_free so stripped DDKs do not need hardcoded
/// wrapper RVAs.
static constexpr uint64_t kSynthCtxMallocVA = 0xF0020000ULL;
static constexpr uint64_t kSynthCtxFreeVA   = 0xF0020010ULL;

/// Declarative per-DDK target profile isolating every binary-specific RVA,
/// struct offset, and feature toggle from the shared oracle runtime.
struct MaliDdkProfile {
    const char* ddk_tag;          // e.g., "r54p3" or "r44p1"
    const char* oracle_name;      // e.g., "panthor_r54p3_oracle" or "panthor_r44p1_oracle"
    const char* default_so_path;  // e.g., "ddk/libGLES_mali.so" or "ddk/libGLES_mali.r44p1.so"
    uint64_t image_base;          // Guest virtual base address (0x400000000ULL)
    uint32_t default_gpu_id;      // Default Valhall GPU ID (e.g., 0x1c0000 for Mali-G715/G615)

    // cmpbe context struct offsets
    uint32_t ctx_malloc_offset;
    uint32_t ctx_free_offset;
    uint32_t ctx_gpu_id_offset;
    uint32_t ctx_spirv_flag_offset;

    // Optional DDK-native ctx->malloc/free wrapper RVAs (0 => use kSynthCtxMallocVA/FreeVA)
    uint64_t rva_ctx_malloc;
    uint64_t rva_ctx_free;

    // Internal cmpbe/mempool RVAs used for structured MBS2 deserialization
    uint64_t rva_mempool_tracker_init;
    uint64_t rva_mempool_init;
    uint64_t rva_mempool_alloc;
    uint64_t rva_chunk_stream_init_for_read;
    uint64_t rva_chunk_read_MBS2;

    // Return value indicating success from _essl_mempool_init (r44p1: bool 1; r54p3: int 0)
    int mempool_init_ok_val;

    // Feature toggles separating symbolicated r54p3 from stripped MediaTek r44p1
    bool has_debug_symbols;
    bool has_pass_hooks;
    bool has_r54p3_icd_bss_init;
    bool enable_5th_gen_hw_bits;
};

/// Returns the active DDK profile linked into this oracle binary.
const MaliDdkProfile& get_ddk_profile();

} // namespace mali_oracle
