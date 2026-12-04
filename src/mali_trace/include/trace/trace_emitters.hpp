#pragma once

#include "trace_model.hpp"
#include "trace_types.hpp"

#include <string>

namespace mali_bionic::trace {

/// Emit View 1 (Perfetto native binary protobuf TracePacket stream) to a byte buffer.
std::string emit_perfetto_protobuf(const CompilerTrace& trace);

/// Emit View 1 companion (Chrome Trace Event JSON with "ph":"X" and "ph":"C") to a string.
std::string emit_perfetto_json(const CompilerTrace& trace);

/// Emit View 2 (Flat Timeline: Pass -> Subpass -> Major Functions) in text format.
std::string emit_flat_timeline(const CompilerTrace& trace);

/// Emit View 2 machine-readable companion (newline-delimited JSON).
std::string emit_flat_timeline_ndjson(const CompilerTrace& trace);

/// Emit View 3 (High-Level Pass Timeline: Top-Level Passes Only + Layer Breakdown).
std::string emit_pass_summary(const CompilerTrace& trace);

/// Emit View 4 (Graphviz DOT Control-Flow & Call-Topology Graph) with node complexity cap.
std::string emit_graphviz_dot(const CompilerTrace& trace, size_t max_nodes = 150);

/// Write all views requested in TraceConfig into cfg.out_dir (creating the directory if needed).
/// Returns true if all requested files were written successfully.
bool emit_configured_views(const CompilerTrace& trace, const TraceConfig& cfg, std::string* err_out = nullptr);

} // namespace mali_bionic::trace
