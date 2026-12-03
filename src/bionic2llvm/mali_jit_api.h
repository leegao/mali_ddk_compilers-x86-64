#pragma once

#include <cstddef>
#include <cstdint>

extern "C" {

/**
 * Initializes the on-demand JIT session using the default shader-compiler
 * closure PLT slot ordering and `g_aot_plt_table`.
 */
int mali_jit_init_session(const char *so_path, const char *cache_dir);

/**
 * Initializes the on-demand JIT session with an explicit caller-supplied PLT
 * slot table (e.g. `ddk_vulkan_icd`'s 397-slot `<prefix>_plt_imports.inc`) and
 * target PLT global symbol name. When `plt_slot_names` is non-null and
 * `plt_slot_count > 0`, JIT-compiled functions dispatch through the exact
 * `plt_table_name[i]` slots matching the host AOT binary.
 */
int mali_jit_init_session_ex(
    const char *so_path,
    const char *cache_dir,
    const char *const *plt_slot_names,
    size_t plt_slot_count,
    const char *plt_table_name);

/**
 * Initializes the on-demand JIT session with an explicit LifterPluginRegistry
 * plugin name (e.g. "ddk_compiler" vs "ddk_vulkan_icd") so compiler JIT sessions
 * do not apply Vulkan ICD lowering hooks.
 */
int mali_jit_init_session_with_plugin(
    const char *so_path,
    const char *cache_dir,
    const char *const *plt_slot_names,
    size_t plt_slot_count,
    const char *plt_table_name,
    const char *plugin_name);

/** Returns the active LifterPluginRegistry plugin name for the current JIT session. */
const char *mali_jit_get_active_plugin_name(void);

uint64_t mali_jit_find_func_start(uint64_t rva);
int mali_jit_get_func_info(uint64_t rva, const char **out_name, uint32_t *out_size);
int mali_jit_compile_subgraph(
    uint64_t root_rva,
    int max_batch_funcs,
    int max_depth,
    int (*query_rva_status)(uint64_t rva, void *user),
    void (*on_compiled)(uint64_t rva, void *fn_ptr, const char *fn_name, uint32_t fn_size, void *user),
    void *user);

} // extern "C"
