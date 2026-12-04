#include "runtime_config.hpp"
#ifndef CMPBE_CHUNKS_VERSION
#define CMPBE_CHUNKS_VERSION 54
#endif
#include "lir_guest_inspector.hpp"
#include "ddk_profile.hpp"
#include "compiler_runtime_state.hpp"
#include "mali_aot_runtime.hpp"
#include "guest_heap_allocator.hpp"
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#include "cmpbe_chunks.h"
#include "generated/mali_aot_forwarders_autogen.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>

#ifdef MALI_BIFROST_ORACLE
#include "bifrost_disasm.h"
#else
extern "C" {
void disassemble_valhall(FILE* fp, const void* code, size_t size, bool verbose, const cmpbe_chunk_CMMN* ctx);
}
#endif

namespace mali_bionic::r54p3 {

static const uint64_t g_guest_os_vtable[16] = {
    0,
    0,
    kStreamNopVA,       // +0x00
    kStreamNopVA,       // +0x08
    kStreamNopVA,       // +0x10
    kStreamNopVA,       // +0x18
    kStreamNopVA,       // +0x20
    kStreamNopVA,       // +0x28
    kStreamNopVA,       // +0x30
    kStreamNopVA,       // +0x38
    kStreamNopVA,       // +0x40
    kStreamWriteImplVA, // +0x48: write_impl(const char*, size_t)
    kStreamCurPosVA,    // +0x50: current_pos()
    kStreamPrefBufVA,   // +0x58: preferred_buffer_size()
    kStreamNopVA,       // +0x60: anchor()
    kStreamNopVA        // +0x68
};


std::string dump_guest_module(AOTCPUState* cpu, const void* mod) {
    std::string out;
    GuestRawOStream os{};
    os.vtable = &g_guest_os_vtable[2];
    os.buffer_mode = 0;
    os.dest = &out;
    AOTCPUState saved = *cpu;
    aot_forward_llvm_module_print(cpu, mod, &os, nullptr, 0, 0);
    *cpu = saved;
    if (os.out_buf_cur > os.out_buf_start) {
        out.append(os.out_buf_start, static_cast<size_t>(os.out_buf_cur - os.out_buf_start));
    }
    return out;
}

std::string dump_guest_function(AOTCPUState* cpu, const void* fn) {
    std::string out;
    GuestRawOStream os{};
    os.vtable = &g_guest_os_vtable[2];
    os.buffer_mode = 0;
    os.dest = &out;
    AOTCPUState saved = *cpu;
    aot_forward_llvm_function_print(cpu, fn, &os, nullptr, 0, 0);
    *cpu = saved;
    if (os.out_buf_cur > os.out_buf_start) {
        out.append(os.out_buf_start, static_cast<size_t>(os.out_buf_cur - os.out_buf_start));
    }
    return out;
}

std::string dump_guest_machine_function(AOTCPUState* cpu, const void* mf) {
    std::string out;
    GuestRawOStream os{};
    os.vtable = &g_guest_os_vtable[2];
    os.buffer_mode = 0;
    os.dest = &out;
    AOTCPUState saved = *cpu;
    aot_forward_llvm_machine_function_print(cpu, mf, &os, nullptr);
    *cpu = saved;
    if (os.out_buf_cur > os.out_buf_start) {
        out.append(os.out_buf_start, static_cast<size_t>(os.out_buf_cur - os.out_buf_start));
    }
    return out;
}

void summarize_llvm_ir(const std::string& ir, int& out_bbs, int& out_insts, std::string& out_hist) {
    out_bbs = 0;
    out_insts = 0;
    std::map<std::string, int> counts;
    std::istringstream iss(ir);
    std::string line;
    bool in_fn = false;
    while (std::getline(iss, line)) {
        if (line.rfind("define ", 0) == 0) {
            in_fn = true;
            out_bbs++;
            continue;
        }
        if (!in_fn) continue;
        if (line == "}") { in_fn = false; continue; }
        if (!line.empty() && line[0] != ' ' && line.back() == ':') {
            out_bbs++;
            continue;
        }
        if (line.size() > 2 && line[0] == ' ' && line[1] == ' ') {
            std::string trimmed = line.substr(2);
            if (trimmed.empty() || trimmed[0] == ';') continue;
            out_insts++;
            size_t eq = trimmed.find(" = ");
            std::string rhs = (eq != std::string::npos) ? trimmed.substr(eq + 3) : trimmed;
            std::istringstream rss(rhs);
            std::string op;
            rss >> op;
            if (op == "tail") rss >> op;
            if (op == "call") {
                size_t at = rhs.find('@');
                if (at != std::string::npos) {
                    size_t paren = rhs.find('(', at);
                    if (paren != std::string::npos) op = rhs.substr(at, paren - at);
                }
            }
            counts[op]++;
        }
    }
    std::vector<std::pair<int, std::string>> sorted;
    for (const auto& kv : counts) sorted.push_back({-kv.second, kv.first});
    std::sort(sorted.begin(), sorted.end());
    std::ostringstream hss;
    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 8); ++i) {
        if (i > 0) hss << ",";
        hss << sorted[i].second << ":" << -sorted[i].first;
    }
    out_hist = hss.str();
}

