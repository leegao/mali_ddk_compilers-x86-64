#include "trace_emitters.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <sys/stat.h>
#include <unordered_map>
#include <unordered_set>

namespace mali_bionic::trace {

namespace {

// Minimal zero-dependency Protobuf wire writer (varint + length-delimited).
class ProtoWriter {
public:
    void write_varint(uint64_t v) {
        while (v >= 0x80ULL) {
            buf_.push_back(static_cast<char>((v & 0x7FULL) | 0x80ULL));
            v >>= 7;
        }
        buf_.push_back(static_cast<char>(v));
    }

    void write_tag(uint32_t field_num, uint32_t wire_type) {
        write_varint((static_cast<uint64_t>(field_num) << 3) | (wire_type & 0x7U));
    }

    void write_uint64(uint32_t field_num, uint64_t v) {
        write_tag(field_num, 0);
        write_varint(v);
    }

    void write_int64(uint32_t field_num, int64_t v) {
        write_tag(field_num, 0);
        write_varint(static_cast<uint64_t>(v));
    }

    void write_uint32(uint32_t field_num, uint32_t v) {
        write_tag(field_num, 0);
        write_varint(v);
    }

    void write_bool(uint32_t field_num, bool v) {
        write_tag(field_num, 0);
        write_varint(v ? 1ULL : 0ULL);
    }

    void write_string(uint32_t field_num, const std::string& s) {
        write_tag(field_num, 2);
        write_varint(s.size());
        buf_.append(s.data(), s.size());
    }

    void write_bytes(uint32_t field_num, const std::string& b) {
        write_tag(field_num, 2);
        write_varint(b.size());
        buf_.append(b.data(), b.size());
    }

    std::string take() { return std::move(buf_); }
    const std::string& str() const { return buf_; }

private:
    std::string buf_;
};

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out.append(buf);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string dot_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (c == '\n') {
            out.append("\\n");
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::string basename_only(const std::string& path) {
    size_t pos = path.find_last_of("/\\");
    return (pos == std::string::npos) ? path : path.substr(pos + 1);
}

std::string format_ir_delta_short(const PassSpan& p) {
    char buf[96];
    if (p.skipped) return "(--disable-pass)";
    if (!p.has_ir_before && !p.has_ir_after) return "";
    const char* unit = "N";
    const char* bb_unit = "BB";
    if (p.layer == CompilerLayer::Lir2Llvm || p.layer == CompilerLayer::LlvmNewPm) {
        unit = "Inst";
    } else if (p.layer == CompilerLayer::ValhallMir) {
        unit = "MI";
        bb_unit = "MBB";
    }
    if (p.has_ir_before && p.has_ir_after) {
        std::snprintf(buf, sizeof(buf), "%s=%u->%u %s=%u->%u",
                      bb_unit, p.bbs_before, p.bbs_after,
                      unit, p.insts_before, p.insts_after);
    } else if (p.has_ir_after) {
        std::snprintf(buf, sizeof(buf), "%s=%u %s=%u",
                      bb_unit, p.bbs_after, unit, p.insts_after);
    } else {
        std::snprintf(buf, sizeof(buf), "%s=%u %s=%u",
                      bb_unit, p.bbs_before, unit, p.insts_before);
    }
    return buf;
}

std::string format_ir_delta_summary(const PassSpan& p) {
    char buf[96];
    if (p.skipped) return "(--disable-pass)";
    if (!p.has_ir_before && !p.has_ir_after) return "-";
    const char* unit = "LIRNodes";
    const char* bb_unit = "BB";
    if (p.layer == CompilerLayer::Lir2Llvm || p.layer == CompilerLayer::LlvmNewPm) {
        unit = "LLVM Insts";
    } else if (p.layer == CompilerLayer::ValhallMir) {
        unit = "Valhall MIs";
        bb_unit = "MBB";
    }
    if (p.has_ir_before && p.has_ir_after) {
        std::snprintf(buf, sizeof(buf), "%u -> %u %s (%u %s)",
                      p.insts_before, p.insts_after, unit, p.bbs_after, bb_unit);
    } else if (p.has_ir_after) {
        std::snprintf(buf, sizeof(buf), "%u %s (%u %s)",
                      p.insts_after, unit, p.bbs_after, bb_unit);
    } else {
        std::snprintf(buf, sizeof(buf), "%u %s (%u %s)",
                      p.insts_before, unit, p.bbs_before, bb_unit);
    }
    return buf;
}

bool mkdir_p(const std::string& path) {
    if (path.empty()) return false;
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' || i + 1 == path.size()) {
            if (cur == "/") continue;
            struct stat st{};
            if (::stat(cur.c_str(), &st) != 0) {
                if (::mkdir(cur.c_str(), 0755) != 0) {
                    return false;
                }
            }
        }
    }
    return true;
}

void write_debug_annotation_str(ProtoWriter& te, uint64_t name_iid, const std::string& val) {
    ProtoWriter da;
    da.write_uint64(1, name_iid); // DebugAnnotation.name_iid
    da.write_string(6, val);      // DebugAnnotation.string_value
    te.write_bytes(4, da.str());  // TrackEvent.debug_annotations
}

void write_debug_annotation_uint(ProtoWriter& te, uint64_t name_iid, uint64_t val) {
    ProtoWriter da;
    da.write_uint64(1, name_iid);
    da.write_uint64(3, val);      // DebugAnnotation.uint_value
    te.write_bytes(4, da.str());
}

void write_debug_annotation_int(ProtoWriter& te, uint64_t name_iid, int64_t val) {
    ProtoWriter da;
    da.write_uint64(1, name_iid);
    da.write_int64(4, val);       // DebugAnnotation.int_value
    te.write_bytes(4, da.str());
}

void write_debug_annotation_bool(ProtoWriter& te, uint64_t name_iid, bool val) {
    ProtoWriter da;
    da.write_uint64(1, name_iid);
    da.write_bool(2, val);        // DebugAnnotation.bool_value
    te.write_bytes(4, da.str());
}

} // namespace

