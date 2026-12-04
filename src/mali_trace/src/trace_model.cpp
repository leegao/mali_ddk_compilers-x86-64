#include "trace_model.hpp"

#include <algorithm>
#include <cstdio>
#include <unordered_map>

namespace mali_bionic::trace {

namespace {

std::string resolve_rva_name(const TraceClassifier* classifier, uint32_t rva) {
    if (classifier) {
        const ClassifiedSymbol* sym = classifier->lookup(rva);
        if (sym && sym->full_name && sym->full_name[0]) {
            return sym->full_name;
        }
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "sub_%08x", rva);
    return buf;
}

std::string resolve_pass_name(const std::vector<PassSlotMeta>& catalog, uint32_t slot_id) {
    for (const auto& p : catalog) {
        if (p.slot_id == slot_id && p.name && p.name[0]) {
            return p.name;
        }
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "pass_slot_%u", slot_id);
    return buf;
}

struct OpenFnFrame {
    uint32_t rva = 0;
    uint32_t caller_rva = 0;
    uint32_t pass_idx = 0; // index into trace.passes
    uint64_t enter_ns = 0;
    uint64_t child_ns = 0;
    uint16_t depth = 0;
    uint8_t  tier_and_layer = 0;
    bool     jit_compiled = false;
    uint32_t vertex_id = 0;
    // Path of child indices inside PassSpan::root_funcs to locate this FuncNode.
    std::vector<size_t> tree_path;
};

struct OpenPassFrame {
    size_t pass_idx = 0;
    uint32_t slot_id = 0;
    uint32_t pass_seq_id = 0;
    uint32_t entry_vertex_id = 0;
};

FuncNode* find_or_create_func_node(std::vector<FuncNode>& siblings,
                                   uint32_t rva,
                                   const std::string& full_name,
                                   const std::string& short_name,
                                   SymbolTier tier,
                                   bool jit_compiled,
                                   size_t& out_idx) {
    for (size_t i = 0; i < siblings.size(); ++i) {
        if (siblings[i].fn_rva == rva) {
            out_idx = i;
            if (jit_compiled) siblings[i].jit_compiled = true;
            return &siblings[i];
        }
    }
    out_idx = siblings.size();
    FuncNode node{};
    node.fn_rva = rva;
    node.name = full_name;
    node.short_name = short_name;
    node.tier = tier;
    node.jit_compiled = jit_compiled;
    siblings.push_back(std::move(node));
    return &siblings.back();
}

FuncNode* resolve_tree_path(PassSpan& pass, const std::vector<size_t>& path) {
    if (path.empty()) return nullptr;
    if (path[0] >= pass.root_funcs.size()) return nullptr;
    FuncNode* cur = &pass.root_funcs[path[0]];
    for (size_t i = 1; i < path.size(); ++i) {
        if (path[i] >= cur->children.size()) return nullptr;
        cur = &cur->children[path[i]];
    }
    return cur;
}

uint64_t vertex_key(uint32_t pass_seq_id, uint32_t fn_rva, bool is_pass_entry, bool merge_passes) {
    if (is_pass_entry) {
        return (1ULL << 63) | static_cast<uint64_t>(pass_seq_id);
    }
    uint32_t scope = merge_passes ? 0U : pass_seq_id;
    return (static_cast<uint64_t>(scope) << 32) | static_cast<uint64_t>(fn_rva);
}

uint64_t edge_key(uint32_t from_id, uint32_t to_id, bool is_spine) {
    return (static_cast<uint64_t>(is_spine ? 1U : 0U) << 63) |
           (static_cast<uint64_t>(from_id) << 31) |
           static_cast<uint64_t>(to_id);
}

} // namespace

CompilerTrace TraceModelBuilder::build(const TraceRecorder& recorder, const TraceRunMeta& meta) {
    std::vector<TraceRecord> flat;
    flat.reserve(recorder.total_records());
    recorder.for_each_record([&](const TraceRecord& rec) { flat.push_back(rec); });

    CompilerTrace trace = build_from_records(
        flat,
        recorder.folded_summaries(),
        recorder.classifier(),
        recorder.pass_catalog(),
        meta,
        recorder.config().dot_merge_passes);
    trace.total_records = recorder.total_records();
    trace.dropped_records = recorder.dropped_records();
    trace.suppressed_noise_calls = recorder.suppressed_noise_calls();
    if (recorder.start_ns() != 0 && (trace.trace_start_ns == 0 || recorder.start_ns() < trace.trace_start_ns)) {
        trace.trace_start_ns = recorder.start_ns();
    }
    if (recorder.end_ns() > trace.trace_end_ns) {
        trace.trace_end_ns = recorder.end_ns();
    }
    return trace;
}

CompilerTrace TraceModelBuilder::build_from_records(const std::vector<TraceRecord>& records,
                                                    const std::vector<FoldedCallSummary>& folded,
                                                    const TraceClassifier* classifier,
                                                    const std::vector<PassSlotMeta>& pass_catalog,
                                                    const TraceRunMeta& meta,
                                                    bool merge_passes_in_graph) {
    CompilerTrace trace{};
    trace.meta = meta;
    trace.total_records = records.size();

    if (!records.empty()) {
        trace.trace_start_ns = records.front().timestamp_ns;
        trace.trace_end_ns = records.back().timestamp_ns;
    }

    std::unordered_map<uint64_t, uint32_t> vertex_map;
    std::unordered_map<uint64_t, size_t> edge_map;

    auto get_or_add_vertex = [&](uint32_t pass_seq_id,
                                 uint32_t fn_rva,
                                 const std::string& short_name,
                                 CompilerLayer layer,
                                 bool is_pass_entry,
                                 bool jit_compiled) -> uint32_t {
        uint64_t k = vertex_key(pass_seq_id, fn_rva, is_pass_entry, merge_passes_in_graph);
        auto it = vertex_map.find(k);
        if (it != vertex_map.end()) {
            if (jit_compiled) trace.vertices[it->second].jit_compiled = true;
            return it->second;
        }
        uint32_t id = static_cast<uint32_t>(trace.vertices.size());
        GraphVertex v{};
        v.id = id;
        v.pass_seq_id = pass_seq_id;
        v.fn_rva = fn_rva;
        v.short_name = short_name;
        v.layer = layer;
        v.is_pass_entry = is_pass_entry;
        v.jit_compiled = jit_compiled;
        trace.vertices.push_back(std::move(v));
        vertex_map[k] = id;
        return id;
    };

    auto add_or_update_edge = [&](uint32_t from_id,
                                  uint32_t to_id,
                                  uint64_t dur_ns,
                                  bool is_spine,
                                  bool is_backedge,
                                  bool is_bypass) {
        if (from_id == to_id && !is_backedge) return;
        uint64_t k = edge_key(from_id, to_id, is_spine);
        auto it = edge_map.find(k);
        if (it != edge_map.end()) {
            GraphEdge& e = trace.edges[it->second];
            e.call_count++;
            e.total_ns += dur_ns;
            if (is_backedge) e.is_backedge = true;
            return;
        }
        edge_map[k] = trace.edges.size();
        GraphEdge e{};
        e.from_id = from_id;
        e.to_id = to_id;
        e.call_count = 1;
        e.total_ns = dur_ns;
        e.is_spine = is_spine;
        e.is_backedge = is_backedge;
        e.is_bypass = is_bypass;
        trace.edges.push_back(e);
    };

    std::vector<OpenPassFrame> open_passes;
    std::vector<OpenFnFrame> open_fns;
    uint32_t next_seq_id = 1;
    bool has_prev_spine = false;
    uint32_t prev_spine_vertex = 0;

    bool seen_hooked_pass = false;
    bool seen_mir_pass = false;
    CompilerLayer last_hooked_layer = CompilerLayer::Spir2Lir;

    // Synthesize a single contiguous ambient pass between hooked passes (SPIR2LIR before the
    // first hooked pass, MBS2::serialize after Valhall-MIR, or a single stage transition span)
    // without fragmenting on individual helper function namespaces.
    auto ensure_ambient_pass = [&](CompilerLayer /*fn_layer*/, uint64_t ts) -> size_t {
        if (!open_passes.empty()) return open_passes.back().pass_idx;
        if (!trace.passes.empty() && trace.passes.back().slot_id == 0xFFFFFFFFU) {
            trace.passes.back().end_ns = std::max(trace.passes.back().end_ns, ts);
            return trace.passes.size() - 1;
        }

        CompilerLayer synth_layer = !seen_hooked_pass
            ? CompilerLayer::Spir2Lir
            : (seen_mir_pass ? CompilerLayer::Mbs2Emit : last_hooked_layer);
        const char* synth_name = !seen_hooked_pass
            ? "SPIR2LIR::convert_module"
            : (seen_mir_pass ? "MBS2::serialize" : "CompilerDriver");

        size_t idx = trace.passes.size();
        uint32_t seq = next_seq_id++;
        PassSpan p{};
        p.pass_seq_id = seq;
        p.slot_id = 0xFFFFFFFFU;
        p.name = synth_name;
        p.layer = synth_layer;
        p.start_ns = ts;
        p.end_ns = ts;
        trace.passes.push_back(std::move(p));

        uint32_t v_id = get_or_add_vertex(seq, 0, synth_name, synth_layer, true, false);
        trace.vertices[v_id].call_count = 1;
        if (has_prev_spine) {
            add_or_update_edge(prev_spine_vertex, v_id, 0, true, false, false);
        }
        prev_spine_vertex = v_id;
        has_prev_spine = true;
        return idx;
    };

    for (const auto& rec : records) {
        TraceEventKind kind = static_cast<TraceEventKind>(rec.kind);
        SymbolTier tier = unpack_tier(rec.tier_and_layer);
        CompilerLayer layer = unpack_layer(rec.tier_and_layer);

        if (rec.timestamp_ns < trace.trace_start_ns || trace.trace_start_ns == 0) {
            trace.trace_start_ns = rec.timestamp_ns;
        }
        if (rec.timestamp_ns > trace.trace_end_ns) {
            trace.trace_end_ns = rec.timestamp_ns;
        }

        if (kind == TraceEventKind::PassBegin) {
            seen_hooked_pass = true;
            if (layer == CompilerLayer::ValhallMir) seen_mir_pass = true;
            if (layer != CompilerLayer::Unknown) last_hooked_layer = layer;
            bool skipped = (rec.seq_flags & kTraceFlagPassSkipped) != 0;
            uint32_t seq = next_seq_id++;
            std::string pname = resolve_pass_name(pass_catalog, rec.rva_or_pass_id);

            size_t idx = trace.passes.size();
            PassSpan p{};
            p.pass_seq_id = seq;
            p.slot_id = rec.rva_or_pass_id;
            p.name = pname;
            p.layer = layer;
            p.start_ns = rec.timestamp_ns;
            p.end_ns = rec.timestamp_ns;
            p.skipped = skipped;
            if (rec.arg0_or_bbs != 0 || rec.arg1_or_insts != 0) {
                p.has_ir_before = true;
                p.bbs_before = rec.arg0_or_bbs;
                p.insts_before = rec.arg1_or_insts;
            }
            trace.passes.push_back(std::move(p));

            uint32_t v_id = get_or_add_vertex(seq, 0, pname, layer, true, false);
            trace.vertices[v_id].call_count = skipped ? 0 : 1;
            if (has_prev_spine) {
                add_or_update_edge(prev_spine_vertex, v_id, 0, true, false, skipped);
            }
            prev_spine_vertex = v_id;
            has_prev_spine = true;

            if (!skipped) {
                open_passes.push_back(OpenPassFrame{idx, rec.rva_or_pass_id, seq, v_id});
            }
            if (rec.arg0_or_bbs != 0 || rec.arg1_or_insts != 0) {
                trace.ir_counters.push_back(IrCounterSample{
                    rec.timestamp_ns, layer, rec.arg0_or_bbs, rec.arg1_or_insts});
            }
            continue;
        }

        if (kind == TraceEventKind::PassEnd) {
            bool skipped = (rec.seq_flags & kTraceFlagPassSkipped) != 0;
            bool stopped = (rec.seq_flags & kTraceFlagPassStopped) != 0;
            bool unwound = (rec.seq_flags & kTraceFlagUnwound) != 0;
            if (skipped) continue;

            if (!open_passes.empty()) {
                OpenPassFrame op = open_passes.back();
                open_passes.pop_back();
                PassSpan& p = trace.passes[op.pass_idx];
                p.end_ns = std::max(p.start_ns, rec.timestamp_ns);
                p.stopped = p.stopped || stopped;
                p.unwound = p.unwound || unwound;
                if (rec.arg0_or_bbs != 0 || rec.arg1_or_insts != 0) {
                    p.has_ir_after = true;
                    p.bbs_after = rec.arg0_or_bbs;
                    p.insts_after = rec.arg1_or_insts;
                    trace.ir_counters.push_back(IrCounterSample{
                        rec.timestamp_ns, layer, rec.arg0_or_bbs, rec.arg1_or_insts});
                }
                trace.vertices[op.entry_vertex_id].inclusive_ns += p.duration_ns();

                TraceSlice s{};
                s.start_ns = p.start_ns;
                s.end_ns = p.end_ns;
                s.pass_seq_id = p.pass_seq_id;
                s.depth = static_cast<uint16_t>(open_passes.size());
                s.layer = p.layer;
                s.tier = SymbolTier::PassBoundary;
                s.name = p.name;
                s.is_pass = true;
                s.unwound = p.unwound;
                s.bbs_before = p.bbs_before;
                s.bbs_after = p.bbs_after;
                s.insts_before = p.insts_before;
                s.insts_after = p.insts_after;
                trace.slices.push_back(std::move(s));
            }
            continue;
        }

        if (kind == TraceEventKind::IrMetric) {
            trace.ir_counters.push_back(IrCounterSample{
                rec.timestamp_ns, layer, rec.arg0_or_bbs, rec.arg1_or_insts});
            continue;
        }

        if (kind == TraceEventKind::FnEnter) {
            size_t pass_idx = ensure_ambient_pass(layer, rec.timestamp_ns);
            PassSpan& pass = trace.passes[pass_idx];
            if (pass.slot_id == 0xFFFFFFFFU) {
                pass.end_ns = std::max(pass.end_ns, rec.timestamp_ns);
            }

            std::string full_name = resolve_rva_name(classifier, rec.rva_or_pass_id);
            std::string short_name = TraceClassifier::shorten_symbol_name(full_name.c_str());
            bool is_jit = (rec.seq_flags & kTraceFlagJitCompiled) != 0;

            OpenFnFrame fr{};
            fr.rva = rec.rva_or_pass_id;
            fr.caller_rva = rec.caller_rva;
            fr.pass_idx = static_cast<uint32_t>(pass_idx);
            fr.enter_ns = rec.timestamp_ns;
            fr.depth = rec.depth;
            fr.tier_and_layer = rec.tier_and_layer;
            fr.jit_compiled = is_jit;

            // Locate parent FuncNode inside the same pass (if any).
            std::vector<FuncNode>* target_vec = &pass.root_funcs;
            if (!open_fns.empty() && open_fns.back().pass_idx == pass_idx) {
                FuncNode* parent_node = resolve_tree_path(pass, open_fns.back().tree_path);
                if (parent_node) {
                    target_vec = &parent_node->children;
                    fr.tree_path = open_fns.back().tree_path;
                }
            }
            size_t child_idx = 0;
            find_or_create_func_node(*target_vec, fr.rva, full_name, short_name, tier, is_jit, child_idx);
            fr.tree_path.push_back(child_idx);

            CompilerLayer v_layer = (layer != CompilerLayer::Unknown) ? layer : pass.layer;
            fr.vertex_id = get_or_add_vertex(pass.pass_seq_id, fr.rva, short_name, v_layer, false, is_jit);
            open_fns.push_back(std::move(fr));
            continue;
        }

        if (kind == TraceEventKind::FnExit) {
            if (open_fns.empty()) continue;
            // Pop matching open frame.
            int match_idx = static_cast<int>(open_fns.size()) - 1;
            if (open_fns[match_idx].rva != rec.rva_or_pass_id) {
                match_idx = -1;
                for (int i = static_cast<int>(open_fns.size()) - 1; i >= 0; --i) {
                    if (open_fns[i].rva == rec.rva_or_pass_id) {
                        match_idx = i;
                        break;
                    }
                }
                if (match_idx < 0) continue;
            }

            OpenFnFrame fr = std::move(open_fns[match_idx]);
            open_fns.erase(open_fns.begin() + match_idx);

            uint64_t end_ns = std::max(fr.enter_ns, rec.timestamp_ns);
            uint64_t incl_ns = end_ns - fr.enter_ns;
            uint64_t excl_ns = (incl_ns >= fr.child_ns) ? (incl_ns - fr.child_ns) : 0ULL;

            if (!open_fns.empty() && open_fns.back().pass_idx == fr.pass_idx) {
                open_fns.back().child_ns += incl_ns;
            }

            PassSpan& pass = trace.passes[fr.pass_idx];
            if (pass.slot_id == 0xFFFFFFFFU) {
                pass.end_ns = std::max(pass.end_ns, end_ns);
            }

            if (FuncNode* node = resolve_tree_path(pass, fr.tree_path)) {
                node->call_count++;
                node->inclusive_ns += incl_ns;
                node->exclusive_ns += excl_ns;
            }

            GraphVertex& v = trace.vertices[fr.vertex_id];
            v.call_count++;
            v.inclusive_ns += incl_ns;
            v.exclusive_ns += excl_ns;

            // Determine parent vertex (either enclosing function or pass entrypoint).
            uint32_t parent_v_id = 0;
            bool has_parent_v = false;
            bool is_backedge = false;
            if (!open_fns.empty() && open_fns.back().pass_idx == fr.pass_idx) {
                parent_v_id = open_fns.back().vertex_id;
                has_parent_v = true;
                for (const auto& anc : open_fns) {
                    if (anc.rva == fr.rva) {
                        is_backedge = true;
                        break;
                    }
                }
            } else {
                uint64_t pk = vertex_key(pass.pass_seq_id, 0, true, merge_passes_in_graph);
                auto pit = vertex_map.find(pk);
                if (pit != vertex_map.end()) {
                    parent_v_id = pit->second;
                    has_parent_v = true;
                }
            }
            if (has_parent_v) {
                add_or_update_edge(parent_v_id, fr.vertex_id, incl_ns, false, is_backedge, false);
            }

            TraceSlice s{};
            s.start_ns = fr.enter_ns;
            s.end_ns = end_ns;
            s.rva = fr.rva;
            s.pass_seq_id = pass.pass_seq_id;
            s.depth = fr.depth;
            s.layer = (layer != CompilerLayer::Unknown) ? layer : pass.layer;
            s.tier = unpack_tier(fr.tier_and_layer);
            s.name = resolve_rva_name(classifier, fr.rva);
            s.is_pass = false;
            s.jit_compiled = fr.jit_compiled;
            s.unwound = (rec.seq_flags & kTraceFlagUnwound) != 0;
            trace.slices.push_back(std::move(s));
        }
    }

    // Close any synthetic ambient passes' Perfetto slices so Track 1 includes SPIR2LIR/MBS2-Emit.
    for (const auto& p : trace.passes) {
        if (p.slot_id == 0xFFFFFFFFU) {
            TraceSlice s{};
            s.start_ns = p.start_ns;
            s.end_ns = p.end_ns;
            s.pass_seq_id = p.pass_seq_id;
            s.depth = 0;
            s.layer = p.layer;
            s.tier = SymbolTier::PassBoundary;
            s.name = p.name;
            s.is_pass = true;
            trace.slices.push_back(std::move(s));

            uint64_t pk = vertex_key(p.pass_seq_id, 0, true, merge_passes_in_graph);
            auto pit = vertex_map.find(pk);
            if (pit != vertex_map.end()) {
                trace.vertices[pit->second].inclusive_ns = p.duration_ns();
            }
        }
    }

    // Merge folded hysteresis summaries into the matching PassSpan FuncNodes and graph vertices.
    for (const auto& f : folded) {
        PassSpan* target_pass = nullptr;
        for (auto& p : trace.passes) {
            if (p.pass_seq_id == f.pass_seq_id) {
                target_pass = &p;
                break;
            }
        }
        if (!target_pass && !trace.passes.empty()) {
            target_pass = &trace.passes.back();
        }
        if (!target_pass) continue;

        std::string full_name = resolve_rva_name(classifier, f.fn_rva);
        std::string short_name = TraceClassifier::shorten_symbol_name(full_name.c_str());
        size_t idx = 0;
        FuncNode* node = find_or_create_func_node(
            target_pass->root_funcs, f.fn_rva, full_name, short_name,
            unpack_tier(f.tier_and_layer), f.jit_compiled, idx);
        node->call_count += f.folded_calls;
        node->folded_calls += f.folded_calls;
        node->inclusive_ns += f.folded_inclusive_ns;
        node->exclusive_ns += f.folded_inclusive_ns;

        CompilerLayer v_layer = (unpack_layer(f.tier_and_layer) != CompilerLayer::Unknown)
            ? unpack_layer(f.tier_and_layer)
            : target_pass->layer;
        uint32_t v_id = get_or_add_vertex(
            target_pass->pass_seq_id, f.fn_rva, short_name, v_layer, false, f.jit_compiled);
        trace.vertices[v_id].call_count += f.folded_calls;
        trace.vertices[v_id].inclusive_ns += f.folded_inclusive_ns;
        trace.vertices[v_id].exclusive_ns += f.folded_inclusive_ns;
    }

    // Sort slices chronologically by start_ns (stable on end_ns descending for proper nesting).
    std::stable_sort(trace.slices.begin(), trace.slices.end(),
                     [](const TraceSlice& a, const TraceSlice& b) {
                         if (a.start_ns != b.start_ns) return a.start_ns < b.start_ns;
                         return a.end_ns > b.end_ns;
                     });

    return trace;
}

} // namespace mali_bionic::trace