void summarize_mir(const std::string& mir, int& out_mbbs, int& out_mis, std::string& out_hist) {
    out_mbbs = 0;
    out_mis = 0;
    std::map<std::string, int> counts;
    std::istringstream iss(mir);
    std::string line;
    while (std::getline(iss, line)) {
        if (line.rfind("bb.", 0) == 0 && line.find(':') != std::string::npos) {
            out_mbbs++;
            continue;
        }
        if (line.size() > 2 && (line[0] == ' ' || line[0] == '\t')) {
            size_t p = line.find_first_not_of(" \t");
            if (p == std::string::npos) continue;
            std::string trimmed = line.substr(p);
            if (trimmed.rfind("successors:", 0) == 0 || trimmed.rfind("liveins:", 0) == 0) continue;
            out_mis++;
            size_t eq = trimmed.find(" = ");
            std::string rhs = (eq != std::string::npos) ? trimmed.substr(eq + 3) : trimmed;
            std::istringstream rss(rhs);
            std::string op;
            rss >> op;
            while (op == "frame-setup" || op == "nsw" || op == "nuw" || op == "nnan" || op == "contract") {
                if (!(rss >> op)) break;
            }
            counts[op]++;
        }
    }
    std::vector<std::pair<int, std::string>> sorted;
    for (const auto& kv : counts) sorted.push_back({-kv.second, kv.first});
    std::sort(sorted.begin(), sorted.end());
    std::ostringstream hss;
    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 8); ++i) {
        if (i > 0) hss << ",";
        hss << sorted[i].second << ":" << -sorted[i].first;
    }
    out_hist = hss.str();
}

bool is_plausible_guest_ptr(const void* p) {
    uintptr_t v = reinterpret_cast<uintptr_t>(p);
    if (v < 0x10000000ULL || (v & 0x7ULL) != 0) return false;
    // Fast O(1) mapped guest-arena bounds check (zero kernel syscalls).
    if (guest_heap_owns(static_cast<uint64_t>(v))) return true;
    constexpr uintptr_t kDrvBase = static_cast<uintptr_t>(mali_bionic::mem::kGuestDriverBase);
    constexpr uintptr_t kLibcppBase = static_cast<uintptr_t>(mali_bionic::mem::kGuestLibcppBase);
    constexpr uintptr_t kStackBase = static_cast<uintptr_t>(mali_bionic::mem::kGuestStackBase);
    if (v >= kDrvBase && v < kDrvBase + 0x08000000ULL) return true;
    if (v >= kLibcppBase && v < kLibcppBase + 0x01000000ULL) return true;
    if (v >= kStackBase && v < kStackBase + 0x04000000ULL) return true;
    return false;
}

void inspect_lir_function(const void* lir_func, int& out_bbs, int& out_nodes, std::map<uint32_t, int>& op_counts) {
    if (!is_plausible_guest_ptr(lir_func)) return;
    const void* bb = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(lir_func) + 0x38);
    int guard_bb = 0;
    while (is_plausible_guest_ptr(bb) && guard_bb++ < 10000) {
        out_bbs++;
        const void* node = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(bb) + 0x40);
        int guard_node = 0;
        while (is_plausible_guest_ptr(node) && guard_node++ < 10000) {
            out_nodes++;
            uint32_t op = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(node) + 0x48);
            op_counts[op]++;
            node = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(node) + 0x60);
        }
        bb = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(bb) + 0x18);
    }
}