std::string emit_perfetto_protobuf(const CompilerTrace& trace) {
    static constexpr uint32_t kSeqId = 1;
    static constexpr uint64_t kUuidProcess = 1;
    static constexpr uint64_t kUuidPassTrack = 10;
    static constexpr uint64_t kUuidFuncTrack = 20;
    static constexpr uint64_t kUuidCounterTrack = 30;

    ProtoWriter root;

    auto emit_packet = [&](const ProtoWriter& pkt) {
        root.write_bytes(1, pkt.str()); // Trace.packet
    };

    // TrackDescriptor packets: Process (1), Pass Track (10), Semantic Call Track (20), IR Counter Track (30).
    {
        ProtoWriter proc;
        proc.write_int64(1, 1); // pid = 1
        proc.write_string(6, "ddk_google_r54p3_compiler"); // process_name

        ProtoWriter td;
        td.write_uint64(1, kUuidProcess);
        td.write_string(2, "ddk_google_r54p3_compiler");
        td.write_bytes(3, proc.str());

        ProtoWriter pkt;
        pkt.write_uint32(10, kSeqId);
        pkt.write_uint32(13, 1); // SEQ_INCREMENTAL_STATE_CLEARED
        pkt.write_bytes(60, td.str());
        emit_packet(pkt);
    }

    auto emit_child_track = [&](uint64_t uuid, const std::string& name, bool is_counter) {
        ProtoWriter td;
        td.write_uint64(1, uuid);
        td.write_string(2, name);
        td.write_uint64(5, kUuidProcess); // parent_uuid
        if (is_counter) {
            ProtoWriter cd;
            cd.write_string(2, "insts"); // unit_name
            td.write_bytes(8, cd.str()); // TrackDescriptor.counter
        }
        ProtoWriter pkt;
        pkt.write_uint32(10, kSeqId);
        pkt.write_bytes(60, td.str());
        emit_packet(pkt);
    };

    emit_child_track(kUuidPassTrack, "Track 1: Passes", false);
    emit_child_track(kUuidFuncTrack, "Track 2: Compiler Semantic Slices", false);
    emit_child_track(kUuidCounterTrack, "Track 3: IR / MIR Inst Count", true);

    // Intern categories, event names, and debug annotation keys in a single InternedData packet.
    std::unordered_map<std::string, uint64_t> cat_iids;
    std::unordered_map<std::string, uint64_t> name_iids;
    std::unordered_map<std::string, uint64_t> da_iids;
    std::vector<std::pair<uint64_t, std::string>> cat_list;
    std::vector<std::pair<uint64_t, std::string>> name_list;
    std::vector<std::pair<uint64_t, std::string>> da_list;

    auto intern_cat = [&](const std::string& s) -> uint64_t {
        auto it = cat_iids.find(s);
        if (it != cat_iids.end()) return it->second;
        uint64_t id = cat_list.size() + 1;
        cat_iids[s] = id;
        cat_list.emplace_back(id, s);
        return id;
    };
    auto intern_name = [&](const std::string& s) -> uint64_t {
        auto it = name_iids.find(s);
        if (it != name_iids.end()) return it->second;
        uint64_t id = name_list.size() + 1;
        name_iids[s] = id;
        name_list.emplace_back(id, s);
        return id;
    };
    auto intern_da = [&](const std::string& s) -> uint64_t {
        auto it = da_iids.find(s);
        if (it != da_iids.end()) return it->second;
        uint64_t id = da_list.size() + 1;
        da_iids[s] = id;
        da_list.emplace_back(id, s);
        return id;
    };

    uint64_t da_rva = intern_da("guest_rva");
    uint64_t da_layer = intern_da("layer");
    uint64_t da_bbs_delta = intern_da("bbs_delta");
    uint64_t da_insts_delta = intern_da("insts_delta");
    uint64_t da_jit = intern_da("jit_compiled");
    uint64_t da_unwound = intern_da("unwound");

    for (const auto& s : trace.slices) {
        intern_cat(compiler_layer_name(s.layer));
        intern_name(s.name);
    }

    {
        ProtoWriter idata;
        for (const auto& kv : cat_list) {
            ProtoWriter ec;
            ec.write_uint64(1, kv.first);
            ec.write_string(2, kv.second);
            idata.write_bytes(1, ec.str()); // InternedData.event_categories
        }
        for (const auto& kv : name_list) {
            ProtoWriter en;
            en.write_uint64(1, kv.first);
            en.write_string(2, kv.second);
            idata.write_bytes(2, en.str()); // InternedData.event_names
        }
        for (const auto& kv : da_list) {
            ProtoWriter dan;
            dan.write_uint64(1, kv.first);
            dan.write_string(2, kv.second);
            idata.write_bytes(3, dan.str()); // InternedData.debug_annotation_names
        }
        ProtoWriter pkt;
        pkt.write_uint32(10, kSeqId);
        pkt.write_uint32(13, 2); // SEQ_NEEDS_INCREMENTAL_STATE
        pkt.write_bytes(12, idata.str());
        emit_packet(pkt);
    }

    // Expand slices into strictly balanced BEGIN / END boundary events per track.
    struct TrackBoundEvt {
        uint64_t ts;
        uint64_t track_uuid;
        bool is_end;
        uint16_t depth;
        size_t slice_idx;
    };
    std::vector<TrackBoundEvt> evts;
    evts.reserve(trace.slices.size() * 2);
    for (size_t i = 0; i < trace.slices.size(); ++i) {
        const auto& s = trace.slices[i];
        uint64_t track = s.is_pass ? kUuidPassTrack : kUuidFuncTrack;
        uint64_t t0 = (s.start_ns >= trace.trace_start_ns) ? (s.start_ns - trace.trace_start_ns) : 0ULL;
        uint64_t t1 = (s.end_ns >= trace.trace_start_ns) ? (s.end_ns - trace.trace_start_ns) : t0;
        if (t1 < t0) t1 = t0;
        evts.push_back(TrackBoundEvt{t0, track, false, s.depth, i});
        evts.push_back(TrackBoundEvt{t1, track, true, s.depth, i});
    }

    // Order chronologically; at identical timestamps, deeper exits close first, shallower begins open first.
    std::stable_sort(evts.begin(), evts.end(), [](const TrackBoundEvt& a, const TrackBoundEvt& b) {
        if (a.ts != b.ts) return a.ts < b.ts;
        if (a.is_end != b.is_end) return a.is_end && !b.is_end;
        if (a.is_end) return a.depth > b.depth;
        return a.depth < b.depth;
    });

    for (const auto& ev : evts) {
        const TraceSlice& s = trace.slices[ev.slice_idx];
        ProtoWriter te;
        te.write_uint64(11, ev.track_uuid); // track_uuid
        if (!ev.is_end) {
            te.write_uint32(9, 1); // TYPE_SLICE_BEGIN
            te.write_uint64(3, intern_cat(compiler_layer_name(s.layer)));
            te.write_uint64(10, intern_name(s.name));
            write_debug_annotation_str(te, da_layer, compiler_layer_name(s.layer));
            if (s.rva != 0) {
                char rva_buf[24];
                std::snprintf(rva_buf, sizeof(rva_buf), "0x%08x", s.rva);
                write_debug_annotation_str(te, da_rva, rva_buf);
            }
            if (s.is_pass && (s.bbs_before || s.bbs_after || s.insts_before || s.insts_after)) {
                write_debug_annotation_int(te, da_bbs_delta,
                    static_cast<int64_t>(s.bbs_after) - static_cast<int64_t>(s.bbs_before));
                write_debug_annotation_int(te, da_insts_delta,
                    static_cast<int64_t>(s.insts_after) - static_cast<int64_t>(s.insts_before));
            }
            if (s.jit_compiled) write_debug_annotation_bool(te, da_jit, true);
            if (s.unwound) write_debug_annotation_bool(te, da_unwound, true);
        } else {
            te.write_uint32(9, 2); // TYPE_SLICE_END
        }

        ProtoWriter pkt;
        pkt.write_uint64(8, ev.ts);
        pkt.write_uint32(10, kSeqId);
        pkt.write_uint32(13, 2); // SEQ_NEEDS_INCREMENTAL_STATE
        pkt.write_bytes(11, te.str());
        emit_packet(pkt);
    }

    for (const auto& c : trace.ir_counters) {
        uint64_t ts = (c.timestamp_ns >= trace.trace_start_ns) ? (c.timestamp_ns - trace.trace_start_ns) : 0ULL;
        ProtoWriter te;
        te.write_uint64(11, kUuidCounterTrack);
        te.write_uint32(9, 4); // TYPE_COUNTER
        te.write_int64(30, static_cast<int64_t>(c.insts)); // counter_value
        write_debug_annotation_uint(te, da_bbs_delta, c.bbs);

        ProtoWriter pkt;
        pkt.write_uint64(8, ts);
        pkt.write_uint32(10, kSeqId);
        pkt.write_uint32(13, 2);
        pkt.write_bytes(11, te.str());
        emit_packet(pkt);
    }

    return root.take();
}

