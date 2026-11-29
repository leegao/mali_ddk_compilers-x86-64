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
    check(prof.oracle_name != nullptr && std::strncmp(prof.oracle_name, "ddk_", 4) == 0,
          "oracle_name uses unified ddk_<vendor>_<ver>_compiler naming");
    check(prof.default_so_path != nullptr && prof.default_so_path[0] != '\0', "default_so_path is non-empty");
    check(prof.image_base == 0x400000000ULL, "image_base is 0x400000000");
    check(prof.default_gpu_id != 0U, "default_gpu_id is non-zero");
    check(mali_oracle::kSynthCtxMallocVA != mali_oracle::kSynthCtxFreeVA,
          "synthetic malloc and free VAs are distinct");
    check(prof.aot_seeds_path != nullptr && prof.aot_seeds_path[0] != '\0', "aot_seeds_path is set");
    check(prof.unhandled_jit_path != nullptr && prof.unhandled_jit_path[0] != '\0', "unhandled_jit_path is set");
    check(prof.rva_mempool_tracker_init != 0 && prof.rva_mempool_init != 0 &&
              prof.rva_mempool_alloc != 0 && prof.rva_chunk_stream_init_for_read != 0 &&
              prof.rva_chunk_read_MBS2 != 0,
          "all 5 internal MBS2/mempool RVAs are set");

    if (std::strcmp(prof.ddk_tag, "mtk_r32p1_jm") == 0) {
        check(prof.default_gpu_id == 0x110001U, "mtk_r32p1_jm default_gpu_id is Mali-G77 0x110001");
        check(!prof.enable_5th_gen_hw_bits, "mtk_r32p1_jm disables 5th-gen hw bits");
        check(prof.ctx_malloc_offset == 0x70U, "mtk_r32p1_jm ctx_malloc_offset is 0x70");
        check(prof.ctx_free_offset == 0x78U, "mtk_r32p1_jm ctx_free_offset is 0x78");
        check(prof.ctx_gpu_id_offset == 0x88U, "mtk_r32p1_jm ctx_gpu_id_offset is 0x88");
        check(prof.ctx_spirv_flag_offset == 0xbdU, "mtk_r32p1_jm ctx_spirv_flag_offset is 0xbd");
        check(prof.compile_out_results_stack_offset == 0x08U, "mtk_r32p1_jm stack offset is 0x08");
        check(prof.mempool_init_ok_val == 1, "mtk_r32p1_jm mempool_init returns bool 1");
        check(prof.pass_hooks != nullptr && prof.pass_hooks_count >= 90, "mtk_r32p1_jm pass hooks loaded");
    } else if (std::strcmp(prof.ddk_tag, "mtk_r38p1") == 0) {
        check(prof.ctx_malloc_offset == 0x70U, "mtk_r38p1 ctx_malloc_offset is 0x70");
        check(prof.ctx_free_offset == 0x78U, "mtk_r38p1 ctx_free_offset is 0x78");
        check(prof.ctx_gpu_id_offset == 0x88U, "mtk_r38p1 ctx_gpu_id_offset is 0x88");
        check(prof.ctx_spirv_flag_offset == 0xbfU, "mtk_r38p1 ctx_spirv_flag_offset is 0xbf");
        check(prof.compile_out_results_stack_offset == 0x08U, "mtk_r38p1 10-arg stack offset is 0x08");
        check(prof.mempool_init_ok_val == 1, "mtk_r38p1 mempool_init returns bool 1");
        check(prof.pass_hooks != nullptr && prof.pass_hooks_count >= 50, "mtk_r38p1 pass hooks loaded");
    } else if (std::strcmp(prof.ddk_tag, "mtk_r44p1") == 0 ||
               std::strcmp(prof.ddk_tag, "mtk_r44p1_lava") == 0 ||
               std::strcmp(prof.ddk_tag, "mtk_r44p1_rothko") == 0) {
        check(prof.ctx_malloc_offset == 0x78U, "mtk_r44p1 ctx_malloc_offset is 0x78");
        check(prof.ctx_free_offset == 0x80U, "mtk_r44p1 ctx_free_offset is 0x80");
        check(prof.ctx_gpu_id_offset == 0x98U, "mtk_r44p1 ctx_gpu_id_offset is 0x98");
        check(prof.ctx_spirv_flag_offset == 0xd8U, "mtk_r44p1 ctx_spirv_flag_offset is 0xd8");
        check(prof.compile_out_results_stack_offset == 0x10U, "mtk_r44p1 11-arg stack offset is 0x10");
        check(prof.mempool_init_ok_val == 1, "mtk_r44p1 mempool_init returns bool 1");
        check(prof.pass_hooks != nullptr && prof.pass_hooks_count >= 60, "mtk_r44p1 pass hooks loaded");
    } else if (std::strcmp(prof.ddk_tag, "mtk_r49p1") == 0 ||
               std::strcmp(prof.ddk_tag, "mtk_r49p1_op5aa5l1") == 0) {
        check(prof.ctx_malloc_offset == 0x80U, "mtk_r49p1 ctx_malloc_offset is 0x80");
        check(prof.ctx_free_offset == 0x88U, "mtk_r49p1 ctx_free_offset is 0x88");
        check(prof.ctx_gpu_id_offset == 0xa0U, "mtk_r49p1 ctx_gpu_id_offset is 0xa0");
        check(prof.ctx_spirv_flag_offset == 0xe0U, "mtk_r49p1 ctx_spirv_flag_offset is 0xe0");
        check(prof.compile_out_results_stack_offset == 0x10U, "mtk_r49p1 stack offset is 0x10");
        check(prof.mempool_init_ok_val == 1, "mtk_r49p1 mempool_init returns bool 1");
        check(prof.pass_hooks != nullptr && prof.pass_hooks_count >= 70, "mtk_r49p1 pass hooks loaded");
    } else if (std::strcmp(prof.ddk_tag, "mtk_r54p1") == 0) {
        check(prof.ctx_malloc_offset == 0x78U, "mtk_r54p1 ctx_malloc_offset is 0x78");
        check(prof.ctx_free_offset == 0x80U, "mtk_r54p1 ctx_free_offset is 0x80");
        check(prof.ctx_gpu_id_offset == 0x98U, "mtk_r54p1 ctx_gpu_id_offset is 0x98");
        check(prof.ctx_spirv_flag_offset == 0xd6U, "mtk_r54p1 ctx_spirv_flag_offset is 0xd6");
        check(prof.compile_out_results_stack_offset == 0x10U, "mtk_r54p1 stack offset is 0x10");
        check(prof.mempool_init_ok_val == 0, "mtk_r54p1 mempool_init returns int 0");
        check(prof.pass_hooks != nullptr && prof.pass_hooks_count >= 100, "mtk_r54p1 pass hooks loaded");
    } else if (std::strcmp(prof.ddk_tag, "google_r54p3") == 0) {
        check(prof.ctx_malloc_offset == 0x78U, "google_r54p3 ctx_malloc_offset is 0x78");
        check(prof.ctx_free_offset == 0x80U, "google_r54p3 ctx_free_offset is 0x80");
        check(prof.ctx_gpu_id_offset == 0x98U, "google_r54p3 ctx_gpu_id_offset is 0x98");
        check(prof.ctx_spirv_flag_offset == 0xd6U, "google_r54p3 ctx_spirv_flag_offset is 0xd6");
        check(prof.compile_out_results_stack_offset == 0x10U, "google_r54p3 stack offset is 0x10");
        check(prof.mempool_init_ok_val == 0, "google_r54p3 mempool_init returns int 0");
        check(prof.has_debug_symbols && prof.has_r54p3_icd_bss_init, "google_r54p3 symbolicated flags");
    } else if (std::strcmp(prof.ddk_tag, "mtk_r32p1_bifrost") == 0) {
        check(prof.ctx_malloc_offset == 0x70U, "mtk_r32p1_bifrost ctx_malloc_offset is 0x70");
        check(prof.ctx_free_offset == 0x78U, "mtk_r32p1_bifrost ctx_free_offset is 0x78");
        check(prof.ctx_gpu_id_offset == 0x88U, "mtk_r32p1_bifrost ctx_gpu_id_offset is 0x88");
        check(prof.ctx_spirv_flag_offset == 0xbdU, "mtk_r32p1_bifrost ctx_spirv_flag_offset is 0xbd");
        check(prof.compile_out_results_stack_offset == 0x08U, "mtk_r32p1_bifrost stack offset is 0x08");
        check(prof.default_gpu_id == 0x120100U, "mtk_r32p1_bifrost default_gpu_id is 0x120100");
        check(prof.mempool_init_ok_val == 1, "mtk_r32p1_bifrost mempool_init returns bool 1");
        check(!prof.enable_5th_gen_hw_bits, "mtk_r32p1_bifrost disables 5th-gen HW bits");
        check(prof.pass_hooks != nullptr && prof.pass_hooks_count >= 85, "mtk_r32p1_bifrost pass hooks loaded");
    } else if (std::strcmp(prof.ddk_tag, "exynos9810_r38p1_bifrost") == 0) {
        check(prof.ctx_malloc_offset == 0x70U, "exynos9810_r38p1_bifrost ctx_malloc_offset is 0x70");
        check(prof.ctx_free_offset == 0x78U, "exynos9810_r38p1_bifrost ctx_free_offset is 0x78");
        check(prof.ctx_gpu_id_offset == 0x88U, "exynos9810_r38p1_bifrost ctx_gpu_id_offset is 0x88");
        check(prof.ctx_spirv_flag_offset == 0xbfU, "exynos9810_r38p1_bifrost ctx_spirv_flag_offset is 0xbf");
        check(prof.compile_out_results_stack_offset == 0x08U, "exynos9810_r38p1_bifrost stack offset is 0x08");
        check(prof.default_gpu_id == 0x0e0001U, "exynos9810_r38p1_bifrost default_gpu_id is 0x0e0001 (Mali-G72)");
        check(prof.mempool_init_ok_val == 1, "exynos9810_r38p1_bifrost mempool_init returns bool 1");
        check(!prof.enable_5th_gen_hw_bits, "exynos9810_r38p1_bifrost disables 5th-gen HW bits");
        check(prof.pass_hooks != nullptr && prof.pass_hooks_count >= 85, "exynos9810_r38p1_bifrost pass hooks loaded");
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