const char* lir_opcode_name(uint32_t op) {
    switch (op) {
        case 0:   return "IADD";
        case 1:   return "FADD";
        case 2:   return "ISUB";
        case 3:   return "FSUB";
        case 12:  return "IMUL";
        case 13:  return "FMUL";
        case 31:  return "BITCAST";
        case 50:  return "ZEXT";
        case 51:  return "SYMBOL";
        case 54:  return "CONST";
        case 63:  return "EXTRACT";
        case 124: return "AND";
        case 170: return "SHL";
        case 220: return "LD_BUF_BASE";
        case 222: return "LD_BUF";
        case 22:  return "FCMP";
        case 25:  return "ICMP";
        case 28:  return "DISCARD";
        case 43:  return "TRUNC";
        case 59:  return "PHI";
        case 60:  return "UNDEF";
        case 65:  return "EXTRACT_0";
        case 69:  return "ATEST";
        case 70:  return "BLEND";
        case 78:  return "LD_COVERAGE";
        case 211: return "LD_VAR";
        case 231: return "ST_BUF";
        case 250: return "LD_GLOBAL_ID";
        case 251: return "LD_BLEND_DESC";
        default:  return nullptr;
    }
}

std::string format_lir_type(uint8_t base_ty, uint8_t log2_bytes, uint8_t comps, uint8_t addrspace) {
    std::ostringstream ss;
    if (addrspace != 0) ss << "p" << (unsigned)addrspace << ".";
    if (comps > 1) ss << "v" << (unsigned)comps;
    const char* prefix = "t";
    if (base_ty == 2) prefix = "i";
    else if (base_ty == 3) prefix = "ptr";
    else if (base_ty == 4) prefix = "f";
    else if (base_ty == 1) prefix = "b";
    unsigned bits = (log2_bytes <= 6) ? (8u << log2_bytes) : 0u;
    if (base_ty == 3) ss << "ptr" << bits;
    else ss << prefix << bits;
    return ss.str();
}