std::string emit_perfetto_json(const CompilerTrace& trace) {
    std::ostringstream oss;
    oss << "{\"traceEvents\":[\n";
    oss << "{\"name\":\"process_name\",\"ph\":\"M\",\"pid\":1,\"tid\":0,\"args\":{\"name\":\"ddk_google_r54p3_compiler\"}},\n";
    oss << "{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":1,\"tid\":10,\"args\":{\"name\":\"Track 1: Passes\"}},\n";
    oss << "{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":1,\"tid\":20,\"args\":{\"name\":\"Track 2: Compiler Semantic Slices\"}}";

    for (const auto& s : trace.slices) {
        double ts_us = (s.start_ns >= trace.trace_start_ns)
            ? static_cast<double>(s.start_ns - trace.trace_start_ns) / 1000.0 : 0.0;
        double dur_us = (s.end_ns >= s.start_ns)
            ? static_cast<double>(s.end_ns - s.start_ns) / 1000.0 : 0.0;
        int tid = s.is_pass ? 10 : 20;
        oss << ",\n{\"name\":\"" << json_escape(s.name)
            << "\",\"cat\":\"" << compiler_layer_name(s.layer)
            << "\",\"ph\":\"X\",\"pid\":1,\"tid\":" << tid
            << ",\"ts\":" << std::fixed << std::setprecision(3) << ts_us
            << ",\"dur\":" << std::fixed << std::setprecision(3) << dur_us
            << ",\"args\":{\"layer\":\"" << compiler_layer_name(s.layer) << "\"";
        if (s.rva != 0) {
            char buf[24];
            std::snprintf(buf, sizeof(buf), "0x%08x", s.rva);
            oss << ",\"guest_rva\":\"" << buf << "\"";
        }
        if (s.is_pass && (s.bbs_before || s.bbs_after || s.insts_before || s.insts_after)) {
            oss << ",\"bbs_before\":" << s.bbs_before
                << ",\"bbs_after\":" << s.bbs_after
                << ",\"insts_before\":" << s.insts_before
                << ",\"insts_after\":" << s.insts_after;
        }
        if (s.jit_compiled) oss << ",\"jit_compiled\":true";
        if (s.unwound) oss << ",\"unwound\":true";
        oss << "}}";
    }

    for (const auto& c : trace.ir_counters) {
        double ts_us = (c.timestamp_ns >= trace.trace_start_ns)
            ? static_cast<double>(c.timestamp_ns - trace.trace_start_ns) / 1000.0 : 0.0;
        oss << ",\n{\"name\":\"IR/MIR Inst Count\",\"cat\":\"" << compiler_layer_name(c.layer)
            << "\",\"ph\":\"C\",\"pid\":1,\"tid\":30,\"ts\":"
            << std::fixed << std::setprecision(3) << ts_us
            << ",\"args\":{\"insts\":" << c.insts << ",\"bbs\":" << c.bbs << "}}";
    }

    oss << "\n]}\n";
    return oss.str();
}

