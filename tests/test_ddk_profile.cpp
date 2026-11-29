#include "ddk_profile.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s\n", msg);
        ++g_failures;
    }
}

} // namespace

int main() {
    const mali_oracle::MaliDdkProfile& prof = mali_oracle::get_ddk_profile();

    check(prof.ddk_tag != nullptr && prof.ddk_tag[0] != '\0', "ddk_tag is non-empty");
    check(prof.build_id_short != nullptr && std::strlen(prof.build_id_short) == 8,
          "build_id_short is 8 hex chars for JIT cache isolation");
    check(prof.oracle_name != nullptr && prof.oracle_name[0] != '\0', "oracle_name is non-empty");
    check(prof.default_so_path != nullptr && prof.default_so_path[0] != '\0', "default_so_path is non-empty");
    check(prof.image_base == 0x400000000ULL, "image_base is 0x400000000");
    check(prof.default_gpu_id == 0x1c0000U, "default_gpu_id is 0x1c0000");

    // Synthetic allocator VAs must remain distinct and outside guest ELF space.
    check(mali_oracle::kSynthCtxMallocVA != mali_oracle::kSynthCtxFreeVA,
          "synthetic malloc and free VAs are distinct");
    check(mali_oracle::kSynthCtxMallocVA >= 0xF0000000ULL &&
              mali_oracle::kSynthCtxMallocVA < prof.image_base,
          "synthetic malloc VA is in reserved thunk range");

    // Isolated per-DDK seed and JIT profile paths must be non-empty.
    check(prof.aot_seeds_path != nullptr && prof.aot_seeds_path[0] != '\0', "aot_seeds_path is set");
    check(prof.unhandled_jit_path != nullptr && prof.unhandled_jit_path[0] != '\0', "unhandled_jit_path is set");

    // Every profile must provide non-zero MBS2/mempool RVAs.
    check(prof.rva_mempool_tracker_init != 0, "rva_mempool_tracker_init is set");
    check(prof.rva_mempool_init != 0, "rva_mempool_init is set");
    check(prof.rva_mempool_alloc != 0, "rva_mempool_alloc is set");
    check(prof.rva_chunk_stream_init_for_read != 0, "rva_chunk_stream_init_for_read is set");
    check(prof.rva_chunk_read_MBS2 != 0, "rva_chunk_read_MBS2 is set");

    if (std::strcmp(prof.ddk_tag, "mtk_r38p1") == 0) {
        check(prof.ctx_malloc_offset == 0x70U, "mtk_r38p1 ctx_malloc_offset is 0x70 (-8B vs r44p1)");
        check(prof.ctx_free_offset == 0x78U, "mtk_r38p1 ctx_free_offset is 0x78 (-8B vs r44p1)");
        check(prof.ctx_gpu_id_offset == 0x88U, "mtk_r38p1 ctx_gpu_id_offset is 0x88 (-16B vs r44p1)");
        check(prof.ctx_spirv_flag_offset == 0xbfU, "mtk_r38p1 ctx_spirv_flag_offset is 0xbf");
        check(prof.rva_ctx_malloc == 0ULL && prof.rva_ctx_free == 0ULL,
              "mtk_r38p1 routes ctx malloc/free via synthetic thunks");
        check(prof.mempool_init_ok_val == 1, "mtk_r38p1 _essl_mempool_init returns bool 1 on success");
        check(!prof.has_debug_symbols, "mtk_r38p1 is stripped");
        check(prof.has_pass_hooks && prof.pass_hooks != nullptr && prof.pass_hooks_count >= 50,
              "mtk_r38p1 carries auto-recovered pass hook table");
        check(!prof.has_r54p3_icd_bss_init, "mtk_r38p1 skips r54p3 .bss format table init");
        check(std::strcmp(prof.aot_seeds_path, "aot_seeds.txt") != 0,
              "mtk_r38p1 does not clobber r54p3 aot_seeds.txt");
    } else if (std::strcmp(prof.ddk_tag, "r44p1") == 0) {
        check(prof.ctx_malloc_offset == 0x78U, "r44p1 ctx_malloc_offset is 0x78");
        check(prof.ctx_free_offset == 0x80U, "r44p1 ctx_free_offset is 0x80");
        check(prof.ctx_gpu_id_offset == 0x98U, "r44p1 ctx_gpu_id_offset is 0x98");
        check(prof.ctx_spirv_flag_offset == 0xd8U, "r44p1 ctx_spirv_flag_offset is 0xd8");
        check(prof.rva_ctx_malloc == 0ULL && prof.rva_ctx_free == 0ULL,
              "r44p1 routes ctx malloc/free via synthetic thunks");
        check(prof.mempool_init_ok_val == 1, "r44p1 _essl_mempool_init returns bool 1 on success");
        check(!prof.has_debug_symbols, "r44p1 is stripped");
        check(prof.has_pass_hooks && prof.pass_hooks != nullptr && prof.pass_hooks_count >= 60,
              "r44p1 carries auto-recovered pass hook table");
        check(!prof.has_r54p3_icd_bss_init, "r44p1 skips r54p3 .bss format table init");
        check(std::strcmp(prof.aot_seeds_path, "aot_seeds.txt") != 0,
              "r44p1 does not clobber r54p3 aot_seeds.txt");
    } else if (std::strcmp(prof.ddk_tag, "r54p3") == 0) {
        check(prof.ctx_malloc_offset == 0x78U, "r54p3 ctx_malloc_offset is 0x78");
        check(prof.ctx_free_offset == 0x80U, "r54p3 ctx_free_offset is 0x80");
        check(prof.ctx_gpu_id_offset == 0x98U, "r54p3 ctx_gpu_id_offset is 0x98");
        check(prof.ctx_spirv_flag_offset == 0xd6U, "r54p3 ctx_spirv_flag_offset is 0xd6");
        check(prof.rva_ctx_malloc != 0ULL && prof.rva_ctx_free != 0ULL,
              "r54p3 uses DDK-native ctx malloc/free RVAs");
        check(prof.mempool_init_ok_val == 0, "r54p3 _essl_mempool_init returns 0 on success");
        check(prof.has_debug_symbols, "r54p3 has debug symbols");
        check(prof.has_pass_hooks, "r54p3 enables pass hooks");
        check(prof.has_r54p3_icd_bss_init, "r54p3 enables .bss format table init");
    } else {
        check(false, "unexpected ddk_tag");
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "test_ddk_profile (%s): %d failure(s)\n", prof.ddk_tag, g_failures);
        return 1;
    }
    std::printf("test_ddk_profile (%s): PASS (pass_hooks=%zu)\n", prof.ddk_tag, prof.pass_hooks_count);
    return 0;
}
