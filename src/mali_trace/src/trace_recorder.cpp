#include "trace_recorder.hpp"

#include <cstring>
#include <ctime>
#include <fstream>
#include <string>

#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#endif

namespace mali_bionic::trace {

namespace {

inline uint64_t read_monotonic_ns() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
           static_cast<uint64_t>(ts.tv_nsec);
}

inline uint32_t va_to_rva(uint64_t va) {
    if (va >= kMaliImageBase && va < kMaliImageBase + 0x20000000ULL) {
        return static_cast<uint32_t>(va - kMaliImageBase);
    }
    if (va < 0x20000000ULL) {
        return static_cast<uint32_t>(va);
    }
    return static_cast<uint32_t>(va & 0xFFFFFFFFULL);
}

inline uint32_t fold_arg_hash(uint64_t v) {
    return static_cast<uint32_t>(v ^ (v >> 32));
}

bool cpu_has_invariant_tsc() {
#if defined(__x86_64__) || defined(_M_X64)
    std::ifstream f("/proc/cpuinfo");
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("flags", 0) == 0) {
            return (line.find("constant_tsc") != std::string::npos &&
                    line.find("nonstop_tsc") != std::string::npos);
        }
    }
#endif
    return false;
}

} // namespace

TraceRecorder& TraceRecorder::instance() {
    static TraceRecorder inst;
    return inst;
}

void TraceRecorder::calibrate_clock() {
    use_rdtsc_ = false;
#if defined(__x86_64__) || defined(_M_X64)
    if (!cpu_has_invariant_tsc()) return;
    uint64_t t0_ns = read_monotonic_ns();
    uint64_t c0 = __rdtsc();
    struct timespec req{};
    req.tv_sec = 0;
    req.tv_nsec = 5000000; // 5 ms calibration window
    nanosleep(&req, nullptr);
    uint64_t c1 = __rdtsc();
    uint64_t t1_ns = read_monotonic_ns();
    if (c1 > c0 && t1_ns > t0_ns) {
        double rate = static_cast<double>(t1_ns - t0_ns) / static_cast<double>(c1 - c0);
        if (rate > 0.05 && rate < 10.0) {
            rdtsc_base_ = c1;
            mono_base_ns_ = t1_ns;
            ns_per_tick_ = rate;
            use_rdtsc_ = true;
        }
    }
#endif
}

uint64_t TraceRecorder::now_ns() const {
    uint64_t ts = 0;
#if defined(__x86_64__) || defined(_M_X64)
    if (__builtin_expect(use_rdtsc_, 1)) {
        uint64_t c = __rdtsc();
        uint64_t delta = (c >= rdtsc_base_) ? (c - rdtsc_base_) : 0ULL;
        ts = mono_base_ns_ + static_cast<uint64_t>(static_cast<double>(delta) * ns_per_tick_);
    } else {
        ts = read_monotonic_ns();
    }
#else
    ts = read_monotonic_ns();
#endif
    if (ts < last_ts_ns_) ts = last_ts_ns_;
    last_ts_ns_ = ts;
    return ts;
}

void TraceRecorder::reset() {
    active_ = false;
    chunks_.clear();
    total_records_ = 0;
    dropped_records_ = 0;
    suppressed_noise_calls_ = 0;
    frame_depth_ = 0;
    semantic_depth_ = 0;
    pass_depth_ = 0;
    next_pass_seq_ = 1;
    last_ts_ns_ = 0;
    trace_start_ns_ = 0;
    trace_end_ns_ = 0;
    pass_fn_hits_.clear();
    folded_summaries_.clear();
    jit_rvas_.clear();
}

void TraceRecorder::start(const TraceConfig& cfg,
                          const TraceClassifier* classifier,
                          const std::vector<PassSlotMeta>& pass_catalog) {
    reset();
    cfg_ = cfg;
    classifier_ = classifier;
    pass_catalog_ = pass_catalog;
    calibrate_clock();
    chunks_.emplace_back();
    chunks_.back().reserve(kRecordsPerChunk);
    pass_fn_hits_.reserve(256);
    trace_start_ns_ = now_ns();
    active_ = true;
}

void TraceRecorder::stop() {
    if (!active_) return;
    trace_end_ns_ = now_ns();
    if (pass_depth_ > 0 || frame_depth_ > 0) {
        unwind_all();
    }
    flush_pass_hysteresis(0);
    active_ = false;
}