std::string emit_flat_timeline(const CompilerTrace& trace) {
    std::ostringstream oss;
    char hdr[256];
    std::snprintf(hdr, sizeof(hdr),
        "# mali-trace Flat Timeline | shader=%s | stage=%s | gpu=0x%x\n",
        basename_only(trace.meta.shader_path).c_str(),
        trace.meta.stage.c_str(),
        trace.meta.gpu_id);
    oss << hdr;
    oss << "# Seq  Layer        Pass / Subpass / Major Function                Calls   Incl(us)  Excl(us)  IR Delta\n";
    oss << "----------------------------------------------------------------------------------------------------------\n";

    auto emit_children = [&](auto&& self,
                             const std::vector<FuncNode>& nodes,
                             uint64_t pass_dur_ns,
                             const std::string& prefix,
                             int depth) -> void {
        if (depth > 3 || nodes.empty()) return;

        // Significance filter: keep direct subpasses (depth==1), >= 2% of pass time, or >= 4 calls.
        std::vector<const FuncNode*> kept;
        size_t minor_count = 0;
        for (const auto& n : nodes) {
            bool significant = (depth == 1) ||
                               (n.call_count >= 4) ||
                               (pass_dur_ns > 0 && (n.inclusive_ns * 50ULL >= pass_dur_ns));
            if (significant) {
                kept.push_back(&n);
            } else {
                ++minor_count;
            }
        }

        for (size_t i = 0; i < kept.size(); ++i) {
            const FuncNode* n = kept[i];
            bool is_last = (i + 1 == kept.size() && minor_count == 0);
            const char* branch = is_last ? "└─" : "├─";
            const char* tag = (depth == 1) ? "[subpass]      " : "               ";
            std::string label = prefix + branch + "   " + tag + n->short_name;
            if (n->folded_calls > 0) {
                label += " [folded +" + std::to_string(n->folded_calls) + "]";
            }
            if (n->jit_compiled) {
                label += " [JIT]";
            }
            char line[512];
            std::snprintf(line, sizeof(line), "  %-60s %7u %10.1f %9.1f\n",
                          label.c_str(),
                          n->call_count,
                          static_cast<double>(n->inclusive_ns) / 1000.0,
                          static_cast<double>(n->exclusive_ns) / 1000.0);
            oss << line;

            std::string next_prefix = prefix + (is_last ? "     " : "│    ");
            self(self, n->children, pass_dur_ns, next_prefix, depth + 1);
        }

        if (minor_count > 0) {
            oss << "  " << prefix << "└─   (+" << minor_count << " minor helpers)\n";
        }
    };

    for (const auto& p : trace.passes) {
        uint64_t dur_ns = p.duration_ns();
        uint64_t child_ns = 0;
        for (const auto& fn : p.root_funcs) child_ns += fn.inclusive_ns;
        uint64_t excl_ns = (dur_ns >= child_ns) ? (dur_ns - child_ns) : 0ULL;

        std::string ir_delta = format_ir_delta_short(p);
        char line[512];
        std::snprintf(line, sizeof(line), "#%02u    %-12s %-42s %7u %10.1f %9.1f  %s\n",
                      p.pass_seq_id,
                      compiler_layer_name(p.layer),
                      p.name.c_str(),
                      p.skipped ? 0U : 1U,
                      static_cast<double>(dur_ns) / 1000.0,
                      static_cast<double>(excl_ns) / 1000.0,
                      ir_delta.c_str());
        oss << line;

        emit_children(emit_children, p.root_funcs, dur_ns, "", 1);
    }

    return oss.str();
}

