#pragma once

#include <cstdint>
#include "guest_memory_map.h"
#include <string>
#include <vector>

namespace mali_bionic::trace {

/// Guest virtual address base of libGLES_mali.so in ddk_google_r54p3_compiler.
static constexpr uint64_t kMaliImageBase = mali_bionic::mem::kGuestDriverBase;

/// Semantic importance tier assigned to each DDK function RVA at startup.
enum class SymbolTier : uint8_t {
    PassBoundary = 0, // Hooked LIR / LIR2LLVM / NewPM / Valhall-MIR pass entrypoints
    DdkSemantic  = 1, // Mali/Valhall/SPIR2LIR/CMPBE compiler logic
    LlvmCore     = 2, // Core LLVM optimization, ISel, scheduling, and regalloc passes
    Noise        = 3, // STL containers, SmallVector, DenseMap, cast/isa, mempool helpers
};

/// High-level compiler pipeline layer for grouping passes and coloring visualizations.
enum class CompilerLayer : uint8_t {
    Unknown    = 0,
    Spir2Lir   = 1,
    CmpbeLir   = 2,
    Lir2Llvm   = 3,
    LlvmNewPm  = 4,
    ValhallMir = 5,
    Mbs2Emit   = 6,
};

/// Human-readable short label for a CompilerLayer.
inline const char* compiler_layer_name(CompilerLayer layer) {
    switch (layer) {
        case CompilerLayer::Spir2Lir:   return "SPIR2LIR";
        case CompilerLayer::CmpbeLir:   return "CMPBE-LIR";
        case CompilerLayer::Lir2Llvm:   return "LIR2LLVM";
        case CompilerLayer::LlvmNewPm:  return "LLVM-NewPM";
        case CompilerLayer::ValhallMir: return "Valhall-MIR";
        case CompilerLayer::Mbs2Emit:   return "MBS2-Emit";
        default:                        return "Compiler";
    }
}

/// Kind of event appended to the hot-path recording arena.
enum class TraceEventKind : uint8_t {
    FnEnter   = 0, // Semantic compiler function entry
    FnExit    = 1, // Semantic compiler function exit
    PassBegin = 2, // Pass-hook boundary start
    PassEnd   = 3, // Pass-hook boundary end (with IR/MIR metrics)
    IrMetric  = 4, // Instant IR/MIR counter sample
};

/// Bitmask flags stored in TraceRecord::seq_flags.
static constexpr uint32_t kTraceFlagJitCompiled = (1U << 0);
static constexpr uint32_t kTraceFlagPassSkipped = (1U << 1);
static constexpr uint32_t kTraceFlagUnwound     = (1U << 2);
static constexpr uint32_t kTraceFlagPassStopped = (1U << 3);

/// Pack SymbolTier (low 2 bits) and CompilerLayer (bits 2..4) into a single byte.
inline uint8_t pack_tier_and_layer(SymbolTier tier, CompilerLayer layer) {
    return static_cast<uint8_t>((static_cast<uint8_t>(tier) & 0x3U) |
                                ((static_cast<uint8_t>(layer) & 0x7U) << 2));
}

inline SymbolTier unpack_tier(uint8_t packed) {
    return static_cast<SymbolTier>(packed & 0x3U);
}

inline CompilerLayer unpack_layer(uint8_t packed) {
    return static_cast<CompilerLayer>((packed >> 2) & 0x7U);
}

/// Cache-line-aligned 32-byte event record stored in the thread-local chunked arena.
struct alignas(32) TraceRecord {
    uint64_t timestamp_ns;   // Monotonic nanoseconds (calibrated rdtsc or CLOCK_MONOTONIC)
    uint32_t rva_or_pass_id; // Guest RVA (FnEnter/Exit) or PassHookSlot index (PassBegin/End)
    uint16_t depth;          // Semantic call stack depth (excludes filtered-out frames)
    uint8_t  kind;           // TraceEventKind
    uint8_t  tier_and_layer; // Low 2 bits: SymbolTier; Bits 2..4: CompilerLayer
    uint32_t arg0_or_bbs;    // Function arg0 hash or basic-block count
    uint32_t arg1_or_insts;  // Function arg1 hash or instruction/node count
    uint32_t caller_rva;     // Immediate semantic parent RVA (for O(1) edge reconstruction)
    uint32_t seq_flags;      // kTraceFlag* bitmask
};
static_assert(sizeof(TraceRecord) == 32, "TraceRecord must fit two per 64B cache line");

/// Filter preset controlling which tiers and hysteresis thresholds are active during recording.
enum class TraceFilterPreset : uint8_t {
    Minimal  = 0, // Tier 0 passes + top-level Tier 1 entrypoints (depth <= 2 inside pass)
    Standard = 1, // Tier 0 + Tier 1 + Tier 2 with per-pass hysteresis (K=64, <2us)
    Verbose  = 2, // Tier 0 + Tier 1 + Tier 2 with hysteresis disabled
};

/// Declarative metadata for a hooked pass slot, shared between pass hooks and tracer.
struct PassSlotMeta {
    uint32_t slot_id = 0;
    const char* name = "";
    CompilerLayer layer = CompilerLayer::Unknown;
    uint32_t entry_rva = 0;
};

/// Aggregated statistics for a function folded by per-pass hysteresis.
struct FoldedCallSummary {
    uint32_t pass_seq_id = 0;
    uint32_t fn_rva = 0;
    uint32_t caller_rva = 0;
    uint32_t folded_calls = 0;
    uint64_t folded_inclusive_ns = 0;
    uint8_t  tier_and_layer = 0;
    bool     jit_compiled = false;
};

/// Runtime configuration for mali-trace recording and multi-view emission.
struct TraceConfig {
    bool enabled = false;
    std::string out_dir;
    bool view_perfetto = false;
    bool view_perfetto_json = false;
    bool view_flat = false;
    bool view_summary = false;
    bool view_dot = false;
    bool flat_json_format = false;
    TraceFilterPreset filter_preset = TraceFilterPreset::Standard;
    std::string include_regex;
    size_t max_events = 2000000;
    size_t dot_max_nodes = 150;
    bool dot_merge_passes = false;
    uint32_t hysteresis_threshold = 64;
    uint64_t hysteresis_max_median_ns = 2000; // 2 us
};

} // namespace mali_bionic::trace
