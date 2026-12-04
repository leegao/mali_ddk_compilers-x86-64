#include "runtime_config.hpp"
#ifndef CMPBE_CHUNKS_VERSION
#define CMPBE_CHUNKS_VERSION 54
#endif
#include "r54p3_pass_hooks.hpp"
#include "ddk_profile.hpp"
#include "trace/trace_recorder.hpp"
#include "mali_icd_internal.hpp"
#include "cmpbe_chunks.h"
#include "generated/mali_aot_forwarders_autogen.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>
#include <sys/mman.h>
#include <unistd.h>

#ifdef MALI_BIFROST_ORACLE
#include "bifrost_disasm.h"
#else
extern "C" {
void disassemble_valhall(FILE* fp, const void* code, size_t size, bool verbose, const cmpbe_chunk_CMMN* ctx);
}
#endif

namespace mali_bionic::r54p3 {

namespace {

constexpr uint64_t kSynthHookBase   = 0x7FFE0000ULL;
constexpr uint64_t kSynthStreamBase = 0x7FFE1000ULL;
constexpr uint64_t kSynthHookStride = 8ULL;

constexpr uint64_t kStreamNopVA       = kSynthStreamBase + 0x00ULL;
constexpr uint64_t kStreamWriteImplVA = kSynthStreamBase + 0x08ULL;
constexpr uint64_t kStreamCurPosVA    = kSynthStreamBase + 0x10ULL;
constexpr uint64_t kStreamPrefBufVA   = kSynthStreamBase + 0x18ULL;

// Guest-compatible llvm::raw_ostream layout matching AArch64 libGLES_mali.so (LLVM 15).
struct GuestRawOStream {
    const uint64_t* vtable;   // +0x00
    uint32_t pad0;            // +0x08
    uint32_t pad1;            // +0x0c
    char* out_buf_start;      // +0x10
    char* out_buf_end;        // +0x18
    char* out_buf_cur;        // +0x20
    uint64_t color_enabled;   // +0x28
    void* tied_stream;        // +0x30
    uint32_t buffer_mode;     // +0x38 (0 = Unbuffered)
    uint32_t pad2;            // +0x3c
    std::string* dest;        // +0x40
};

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

enum class HookKind : uint8_t {
    LirPass = 0,
    DummyModulePass = 1,
    NewPmModulePass = 2,
    NewPmFuncPass = 3,
    MachineFuncPass = 4,
    LegacyPass = 5,
};

struct PassHookSlot {
    const char* name;
    HookKind kind;
    uint64_t patch_rva;   // Offset in libGLES_mali.so where the 8-byte guest fn ptr lives
    uint32_t lir_kind;    // For LirPass: 0 = module, 1 = function
    uint64_t orig_va;     // Saved original guest VA before patching
    bool patched;
};

struct PassHookState {
    PassHookConfig cfg;
    bool active = false;
    bool stopped_early = false;
    sigjmp_buf* stop_jmp = nullptr;
    int lir_step = 0;
    int npm_step = 0;
    int mir_step = 0;
    std::vector<PassHookSlot> slots;
};

PassHookState& hook_state() {
    static PassHookState s;
    return s;
}

void init_default_slots(std::vector<PassHookSlot>& out) {
    out.clear();
    const auto& prof = mali_bionic::oracle::get_ddk_profile();
    if (prof.pass_hooks && prof.pass_hooks_count > 0) {
        for (size_t i = 0; i < prof.pass_hooks_count; ++i) {
            const auto& sp = prof.pass_hooks[i];
            out.push_back({sp.name, static_cast<HookKind>(sp.kind), sp.patch_rva, sp.lir_kind, 0, false});
        }
        return;
    }

    // 40 CMPBE LIR pass descriptors (fn pointer at desc_rva + 16)
    struct LirSpec { const char* name; uint64_t desc_rva; uint32_t kind; };
    static const LirSpec kLirSpecs[] = {
        {"alloca2const",                        0x02ffdbb0ULL, 1u},
        {"conditional_select",                  0x02ffdbd0ULL, 1u},
        {"constant_fold_blocks",                0x02ffdbf0ULL, 1u},
        {"cse_nodes",                           0x02ffdc10ULL, 1u},
        {"forward_tls_const",                   0x02ffdc30ULL, 1u},
        {"geometry_static_vertex_count",        0x02ffdc50ULL, 0u},
        {"inline_functions",                    0x02ffdc70ULL, 0u},
        {"legalize_cfg",                        0x02ffdc90ULL, 1u},
        {"loop_unroll",                         0x02ffdcb0ULL, 1u},
        {"mem2reg",                             0x02ffdcd0ULL, 1u},
        {"mix_fast_path",                       0x02ffdcf0ULL, 1u},
        {"narrow_tl_wl",                        0x02ffdd10ULL, 1u},
        {"cmpbep_noperspective_interpolation",  0x02ffe660ULL, 1u},
        {"no_index_buffer_variant",             0x02ffdd30ULL, 1u},
        {"optimize_basic_block_joins",          0x02ffdd70ULL, 1u},
        {"optimize_basic_block_sequences",      0x02ffdd50ULL, 1u},
        {"optimize_memcpy",                     0x02ffdd90ULL, 0u},
        {"optimize_precision",                  0x02ffddb0ULL, 1u},
        {"pre_expand_optimize",                 0x02ffddd0ULL, 1u},
        {"program_metadata_pass",               0x02ffddf0ULL, 0u},
        {"range_analysis",                      0x02ffde10ULL, 1u},
        {"reassociate_nodes",                   0x02ffde30ULL, 1u},
        {"remove_dead_code",                    0x02ffde50ULL, 1u},
        {"remove_per_vertex_passthroughs",      0x02ffde70ULL, 1u},
        {"remove_redundant_st_tile",            0x02ffde90ULL, 1u},
        {"remove_undefs",                       0x02ffdeb0ULL, 1u},
        {"rewrite_sampler_transform_variant",   0x02ffded0ULL, 1u},
        {"shrink_phis",                         0x02ffdf10ULL, 1u},
        {"simplify_nodes",                      0x02ffdf30ULL, 1u},
        {"split_blocks",                        0x02ffdf50ULL, 1u},
        {"tls2alloca",                          0x02ffdf70ULL, 0u},
        {"transform_for_multiview",             0x02ffdf90ULL, 1u},
        {"split_vector_combine",                0x02ffdfb0ULL, 1u},
        {"varying_precision",                   0x02ffdfd0ULL, 1u},
        {"vectorizer",                          0x02ffdff0ULL, 1u},
        {"workgroup2alloca",                    0x02ffe010ULL, 1u},
        {"spirv_addr_alloc",                    0x02ffe680ULL, 0u},
        {"spirv_per_stage_caching",             0x02ffe6a0ULL, 0u},
        {"coalesce_fifo_attributes",            0x02fff288ULL, 1u},
        {"normalize_before_llvm",               0x02feed08ULL, 1u},
    };
    for (const auto& s : kLirSpecs) {
        out.push_back({s.name, HookKind::LirPass, s.desc_rva + 16ULL, s.kind, 0, false});
    }

    // DummyModulePass::runOnModule (lir2llvm entry + post-NewPM exit)
    out.push_back({"DummyModulePass", HookKind::DummyModulePass, 0x02f72f10ULL, 0, 0, false});

    // NewPM PassModel::run vtable slots
    struct NpmSpec { const char* name; uint64_t slot_rva; bool is_module; };
    static const NpmSpec kNpmSpecs[] = {
        {"ValhallOptimizeFunctionCall",      0x02f73010ULL, true},
        {"MaliIDVSVariants",                 0x02f73610ULL, true},
        {"MaliCodeGenPrepare",               0x02f74030ULL, true},
        {"MaliPilotShader",                  0x02f73590ULL, true},
        {"ValhallOptimizeFunctionCallArgs",  0x02f735d0ULL, true},
        {"MaliIndexAllocation",              0x02f73690ULL, true},
        {"mali-sink-eos-intrinsics",         0x02f736d0ULL, true},
        {"mali-expand-lib-calls",            0x02f73710ULL, true},
        {"MaliUniformAllocation",            0x02f737d0ULL, true},
        {"MaliTexGatherOptimize",            0x02f73290ULL, false},
        {"MaliOptimizeNode",                 0x02f732d0ULL, false},
        {"MaliScalarizer",                   0x02f73190ULL, false},
        {"mali-simplifycfg",                 0x02f73110ULL, false},
        {"mali-latesimplifycfg",             0x02f738d0ULL, false},
        {"MaliIC",                           0x02f73090ULL, false},
        {"mali-loop-schedule",               0x02f733d0ULL, false},
        {"MaliOptimizeDiscard",              0x02f73350ULL, false},
        {"MaliDeadVectorElementRemoval",     0x02f73650ULL, false},
        {"MaliLoadStoreVectorizer",          0x02f73810ULL, false},
        {"ValhallTexLowering",               0x02f741b0ULL, false},
        {"MaliSplitSelects",                 0x02f73950ULL, false},
        {"ValhallPreISel",                   0x02f74330ULL, false},
        {"DCEPass",                          0x02f77cb8ULL, false},
        {"GVNPass",                          0x02f7b8c0ULL, false},
        {"SLPVectorizerPass",                0x02f7c480ULL, false},
        {"LoopUnrollPass",                   0x02f7c380ULL, false},
        {"EarlyCSEPass",                     0x02f7afc0ULL, false},
        {"ADCEPass",                         0x02f7b540ULL, false},
    };
    for (const auto& s : kNpmSpecs) {
        out.push_back({s.name, s.is_module ? HookKind::NewPmModulePass : HookKind::NewPmFuncPass,
                       s.slot_rva, 0, 0, false});
    }

    // Valhall MachineFunctionPass::runOnMachineFunction vtable slots
    struct MfSpec { const char* name; uint64_t slot_rva; };
    static const MfSpec kMfSpecs[] = {
        {"ValhallDAGToDAGISel",              0x02f74660ULL},
        {"ValhallTexCombine",                0x02f74f10ULL},
        {"ValhallMachineOptimizeNode",       0x02f71830ULL},
        {"ValhallAllocateFAU",               0x02f6f8a8ULL},
        {"ValhallConstCSE",                  0x02f6fce0ULL},
        {"ValhallOptimizeRegSequence",       0x02f718f8ULL},
        {"ValhallPropagateOutputModifiers",  0x02f703e8ULL},
        {"ValhallPropagateInputModifiers",   0x02f70320ULL},
        {"ValhallPeepholeOptimizer",         0x02f719c0ULL},
        {"ValhallSmallConstantPropagation",  0x02f72300ULL},
        {"ValhallGlobalConstProp",           0x02f70258ULL},
        {"ValhallExpandBlend",               0x02f6ff38ULL},
        {"ValhallBreakLiveRange",            0x02f6fb50ULL},
        {"ValhallCreateImmSequence",         0x02f6fe70ULL},
        {"ValhallUnspiller",                 0x02f75148ULL},
        {"ValhallSIMDStateSaveRestore",      0x02f71fe0ULL},
        {"ValhallPostRALICM",                0x02f71b50ULL},
        {"ValhallInstructionPatcher",        0x02f71460ULL},
        {"ValhallPostRAOptimizeNode",        0x02f71c18ULL},
        {"ValhallConvergence",               0x02f6fda8ULL},
        {"ValhallExpandViewportTransform",   0x02f70000ULL},
        {"ValhallFinalize",                  0x02f700c8ULL},
    };
    for (const auto& s : kMfSpecs) {
        out.push_back({s.name, HookKind::MachineFuncPass, s.slot_rva, 0, 0, false});
    }
}

void make_page_rw(void* addr, size_t len) {
    long page_size = ::sysconf(_SC_PAGESIZE);
    uintptr_t p = reinterpret_cast<uintptr_t>(addr);
    uintptr_t start = p & ~static_cast<uintptr_t>(page_size - 1);
    uintptr_t end = (p + len + static_cast<uintptr_t>(page_size) - 1) & ~static_cast<uintptr_t>(page_size - 1);
    ::mprotect(reinterpret_cast<void*>(start), end - start, PROT_READ | PROT_WRITE);
}

bool pass_is_disabled(const PassHookConfig& cfg, const char* name) {
    std::string s(name);
    if (cfg.disabled_passes.count(s)) return true;
    if (cfg.has_explicit_pass_list) {
        if (s == "DummyModulePass" || s == "ValhallDAGToDAGISel" || s == "ValhallFinalize") {
            return false;
        }
        return cfg.explicit_passes.count(s) == 0 && cfg.enabled_passes.count(s) == 0;
    }
    return false;
}

bool pass_matches_stop(const PassHookConfig& cfg, const char* name) {
    if (cfg.stop_at_pass.empty()) return false;
    return cfg.stop_at_pass == name;
}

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
    uintptr_t page = v & ~static_cast<uintptr_t>(4095ULL);
    return ::msync(reinterpret_cast<void*>(page), 4096, MS_ASYNC) == 0;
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

static mali_bionic::trace::CompilerLayer hook_kind_to_layer(HookKind k) {
    switch (k) {
        case HookKind::LirPass:         return mali_bionic::trace::CompilerLayer::CmpbeLir;
        case HookKind::DummyModulePass: return mali_bionic::trace::CompilerLayer::Lir2Llvm;
        case HookKind::NewPmModulePass:
        case HookKind::NewPmFuncPass:   return mali_bionic::trace::CompilerLayer::LlvmNewPm;
        case HookKind::MachineFuncPass: return mali_bionic::trace::CompilerLayer::ValhallMir;
    }
    return mali_bionic::trace::CompilerLayer::Unknown;
}

/* Collects all cmpbe_function* LIR function pointers reachable from a pass context.
 * - kind==1 (function pass): reads ctx->func (+0x28) -> +0xc8 -> *r12, falling back to
 *   cmpbe_program* traversal if ctx->func is null or empty.
 * - kind==0 (module/program pass): reads cmpbe_program* = *(ctx + 0x20), then walks the
 *   sentinel-headed intrusive function list at *(prog + 0x2a8) (node = *head, fobj = *(node+8),
 *   r12 = *(fobj+0xc8), lir_func = *r12). */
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

static void sample_lir_counts_fast(const PassHookSlot& slot, const void* ctx,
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
        const auto lir_cfg = mali_bionic::RuntimeConfig::fromEnvironment();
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

void trigger_stop_if_needed(PassHookState& st, const char* pass_name) {
    if (!pass_matches_stop(st.cfg, pass_name)) return;
    st.stopped_early = true;
    FILE* out = st.cfg.out_stream ? st.cfg.out_stream : stdout;
    std::fflush(out);
    if (st.stop_jmp) {
        siglongjmp(*st.stop_jmp, 1);
    }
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

} // namespace

SpirvMetadata inspect_spirv(const uint8_t* data, size_t size) {
    SpirvMetadata meta;
    if (!data || size < 20 || (size % 4) != 0) return meta;
    const auto* words = reinterpret_cast<const uint32_t*>(data);
    size_t nwords = size / 4;
    if (words[0] != 0x07230203U) return meta;

    meta.valid = true;
    meta.version = words[1];

    size_t idx = 5;
    while (idx < nwords) {
        uint32_t wc = words[idx] >> 16;
        uint32_t op = words[idx] & 0xFFFFU;
        if (wc == 0 || idx + wc > nwords) break;
        if (op == 17 && wc >= 2) {
            meta.capabilities.push_back(words[idx + 1]);
        } else if (op == 15 && wc >= 4) {
            uint32_t exec_model = words[idx + 1];
            switch (exec_model) {
                case 0: meta.stage = "vertex"; break;
                case 1: meta.stage = "tessellation_control"; break;
                case 2: meta.stage = "tessellation_evaluation"; break;
                case 3: meta.stage = "geometry"; break;
                case 4: meta.stage = "fragment"; break;
                case 5: meta.stage = "compute"; break;
                default: meta.stage = "compute"; break;
            }
            const char* name_bytes = reinterpret_cast<const char*>(&words[idx + 3]);
            size_t max_len = (wc - 3) * 4;
            size_t len = 0;
            while (len < max_len && name_bytes[len] != '\0') ++len;
            if (len > 0) meta.entry_point.assign(name_bytes, len);
        } else if (op == 22 && wc >= 3 && words[idx + 2] == 64U) {
            meta.has_float64_type = true;
        }
        idx += wc;
    }
    return meta;
}

size_t normalize_spirv_capabilities(std::vector<uint8_t>& spv_bytes) {
    if (spv_bytes.size() < 20 || (spv_bytes.size() % 4) != 0) return 0;
    const auto* words = reinterpret_cast<const uint32_t*>(spv_bytes.data());
    size_t nwords = spv_bytes.size() / 4;
    if (words[0] != 0x07230203U) return 0;

    std::vector<uint32_t> out;
    out.reserve(nwords);
    for (size_t i = 0; i < 5; ++i) out.push_back(words[i]);

    size_t changes = 0;
    if (out[1] > 0x00010500U) {
        out[1] = 0x00010500U;
        changes++;
    }

    size_t idx = 5;
    while (idx < nwords) {
        uint32_t wc = words[idx] >> 16;
        uint32_t op = words[idx] & 0xFFFFU;
        if (wc == 0 || idx + wc > nwords) {
            for (size_t j = idx; j < nwords; ++j) out.push_back(words[j]);
            break;
        }
        if (op == 10 && wc >= 2) {
            // OpExtension: strip extensions not present in r54p3 libGLES_mali.so
            std::string ext;
            for (uint32_t k = 1; k < wc; ++k) {
                uint32_t w = words[idx + k];
                for (int b = 0; b < 4; ++b) {
                    char ch = static_cast<char>((w >> (8 * b)) & 0xFF);
                    if (ch == '\0') break;
                    ext.push_back(ch);
                }
            }
            if (ext == "SPV_EXT_fragment_shader_interlock" ||
                ext == "SPV_EXT_demote_to_helper_invocation" ||
                ext == "SPV_EXT_descriptor_indexing") {
                changes++;
                idx += wc;
                continue;
            }
        } else if (op == 17 && wc == 2) {
            uint32_t cap = words[idx + 1];
            // Strip capabilities absent from r54p3's 0x40fb44 table (or requiring newer
            // desktop/Vulkan extensions), matching mali_r55p0_pass_runner.
            if (cap == 10U ||   // Float64
                cap == 32U ||   // ClipDistance
                cap == 33U ||   // CullDistance
                cap == 4423U || // StorageBuffer16BitAccess
                cap == 5301U || // ShaderNonUniform
                cap == 5302U || // RuntimeDescriptorArray
                cap == 5303U || // StorageBufferArrayNonUniformIndexing
                cap == 5378U || // FragmentShaderPixelInterlockEXT
                cap == 5379U) { // DemoteToHelperInvocation
                changes++;
                idx += wc;
                continue;
            }
        } else if (op == 268 && wc == 1) {
            // OpDemoteToHelperInvocation -> OpKill (252)
            out.push_back((1U << 16) | 252U);
            changes++;
            idx += wc;
            continue;
        }
        for (uint32_t k = 0; k < wc; ++k) out.push_back(words[idx + k]);
        idx += wc;
    }

    if (changes > 0) {
        spv_bytes.resize(out.size() * sizeof(uint32_t));
        std::memcpy(spv_bytes.data(), out.data(), spv_bytes.size());
    }
    return changes;
}

bool install_pass_hooks(const PassHookConfig& cfg, uint8_t* guest_image_base) {
    auto& st = hook_state();
    st.cfg = cfg;
    st.stopped_early = false;
    st.lir_step = 0;
    st.npm_step = 0;
    st.mir_step = 0;

    const bool need_hooks =
        cfg.enable_trace ||
        cfg.emit_mode == "lir" || cfg.emit_mode == "lir-full" || cfg.emit_mode == "ll" || cfg.emit_mode == "llvm-ir" ||
        cfg.emit_mode == "isa-ir" || cfg.emit_mode == "bisect" || cfg.emit_mode == "all" ||
        !cfg.stop_at_pass.empty() || !cfg.disabled_passes.empty() || cfg.has_explicit_pass_list;

    if (!need_hooks || !guest_image_base) {
        st.active = false;
        return false;
    }

    init_default_slots(st.slots);
    for (size_t i = 0; i < st.slots.size(); ++i) {
        auto& slot = st.slots[i];
        uint64_t* guest_slot = reinterpret_cast<uint64_t*>(guest_image_base + slot.patch_rva);
        make_page_rw(guest_slot, sizeof(uint64_t));
        if (slot.kind == HookKind::LirPass) {
            slot.lir_kind = *reinterpret_cast<const uint32_t*>(guest_image_base + slot.patch_rva + 0x18);
        }
        slot.orig_va = *guest_slot;
        *guest_slot = kSynthHookBase + static_cast<uint64_t>(i) * kSynthHookStride;
        slot.patched = true;
    }
    st.active = true;
    return true;
}

void uninstall_pass_hooks(uint8_t* guest_image_base) {
    auto& st = hook_state();
    if (!st.active || !guest_image_base) return;
    for (auto& slot : st.slots) {
        if (slot.patched && slot.orig_va != 0) {
            uint64_t* guest_slot = reinterpret_cast<uint64_t*>(guest_image_base + slot.patch_rva);
            *guest_slot = slot.orig_va;
            slot.patched = false;
        }
    }
    st.active = false;
}

std::vector<mali_bionic::trace::PassSlotMeta> get_hooked_pass_catalog() {
    std::vector<PassHookSlot> slots;
    init_default_slots(slots);
    std::vector<mali_bionic::trace::PassSlotMeta> out;
    out.reserve(slots.size());
    for (size_t i = 0; i < slots.size(); ++i) {
        mali_bionic::trace::PassSlotMeta m{};
        m.slot_id = static_cast<uint32_t>(i);
        m.name = slots[i].name;
        m.layer = hook_kind_to_layer(slots[i].kind);
        m.entry_rva = static_cast<uint32_t>(slots[i].patch_rva);
        out.push_back(m);
    }
    return out;
}

void list_hookable_passes(FILE* out) {
    std::vector<PassHookSlot> slots;
    init_default_slots(slots);
    const char* prev_layer = "";
    for (const auto& s : slots) {
        const char* layer = "LIR";
        if (s.kind == HookKind::DummyModulePass) layer = "LIR2LLVM";
        else if (s.kind == HookKind::NewPmModulePass) layer = "NewPM(Module)";
        else if (s.kind == HookKind::NewPmFuncPass) layer = "NewPM(Function)";
        else if (s.kind == HookKind::MachineFuncPass) layer = "Valhall-MIR";
        if (std::strcmp(layer, prev_layer) != 0) {
            std::fprintf(out, "\n[%s]\n", layer);
            prev_layer = layer;
        }
        std::fprintf(out, "  %s (slot_rva=0x%08llx)\n",
                     s.name, static_cast<unsigned long long>(s.patch_rva));
    }
}

void set_stop_at_jmp_buf(sigjmp_buf* env) {
    hook_state().stop_jmp = env;
}

bool was_stopped_early() {
    return hook_state().stopped_early;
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

extern "C" bool r54p3_try_dispatch_pass_hook(AOTCPUState* cpu, uint64_t target_va) {
    using namespace mali_bionic::r54p3;

    // 1. CustomRawOStream guest vtable thunks
    if (target_va >= kSynthStreamBase && target_va < kSynthStreamBase + 0x40ULL) {
        if (target_va == kStreamNopVA) {
            cpu->x[0] = 0;
            return true;
        }
        if (target_va == kStreamWriteImplVA) {
            auto* self = reinterpret_cast<GuestRawOStream*>(cpu->x[0]);
            const char* ptr = reinterpret_cast<const char*>(cpu->x[1]);
            size_t sz = static_cast<size_t>(cpu->x[2]);
            if (self && self->dest && ptr && sz > 0) {
                self->dest->append(ptr, sz);
            }
            return true;
        }
        if (target_va == kStreamCurPosVA) {
            auto* self = reinterpret_cast<GuestRawOStream*>(cpu->x[0]);
            cpu->x[0] = (self && self->dest) ? self->dest->size() : 0ULL;
            return true;
        }
        if (target_va == kStreamPrefBufVA) {
            cpu->x[0] = 65536ULL;
            return true;
        }
        return false;
    }

    // 2. Pass hooks
    auto& st = hook_state();
    if (!st.active || target_va < kSynthHookBase) return false;
    uint64_t off = target_va - kSynthHookBase;
    if ((off % kSynthHookStride) != 0) return false;
    size_t idx = static_cast<size_t>(off / kSynthHookStride);
    if (idx >= st.slots.size()) return false;

    const PassHookSlot& slot = st.slots[idx];
    FILE* out = st.cfg.out_stream ? st.cfg.out_stream : stdout;
    const std::string& mode = st.cfg.emit_mode;
    const bool want_ll = (mode == "all" || mode == "ll" || mode == "llvm-ir" || mode == "bisect");
    const bool want_mir = (mode == "all" || mode == "isa-ir" || mode == "bisect");

    const bool tracing = mali_bionic::trace::TraceRecorder::instance().is_active();

    if (slot.kind == HookKind::LirPass) {
        const void* ctx = reinterpret_cast<const void*>(cpu->x[0]);
        if (pass_is_disabled(st.cfg, slot.name)) {
            if (tracing) {
                mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::CmpbeLir, 0, 0, true);
                mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::CmpbeLir, 0, 0, true, false);
            }
            cpu->x[0] = 0;
            return true;
        }
        uint32_t bbs_before = 0, nodes_before = 0;
        if (tracing) {
            sample_lir_counts_fast(slot, ctx, bbs_before, nodes_before);
            mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::CmpbeLir, bbs_before, nodes_before, false);
        }
        aot_indirect_dispatch(cpu, slot.orig_va);
        ++st.lir_step;
        emit_lir_stats(st, slot, ctx);
        const bool will_stop = pass_matches_stop(st.cfg, slot.name);
        if (tracing) {
            uint32_t bbs_after = 0, nodes_after = 0;
            sample_lir_counts_fast(slot, ctx, bbs_after, nodes_after);
            mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::CmpbeLir,
                bbs_after, nodes_after, false, will_stop);
        }
        trigger_stop_if_needed(st, slot.name);
        return true;
    }