std::string emit_flat_timeline_ndjson(const CompilerTrace& trace) {
    std::ostringstream oss;
    auto emit_func = [&](auto&& self, uint32_t pass_seq, CompilerLayer layer,
                         const FuncNode& fn, int depth) -> void {
        oss << "{\"kind\":\"func\",\"pass_seq\":" << pass_seq
            << ",\"depth\":" << depth
            << ",\"layer\":\"" << compiler_layer_name(layer) << "\""
            << ",\"rva\":\"0x" << std::hex << fn.fn_rva << std::dec << "\""
            << ",\"name\":\"" << json_escape(fn.short_name) << "\""
            << ",\"calls\":" << fn.call_count
            << ",\"folded_calls\":" << fn.folded_calls
            << ",\"incl_us\":" << std::fixed << std::setprecision(2) << (static_cast<double>(fn.inclusive_ns) / 1000.0)
            << ",\"excl_us\":" << std::fixed << std::setprecision(2) << (static_cast<double>(fn.exclusive_ns) / 1000.0)
            << ",\"jit\":" << (fn.jit_compiled ? "true" : "false")
            << "}\n";
        for (const auto& c : fn.children) {
            self(self, pass_seq, layer, c, depth + 1);
        }
    };

    for (const auto& p : trace.passes) {
        const char* status = p.skipped ? "SKIPPED" : (p.stopped ? "STOPPED" : "RAN");
        oss << "{\"kind\":\"pass\",\"pass_seq\":" << p.pass_seq_id
            << ",\"layer\":\"" << compiler_layer_name(p.layer) << "\""
            << ",\"name\":\"" << json_escape(p.name) << "\""
            << ",\"status\":\"" << status << "\""
            << ",\"dur_us\":" << std::fixed << std::setprecision(2) << (static_cast<double>(p.duration_ns()) / 1000.0)
            << ",\"bbs_before\":" << p.bbs_before << ",\"bbs_after\":" << p.bbs_after
            << ",\"insts_before\":" << p.insts_before << ",\"insts_after\":" << p.insts_after
            << "}\n";
        for (const auto& fn : p.root_funcs) {
            emit_func(emit_func, p.pass_seq_id, p.layer, fn, 1);
        }
    }
    return oss.str();
}