void TraceRecorder::append_record(const TraceRecord& rec) {
    if (total_records_ >= cfg_.max_events) {
        ++dropped_records_;
        return;
    }
    if (chunks_.empty() || chunks_.back().size() >= kRecordsPerChunk) {
        chunks_.emplace_back();
        chunks_.back().reserve(kRecordsPerChunk);
    }
    chunks_.back().push_back(rec);
    ++total_records_;
}

void TraceRecorder::flush_pass_hysteresis(uint32_t pass_seq_id) {
    for (const auto& kv : pass_fn_hits_) {
        const HysteresisBucket& b = kv.second;
        if (b.folded_calls > 0) {
            FoldedCallSummary s{};
            s.pass_seq_id = pass_seq_id;
            s.fn_rva = kv.first;
            s.caller_rva = b.caller_rva;
            s.folded_calls = b.folded_calls;
            s.folded_inclusive_ns = b.folded_ns;
            s.tier_and_layer = b.tier_and_layer;
            s.jit_compiled = b.jit_compiled;
            folded_summaries_.push_back(s);
        }
    }
    pass_fn_hits_.clear();
}

void TraceRecorder::mark_rva_jit_compiled(uint32_t rva) {
    if (rva != 0) jit_rvas_.insert(rva);
}

bool TraceRecorder::is_rva_jit_compiled(uint32_t rva) const {
    return jit_rvas_.find(rva) != jit_rvas_.end();
}

void TraceRecorder::on_fn_enter(uint64_t fn_va, uint64_t arg0, uint64_t arg1) {
    if (__builtin_expect(!active_, 0)) return;
    uint32_t rva = va_to_rva(fn_va);
    uint8_t packed = classifier_
        ? classifier_->classify_rva_packed(rva)
        : pack_tier_and_layer(SymbolTier::DdkSemantic, CompilerLayer::Unknown);
    SymbolTier tier = unpack_tier(packed);

    // Fast-path O(1) suppression of Tier-3 noise.
    if (tier == SymbolTier::Noise) {
        ++suppressed_noise_calls_;
        return;
    }
    if (cfg_.filter_preset == TraceFilterPreset::Minimal) {
        if (tier == SymbolTier::LlvmCore) {
            ++suppressed_noise_calls_;
            return;
        }
        uint16_t base_depth = (pass_depth_ > 0) ? pass_stack_[pass_depth_ - 1].entry_semantic_depth : 0;
        if (tier == SymbolTier::DdkSemantic && semantic_depth_ >= base_depth + 2U) {
            ++suppressed_noise_calls_;
            return;
        }
    }

    // Determine immediate semantic caller RVA.
    uint32_t caller_rva = 0;
    for (uint32_t i = frame_depth_; i > 0; --i) {
        if (frame_stack_[i - 1].recorded) {
            caller_rva = frame_stack_[i - 1].rva;
            break;
        }
    }

    uint64_t ts = now_ns();
    bool is_jit = is_rva_jit_compiled(rva);

    // Per-pass hysteresis check under Standard preset.
    bool fold_this = false;
    if (cfg_.filter_preset == TraceFilterPreset::Standard &&
        tier != SymbolTier::PassBoundary &&
        cfg_.hysteresis_threshold > 0) {
        auto it = pass_fn_hits_.find(rva);
        if (it != pass_fn_hits_.end() && it->second.hits >= cfg_.hysteresis_threshold) {
            uint64_t avg_ns = it->second.total_ns / it->second.hits;
            if (avg_ns < cfg_.hysteresis_max_median_ns) {
                fold_this = true;
            }
        }
    }

    if (frame_depth_ < kMaxActiveFrames) {
        ActiveFrame& fr = frame_stack_[frame_depth_++];
        fr.rva = rva;
        fr.caller_rva = caller_rva;
        fr.enter_ns = ts;
        fr.tier_and_layer = packed;
        fr.recorded = !fold_this;
        fr.folded = fold_this;
        fr.jit_compiled = is_jit;
    }

    if (fold_this) {
        return;
    }

    TraceRecord rec{};
    rec.timestamp_ns = ts;
    rec.rva_or_pass_id = rva;
    rec.depth = semantic_depth_;
    rec.kind = static_cast<uint8_t>(TraceEventKind::FnEnter);
    rec.tier_and_layer = packed;
    rec.arg0_or_bbs = fold_arg_hash(arg0);
    rec.arg1_or_insts = fold_arg_hash(arg1);
    rec.caller_rva = caller_rva;
    rec.seq_flags = is_jit ? kTraceFlagJitCompiled : 0U;
    append_record(rec);
    ++semantic_depth_;
}