    if (slot.kind == HookKind::DummyModulePass) {
        const void* mod = reinterpret_cast<const void*>(cpu->x[1]);
        const bool stop_lir2llvm = pass_matches_stop(st.cfg, "lir2llvm");
        uint32_t dummy_bbs_in = 0, dummy_insts_in = 0;
        if (want_ll || mode == "lir" || stop_lir2llvm) {
            std::string ir = dump_guest_module(cpu, mod);
            if (mode == "bisect") {
                int bbs = 0, insts = 0;
                std::string hist;
                summarize_llvm_ir(ir, bbs, insts, hist);
                std::fprintf(out, "[BISECT:LIR2LLVM] step=00 pass=lir2llvm bbs=%d insts=%d hist=%s\n",
                             bbs, insts, hist.c_str());
                std::fflush(out);
            } else if (stop_lir2llvm || st.cfg.filter_pass.empty() ||
                       st.cfg.filter_pass == "lir2llvm" || st.cfg.filter_pass == "DummyModulePass") {
                std::fprintf(out, "=== [STAGE: lir2llvm / DummyModulePass Entry] LLVM Module IR (%zu bytes) ===\n%s\n",
                             ir.size(), ir.c_str());
                std::fflush(out);
            }
            if (stop_lir2llvm) {
                trigger_stop_if_needed(st, "lir2llvm");
            }
        }
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::Lir2Llvm,
                dummy_bbs_in, dummy_insts_in, false);
        }
        aot_indirect_dispatch(cpu, slot.orig_va);
        const bool stop_dummy = pass_matches_stop(st.cfg, "DummyModulePass");
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::Lir2Llvm,
                0, 0, false, stop_dummy);
        }
        if (want_ll || stop_dummy) {
            std::string ir = dump_guest_module(cpu, mod);
            if (mode == "bisect") {
                int bbs = 0, insts = 0;
                std::string hist;
                summarize_llvm_ir(ir, bbs, insts, hist);
                std::fprintf(out, "[BISECT:NEWPM_EXIT] step=%02d pass=DummyModulePassExit bbs=%d insts=%d hist=%s\n",
                             st.npm_step + 1, bbs, insts, hist.c_str());
                std::fflush(out);
            } else if (stop_dummy || st.cfg.filter_pass.empty() || st.cfg.filter_pass == "DummyModulePass") {
                std::fprintf(out, "=== [STAGE: DummyModulePass Exit (Post-NewPM)] LLVM Module IR (%zu bytes) ===\n%s\n",
                             ir.size(), ir.c_str());
                std::fflush(out);
            }
            if (stop_dummy) {
                trigger_stop_if_needed(st, "DummyModulePass");
            }
        }
        return true;
    }

    if (slot.kind == HookKind::NewPmModulePass || slot.kind == HookKind::NewPmFuncPass) {
        // AAPCS64: x8 = sret (PreservedAnalyses*), x0 = self, x1 = ir_unit, x2 = am
        uint64_t sret_ptr = cpu->x[8];
        const void* ir_unit = reinterpret_cast<const void*>(cpu->x[1]);
        if (pass_is_disabled(st.cfg, slot.name)) {
            if (tracing) {
                mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm, 0, 0, true);
                mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm, 0, 0, true, false);
            }
            if (sret_ptr) {
                std::memset(reinterpret_cast<void*>(sret_ptr), 0, 64);
            }
            cpu->x[0] = sret_ptr;
            return true;
        }
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm, 0, 0, false);
        }
        aot_indirect_dispatch(cpu, slot.orig_va);
        const bool force_stop = pass_matches_stop(st.cfg, slot.name);
        uint32_t npm_bbs = 0, npm_insts = 0;
        if (want_ll || force_stop) {
            std::string ir = (slot.kind == HookKind::NewPmModulePass)
                ? dump_guest_module(cpu, ir_unit)
                : dump_guest_function(cpu, ir_unit);
            ++st.npm_step;
            int bbs = 0, insts = 0;
            std::string hist;
            summarize_llvm_ir(ir, bbs, insts, hist);
            npm_bbs = static_cast<uint32_t>(bbs);
            npm_insts = static_cast<uint32_t>(insts);
            if (mode == "bisect") {
                std::fprintf(out, "[BISECT:NEWPM] step=%02d pass=%s bbs=%d insts=%d hist=%s\n",
                             st.npm_step, slot.name, bbs, insts, hist.c_str());
                std::fflush(out);
            } else if (force_stop || st.cfg.filter_pass.empty() || st.cfg.filter_pass == slot.name) {
                std::fprintf(out, "=== [NewPM PASS: %s] LLVM IR (%zu bytes) ===\n%s\n",
                             slot.name, ir.size(), ir.c_str());
                std::fflush(out);
            }
        }
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm,
                npm_bbs, npm_insts, false, force_stop);
        }
        if (force_stop) {
            trigger_stop_if_needed(st, slot.name);
        }
        return true;
    }

    if (slot.kind == HookKind::MachineFuncPass) {
        const void* mf = reinterpret_cast<const void*>(cpu->x[1]);
        if (pass_is_disabled(st.cfg, slot.name)) {
            if (tracing) {
                mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::ValhallMir, 0, 0, true);
                mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::ValhallMir, 0, 0, true, false);
            }
            cpu->x[0] = 0;
            return true;
        }
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::ValhallMir, 0, 0, false);
        }
        aot_indirect_dispatch(cpu, slot.orig_va);
        uint64_t changed = cpu->x[0] & 1ULL;
        const bool force_stop = pass_matches_stop(st.cfg, slot.name);
        uint32_t mir_bbs = 0, mir_insts = 0;
        if (want_mir || force_stop) {
            std::string mir = dump_guest_machine_function(cpu, mf);
            ++st.mir_step;
            int mbbs = 0, mis = 0;
            std::string hist;
            summarize_mir(mir, mbbs, mis, hist);
            mir_bbs = static_cast<uint32_t>(mbbs);
            mir_insts = static_cast<uint32_t>(mis);
            if (mode == "bisect") {
                std::fprintf(out, "[BISECT:MIR] step=%02d pass=%s bbs=%d insts=%d hist=%s\n",
                             st.mir_step, slot.name, mbbs, mis, hist.c_str());
                std::fflush(out);
            } else if (force_stop || st.cfg.filter_pass.empty() || st.cfg.filter_pass == slot.name) {
                std::fprintf(out, "=== [PASS: %s] Valhall MachineFunction MIR (%zu bytes, changed=%llu) ===\n%s\n",
                             slot.name, mir.size(), static_cast<unsigned long long>(changed), mir.c_str());
                std::fflush(out);
            }
        }
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::ValhallMir,
                mir_bbs, mir_insts, false, force_stop);
        }
        if (force_stop) {
            trigger_stop_if_needed(st, slot.name);
        }
        return true;
    }

    if (slot.kind == HookKind::LegacyPass) {
        // LLVM 9 Legacy FunctionPass::runOnFunction / ModulePass::runOnModule:
        // AAPCS64: x0 = this, x1 = Function*/Module*, returns bool in w0.
        if (pass_is_disabled(st.cfg, slot.name)) {
            if (tracing) {
                mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm, 0, 0, true);
                mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm, 0, 0, true, false);
            }
            cpu->x[0] = 0;
            return true;
        }
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm, 0, 0, false);
        }
        aot_indirect_dispatch(cpu, slot.orig_va);
        const bool force_stop = pass_matches_stop(st.cfg, slot.name);
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm,
                0, 0, false, force_stop);
        }
        if (force_stop) {
            trigger_stop_if_needed(st, slot.name);
        }
        return true;
    }

    return false;
}
