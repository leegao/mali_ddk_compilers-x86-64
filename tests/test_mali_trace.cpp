#include "trace/trace_classifier.hpp"
#include "trace/trace_emitters.hpp"
#include "trace/trace_model.hpp"
#include "trace/trace_recorder.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace mali_bionic::trace;

namespace {

// Minimal protobuf wire verifier asserting well-formed TracePacket framing
// and strictly balanced TYPE_SLICE_BEGIN / TYPE_SLICE_END per track_uuid.
struct WireReader {
    const uint8_t* data;
    size_t size;
    size_t pos = 0;

    bool eof() const { return pos >= size; }

    uint64_t read_varint() {
        uint64_t out = 0;
        unsigned shift = 0;
        while (pos < size) {
            uint8_t b = data[pos++];
            out |= static_cast<uint64_t>(b & 0x7FU) << shift;
            if ((b & 0x80U) == 0) return out;
            shift += 7;
            assert(shift < 70);
        }
        assert(false && "truncated varint");
        return 0;
    }

    void skip_field(uint32_t wire_type) {
        if (wire_type == 0) {
            (void)read_varint();
        } else if (wire_type == 1) {
            assert(pos + 8 <= size);
            pos += 8;
        } else if (wire_type == 2) {
            uint64_t len = read_varint();
            assert(pos + len <= size);
            pos += static_cast<size_t>(len);
        } else if (wire_type == 5) {
            assert(pos + 4 <= size);
            pos += 4;
        } else {
            assert(false && "unexpected protobuf wire type");
        }
    }
};

void verify_perfetto_wire(const std::string& bytes,
                          size_t expected_min_packets,
                          size_t expected_slices) {
    assert(!bytes.empty());
    WireReader root{reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), 0};
    size_t packet_count = 0;
    size_t td_count = 0;
    size_t intern_count = 0;
    size_t counter_count = 0;
    std::unordered_map<uint64_t, int> track_depth;
    std::unordered_map<uint64_t, size_t> track_begins;
    uint64_t last_ts = 0;

    while (!root.eof()) {
        uint64_t tag = root.read_varint();
        uint32_t field_num = static_cast<uint32_t>(tag >> 3);
        uint32_t wire_type = static_cast<uint32_t>(tag & 7U);
        assert(field_num == 1 && wire_type == 2); // Trace.packet
        uint64_t pkt_len = root.read_varint();
        assert(root.pos + pkt_len <= root.size);
        WireReader pkt{root.data + root.pos, static_cast<size_t>(pkt_len), 0};
        root.pos += static_cast<size_t>(pkt_len);
        ++packet_count;

        uint64_t ts = 0;
        bool has_ts = false;
        while (!pkt.eof()) {
            uint64_t ptag = pkt.read_varint();
            uint32_t pf = static_cast<uint32_t>(ptag >> 3);
            uint32_t pw = static_cast<uint32_t>(ptag & 7U);
            if (pf == 8 && pw == 0) {
                ts = pkt.read_varint();
                has_ts = true;
            } else if (pf == 60 && pw == 2) {
                ++td_count;
                pkt.skip_field(pw);
            } else if (pf == 12 && pw == 2) {
                ++intern_count;
                pkt.skip_field(pw);
            } else if (pf == 11 && pw == 2) {
                uint64_t te_len = pkt.read_varint();
                WireReader te{pkt.data + pkt.pos, static_cast<size_t>(te_len), 0};
                pkt.pos += static_cast<size_t>(te_len);
                uint64_t track_uuid = 0;
                uint64_t te_type = 0;
                while (!te.eof()) {
                    uint64_t ttag = te.read_varint();
                    uint32_t tf = static_cast<uint32_t>(ttag >> 3);
                    uint32_t tw = static_cast<uint32_t>(ttag & 7U);
                    if (tf == 9 && tw == 0) te_type = te.read_varint();
                    else if (tf == 11 && tw == 0) track_uuid = te.read_varint();
                    else te.skip_field(tw);
                }
                if (te_type == 1) {
                    track_depth[track_uuid]++;
                    track_begins[track_uuid]++;
                } else if (te_type == 2) {
                    track_depth[track_uuid]--;
                    assert(track_depth[track_uuid] >= 0);
                } else if (te_type == 4) {
                    ++counter_count;
                }
            } else {
                pkt.skip_field(pw);
            }
        }
        if (has_ts && td_count >= 4 && counter_count == 0) {
            assert(ts >= last_ts);
            last_ts = ts;
        }
    }

    assert(packet_count >= expected_min_packets);
    assert(td_count == 4);
    assert(intern_count == 1);
    size_t total_begins = 0;
    for (const auto& kv : track_depth) {
        assert(kv.second == 0 && "unbalanced Perfetto slice on track");
    }
    for (const auto& kv : track_begins) {
        total_begins += kv.second;
    }
    assert(total_begins == expected_slices);
}