std::string emit_pass_summary(const CompilerTrace& trace) {
    std::ostringstream oss;
    uint64_t total_pass_ns = 0;
    uint64_t layer_ns[7]{};
    for (const auto& p : trace.passes) {
        uint64_t d = p.duration_ns();
        total_pass_ns += d;
        size_t li = static_cast<size_t>(p.layer);
        if (li < 7) layer_ns[li] += d;
    }
    uint64_t denom_ns = std::max<uint64_t>(total_pass_ns, trace.total_duration_ns());
    if (denom_ns == 0) denom_ns = 1;

    char hdr[256];
    std::snprintf(hdr, sizeof(hdr),
        "# mali-trace High-Level Pass Timeline | shader=%s | total=%.2f ms | ISA=%u insns\n",
        basename_only(trace.meta.shader_path).c_str(),
        static_cast<double>(denom_ns) / 1000000.0,
        trace.meta.isa_insns);
    oss << hdr;
    oss << "# Seq  Layer        Pass Name                        Status     Time(us)  Share   IR Size (Before -> After)\n";
    oss << "-----------------------------------------------------------------------------------------------------------\n";

    for (const auto& p : trace.passes) {
        const char* status = p.skipped ? "SKIPPED" : (p.stopped ? "STOPPED" : "RAN");
        double us = static_cast<double>(p.duration_ns()) / 1000.0;
        double share = 100.0 * static_cast<double>(p.duration_ns()) / static_cast<double>(denom_ns);
        std::string ir_str = format_ir_delta_summary(p);
        char line[512];
        std::snprintf(line, sizeof(line), "#%02u    %-12s %-32s %-8s %10.1f %5.1f%%   %s\n",
                      p.pass_seq_id,
                      compiler_layer_name(p.layer),
                      p.name.c_str(),
                      status,
                      us,
                      share,
                      ir_str.c_str());
        oss << line;
    }

    oss << "Layer Breakdown:";
    const CompilerLayer order[] = {
        CompilerLayer::Spir2Lir,
        CompilerLayer::CmpbeLir,
        CompilerLayer::Lir2Llvm,
        CompilerLayer::LlvmNewPm,
        CompilerLayer::ValhallMir,
        CompilerLayer::Mbs2Emit,
    };
    bool first = true;
    for (CompilerLayer l : order) {
        double pct = 100.0 * static_cast<double>(layer_ns[static_cast<size_t>(l)]) /
                     static_cast<double>(denom_ns);
        char part[64];
        std::snprintf(part, sizeof(part), "%s %s %.1f%%", first ? "" : " |", compiler_layer_name(l), pct);
        oss << part;
        first = false;
    }
    oss << "\n";
    return oss.str();
}