void TraceRecorder::on_fn_exit(uint64_t fn_va) {
    if (__builtin_expect(!active_, 0)) return;
    if (frame_depth_ == 0) return;

    uint32_t rva = va_to_rva(fn_va);
    // Match top frame (or search a few levels down if a tail call skipped an exit).
    if (frame_stack_[frame_depth_ - 1].rva != rva) {
        // Noise functions were never pushed onto frame_stack_.
        uint8_t packed = classifier_
            ? classifier_->classify_rva_packed(rva)
            : pack_tier_and_layer(SymbolTier::DdkSemantic, CompilerLayer::Unknown);
        if (unpack_tier(packed) == SymbolTier::Noise) {
            return;
        }
        int match_idx = -1;
        uint32_t floor = (frame_depth_ > 8) ? (frame_depth_ - 8) : 0;
        for (int i = static_cast<int>(frame_depth_) - 1; i >= static_cast<int>(floor); --i) {
            if (frame_stack_[i].rva == rva) {
                match_idx = i;
                break;
            }
        }
        if (match_idx < 0) return;
        // Close skipped intermediate frames cleanly so slices remain balanced.
        uint64_t ts = now_ns();
        while (static_cast<int>(frame_depth_) - 1 > match_idx) {
            const ActiveFrame& skipped = frame_stack_[--frame_depth_];
            if (skipped.recorded && semantic_depth_ > 0) {
                --semantic_depth_;
                TraceRecord rec{};
                rec.timestamp_ns = ts;
                rec.rva_or_pass_id = skipped.rva;
                rec.depth = semantic_depth_;
                rec.kind = static_cast<uint8_t>(TraceEventKind::FnExit);
                rec.tier_and_layer = skipped.tier_and_layer;
                rec.caller_rva = skipped.caller_rva;
                rec.seq_flags = (skipped.jit_compiled ? kTraceFlagJitCompiled : 0U) | kTraceFlagUnwound;
                append_record(rec);
            }
        }
    }

    const ActiveFrame fr = frame_stack_[--frame_depth_];
    uint64_t ts = now_ns();
    uint64_t elapsed = (ts >= fr.enter_ns) ? (ts - fr.enter_ns) : 0ULL;

    if (cfg_.filter_preset == TraceFilterPreset::Standard &&
        unpack_tier(fr.tier_and_layer) != SymbolTier::PassBoundary) {
        HysteresisBucket& b = pass_fn_hits_[fr.rva];
        if (fr.folded) {
            b.folded_calls++;
            b.folded_ns += elapsed;
            b.caller_rva = fr.caller_rva;
            b.tier_and_layer = fr.tier_and_layer;
            b.jit_compiled = b.jit_compiled || fr.jit_compiled;
        } else {
            b.hits++;
            b.total_ns += elapsed;
            b.caller_rva = fr.caller_rva;
            b.tier_and_layer = fr.tier_and_layer;
            b.jit_compiled = b.jit_compiled || fr.jit_compiled;
        }
    }

    if (!fr.recorded) return;
    if (semantic_depth_ > 0) --semantic_depth_;

    TraceRecord rec{};
    rec.timestamp_ns = ts;
    rec.rva_or_pass_id = fr.rva;
    rec.depth = semantic_depth_;
    rec.kind = static_cast<uint8_t>(TraceEventKind::FnExit);
    rec.tier_and_layer = fr.tier_and_layer;
    rec.caller_rva = fr.caller_rva;
    rec.seq_flags = fr.jit_compiled ? kTraceFlagJitCompiled : 0U;
    append_record(rec);
}

uint32_t TraceRecorder::on_pass_begin(uint32_t slot_id,
                                      CompilerLayer layer,
                                      uint32_t bbs_before,
                                      uint32_t insts_before,
                                      bool skipped) {
    if (!active_) return 0;
    uint32_t prev_seq = (pass_depth_ > 0) ? pass_stack_[pass_depth_ - 1].pass_seq_id : 0;
    flush_pass_hysteresis(prev_seq);

    uint32_t seq = next_pass_seq_++;
    uint64_t ts = now_ns();
    if (!skipped && pass_depth_ < kMaxActivePasses) {
        ActivePass& p = pass_stack_[pass_depth_++];
        p.slot_id = slot_id;
        p.pass_seq_id = seq;
        p.layer = layer;
        p.enter_ns = ts;
        p.entry_semantic_depth = semantic_depth_;
    }

    TraceRecord rec{};
    rec.timestamp_ns = ts;
    rec.rva_or_pass_id = slot_id;
    rec.depth = static_cast<uint16_t>(pass_depth_);
    rec.kind = static_cast<uint8_t>(TraceEventKind::PassBegin);
    rec.tier_and_layer = pack_tier_and_layer(SymbolTier::PassBoundary, layer);
    rec.arg0_or_bbs = bbs_before;
    rec.arg1_or_insts = insts_before;
    rec.caller_rva = seq;
    rec.seq_flags = skipped ? kTraceFlagPassSkipped : 0U;
    append_record(rec);
    return seq;
}

