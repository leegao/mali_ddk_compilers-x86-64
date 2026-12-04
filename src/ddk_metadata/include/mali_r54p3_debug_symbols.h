/* Compiled-once C ABI for Google r54p3 .gnu_debugdata symbol resolution. */
#ifndef MALI_DDK_METADATA_R54P3_DEBUG_SYMBOLS_H
#define MALI_DDK_METADATA_R54P3_DEBUG_SYMBOLS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*MaliR54p3DebugSymbolVisitorFn)(uint32_t rva, const char *name, void *user);

const char *mali_r54p3_lookup_debug_symbol_by_va(uint64_t va);
void mali_r54p3_visit_debug_symbols(MaliR54p3DebugSymbolVisitorFn visitor, void *user);
size_t mali_r54p3_debug_symbol_count(void);
uint64_t mali_r54p3_lookup_rva_by_name(const char *name);

#ifdef __cplusplus
}
#endif

#endif /* MALI_DDK_METADATA_R54P3_DEBUG_SYMBOLS_H */
