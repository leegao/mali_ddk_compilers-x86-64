#include "mali_r54p3_debug_symbols.h"

#if __has_include("../generated/r54p3_debug_symbols.h")
#include "../generated/r54p3_debug_symbols.h"
#define MALI_DDK_METADATA_HAS_R54P3_SYMS 1
#endif

extern "C" {

const char *mali_r54p3_lookup_debug_symbol_by_va(uint64_t va) {
#if defined(MALI_DDK_METADATA_HAS_R54P3_SYMS)
    return r54p3_lookup_debug_symbol_by_va(va);
#else
    (void)va;
    return nullptr;
#endif
}

void mali_r54p3_visit_debug_symbols(MaliR54p3DebugSymbolVisitorFn visitor, void *user) {
#if defined(MALI_DDK_METADATA_HAS_R54P3_SYMS)
    if (!visitor) return;
    for (size_t i = 0; i < kR54p3DebugSymbolCount; ++i) {
        visitor(kR54p3DebugSymbols[i].rva, kR54p3DebugSymbols[i].name, user);
    }
#else
    (void)visitor;
    (void)user;
#endif
}

size_t mali_r54p3_debug_symbol_count(void) {
#if defined(MALI_DDK_METADATA_HAS_R54P3_SYMS)
    return kR54p3DebugSymbolCount;
#else
    return 0;
#endif
}


uint64_t mali_r54p3_lookup_rva_by_name(const char *name) {
#if defined(MALI_DDK_METADATA_HAS_R54P3_SYMS)
    return name ? r54p3_rva_by_name(name) : 0ULL;
#else
    (void)name;
    return 0ULL;
#endif
}

} // extern "C"

