#pragma once

#include "trace_classifier.hpp"
#include "trace_types.hpp"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mali_bionic::trace {

/// Hot-path thread-local chunked arena recorder with O(1) Tier-3 suppression,
/// per-pass call-count hysteresis, calibrated rdtsc timestamping, and unwind safety.
class TraceRecorder {
public:
    static constexpr size_t kRecordsPerChunk = 32768; // 32,768 * 32B = 1 MB per chunk
    static constexpr size_t kMaxActiveFrames = 256;
    static constexpr size_t kMaxActivePasses = 32;

    static TraceRecorder& instance();

    /// Configure and activate the recorder before shader compilation begins.
    void start(const TraceConfig& cfg,
               const TraceClassifier* classifier,
               const std::vector<PassSlotMeta>& pass_catalog);

    /// Deactivate recording (retaining captured records for post-compilation model building).
    void stop();

    /// Reset all buffers and counters for reuse (used by unit tests).
    void reset();

    bool is_active() const { return active_; }
    const TraceConfig& config() const { return cfg_; }
    const TraceClassifier* classifier() const { return classifier_; }
    const std::vector<PassSlotMeta>& pass_catalog() const { return pass_catalog_; }

    /// Record a guest function entry from aot_so_trace_fn_enter.
    void on_fn_enter(uint64_t fn_va, uint64_t arg0, uint64_t arg1);

    /// Record a guest function exit from aot_so_trace_fn_exit.
    void on_fn_exit(uint64_t fn_va);

    /// Record a pass-hook boundary start. Returns the assigned pass_seq_id.
    uint32_t on_pass_begin(uint32_t slot_id,
                           CompilerLayer layer,
                           uint32_t bbs_before = 0,
                           uint32_t insts_before = 0,
                           bool skipped = false);

    /// Record a pass-hook boundary end with post-pass IR/MIR metrics.
    void on_pass_end(uint32_t slot_id,
                     CompilerLayer layer,
                     uint32_t bbs_after = 0,
                     uint32_t insts_after = 0,
                     bool skipped = false,
                     bool stopped = false);

    /// Record an instantaneous IR/MIR size counter sample.
    void on_ir_metric(uint32_t slot_id, CompilerLayer layer, uint32_t bbs, uint32_t insts);

    /// Synthesize matching FnExit and PassEnd records for all open frames after siglongjmp.
    void unwind_all();

    /// Tag a guest RVA as having been JIT-compiled by libmali_jit.so during this run.
    void mark_rva_jit_compiled(uint32_t rva);
    bool is_rva_jit_compiled(uint32_t rva) const;

    /// Calibrated monotonic nanosecond timestamp.
    uint64_t now_ns() const;

    /// Accessors for post-compilation model building.
    size_t total_records() const { return total_records_; }
    size_t dropped_records() const { return dropped_records_; }
    size_t suppressed_noise_calls() const { return suppressed_noise_calls_; }
    uint64_t start_ns() const { return trace_start_ns_; }
    uint64_t end_ns() const { return trace_end_ns_; }

    /// Iterate all recorded TraceRecords in chronological order.
    template <typename Fn>
    void for_each_record(Fn&& fn) const {
        for (const auto& chunk : chunks_) {
            for (const auto& rec : chunk) {
                fn(rec);
            }
        }
    }

    const std::vector<FoldedCallSummary>& folded_summaries() const { return folded_summaries_; }

private:
    TraceRecorder() = default;

    struct ActiveFrame {
        uint32_t rva = 0;
        uint32_t caller_rva = 0;
        uint64_t enter_ns = 0;
        uint8_t  tier_and_layer = 0;
        bool     recorded = false;
        bool     folded = false;
        bool     jit_compiled = false;
    };

    struct ActivePass {
        uint32_t slot_id = 0;
        uint32_t pass_seq_id = 0;
        CompilerLayer layer = CompilerLayer::Unknown;
        uint64_t enter_ns = 0;
        uint16_t entry_semantic_depth = 0;
    };

    struct HysteresisBucket {
        uint32_t hits = 0;
        uint64_t total_ns = 0;
        uint32_t folded_calls = 0;
        uint64_t folded_ns = 0;
        uint32_t caller_rva = 0;
        uint8_t  tier_and_layer = 0;
        bool     jit_compiled = false;
    };

    void calibrate_clock();
    void append_record(const TraceRecord& rec);
    void flush_pass_hysteresis(uint32_t pass_seq_id);

    bool active_ = false;
    TraceConfig cfg_{};
    const TraceClassifier* classifier_ = nullptr;
    std::vector<PassSlotMeta> pass_catalog_;

    bool use_rdtsc_ = false;
    uint64_t rdtsc_base_ = 0;
    uint64_t mono_base_ns_ = 0;
    double ns_per_tick_ = 1.0;
    mutable uint64_t last_ts_ns_ = 0;

    uint64_t trace_start_ns_ = 0;
    uint64_t trace_end_ns_ = 0;

    std::vector<std::vector<TraceRecord>> chunks_;
    size_t total_records_ = 0;
    size_t dropped_records_ = 0;
    size_t suppressed_noise_calls_ = 0;

    ActiveFrame frame_stack_[kMaxActiveFrames]{};
    uint32_t frame_depth_ = 0;
    uint16_t semantic_depth_ = 0;

    ActivePass pass_stack_[kMaxActivePasses]{};
    uint32_t pass_depth_ = 0;
    uint32_t next_pass_seq_ = 1;

    std::unordered_map<uint32_t, HysteresisBucket> pass_fn_hits_;
    std::vector<FoldedCallSummary> folded_summaries_;
    std::unordered_set<uint32_t> jit_rvas_;
};

} // namespace mali_bionic::trace

extern "C" {
void mali_trace_on_fn_enter(uint64_t fn_va, uint64_t arg0, uint64_t arg1);
void mali_trace_on_fn_exit(uint64_t fn_va);
void mali_trace_mark_jit_rva(uint32_t rva);
}
