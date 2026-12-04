#pragma once

#include "trace_classifier.hpp"
#include "trace_recorder.hpp"
#include "trace_types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace mali_bionic::trace {

/// Metadata about the compiled shader attached to the canonical trace model.
struct TraceRunMeta {
    std::string shader_path;
    std::string stage;
    uint32_t gpu_id = 0x1c0000;
    uint32_t isa_insns = 0;
    bool stopped_early = false;
};

/// A single balanced function or pass timing slice for Perfetto / Chrome JSON emission.
struct TraceSlice {
    uint64_t start_ns = 0;
    uint64_t end_ns = 0;
    uint32_t rva = 0;
    uint32_t pass_seq_id = 0;
    uint16_t depth = 0;
    CompilerLayer layer = CompilerLayer::Unknown;
    SymbolTier tier = SymbolTier::DdkSemantic;
    std::string name;
    bool is_pass = false;
    bool jit_compiled = false;
    bool unwound = false;
    bool skipped = false;
    uint32_t bbs_before = 0;
    uint32_t bbs_after = 0;
    uint32_t insts_before = 0;
    uint32_t insts_after = 0;
    uint32_t folded_calls = 0;
};

/// An IR/MIR size counter sample on the timeline.
struct IrCounterSample {
    uint64_t timestamp_ns = 0;
    CompilerLayer layer = CompilerLayer::Unknown;
    uint32_t bbs = 0;
    uint32_t insts = 0;
};

/// Aggregated semantic function node nested inside a PassSpan (Level 3 hierarchy).
struct FuncNode {
    uint32_t fn_rva = 0;
    std::string name;
    std::string short_name;
    SymbolTier tier = SymbolTier::DdkSemantic;
    uint32_t call_count = 0;
    uint32_t folded_calls = 0;
    uint64_t inclusive_ns = 0;
    uint64_t exclusive_ns = 0;
    bool jit_compiled = false;
    std::vector<FuncNode> children;
};

/// Top-level executed (or skipped) pass span (Level 2 hierarchy).
struct PassSpan {
    uint32_t pass_seq_id = 0;
    uint32_t slot_id = 0;
    std::string name;
    CompilerLayer layer = CompilerLayer::Unknown;
    uint64_t start_ns = 0;
    uint64_t end_ns = 0;
    bool skipped = false;
    bool stopped = false;
    bool unwound = false;
    bool has_ir_before = false;
    bool has_ir_after = false;
    uint32_t bbs_before = 0;
    uint32_t bbs_after = 0;
    uint32_t insts_before = 0;
    uint32_t insts_after = 0;
    std::vector<FuncNode> root_funcs;

    uint64_t duration_ns() const { return (end_ns >= start_ns) ? (end_ns - start_ns) : 0ULL; }
};

/// Vertex in the weighted topological call graph G = (V, E).
struct GraphVertex {
    uint32_t id = 0;
    uint32_t pass_seq_id = 0;
    uint32_t fn_rva = 0;
    std::string short_name;
    CompilerLayer layer = CompilerLayer::Unknown;
    bool is_pass_entry = false;
    bool jit_compiled = false;
    uint32_t call_count = 0;
    uint64_t inclusive_ns = 0;
    uint64_t exclusive_ns = 0;
};

/// Directed edge in G = (V, E): either a pass-to-pass spine edge or a semantic call edge.
struct GraphEdge {
    uint32_t from_id = 0;
    uint32_t to_id = 0;
    uint32_t call_count = 0;
    uint64_t total_ns = 0;
    bool is_spine = false;
    bool is_backedge = false;
    bool is_bypass = false;
};

/// Canonical post-compilation trace model shared by all 4 view emitters.
struct CompilerTrace {
    TraceRunMeta meta;
    uint64_t trace_start_ns = 0;
    uint64_t trace_end_ns = 0;
    size_t total_records = 0;
    size_t dropped_records = 0;
    size_t suppressed_noise_calls = 0;

    std::vector<PassSpan> passes;
    std::vector<TraceSlice> slices;
    std::vector<IrCounterSample> ir_counters;
    std::vector<GraphVertex> vertices;
    std::vector<GraphEdge> edges;

    uint64_t total_duration_ns() const {
        return (trace_end_ns >= trace_start_ns) ? (trace_end_ns - trace_start_ns) : 0ULL;
    }
};

/// Reconstructs a canonical CompilerTrace from recorded TraceRecords in a single linear pass.
class TraceModelBuilder {
public:
    static CompilerTrace build(const TraceRecorder& recorder, const TraceRunMeta& meta);

    /// Build from an explicit vector of records (used by unit tests).
    static CompilerTrace build_from_records(const std::vector<TraceRecord>& records,
                                            const std::vector<FoldedCallSummary>& folded,
                                            const TraceClassifier* classifier,
                                            const std::vector<PassSlotMeta>& pass_catalog,
                                            const TraceRunMeta& meta,
                                            bool merge_passes_in_graph = false);
};

} // namespace mali_bionic::trace
