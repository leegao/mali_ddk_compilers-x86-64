#pragma once

#include <cstdint>

extern "C" {

int mali_jit_init_session(const char *so_path, const char *cache_dir);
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