void dump_lir_function_full(FILE* out, const void* lir_func, bool raw_hex) {
    if (!out || !is_plausible_guest_ptr(lir_func)) return;
    const void* first_bb = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(lir_func) + 0x38);
    std::map<const void*, int> bb_ids;
    std::map<const void*, int> node_ids;
    {
        const void* scan_bb = first_bb;
        int bidx = 0, nid = 0;
        while (is_plausible_guest_ptr(scan_bb) && bidx < 10000) {
            bb_ids[scan_bb] = bidx++;
            const void* n = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(scan_bb) + 0x40);
            int gn = 0;
            while (is_plausible_guest_ptr(n) && gn++ < 10000) {
                node_ids[n] = nid++;
                n = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(n) + 0x60);
            }
            scan_bb = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(scan_bb) + 0x18);
        }
    }
    const void* bb = first_bb;
    int bb_idx = 0;
    while (is_plausible_guest_ptr(bb) && bb_idx < 10000) {
        const auto* bbytes = static_cast<const uint8_t*>(bb);
        uint32_t raw_bb_id = *reinterpret_cast<const uint32_t*>(bbytes + 0x00);
        // Walk BB outgoing edges at +0x28 (same LIR_Edge layout: +0x08=src_bb, +0x10=dst_bb, +0x20=next_out_edge or +0x18)
        std::vector<int> succs;
        const void* edge = *reinterpret_cast<const void* const*>(bbytes + 0x28);
        int eguard = 0;
        while (is_plausible_guest_ptr(edge) && eguard++ < 64) {
            const auto* eb = static_cast<const uint8_t*>(edge);
            const void* dst = *reinterpret_cast<const void* const*>(eb + 0x10);
            auto it = bb_ids.find(dst);
            if (it != bb_ids.end()) succs.push_back(it->second);
            edge = *reinterpret_cast<const void* const*>(eb + 0x20);
        }
        std::fprintf(out, "  bb.%d (id=%u", bb_idx, raw_bb_id);
        if (!succs.empty()) {
            std::fprintf(out, ", succs=[");
            for (size_t i = 0; i < succs.size(); ++i) {
                if (i > 0) std::fprintf(out, ", ");
                std::fprintf(out, "bb.%d", succs[i]);
            }
            std::fprintf(out, "]");
        }
        std::fprintf(out, "):\n");

        const void* node = *reinterpret_cast<const void* const*>(bbytes + 0x40);
        int n_idx = 0;
        while (is_plausible_guest_ptr(node) && n_idx < 10000) {
            const auto* nb = static_cast<const uint8_t*>(node);
            uint32_t op48 = *reinterpret_cast<const uint32_t*>(nb + 0x48);
            uint8_t base_ty = nb[0x44];
            uint8_t log2_b  = nb[0x45];
            uint8_t comps   = nb[0x46];
            uint8_t aspace  = nb[0x47];
            uint32_t st80   = *reinterpret_cast<const uint32_t*>(nb + 0x80);
            const void* in_edge = *reinterpret_cast<const void* const*>(nb + 0x20);
            const void* extra   = *reinterpret_cast<const void* const*>(nb + 0x90);

            std::vector<std::string> ops;
            int oguard = 0;
            while (is_plausible_guest_ptr(in_edge) && oguard++ < 64) {
                const auto* eb = static_cast<const uint8_t*>(in_edge);
                const void* src_n = *reinterpret_cast<const void* const*>(eb + 0x08);
                auto it = node_ids.find(src_n);
                if (it != node_ids.end()) {
                    ops.push_back("%" + std::to_string(it->second));
                } else {
                    char buf[32];
                    std::snprintf(buf, sizeof(buf), "%p", src_n);
                    ops.push_back(buf);
                }
                in_edge = *reinterpret_cast<const void* const*>(eb + 0x18);
            }
            std::reverse(ops.begin(), ops.end());

            const char* opname = lir_opcode_name(op48);
            std::string ty = format_lir_type(base_ty, log2_b, comps, aspace);
            if (opname) {
                std::fprintf(out, "    %%%d = %s.%s", node_ids[node], opname, ty.c_str());
            } else {
                std::fprintf(out, "    %%%d = op_%u.%s", node_ids[node], op48, ty.c_str());
            }
            if (!ops.empty()) {
                std::fprintf(out, " ");
                for (size_t i = 0; i < ops.size(); ++i) {
                    if (i > 0) std::fprintf(out, ", ");
                    std::fprintf(out, "%s", ops[i].c_str());
                }
            }
            if (op48 == 54 && is_plausible_guest_ptr(extra)) {
                uint64_t val = *reinterpret_cast<const uint64_t*>(extra);
                if (base_ty == 4 && log2_b == 2) {
                    float fv = 0.0f;
                    uint32_t u32 = static_cast<uint32_t>(val);
                    std::memcpy(&fv, &u32, sizeof(fv));
                    std::fprintf(out, " %g (0x%x)", static_cast<double>(fv), u32);
                } else {
                    std::fprintf(out, " %llu (0x%llx)",
                                 static_cast<unsigned long long>(val),
                                 static_cast<unsigned long long>(val));
                }
            }
            if (st80 != 3) std::fprintf(out, " [st=%u]", st80);
            std::fprintf(out, "\n");
            if (raw_hex && n_idx < 3 && bb_idx == 0) {
                std::fprintf(out, "      [extra=%p]\n", extra);
            }
            node = *reinterpret_cast<const void* const*>(nb + 0x60);
            n_idx++;
        }
        bb = *reinterpret_cast<const void* const*>(bbytes + 0x18);
        bb_idx++;
    }
}


static void collect_lir_functions_from_program(const void* prog, std::vector<const void*>& out_funcs) {
    if (!is_plausible_guest_ptr(prog)) return;
    // cmpbe_program+0x2a8 points directly to the first intrusive list node:
    //   node+0x00 = next node (nullptr at tail)
    //   node+0x08 = cmpbe_function* fobj  ->  *(fobj+0xc8) = r12  ->  *r12 = lir_func
    const void* node = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(prog) + 0x2a8);
    int fguard = 0;
    while (is_plausible_guest_ptr(node) && fguard++ < 256) {
        const void* fobj = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(node) + 0x08);
        if (is_plausible_guest_ptr(fobj)) {
            const void* r12 = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(fobj) + 0xc8);
            if (is_plausible_guest_ptr(r12)) {
                const void* lir_func = *reinterpret_cast<const void* const*>(r12);
                if (is_plausible_guest_ptr(lir_func)) {
                    out_funcs.push_back(lir_func);
                }
            }
        }
        const void* next = *reinterpret_cast<const void* const*>(node);
        if (next == node) break;
        node = next;
    }
}
static void collect_lir_functions(const PassHookSlot& slot, const void* ctx,
                                  std::vector<const void*>& out_funcs) {
    out_funcs.clear();
    if (!is_plausible_guest_ptr(ctx)) return;
    if (slot.lir_kind == 2u) {
        out_funcs.push_back(ctx);
        return;
    }
    if (slot.lir_kind == 1u) {
        const void* p28 = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(ctx) + 0x28);
        if (is_plausible_guest_ptr(p28)) {
            const void* r12 = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(p28) + 0xc8);
            if (is_plausible_guest_ptr(r12)) {
                const void* lir_func = *reinterpret_cast<const void* const*>(r12);
                if (is_plausible_guest_ptr(lir_func)) {
                    out_funcs.push_back(lir_func);
                    return;
                }
            }
        }
    }
    // Module/program pass (kind==0) or function pass whose ctx->func wasn't populated:
    // walk cmpbe_program* at *(ctx + 0x20) -> list head at +0x2a8.
    const void* p20 = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(ctx) + 0x20);
    collect_lir_functions_from_program(p20, out_funcs);
}