std::string emit_graphviz_dot(const CompilerTrace& trace, size_t max_nodes) {
    if (max_nodes < 8) max_nodes = 8;

    // Select kept vertices: always keep pass entrypoints, then highest-latency semantic vertices up to max_nodes.
    std::unordered_set<uint32_t> kept_ids;
    std::vector<const GraphVertex*> non_pass;
    for (const auto& v : trace.vertices) {
        if (v.is_pass_entry) {
            kept_ids.insert(v.id);
        } else {
            non_pass.push_back(&v);
        }
    }
    std::sort(non_pass.begin(), non_pass.end(), [](const GraphVertex* a, const GraphVertex* b) {
        if (a->inclusive_ns != b->inclusive_ns) return a->inclusive_ns > b->inclusive_ns;
        return a->call_count > b->call_count;
    });
    size_t budget = (max_nodes > kept_ids.size()) ? (max_nodes - kept_ids.size()) : 0;
    std::unordered_map<uint32_t, size_t> pruned_per_pass;
    for (size_t i = 0; i < non_pass.size(); ++i) {
        if (i < budget) {
            kept_ids.insert(non_pass[i]->id);
        } else {
            pruned_per_pass[non_pass[i]->pass_seq_id]++;
        }
    }

    auto layer_colors = [](CompilerLayer l, const char*& bg, const char*& entry_bg, const char*& border) {
        switch (l) {
            case CompilerLayer::Spir2Lir:   bg = "#eff6ff"; entry_bg = "#dbeafe"; border = "#2563eb"; break;
            case CompilerLayer::CmpbeLir:   bg = "#f0fdfa"; entry_bg = "#ccfbf1"; border = "#0d9488"; break;
            case CompilerLayer::Lir2Llvm:   bg = "#eef2ff"; entry_bg = "#e0e7ff"; border = "#4f46e5"; break;
            case CompilerLayer::LlvmNewPm:  bg = "#eef2ff"; entry_bg = "#e0e7ff"; border = "#4338ca"; break;
            case CompilerLayer::ValhallMir: bg = "#f5f3ff"; entry_bg = "#ede9fe"; border = "#6d28d9"; break;
            case CompilerLayer::Mbs2Emit:   bg = "#fffbeb"; entry_bg = "#fef3c7"; border = "#b45309"; break;
            default:                        bg = "#f8fafc"; entry_bg = "#e2e8f0"; border = "#475569"; break;
        }
    };

    // Group vertices by pass_seq_id for cluster emission.
    std::unordered_map<uint32_t, std::vector<const GraphVertex*>> by_pass;
    for (const auto& v : trace.vertices) {
        if (kept_ids.count(v.id)) {
            by_pass[v.pass_seq_id].push_back(&v);
        }
    }

    std::ostringstream oss;
    oss << "digraph mali_compiler_trace {\n";
    oss << "  rankdir=LR;\n";
    oss << "  node [fontname=\"DejaVu Sans\", fontsize=10, shape=box, style=\"rounded,filled\"];\n";
    oss << "  edge [fontname=\"DejaVu Sans\", fontsize=9];\n";

    for (const auto& p : trace.passes) {
        const char* bg = nullptr;
        const char* entry_bg = nullptr;
        const char* border = nullptr;
        layer_colors(p.layer, bg, entry_bg, border);

        std::string ir_short = format_ir_delta_short(p);
        char clabel[256];
        if (!ir_short.empty()) {
            std::snprintf(clabel, sizeof(clabel), "#%u %s (%.0f us | %s)",
                          p.pass_seq_id, p.name.c_str(),
                          static_cast<double>(p.duration_ns()) / 1000.0, ir_short.c_str());
        } else {
            std::snprintf(clabel, sizeof(clabel), "#%u %s (%.0f us)",
                          p.pass_seq_id, p.name.c_str(),
                          static_cast<double>(p.duration_ns()) / 1000.0);
        }

        oss << "  subgraph cluster_pass_" << p.pass_seq_id << " {\n";
        oss << "    label=\"" << dot_escape(clabel) << "\";\n";
        oss << "    style=\"rounded,filled\"; fillcolor=\"" << bg << "\"; color=\"" << border << "\";\n";

        uint32_t entry_vid = 0;
        auto it = by_pass.find(p.pass_seq_id);
        if (it != by_pass.end()) {
            for (const GraphVertex* v : it->second) {
                char nlabel[256];
                if (v->is_pass_entry) {
                    entry_vid = v->id;
                    std::snprintf(nlabel, sizeof(nlabel), "%s\n%.0f us",
                                  v->short_name.c_str(),
                                  static_cast<double>(v->inclusive_ns) / 1000.0);
                    oss << "    v" << v->id << " [label=\"" << dot_escape(nlabel)
                        << "\", fillcolor=\"" << entry_bg << "\", color=\"" << border << "\"];\n";
                } else {
                    std::snprintf(nlabel, sizeof(nlabel), "%s\n%sx%u (%.0f us)",
                                  v->short_name.c_str(),
                                  v->jit_compiled ? "[JIT] " : "",
                                  v->call_count,
                                  static_cast<double>(v->inclusive_ns) / 1000.0);
                    if (v->jit_compiled) {
                        oss << "    v" << v->id << " [label=\"" << dot_escape(nlabel)
                            << "\", style=\"dashed,filled\", fillcolor=\"#fffbeb\", color=\"#d97706\"];\n";
                    } else {
                        oss << "    v" << v->id << " [label=\"" << dot_escape(nlabel)
                            << "\", fillcolor=\"#ffffff\", color=\"#94a3b8\"];\n";
                    }
                }
            }
        }

        auto pit = pruned_per_pass.find(p.pass_seq_id);
        if (pit != pruned_per_pass.end() && pit->second > 0) {
            oss << "    p" << p.pass_seq_id << "_minor [label=\"+" << pit->second
                << " minor funcs\", style=\"dotted,filled\", fillcolor=\"#f8fafc\", color=\"#94a3b8\"];\n";
            if (entry_vid != 0 || !by_pass[p.pass_seq_id].empty()) {
                oss << "    v" << entry_vid << " -> p" << p.pass_seq_id
                    << "_minor [style=dotted, color=\"#94a3b8\"];\n";
            }
        }
        oss << "  }\n";
    }

    for (const auto& e : trace.edges) {
        if (!kept_ids.count(e.from_id) || !kept_ids.count(e.to_id)) continue;
        if (e.is_spine) {
            if (e.is_bypass) {
                oss << "  v" << e.from_id << " -> v" << e.to_id
                    << " [penwidth=1.8, style=dashed, color=\"#94a3b8\"];\n";
            } else {
                oss << "  v" << e.from_id << " -> v" << e.to_id
                    << " [penwidth=2.5, color=\"#1b365d\"];\n";
            }
        } else if (e.is_backedge) {
            char elabel[64];
            std::snprintf(elabel, sizeof(elabel), "x%u (%.0f us)",
                          e.call_count, static_cast<double>(e.total_ns) / 1000.0);
            oss << "  v" << e.from_id << " -> v" << e.to_id
                << " [label=\"" << elabel << "\", constraint=false, style=dashed, color=\"#dc2626\"];\n";
        } else {
            char elabel[64];
            std::snprintf(elabel, sizeof(elabel), "x%u (%.0f us)",
                          e.call_count, static_cast<double>(e.total_ns) / 1000.0);
            oss << "  v" << e.from_id << " -> v" << e.to_id
                << " [label=\"" << elabel << "\", color=\"#475569\"];\n";
        }
    }

    oss << "}\n";
    return oss.str();
}

