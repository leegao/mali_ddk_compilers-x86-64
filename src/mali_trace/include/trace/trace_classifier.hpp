#pragma once

#include "trace_types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mali_bionic::trace {

/// Compact metadata cached per symbol RVA inside the O(1) classifier hash table.
struct ClassifiedSymbol {
    uint32_t rva = 0;
    uint8_t  tier_and_layer = 0; // packed SymbolTier + CompilerLayer
    const char* full_name = nullptr;
};

/// Precomputes an O(1) open-addressed RVA -> SymbolTier/CompilerLayer table from
/// r54p3_debug_symbols.h and registered Tier-0 pass entrypoints.
class TraceClassifier {
public:
    TraceClassifier() = default;

    /// Build the lookup table from the full r54p3 debug symbol table (64,066 entries),
    /// promoting registered pass entry RVAs to Tier 0 and optional regex matches to Tier 1.
    void initialize(const std::vector<PassSlotMeta>& pass_catalog,
                    const std::string& include_regex = "");

    /// Initialize from an arbitrary symbol table (used by unit tests).
    void initialize_from_symbols(const uint32_t* rvas,
                                 const char* const* names,
                                 size_t count,
                                 const std::vector<PassSlotMeta>& pass_catalog,
                                 const std::string& include_regex = "");

    /// O(1) lookup by guest RVA (offset from IMAGE_BASE). Returns nullptr if unknown.
    const ClassifiedSymbol* lookup(uint32_t rva) const;

    /// Register a synthetic Tier-0 symbol (e.g. lifted mali_kbase.ko function) for Perfetto display.
    void register_synthetic_symbol(uint32_t rva, const char* name);

    /// Convenience helper returning packed tier+layer for an RVA (unknown RVAs default to Tier 1).
    uint8_t classify_rva_packed(uint32_t rva) const;

    /// Pure deterministic classification of a demangled symbol name (without RVA table).
    static SymbolTier classify_symbol_name(const char* name);

    /// Infer the compiler pipeline layer from a demangled symbol name.
    static CompilerLayer infer_layer_from_name(const char* name);

    /// Produce a concise, readable short name (stripping argument lists and noisy prefixes)
    /// suitable for timeline tables and Graphviz labels.
    static std::string shorten_symbol_name(const char* full_name, size_t max_len = 56);

    size_t table_capacity() const { return table_.size(); }
    size_t symbol_count() const { return count_; }

private:
    void insert_entry(uint32_t rva, uint8_t tier_and_layer, const char* name);

    std::vector<ClassifiedSymbol> table_;
    size_t mask_ = 0;
    size_t count_ = 0;
};

} // namespace mali_bionic::trace

using MaliTraceDebugSymbolLookupFn = const char* (*)(uint64_t fn_va);
using MaliTraceSymbolVisitorFn = void (*)(uint32_t rva, const char* name, void* user);
using MaliTraceDebugSymbolEnumFn = void (*)(MaliTraceSymbolVisitorFn visitor, void* user);
extern "C" void mali_trace_set_debug_symbol_provider(
    MaliTraceDebugSymbolLookupFn lookup_fn,
    MaliTraceDebugSymbolEnumFn enum_fn,
    size_t approx_count);
extern "C" const char* mali_trace_lookup_debug_symbol(uint64_t fn_va);