void sample_lir_counts_fast(const PassHookSlot& slot, const void* ctx,
                                   uint32_t& out_bbs, uint32_t& out_nodes) {
    out_bbs = 0;
    out_nodes = 0;
    std::vector<const void*> funcs;
    collect_lir_functions(slot, ctx, funcs);
    int bbs = 0, nodes = 0;
    std::map<uint32_t, int> ops;
    for (const void* lir_func : funcs) {
        inspect_lir_function(lir_func, bbs, nodes, ops);
    }
    out_bbs = static_cast<uint32_t>(bbs);
    out_nodes = static_cast<uint32_t>(nodes);
}

void emit_lir_stats(const PassHookState& st, const PassHookSlot& slot, const void* ctx) {
    const std::string& mode = st.cfg.emit_mode;
    const bool force_stop = pass_matches_stop(st.cfg, slot.name);
    if (!force_stop && mode != "lir" && mode != "lir-full" && mode != "bisect" && mode != "all") return;
    if (!force_stop && !st.cfg.filter_pass.empty() && st.cfg.filter_pass != slot.name && st.cfg.filter_pass != "lir") return;

    std::vector<const void*> funcs;
    collect_lir_functions(slot, ctx, funcs);
    int bbs = 0;
    int nodes = 0;
    std::map<uint32_t, int> op_counts;
    for (const void* lir_func : funcs) {
        inspect_lir_function(lir_func, bbs, nodes, op_counts);
    }
    std::vector<std::pair<int, uint32_t>> sorted;
    for (const auto& kv : op_counts) sorted.push_back({-kv.second, kv.first});
    std::sort(sorted.begin(), sorted.end());
    std::ostringstream hss;
    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 8); ++i) {
        if (i > 0) hss << ",";
        hss << "op" << sorted[i].second << ":" << -sorted[i].first;
    }
    FILE* out = st.cfg.out_stream ? st.cfg.out_stream : stdout;
    if (mode == "bisect") {
        std::fprintf(out, "[BISECT:LIR] step=%02d pass=%s bbs=%d insts=%d hist=%s\n",
                     st.lir_step, slot.name, bbs, nodes, hss.str().c_str());
    } else {
        std::fprintf(out, "=== [CMPBE LIR PASS #%02d: %s] BBs=%d LIRNodes=%d TopOpcodes={%s} ===\n",
                     st.lir_step, slot.name, bbs, nodes, hss.str().c_str());
        const auto lir_cfg = mali_bionic::RuntimeConfig::cached();
        const bool dump_raw = lir_cfg.lir_dump_raw;
        const bool dump_full = (mode == "lir-full") || dump_raw || lir_cfg.lir_dump_full;
        if (dump_full && bbs > 0) {
            for (size_t fi = 0; fi < funcs.size(); ++fi) {
                if (funcs.size() > 1) {
                    std::fprintf(out, "  -- [cmpbe_program function %zu/%zu] --\n", fi + 1, funcs.size());
                }
                dump_lir_function_full(out, funcs[fi], dump_raw);
            }
        }
    }
    std::fflush(out);
}


void write_json_str(std::ostringstream& os, const std::string& s) {
    os << '"';
    for (char c : s) {
        switch (c) {
            case '"':  os << "\\\""; break;
            case '\\': os << "\\\\"; break;
            case '\n': os << "\\n";  break;
            case '\r': os << "\\r";  break;
            case '\t': os << "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                    os << buf;
                } else {
                    os << c;
                }
                break;
        }
    }
    os << '"';
}