void test_classifier_tiers() {
    struct Fixture {
        uint32_t rva;
        const char* name;
        SymbolTier expected;
    };
    const Fixture cases[] = {
        {0x01000100U, "ValhallTexCombine::runOnMachineFunction(llvm::MachineFunction&)", SymbolTier::PassBoundary},
        {0x01000200U, "TexCombiner::create(llvm::MachineInstr&)", SymbolTier::DdkSemantic},
        {0x01000300U, "spir2lir::SPIR2LIR::convert_module()", SymbolTier::DdkSemantic},
        {0x01000400U, "cmpbe_build_texture_lookup", SymbolTier::DdkSemantic},
        {0x01000500U, "LIR2LLVMConverter::convert_tex()", SymbolTier::DdkSemantic},
        {0x01000600U, "llvm::SLPVectorizerPass::run(llvm::Function&, llvm::AnalysisManager&)", SymbolTier::LlvmCore},
        {0x01000700U, "llvm::RAGreedy::runOnMachineFunction(llvm::MachineFunction&)", SymbolTier::LlvmCore},
        {0x01000800U, "llvm::SmallVectorBase<unsigned int>::grow_pod(void*, unsigned long, unsigned long)", SymbolTier::Noise},
        {0x01000900U, "llvm::DenseMapBase<llvm::DenseMap<int, int>>::LookupBucketFor()", SymbolTier::Noise},
        {0x01000a00U, "std::__1::__tree<int>::__emplace_unique_key_args()", SymbolTier::Noise},
        {0x01000b00U, "_essl_mempool_alloc", SymbolTier::Noise},
        {0x01000c00U, "llvm::APInt::add(llvm::APInt const&) const", SymbolTier::Noise},
    };

    std::vector<uint32_t> rvas;
    std::vector<const char*> names;
    for (const auto& c : cases) {
        rvas.push_back(c.rva);
        names.push_back(c.name);
    }

    std::vector<PassSlotMeta> catalog = {
        {0, "ValhallTexCombine", CompilerLayer::ValhallMir, 0x01000100U},
    };

    TraceClassifier cls;
    cls.initialize_from_symbols(rvas.data(), names.data(), rvas.size(), catalog);

    for (const auto& c : cases) {
        uint8_t packed = cls.classify_rva_packed(c.rva);
        assert(unpack_tier(packed) == c.expected);
    }

    // Verify include_regex promotes matching Noise symbols to Tier 1.
    TraceClassifier cls_re;
    cls_re.initialize_from_symbols(rvas.data(), names.data(), rvas.size(), catalog, "APInt::add");
    assert(unpack_tier(cls_re.classify_rva_packed(0x01000c00U)) == SymbolTier::DdkSemantic);

    // Verify short-name formatting strips return types, args, and "(anonymous namespace)::".
    assert(TraceClassifier::shorten_symbol_name("void (anonymous namespace)::TexCombiner::create(int, bool)")
           == "TexCombiner::create");
    std::cout << "[PASS] test_classifier_tiers\n";
}