bool emit_configured_views(const CompilerTrace& trace, const TraceConfig& cfg, std::string* err_out) {
    if (!cfg.enabled || cfg.out_dir.empty()) return true;
    if (!mkdir_p(cfg.out_dir)) {
        if (err_out) *err_out = "Failed to create trace output directory: " + cfg.out_dir;
        return false;
    }

    auto write_file = [&](const std::string& filename, const std::string& data) -> bool {
        std::string full = cfg.out_dir + "/" + filename;
        std::ofstream out(full, std::ios::binary);
        if (!out) {
            if (err_out) *err_out = "Failed to open trace output file: " + full;
            return false;
        }
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        return out.good();
    };

    if (cfg.view_perfetto) {
        if (!write_file("trace.perfetto-trace", emit_perfetto_protobuf(trace))) return false;
    }
    if (cfg.view_perfetto_json) {
        if (!write_file("trace.trace.json", emit_perfetto_json(trace))) return false;
    }
    if (cfg.view_flat) {
        if (cfg.flat_json_format) {
            if (!write_file("timeline_flat.ndjson", emit_flat_timeline_ndjson(trace))) return false;
        } else {
            if (!write_file("timeline_flat.txt", emit_flat_timeline(trace))) return false;
        }
    }
    if (cfg.view_summary) {
        if (!write_file("timeline_passes.txt", emit_pass_summary(trace))) return false;
    }
    if (cfg.view_dot) {
        if (!write_file("callgraph.dot", emit_graphviz_dot(trace, cfg.dot_max_nodes))) return false;
    }
    return true;
}

} // namespace mali_bionic::trace