std::string build_equiv_bundle_json(const std::string& spv_path,
                                    const std::string& stage,
                                    uint32_t gpu_id,
                                    const cmpbe_chunk_MBS2* mbs2) {
    std::ostringstream os;
    os << "{\n";
    os << "  \"format\": \"valhall2vulkan_equiv_bundle_v1\",\n";
    os << "  \"oracle\": \"ddk_google_r54p3_compiler\",\n";
    os << "  \"shader_path\": "; write_json_str(os, spv_path); os << ",\n";
    os << "  \"stage\": "; write_json_str(os, stage); os << ",\n";
    os << "  \"gpu_id\": \"0x" << std::hex << gpu_id << std::dec << "\",\n";

    const cmpbe_chunk_CMMN* cmmn = nullptr;
    if (mbs2) {
        if (mbs2->cfra) cmmn = &mbs2->cfra->cmmn;
        else if (mbs2->cver) cmmn = &mbs2->cver->cmmn;
        else if (mbs2->ccom) cmmn = &mbs2->ccom->cmmn;
        else if (mbs2->ctsc) cmmn = &mbs2->ctsc->cmmn;
        else if (mbs2->ctse) cmmn = &mbs2->ctse->cmmn;
        else if (mbs2->cgeo) cmmn = &mbs2->cgeo->cmmn;
    }

    os << "  \"mbs2_context\": {\n";
    if (cmmn) {
        os << "    \"nof_ebin\": " << cmmn->nof_ebin << ",\n";
#if CMPBE_CHUNKS_VERSION >= 38
        os << "    \"nof_fcst\": " << cmmn->nof_fcst << ",\n";
#else
        os << "    \"nof_fcst\": 0,\n";
#endif
        os << "    \"nof_suni\": " << cmmn->suni.count << ",\n";
        os << "    \"nof_s3bo\": " << cmmn->s3bo.count << ",\n";
        os << "    \"nof_simg\": " << cmmn->simg.count << ",\n";
        os << "    \"nof_sinp\": " << cmmn->sinp.count << ",\n";
        os << "    \"nof_sout\": " << cmmn->sout.count << ",\n";
        os << "    \"ebins\": [\n";
        for (uint32_t ei = 0; ei < cmmn->nof_ebin; ++ei) {
            const auto& ob = cmmn->ebin[ei].bytecode;
            if (ei > 0) os << ",\n";
            os << "      {\n";
            os << "        \"index\": " << ei << ",\n";
            os << "        \"size_bytes\": " << ob.size << ",\n";
            os << "        \"instruction_count\": " << (ob.size / 8) << ",\n";
            os << "        \"words_hex\": [";
            if (ob.byte_code && ob.size >= 8) {
                const auto* w64 = reinterpret_cast<const uint64_t*>(ob.byte_code);
                size_t n = ob.size / 8;
                for (size_t k = 0; k < n; ++k) {
                    if (k > 0) os << ", ";
                    char hbuf[24];
                    std::snprintf(hbuf, sizeof(hbuf), "\"0x%016llx\"", static_cast<unsigned long long>(w64[k]));
                    os << hbuf;
                }
            }
            os << "],\n";
            // Capture disassembled text via open_memstream
            char* dis_buf = nullptr;
            size_t dis_sz = 0;
            if (ob.byte_code && ob.size >= 8) {
                FILE* mf = ::open_memstream(&dis_buf, &dis_sz);
                if (mf) {
#ifdef MALI_BIFROST_ORACLE
                    bifrost_disassemble_shader(mf, static_cast<const uint8_t*>(ob.byte_code), ob.size, cmmn, (cmmn && cmmn->nof_ebin > 0) ? &cmmn->ebin[0] : nullptr);
#else
                    disassemble_valhall(mf, ob.byte_code, ob.size, false, cmmn);
#endif
                    std::fclose(mf);
                }
            }
            os << "        \"disassembly\": ";
            write_json_str(os, dis_buf ? std::string(dis_buf, dis_sz) : std::string());
            std::free(dis_buf);
            os << "\n      }";
        }
        os << "\n    ]\n";
    } else {
        os << "    \"ebins\": []\n";
    }
    os << "  }\n";
    os << "}\n";
    return os.str();
}


} // namespace mali_bionic::r54p3