void test_synthetic_stream_hysteresis_unwind_and_views() {
    const uint32_t rva_noise = 0x01100010U;
    const uint32_t rva_sub1  = 0x01100100U;
    const uint32_t rva_rec   = 0x01100200U;
    const uint32_t rva_hot   = 0x01100300U;
    const uint32_t rva_jit   = 0x01100400U;

    const uint32_t rvas[] = {rva_noise, rva_sub1, rva_rec, rva_hot, rva_jit};
    const char* names[] = {
        "llvm::SmallVectorBase::grow_pod",
        "TexCombiner::create",
        "add_address_expression_rec",
        "do_addresses_interfer",
        "ValhallDAGToDAGISel::selectTexture",
    };
    std::vector<PassSlotMeta> catalog = {
        {0, "simplify_nodes", CompilerLayer::CmpbeLir, 0x01200000U},
        {1, "SLPVectorizerPass", CompilerLayer::LlvmNewPm, 0x01200100U},
        {2, "ValhallTexCombine", CompilerLayer::ValhallMir, 0x01200200U},
    };

    TraceClassifier cls;
    cls.initialize_from_symbols(rvas, names, 5, catalog);

    TraceConfig cfg{};
    cfg.enabled = true;
    cfg.filter_preset = TraceFilterPreset::Standard;
    cfg.hysteresis_threshold = 4; // Low threshold for deterministic unit test
    cfg.hysteresis_max_median_ns = 1000000ULL; // 1ms so fast synthetic calls fold

    auto& rec = TraceRecorder::instance();
    rec.start(cfg, &cls, catalog);
    rec.mark_rva_jit_compiled(rva_jit);

    // Pass 0: simplify_nodes (with noise suppression, recursion, and hysteresis folding)
    rec.on_pass_begin(0, CompilerLayer::CmpbeLir, 1, 42, false);
    rec.on_fn_enter(kMaliImageBase + rva_noise, 0, 0);
    rec.on_fn_exit(kMaliImageBase + rva_noise);
    // Recursive call: rva_rec -> rva_rec
    rec.on_fn_enter(kMaliImageBase + rva_rec, 1, 2);
    rec.on_fn_enter(kMaliImageBase + rva_rec, 3, 4);
    rec.on_fn_exit(kMaliImageBase + rva_rec);
    rec.on_fn_exit(kMaliImageBase + rva_rec);
    // Hot leaf helper: 10 invocations -> first 4 recorded, remaining 6 folded by hysteresis
    for (int i = 0; i < 10; ++i) {
        rec.on_fn_enter(kMaliImageBase + rva_hot, i, 0);
        rec.on_fn_exit(kMaliImageBase + rva_hot);
    }
    rec.on_pass_end(0, CompilerLayer::CmpbeLir, 1, 34, false, false);

    // Pass 1: SLPVectorizerPass (SKIPPED via --disable-pass)
    rec.on_pass_begin(1, CompilerLayer::LlvmNewPm, 0, 0, true);
    rec.on_pass_end(1, CompilerLayer::LlvmNewPm, 0, 0, true, false);

    // Pass 2: ValhallTexCombine (contains JIT call + simulated --stop-at unwind!)
    rec.on_pass_begin(2, CompilerLayer::ValhallMir, 1, 28, false);
    rec.on_fn_enter(kMaliImageBase + rva_sub1, 0, 0);
    rec.on_fn_enter(kMaliImageBase + rva_jit, 0, 0);
    // Simulate --stop-at siglongjmp unwind without explicit exits
    rec.unwind_all();
    rec.stop();

    assert(rec.suppressed_noise_calls() == 1);
    assert(!rec.folded_summaries().empty());
    assert(rec.folded_summaries()[0].folded_calls == 6);

    TraceRunMeta meta{};
    meta.shader_path = "corpus_synth_probes/cs_tex_single.spv";
    meta.stage = "compute";
    meta.gpu_id = 0x1c0000;
    meta.isa_insns = 12;
    meta.stopped_early = true;

    CompilerTrace model = TraceModelBuilder::build(rec, meta);
    assert(model.passes.size() == 3);
    assert(model.passes[0].name == "simplify_nodes");
    assert(model.passes[0].insts_before == 42 && model.passes[0].insts_after == 34);
    assert(model.passes[1].skipped);
    assert(model.passes[2].stopped && model.passes[2].unwound);

    // Every slice must have start_ns <= end_ns.
    for (const auto& s : model.slices) {
        assert(s.start_ns <= s.end_ns);
    }

    // Verify back-edge detection on recursive call.
    bool found_backedge = false;
    bool found_jit_vertex = false;
    for (const auto& e : model.edges) {
        if (e.is_backedge) found_backedge = true;
    }
    for (const auto& v : model.vertices) {
        if (v.jit_compiled && v.fn_rva == rva_jit) found_jit_vertex = true;
    }
    assert(found_backedge);
    assert(found_jit_vertex);

    // View 1a: Perfetto protobuf wire verification.
    std::string pb = emit_perfetto_protobuf(model);
    verify_perfetto_wire(pb, 6, model.slices.size());

    // View 1b: Chrome Trace Event JSON verification.
    std::string js = emit_perfetto_json(model);
    assert(js.find("\"traceEvents\"") != std::string::npos);
    assert(js.find("\"ph\":\"X\"") != std::string::npos);
    assert(js.find("\"jit_compiled\":true") != std::string::npos);

    // View 2: Flat Timeline text & NDJSON.
    std::string flat = emit_flat_timeline(model);
    assert(flat.find("simplify_nodes") != std::string::npos);
    assert(flat.find("[folded +6]") != std::string::npos);
    assert(flat.find("[JIT]") != std::string::npos);
    std::string ndjson = emit_flat_timeline_ndjson(model);
    assert(ndjson.find("\"kind\":\"pass\"") != std::string::npos);

    // View 3: High-Level Pass Summary.
    std::string sum = emit_pass_summary(model);
    assert(sum.find("RAN") != std::string::npos);
    assert(sum.find("SKIPPED") != std::string::npos);
    assert(sum.find("STOPPED") != std::string::npos);
    assert(sum.find("Layer Breakdown:") != std::string::npos);

    // View 4: Graphviz DOT syntax & styling checks.
    std::string dot = emit_graphviz_dot(model, 150);
    assert(dot.find("digraph mali_compiler_trace") != std::string::npos);
    assert(dot.find("subgraph cluster_pass_1") != std::string::npos);
    assert(dot.find("penwidth=2.5") != std::string::npos);
    assert(dot.find("constraint=false, style=dashed") != std::string::npos);
    assert(dot.find("color=\"#d97706\"") != std::string::npos);
    int brace_bal = 0;
    for (char c : dot) {
        if (c == '{') ++brace_bal;
        else if (c == '}') --brace_bal;
        assert(brace_bal >= 0);
    }
    assert(brace_bal == 0);

    rec.reset();
    std::cout << "[PASS] test_synthetic_stream_hysteresis_unwind_and_views\n";
}

} // namespace

int main() {
    test_classifier_tiers();
    test_synthetic_stream_hysteresis_unwind_and_views();
    std::cout << "All mali_trace unit tests PASSED.\n";
    return 0;
}