void TraceRecorder::on_pass_end(uint32_t slot_id,
                                CompilerLayer layer,
                                uint32_t bbs_after,
                                uint32_t insts_after,
                                bool skipped,
                                bool stopped) {
    if (!active_) return;
    uint32_t seq = 0;
    if (!skipped && pass_depth_ > 0) {
        ActivePass p = pass_stack_[--pass_depth_];
        seq = p.pass_seq_id;
        flush_pass_hysteresis(seq);
    }

    uint64_t ts = now_ns();
    TraceRecord rec{};
    rec.timestamp_ns = ts;
    rec.rva_or_pass_id = slot_id;
    rec.depth = static_cast<uint16_t>(pass_depth_);
    rec.kind = static_cast<uint8_t>(TraceEventKind::PassEnd);
    rec.tier_and_layer = pack_tier_and_layer(SymbolTier::PassBoundary, layer);
    rec.arg0_or_bbs = bbs_after;
    rec.arg1_or_insts = insts_after;
    rec.caller_rva = seq;
    rec.seq_flags = (skipped ? kTraceFlagPassSkipped : 0U) |
                    (stopped ? kTraceFlagPassStopped : 0U);
    append_record(rec);
}

void TraceRecorder::on_ir_metric(uint32_t slot_id, CompilerLayer layer, uint32_t bbs, uint32_t insts) {
    if (!active_) return;
    TraceRecord rec{};
    rec.timestamp_ns = now_ns();
    rec.rva_or_pass_id = slot_id;
    rec.depth = static_cast<uint16_t>(pass_depth_);
    rec.kind = static_cast<uint8_t>(TraceEventKind::IrMetric);
    rec.tier_and_layer = pack_tier_and_layer(SymbolTier::PassBoundary, layer);
    rec.arg0_or_bbs = bbs;
    rec.arg1_or_insts = insts;
    append_record(rec);
}

void TraceRecorder::unwind_all() {
    if (!active_) return;
    uint64_t ts = now_ns();
    while (frame_depth_ > 0) {
        const ActiveFrame fr = frame_stack_[--frame_depth_];
        if (!fr.recorded) continue;
        if (semantic_depth_ > 0) --semantic_depth_;
        TraceRecord rec{};
        rec.timestamp_ns = ts;
        rec.rva_or_pass_id = fr.rva;
        rec.depth = semantic_depth_;
        rec.kind = static_cast<uint8_t>(TraceEventKind::FnExit);
        rec.tier_and_layer = fr.tier_and_layer;
        rec.caller_rva = fr.caller_rva;
        rec.seq_flags = (fr.jit_compiled ? kTraceFlagJitCompiled : 0U) | kTraceFlagUnwound;
        append_record(rec);
    }
    while (pass_depth_ > 0) {
        const ActivePass p = pass_stack_[--pass_depth_];
        flush_pass_hysteresis(p.pass_seq_id);
        TraceRecord rec{};
        rec.timestamp_ns = ts;
        rec.rva_or_pass_id = p.slot_id;
        rec.depth = static_cast<uint16_t>(pass_depth_);
        rec.kind = static_cast<uint8_t>(TraceEventKind::PassEnd);
        rec.tier_and_layer = pack_tier_and_layer(SymbolTier::PassBoundary, p.layer);
        rec.caller_rva = p.pass_seq_id;
        rec.seq_flags = kTraceFlagUnwound | kTraceFlagPassStopped;
        append_record(rec);
    }
}

} // namespace mali_bionic::trace

extern "C" {

void mali_trace_on_fn_enter(uint64_t fn_va, uint64_t arg0, uint64_t arg1) {
    mali_bionic::trace::TraceRecorder::instance().on_fn_enter(fn_va, arg0, arg1);
}

void mali_trace_on_fn_exit(uint64_t fn_va) {
    mali_bionic::trace::TraceRecorder::instance().on_fn_exit(fn_va);
}

void mali_trace_mark_jit_rva(uint32_t rva) {
    mali_bionic::trace::TraceRecorder::instance().mark_rva_jit_compiled(rva);
}

} // extern "C"
