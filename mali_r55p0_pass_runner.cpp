// mali_r55p0_pass_runner.cpp
// Comprehensive x86-64 Multi-Layer Pass-by-Pass Differential & Bisection Oracle for libMali-Gxx_r55p0-00rel0.so
// Supports:
//   --emit lir       (All 38 CMPBE Early/Late LIR pass executions with BB/Node/Opcode counts + lir2llvm entry IR)
//   --emit llvm-ir   (All key NewPM passes + Legacy FunctionPass/ModulePass IR dumps)
//   --emit isa-ir    (22 Valhall MachineFunctionPass MIR dumps from ValhallDAGToDAGISel through ValhallFinalize)
//   --emit isa-objc  (MBS2 C struct deserialization via cmpbe_v2_deserialize_MBS2_to_C + Valhall ISA disassembly)
//   --emit bisect    (Compact 4-Layer Pass-by-Pass Bisection Trace across LIR -> lir2llvm -> NewPM -> MIR -> OBJC)
//   --emit all       (Full end-to-end multi-layer dump)
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <map>
#include <sstream>
#include <algorithm>
#include <fstream>
#include <iostream>
#include <dlfcn.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>
extern "C" {
#include "disassemble.h"
#include "cmpbe_chunks.h"
}

struct MaliocInput {
    const void* shader_source;
    uint64_t argc;
    const char** argv;
    const char* core_name;
    const char* core_revision;
};

struct MaliocOutput {
    uint64_t f0;
    void* f1;
    uint64_t f2;
    void* f3;
    uint32_t err_count;
    uint32_t pad0;
    char** errors;
    uint32_t warn_count;
    uint32_t pad1;
    char** warnings;
    uint8_t extra[256];
};

typedef int (*malioc_compile_fn)(const MaliocInput*, MaliocOutput*);
typedef void (*module_print_fn)(const void* mod, void* os, void* aaw, bool preserve, bool debug);
typedef void (*func_print_fn)(const void* fn, void* os, void* aaw, bool preserve, bool debug);
typedef void (*mf_print_fn)(const void* mf, void* os, const void* slots);
typedef uint64_t (*deserialize_mbs2_fn)(void* ctx, void* stream_obj, char** out_c_str);

static uintptr_t g_base = 0;
static module_print_fn g_module_print = nullptr;
static func_print_fn g_func_print = nullptr;
static mf_print_fn g_mf_print = nullptr;
static deserialize_mbs2_fn g_deserialize_mbs2 = nullptr;

static std::string g_emit_mode = "all";
static std::string g_filter_pass = "";
static int g_lir_step = 0;
static int g_npm_step = 0;
static int g_mir_step = 0;

// Custom llvm::raw_ostream layout matching libMali-Gxx_r55p0-00rel0.so
struct CustomRawOStream {
    const void** vtable;      // +0x00
    uint32_t pad0;            // +0x08
    uint32_t pad1;            // +0x0c
    char* out_buf_start;      // +0x10
    char* out_buf_end;        // +0x18
    char* out_buf_cur;        // +0x20
    uint64_t color_enabled;   // +0x28
    void* tied_stream;        // +0x30
    uint32_t buffer_mode;     // +0x38 (0 = Unbuffered, 1 = InternalBuffer, 2 = ExternalBuffer)
    uint32_t pad2;            // +0x3c
    std::string* dest;        // +0x40
};

static void custom_os_nop(void*) {}
static void custom_os_write_impl(CustomRawOStream* self, const char* ptr, size_t size) {
    if (self->dest && ptr && size > 0) {
        self->dest->append(ptr, size);
    }
}
static uint64_t custom_os_current_pos(CustomRawOStream* self) {
    return self->dest ? self->dest->size() : 0;
}
static size_t custom_os_preferred_buffer_size(CustomRawOStream*) {
    return 65536;
}

static const void* g_os_vtable[16] = {
    nullptr,
    nullptr,
    (const void*)custom_os_nop,                   // +0x00 from vtable_ptr
    (const void*)custom_os_nop,                   // +0x08
    (const void*)custom_os_nop,                   // +0x10
    (const void*)custom_os_nop,                   // +0x18
    (const void*)custom_os_nop,                   // +0x20
    (const void*)custom_os_nop,                   // +0x28
    (const void*)custom_os_nop,                   // +0x30
    (const void*)custom_os_nop,                   // +0x38
    (const void*)custom_os_nop,                   // +0x40
    (const void*)custom_os_write_impl,            // +0x48: write_impl
    (const void*)custom_os_current_pos,           // +0x50: current_pos
    (const void*)custom_os_preferred_buffer_size, // +0x58: preferred_buffer_size
    (const void*)custom_os_nop,                   // +0x60: anchor
    (const void*)custom_os_nop                    // +0x68
};

static std::string dump_llvm_module(const void* mod) {
    std::string out;
    CustomRawOStream os{};
    os.vtable = &g_os_vtable[2];
    os.buffer_mode = 0;
    os.dest = &out;
    g_module_print(mod, &os, nullptr, false, false);
    if (os.out_buf_cur > os.out_buf_start) {
        out.append(os.out_buf_start, os.out_buf_cur - os.out_buf_start);
    }
    if (os.buffer_mode == 1 && os.out_buf_start) delete[] os.out_buf_start;
    return out;
}

static std::string dump_llvm_function(const void* fn) {
    std::string out;
    CustomRawOStream os{};
    os.vtable = &g_os_vtable[2];
    os.buffer_mode = 0;
    os.dest = &out;
    g_func_print(fn, &os, nullptr, false, false);
    if (os.out_buf_cur > os.out_buf_start) {
        out.append(os.out_buf_start, os.out_buf_cur - os.out_buf_start);
    }
    if (os.buffer_mode == 1 && os.out_buf_start) delete[] os.out_buf_start;
    return out;
}

static std::string dump_machine_function(const void* mf) {
    std::string out;
    CustomRawOStream os{};
    os.vtable = &g_os_vtable[2];
    os.buffer_mode = 0;
    os.dest = &out;
    g_mf_print(mf, &os, nullptr);
    if (os.out_buf_cur > os.out_buf_start) {
        out.append(os.out_buf_start, os.out_buf_cur - os.out_buf_start);
    }
    if (os.buffer_mode == 1 && os.out_buf_start) delete[] os.out_buf_start;
    return out;
}

static void make_writable(uintptr_t addr, size_t len) {
    long page_size = sysconf(_SC_PAGESIZE);
    uintptr_t start = addr & ~(page_size - 1);
    uintptr_t end = (addr + len + page_size - 1) & ~(page_size - 1);
    mprotect((void*)start, end - start, PROT_READ | PROT_WRITE);
}

// Helper to summarize textual LLVM IR (BBs, instruction count, top opcodes/intrinsics)
static void summarize_llvm_ir(const std::string& ir, int& out_bbs, int& out_insts, std::string& out_hist) {
    out_bbs = 0;
    out_insts = 0;
    std::map<std::string, int> counts;
    std::istringstream iss(ir);
    std::string line;
    bool in_start = false;
    while (std::getline(iss, line)) {
        if (line.find("define ") == 0) {
            in_start = (line.find("@__start") != std::string::npos);
            if (in_start) out_bbs = 1; // entry block
            continue;
        }
        if (!in_start) continue;
        if (line == "}") {
            in_start = false;
            continue;
        }
        if (!line.empty() && line[0] != ' ' && line.back() == ':') {
            out_bbs++;
            continue;
        }
        if (line.size() > 2 && line[0] == ' ' && line[1] == ' ') {
            std::string trimmed = line.substr(2);
            if (trimmed.empty() || trimmed[0] == ';') continue;
            out_insts++;
            std::string op;
            size_t eq = trimmed.find(" = ");
            std::string rhs = (eq != std::string::npos) ? trimmed.substr(eq + 3) : trimmed;
            std::istringstream rss(rhs);
            rss >> op;
            if (op == "tail") rss >> op;
            if (op == "call") {
                size_t at = rhs.find('@');
                if (at != std::string::npos) {
                    size_t paren = rhs.find('(', at);
                    if (paren != std::string::npos) {
                        op = rhs.substr(at, paren - at);
                    }
                }
            }
            counts[op]++;
        }
    }
    std::vector<std::pair<int, std::string>> sorted;
    for (auto& kv : counts) sorted.push_back({-kv.second, kv.first});
    std::sort(sorted.begin(), sorted.end());
    std::ostringstream hss;
    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 8); ++i) {
        if (i > 0) hss << ",";
        hss << sorted[i].second << ":" << -sorted[i].first;
    }
    out_hist = hss.str();
}

// Helper to summarize textual Valhall MIR (MBBs, MachineInstr count, top opcodes)
static void summarize_mir(const std::string& mir, int& out_mbbs, int& out_mis, std::string& out_hist) {
    out_mbbs = 0;
    out_mis = 0;
    std::map<std::string, int> counts;
    std::istringstream iss(mir);
    std::string line;
    while (std::getline(iss, line)) {
        if (line.find("bb.") == 0 && line.find(':') != std::string::npos) {
            out_mbbs++;
            continue;
        }
        if (line.size() > 2 && (line[0] == ' ' || line[0] == '\t')) {
            size_t p = line.find_first_not_of(" \t");
            if (p == std::string::npos) continue;
            std::string trimmed = line.substr(p);
            if (trimmed.rfind("successors:", 0) == 0 || trimmed.rfind("liveins:", 0) == 0) continue;
            out_mis++;
            std::string op;
            size_t eq = trimmed.find(" = ");
            std::string rhs = (eq != std::string::npos) ? trimmed.substr(eq + 3) : trimmed;
            std::istringstream rss(rhs);
            rss >> op;
            while (op == "frame-setup" || op == "nsw" || op == "nuw" || op == "nnan" || op == "contract") {
                if (!(rss >> op)) break;
            }
            counts[op]++;
        }
    }
    std::vector<std::pair<int, std::string>> sorted;
    for (auto& kv : counts) sorted.push_back({-kv.second, kv.first});
    std::sort(sorted.begin(), sorted.end());
    std::ostringstream hss;
    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 8); ++i) {
        if (i > 0) hss << ",";
        hss << sorted[i].second << ":" << -sorted[i].first;
    }
    out_hist = hss.str();
}

// 0. CMPBE Early & Late LIR Pass Descriptor Hooks (0x018ec380 .. 0x018ecdc0 and 0x018d8e60)
struct LIRPassDescSlot {
    const char* name;
    uintptr_t desc_rva;
    uint32_t kind; // 0 = Module, 1 = Function
    typedef int (*lir_fn_t)(void* ctx);
    lir_fn_t orig_fn;
};

static LIRPassDescSlot g_lir_passes[40] = {
    {"alloca2const",                        0x018ec380, 1, nullptr},
    {"conditional_select",                  0x018ec3a0, 1, nullptr},
    {"constant_fold_blocks",                0x018ec3c0, 1, nullptr},
    {"cse_nodes",                           0x018ec3e0, 1, nullptr},
    {"forward_tls_const",                   0x018ec400, 1, nullptr},
    {"geometry_static_vertex_count",        0x018ec420, 0, nullptr},
    {"inline_functions",                    0x018ec440, 0, nullptr},
    {"legalize_cfg",                        0x018ec460, 1, nullptr},
    {"loop_unroll",                         0x018ec480, 1, nullptr},
    {"mem2reg",                             0x018ec4a0, 1, nullptr},
    {"mix_fast_path",                       0x018ec4c0, 1, nullptr},
    {"narrow_tl_wl",                        0x018ec4e0, 1, nullptr},
    {"cmpbep_noperspective_interpolation",  0x018ec500, 1, nullptr},
    {"no_index_buffer_variant",             0x018ec520, 1, nullptr},
    {"optimize_basic_block_joins",          0x018ec540, 1, nullptr},
    {"optimize_basic_block_sequences",      0x018ec560, 1, nullptr},
    {"optimize_memcpy",                     0x018ec580, 0, nullptr},
    {"optimize_precision",                  0x018ec5a0, 1, nullptr},
    {"pre_expand_optimize",                 0x018ec5c0, 1, nullptr},
    {"program_metadata_pass",               0x018ec5e0, 0, nullptr},
    {"range_analysis",                      0x018ec600, 1, nullptr},
    {"reassociate_nodes",                   0x018ec620, 1, nullptr},
    {"remove_dead_code",                    0x018ec640, 1, nullptr},
    {"remove_per_vertex_passthroughs",      0x018ec660, 1, nullptr},
    {"remove_redundant_st_tile",            0x018ec680, 1, nullptr},
    {"remove_undefs",                       0x018ec6a0, 1, nullptr},
    {"rewrite_sampler_transform_variant",   0x018ec6c0, 1, nullptr},
    {"shrink_phis",                         0x018ec6e0, 1, nullptr},
    {"simplify_nodes",                      0x018ec700, 1, nullptr},
    {"split_blocks",                        0x018ec720, 1, nullptr},
    {"tls2alloca",                          0x018ec740, 0, nullptr},
    {"transform_for_multiview",             0x018ec760, 1, nullptr},
    {"split_vector_combine",                0x018ec780, 1, nullptr},
    {"varying_precision",                   0x018ec7a0, 1, nullptr},
    {"vectorizer",                          0x018ec7c0, 1, nullptr},
    {"workgroup2alloca",                    0x018ec7e0, 1, nullptr},
    {"spirv_addr_alloc",                    0x018ec800, 0, nullptr},
    {"spirv_per_stage_caching",             0x018ec820, 0, nullptr},
    {"coalesce_fifo_attributes",            0x018ecc80, 1, nullptr},
    {"normalize_before_llvm",               0x018d8e60, 1, nullptr},
};

static void inspect_lir_function(void* lir_func, int& out_bbs, int& out_nodes, std::map<uint32_t, int>& op_counts) {
    if (!lir_func) return;
    void* bb = *(void**)((uint8_t*)lir_func + 0x38);
    int guard_bb = 0;
    while (bb && guard_bb++ < 10000) {
        out_bbs++;
        void* node = *(void**)((uint8_t*)bb + 0x40);
        int guard_node = 0;
        while (node && guard_node++ < 100000) {
            out_nodes++;
            uint32_t op = *(uint32_t*)((uint8_t*)node + 0x80);
            op_counts[op]++;
            node = *(void**)((uint8_t*)node + 0x60);
        }
        bb = *(void**)((uint8_t*)bb + 0x18);
    }
}

static void record_lir_pass_stats(const char* pass_name, uint32_t kind, void* ctx) {
    if (g_emit_mode != "lir" && g_emit_mode != "bisect" && g_emit_mode != "all") return;
    if (!g_filter_pass.empty() && g_filter_pass != pass_name && g_filter_pass != "lir") return;

    int bbs = 0;
    int nodes = 0;
    std::map<uint32_t, int> op_counts;
    if (ctx) {
        if (kind == 1) {
            void* p28 = *(void**)((uint8_t*)ctx + 0x28);
            if (p28) {
                void* r12 = *(void**)((uint8_t*)p28 + 0xc0);
                if (r12) {
                    void* lir_func = *(void**)r12;
                    inspect_lir_function(lir_func, bbs, nodes, op_counts);
                }
            }
        } else {
            void* p20 = *(void**)((uint8_t*)ctx + 0x20);
            if (p20) {
                void* flist = *(void**)((uint8_t*)p20 + 0x2a0);
                int fguard = 0;
                while (flist && fguard++ < 256) {
                    void* fobj = *(void**)((uint8_t*)flist + 0x08);
                    if (fobj) {
                        void* r12 = *(void**)((uint8_t*)fobj + 0xc0);
                        if (r12) {
                            void* lir_func = *(void**)r12;
                            inspect_lir_function(lir_func, bbs, nodes, op_counts);
                        }
                    }
                    flist = *(void**)flist;
                }
            }
        }
    }
    std::vector<std::pair<int, uint32_t>> sorted;
    for (auto& kv : op_counts) sorted.push_back({-kv.second, kv.first});
    std::sort(sorted.begin(), sorted.end());
    std::ostringstream hss;
    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 8); ++i) {
        if (i > 0) hss << ",";
        hss << "op" << sorted[i].second << ":" << -sorted[i].first;
    }
    ++g_lir_step;
    if (g_emit_mode == "bisect") {
        printf("[BISECT:LIR] step=%02d pass=%s bbs=%d insts=%d hist=%s\n",
               g_lir_step, pass_name, bbs, nodes, hss.str().c_str());
    } else {
        printf("=== [CMPBE LIR PASS #%02d: %s] BBs=%d LIRNodes=%d TopOpcodes={%s} ===\n",
               g_lir_step, pass_name, bbs, nodes, hss.str().c_str());
    }
    fflush(stdout);
}

template<int IDX>
static int wrapped_lir_pass(void* ctx) {
    int rc = g_lir_passes[IDX].orig_fn(ctx);
    record_lir_pass_stats(g_lir_passes[IDX].name, g_lir_passes[IDX].kind, ctx);
    return rc;
}

typedef int (*lir_wrapper_fn)(void*);
static lir_wrapper_fn g_lir_wrappers[40] = {
    wrapped_lir_pass<0>,  wrapped_lir_pass<1>,  wrapped_lir_pass<2>,  wrapped_lir_pass<3>,
    wrapped_lir_pass<4>,  wrapped_lir_pass<5>,  wrapped_lir_pass<6>,  wrapped_lir_pass<7>,
    wrapped_lir_pass<8>,  wrapped_lir_pass<9>,  wrapped_lir_pass<10>, wrapped_lir_pass<11>,
    wrapped_lir_pass<12>, wrapped_lir_pass<13>, wrapped_lir_pass<14>, wrapped_lir_pass<15>,
    wrapped_lir_pass<16>, wrapped_lir_pass<17>, wrapped_lir_pass<18>, wrapped_lir_pass<19>,
    wrapped_lir_pass<20>, wrapped_lir_pass<21>, wrapped_lir_pass<22>, wrapped_lir_pass<23>,
    wrapped_lir_pass<24>, wrapped_lir_pass<25>, wrapped_lir_pass<26>, wrapped_lir_pass<27>,
    wrapped_lir_pass<28>, wrapped_lir_pass<29>, wrapped_lir_pass<30>, wrapped_lir_pass<31>,
    wrapped_lir_pass<32>, wrapped_lir_pass<33>, wrapped_lir_pass<34>, wrapped_lir_pass<35>,
    wrapped_lir_pass<36>, wrapped_lir_pass<37>, wrapped_lir_pass<38>, wrapped_lir_pass<39>
};

// 1. DummyModulePass wrapper (captures initial LLVM IR right after lir2llvm and final post-NewPM IR)
typedef bool (*dummy_run_fn)(void* self, void* mod);
static dummy_run_fn g_orig_dummy_run = nullptr;

static bool wrapped_dummy_run(void* self, void* mod) {
    if (g_emit_mode == "all" || g_emit_mode == "llvm-ir" || g_emit_mode == "lir" || g_emit_mode == "bisect") {
        std::string ir = dump_llvm_module(mod);
        if (g_emit_mode == "bisect") {
            int bbs = 0, insts = 0;
            std::string hist;
            summarize_llvm_ir(ir, bbs, insts, hist);
            printf("[BISECT:LIR2LLVM] step=00 pass=lir2llvm bbs=%d insts=%d hist=%s\n", bbs, insts, hist.c_str());
            fflush(stdout);
        } else if (g_filter_pass.empty() || g_filter_pass == "lir2llvm" || g_filter_pass == "DummyModulePass") {
            fflush(stdout); printf("=== [STAGE: lir2llvm / DummyModulePass Entry] LLVM Module IR (%zu bytes) ===\n%s\n", ir.size(), ir.c_str());
        }
    }
    bool rc = g_orig_dummy_run(self, mod);
    if (g_emit_mode == "all" || g_emit_mode == "llvm-ir" || g_emit_mode == "bisect") {
        std::string ir = dump_llvm_module(mod);
        if (g_emit_mode == "bisect") {
            int bbs = 0, insts = 0;
            std::string hist;
            summarize_llvm_ir(ir, bbs, insts, hist);
            printf("[BISECT:NEWPM_EXIT] step=%02d pass=DummyModulePassExit bbs=%d insts=%d hist=%s\n",
                   g_npm_step + 1, bbs, insts, hist.c_str());
            fflush(stdout);
        } else if (g_filter_pass.empty() || g_filter_pass == "DummyModulePass") {
            fflush(stdout); printf("=== [STAGE: DummyModulePass Exit (Post-NewPM)] LLVM Module IR (%zu bytes) ===\n%s\n", ir.size(), ir.c_str());
        }
    }
    return rc;
}

// 2. NewPM PassModel wrappers (captures LLVM IR after 28 key NewPM passes)
struct NewPMSlot {
    const char* name;
    uintptr_t vtable_rva;
    typedef void* (*run_npm_fn)(void* sret, void* self, void* ir_unit, void* am);
    run_npm_fn orig_fn;
    bool is_module_pass;
};

static NewPMSlot g_npm_passes[28] = {
    {"ValhallOptimizeFunctionCall",      0x018f0908, nullptr, true},
    {"MaliIDVSVariants",                 0x018f0a08, nullptr, true},
    {"MaliCodeGenPrepare",               0x018f0a48, nullptr, true},
    {"MaliPilotShader",                  0x018f0a88, nullptr, true},
    {"ValhallOptimizeFunctionCallArgs",  0x018f0ac8, nullptr, true},
    {"MaliIndexAllocation",              0x018f0b08, nullptr, true},
    {"mali-sink-eos-intrinsics",         0x018f0b48, nullptr, true},
    {"mali-expand-lib-calls",            0x018f0b88, nullptr, true},
    {"MaliUniformAllocation",            0x018f0bc8, nullptr, true},
    {"MaliTexGatherOptimize",            0x018f0d88, nullptr, false},
    {"MaliOptimizeNode",                 0x018f0dc8, nullptr, false},
    {"MaliScalarizer",                   0x018f0ec8, nullptr, false},
    {"mali-simplifycfg",                 0x018f0f08, nullptr, false},
    {"mali-latesimplifycfg",             0x018f0f48, nullptr, false},
    {"MaliIC",                           0x018f0f88, nullptr, false},
    {"mali-loop-schedule",               0x018f0fc8, nullptr, false},
    {"MaliOptimizeDiscard",              0x018f1048, nullptr, false},
    {"MaliDeadVectorElementRemoval",     0x018f10c8, nullptr, false},
    {"MaliLoadStoreVectorizer",          0x018f1288, nullptr, false},
    {"ValhallTexLowering",               0x018f13c8, nullptr, false},
    {"MaliSplitSelects",                 0x018f15c8, nullptr, false},
    {"ValhallPreISel",                   0x018f1608, nullptr, false},
    {"DCEPass",                          0x018f1808, nullptr, false},
    {"GVNPass",                          0x018f1848, nullptr, false},
    {"SLPVectorizerPass",                0x018f18c8, nullptr, false},
    {"LoopUnrollPass",                   0x018f1a88, nullptr, false},
    {"EarlyCSEPass",                     0x018f1ac8, nullptr, false},
    {"ADCEPass",                         0x018f1bc8, nullptr, false},
};

template<int IDX>
static void* wrapped_npm_pass(void* sret, void* self, void* ir_unit, void* am) {
    void* pa = g_npm_passes[IDX].orig_fn(sret, self, ir_unit, am);
    if (g_emit_mode == "all" || g_emit_mode == "llvm-ir" || g_emit_mode == "bisect") {
        std::string ir = g_npm_passes[IDX].is_module_pass
            ? dump_llvm_module(ir_unit)
            : dump_llvm_function(ir_unit);
        ++g_npm_step;
        if (g_emit_mode == "bisect") {
            int bbs = 0, insts = 0;
            std::string hist;
            summarize_llvm_ir(ir, bbs, insts, hist);
            printf("[BISECT:NEWPM] step=%02d pass=%s bbs=%d insts=%d hist=%s\n",
                   g_npm_step, g_npm_passes[IDX].name, bbs, insts, hist.c_str());
            fflush(stdout);
        } else if (g_filter_pass.empty() || g_filter_pass == g_npm_passes[IDX].name) {
            fflush(stdout); printf("=== [NewPM PASS: %s] LLVM IR (%zu bytes) ===\n%s\n",
                   g_npm_passes[IDX].name, ir.size(), ir.c_str());
        }
    }
    return pa;
}

typedef void* (*npm_wrapper_fn)(void*, void*, void*, void*);
static npm_wrapper_fn g_npm_wrappers[28] = {
    wrapped_npm_pass<0>,  wrapped_npm_pass<1>,  wrapped_npm_pass<2>,  wrapped_npm_pass<3>,
    wrapped_npm_pass<4>,  wrapped_npm_pass<5>,  wrapped_npm_pass<6>,  wrapped_npm_pass<7>,
    wrapped_npm_pass<8>,  wrapped_npm_pass<9>,  wrapped_npm_pass<10>, wrapped_npm_pass<11>,
    wrapped_npm_pass<12>, wrapped_npm_pass<13>, wrapped_npm_pass<14>, wrapped_npm_pass<15>,
    wrapped_npm_pass<16>, wrapped_npm_pass<17>, wrapped_npm_pass<18>, wrapped_npm_pass<19>,
    wrapped_npm_pass<20>, wrapped_npm_pass<21>, wrapped_npm_pass<22>, wrapped_npm_pass<23>,
    wrapped_npm_pass<24>, wrapped_npm_pass<25>, wrapped_npm_pass<26>, wrapped_npm_pass<27>
};

// 3. Valhall StaticPM MachineFunctionPass wrappers (slot 19 = +0x98)
struct MFPassSlot {
    const char* name;
    uintptr_t vtable_base_rva;
    typedef bool (*run_mf_fn)(void* self, void* mf);
    run_mf_fn orig_fn;
};

static MFPassSlot g_mf_passes[22] = {
    {"ValhallDAGToDAGISel",              0x018ef9c8, nullptr},
    {"ValhallTexCombine",                0x019508c0, nullptr},
    {"ValhallMachineOptimizeNode",       0x0194eef0, nullptr},
    {"ValhallAllocateFAU",               0x0194c598, nullptr},
    {"ValhallConstCSE",                  0x0194cfb8, nullptr},
    {"ValhallOptimizeRegSequence",       0x0194efb8, nullptr},
    {"ValhallPropagateOutputModifiers",  0x0194d700, nullptr},
    {"ValhallPropagateInputModifiers",   0x0194d638, nullptr},
    {"ValhallPeepholeOptimizer",         0x0194f080, nullptr},
    {"ValhallSmallConstantPropagation",  0x0194f9c0, nullptr},
    {"ValhallGlobalConstProp",           0x0194d550, nullptr},
    {"ValhallExpandBlend",               0x0194d210, nullptr},
    {"ValhallBreakLiveRange",            0x0194cd60, nullptr},
    {"ValhallCreateImmSequence",         0x0194d148, nullptr},
    {"ValhallUnspiller",                 0x01950af8, nullptr},
    {"ValhallSIMDStateSaveRestore",      0x0194f768, nullptr},
    {"ValhallPostRALICM",                0x0194f210, nullptr},
    {"ValhallInstructionPatcher",        0x0194ec98, nullptr},
    {"ValhallPostRAOptimizeNode",        0x0194f2d8, nullptr},
    {"ValhallConvergence",               0x0194d080, nullptr},
    {"ValhallExpandViewportTransform",   0x0194d2d8, nullptr},
    {"ValhallFinalize",                  0x0194d3c0, nullptr},
};

template<int IDX>
static bool wrapped_mf_pass(void* self, void* mf) {
    bool changed = g_mf_passes[IDX].orig_fn(self, mf);
    if (g_emit_mode == "all" || g_emit_mode == "isa-ir" || g_emit_mode == "bisect") {
        std::string mir = dump_machine_function(mf);
        ++g_mir_step;
        if (g_emit_mode == "bisect") {
            int mbbs = 0, mis = 0;
            std::string hist;
            summarize_mir(mir, mbbs, mis, hist);
            printf("[BISECT:MIR] step=%02d pass=%s bbs=%d insts=%d hist=%s\n",
                   g_mir_step, g_mf_passes[IDX].name, mbbs, mis, hist.c_str());
            fflush(stdout);
        } else if (g_filter_pass.empty() || g_filter_pass == g_mf_passes[IDX].name) {
            fflush(stdout); printf("=== [PASS: %s] Valhall MachineFunction MIR (%zu bytes, changed=%d) ===\n%s\n",
                   g_mf_passes[IDX].name, mir.size(), (int)changed, mir.c_str());
        }
    }
    return changed;
}

typedef bool (*mf_wrapper_fn)(void*, void*);
static mf_wrapper_fn g_mf_wrappers[22] = {
    wrapped_mf_pass<0>,  wrapped_mf_pass<1>,  wrapped_mf_pass<2>,  wrapped_mf_pass<3>,
    wrapped_mf_pass<4>,  wrapped_mf_pass<5>,  wrapped_mf_pass<6>,  wrapped_mf_pass<7>,
    wrapped_mf_pass<8>,  wrapped_mf_pass<9>,  wrapped_mf_pass<10>, wrapped_mf_pass<11>,
    wrapped_mf_pass<12>, wrapped_mf_pass<13>, wrapped_mf_pass<14>, wrapped_mf_pass<15>,
    wrapped_mf_pass<16>, wrapped_mf_pass<17>, wrapped_mf_pass<18>, wrapped_mf_pass<19>,
    wrapped_mf_pass<20>, wrapped_mf_pass<21>
};

// 4. GOT wrapper for cmpbe_v2_compile_multiple_shaders (captures MBS2 binary + Valhall ISA disassembly)
typedef int (*compile_multi_fn)(
    void* ctx, uint32_t shader_count, void* shaders, void* a3,
    uint32_t a4, void* a5, uint64_t s0, uint64_t s1, uint64_t s2, uint64_t s3, void** out_prog_ptr
);
static compile_multi_fn g_orig_compile_multi = nullptr;

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void extract_and_disassemble_objc(const char* mbs2_c_str) {
    const char* p = mbs2_c_str;
    int bin_idx = 0;
    while ((p = strstr(p, "static const cmpbe_chunk_OBJC OBJC_")) != nullptr) {
        const char* brace = strchr(p, '{');
        if (!brace) break;
        unsigned expected_sz = (unsigned)strtoul(brace + 1, nullptr, 10);
        const char* b_decl = p;
        while (b_decl > mbs2_c_str && strncmp(b_decl, "static const uint8_t b_", 23) != 0) {
            --b_decl;
        }
        if (strncmp(b_decl, "static const uint8_t b_", 23) == 0) {
            const char* eq = strchr(b_decl, '=');
            const char* semi = eq ? strstr(eq, "\";") : nullptr;
            if (eq && semi && semi < p) {
                std::vector<uint8_t> code_bytes;
                const char* cur = eq + 1;
                bool in_str = false;
                while (cur <= semi) {
                    if (!in_str) {
                        if (*cur == '"') in_str = true;
                        ++cur;
                    } else {
                        if (*cur == '"') {
                            in_str = false;
                            ++cur;
                        } else if (*cur == '\\') {
                            ++cur;
                            if (*cur == 'x' && hex_val(cur[1]) >= 0 && hex_val(cur[2]) >= 0) {
                                code_bytes.push_back((uint8_t)((hex_val(cur[1]) << 4) | hex_val(cur[2])));
                                cur += 3;
                            } else if (*cur >= '0' && *cur <= '7') {
                                unsigned v = 0;
                                for (int k = 0; k < 3 && (*cur >= '0' && *cur <= '7'); ++k) {
                                    v = (v << 3) | (*cur - '0');
                                    ++cur;
                                }
                                code_bytes.push_back((uint8_t)v);
                            } else {
                                char esc = *cur++;
                                if (esc == 'n') code_bytes.push_back('\n');
                                else if (esc == 'r') code_bytes.push_back('\r');
                                else if (esc == 't') code_bytes.push_back('\t');
                                else if (esc == 'b') code_bytes.push_back('\b');
                                else if (esc == 'f') code_bytes.push_back('\f');
                                else if (esc == 'v') code_bytes.push_back('\v');
                                else if (esc == 'a') code_bytes.push_back('\a');
                                else code_bytes.push_back((uint8_t)esc);
                            }
                        } else {
                            code_bytes.push_back((uint8_t)(*cur++));
                        }
                    }
                }
                if (code_bytes.size() > expected_sz) {
                    code_bytes.resize(expected_sz);
                }
                fflush(stdout);
                printf("=== [STAGE: Valhall ISA Disassembly (Binary #%d, %zu / %u bytes)] ===\n",
                       bin_idx++, code_bytes.size(), expected_sz);
                if (!code_bytes.empty()) {
                    cmpbe_chunk_CMMN dummy_cmmn{};
                    disassemble_valhall(stdout, code_bytes.data(), code_bytes.size(), false, &dummy_cmmn);
                    fflush(stdout);
                }
            }
        }
        p = brace + 1;
    }
}

static int wrapped_compile_multi(
    void* ctx, uint32_t shader_count, void* shaders, void* a3,
    uint32_t a4, void* a5, uint64_t s0, uint64_t s1, uint64_t s2, uint64_t s3, void** out_prog_ptr
) {
    int rc = g_orig_compile_multi(ctx, shader_count, shaders, a3, a4, a5, s0, s1, s2, s3, out_prog_ptr);
    if (rc == 0 && out_prog_ptr && *out_prog_ptr && g_deserialize_mbs2) {
        if (g_emit_mode == "all" || g_emit_mode == "isa-objc" || g_emit_mode == "bisect") {
            uint8_t* prog_base = (uint8_t*)(*out_prog_ptr);
            for (uint32_t i = 0; i < shader_count; ++i) {
                uint8_t fake_stream[72];
                memcpy(fake_stream, prog_base + i * 72, 72);
                char* c_str = nullptr;
                uint64_t st = g_deserialize_mbs2(ctx, fake_stream, &c_str);
                if (st == 0 && c_str) {
                    if (g_emit_mode != "bisect") {
                        fflush(stdout); printf("=== [STAGE: MBS2 Deserialized C Struct (Shader %u)] ===\n%s\n", i, c_str);
                    }
                    extract_and_disassemble_objc(c_str);
                }
            }
        }
    }
    return rc;
}


static std::string resolve_so_path(const std::string& explicit_path, const std::string& filename, const std::string& fallback_path) {
    if (!explicit_path.empty() && access(explicit_path.c_str(), R_OK) == 0) {
        return explicit_path;
    }
    const char* env_p = getenv("MALI_R55P0_SO");
    if (env_p && access(env_p, R_OK) == 0) return std::string(env_p);

    const std::vector<std::string> candidates = {
        filename,
        "./" + filename,
        "../" + filename,
        "../../" + filename,
        fallback_path
    };
    for (const auto& c : candidates) {
        if (!c.empty() && access(c.c_str(), R_OK) == 0) {
            return c;
        }
    }
    return !explicit_path.empty() ? explicit_path : filename;
}

int main(int argc, char** argv) {
    std::string spv_path;
    std::string stage = "compute";
    std::string core = "Mali-G615";
    std::string explicit_lib_path;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--spirv" && i + 1 < argc) spv_path = argv[++i];
        else if (arg == "--stage" && i + 1 < argc) stage = argv[++i];
        else if (arg == "--core" && i + 1 < argc) core = argv[++i];
        else if (arg == "--emit" && i + 1 < argc) g_emit_mode = argv[++i];
        else if (arg == "--pass" && i + 1 < argc) g_filter_pass = argv[++i];
        else if (arg == "--lib" && i + 1 < argc) explicit_lib_path = argv[++i];
    }

    if (spv_path.empty()) {
        fprintf(stderr, "Usage: %s --spirv <shader.spv> [--stage compute|fragment|vertex] [--core Mali-G615] [--emit lir|llvm-ir|isa-ir|isa-objc|bisect|all] [--pass <name>]\n", argv[0]);
        return 1;
    }

    std::ifstream ifs(spv_path, std::ios::binary);
    if (!ifs) {
        fprintf(stderr, "Failed to open SPIR-V file: %s\n", spv_path.c_str());
        return 1;
    }
    std::vector<uint8_t> spv_bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());

    std::string lib_path = resolve_so_path(explicit_lib_path, "libMali-Gxx_r55p0-00rel0.so", "/working_dir/c_f347e9e62c36d7c5/user_uploaded_files/ttl=63d/user_uploaded/libMali-Gxx_r55p0-00rel0.so");
    void* handle = dlopen(lib_path.c_str(), RTLD_NOW);
    if (!handle) {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 1;
    }

    struct link_map* lm = nullptr;
    dlinfo(handle, RTLD_DI_LINKMAP, &lm);
    g_base = lm->l_addr;

    g_module_print     = (module_print_fn)(g_base + 0x011ec350);
    g_func_print       = (func_print_fn)(g_base + 0x011ea330);
    g_mf_print         = (mf_print_fn)(g_base + 0x00ccca50);
    g_deserialize_mbs2 = (deserialize_mbs2_fn)(g_base + 0x001cada0);

    // 0. Install CMPBE LIR pass descriptor hooks (desc + 16 is fn)
    for (int i = 0; i < 40; ++i) {
        uintptr_t slot = g_base + g_lir_passes[i].desc_rva + 16;
        make_writable(slot, 8);
        g_lir_passes[i].orig_fn = *(LIRPassDescSlot::lir_fn_t*)slot;
        *(LIRPassDescSlot::lir_fn_t*)slot = g_lir_wrappers[i];
    }

    // 1. Install DummyModulePass vtable wrapper (vtable_ptr = 0x01950818 + 16, slot 18 = +0x90)
    uintptr_t dummy_slot = g_base + 0x01950818 + 16 + 18 * 8;
    make_writable(dummy_slot, 8);
    g_orig_dummy_run = *(dummy_run_fn*)dummy_slot;
    *(dummy_run_fn*)dummy_slot = wrapped_dummy_run;

    // 2. Install NewPM vtable wrappers (slot +16 is run)
    for (int i = 0; i < 28; ++i) {
        uintptr_t slot = g_base + g_npm_passes[i].vtable_rva + 16;
        make_writable(slot, 8);
        g_npm_passes[i].orig_fn = *(NewPMSlot::run_npm_fn*)slot;
        *(NewPMSlot::run_npm_fn*)slot = g_npm_wrappers[i];
    }

    // 3. Install StaticPM MachineFunctionPass vtable wrappers (vtable_ptr = base + 16, slot 19 = +0x98)
    for (int i = 0; i < 22; ++i) {
        uintptr_t slot = g_base + g_mf_passes[i].vtable_base_rva + 16 + 19 * 8;
        make_writable(slot, 8);
        g_mf_passes[i].orig_fn = *(MFPassSlot::run_mf_fn*)slot;
        *(MFPassSlot::run_mf_fn*)slot = g_mf_wrappers[i];
    }

    // 4. Install GOT wrapper for cmpbe_v2_compile_multiple_shaders at 0x01967ec0
    uintptr_t got_multi = g_base + 0x01967ec0;
    make_writable(got_multi, 8);
    g_orig_compile_multi = *(compile_multi_fn*)got_multi;
    *(compile_multi_fn*)got_multi = wrapped_compile_multi;

    auto compile_fn = (malioc_compile_fn)dlsym(handle, "malioc_compile");

    // Normalize SPIR-V 1.6 headers and Vulkan 1.3 capabilities (DemoteToHelperInvocation=5379,
    // RuntimeDescriptorArray=5302, ShaderNonUniform=5301) for offline malioc_compile ingestion
    if (spv_bytes.size() >= 20 && (spv_bytes.size() % 4) == 0) {
        uint32_t* words = reinterpret_cast<uint32_t*>(spv_bytes.data());
        size_t nwords = spv_bytes.size() / 4;
        if (words[0] == 0x07230203 && words[1] > 0x00010500) {
            words[1] = 0x00010500;
        }
        size_t idx = 5;
        while (idx < nwords) {
            uint32_t wc = words[idx] >> 16;
            uint32_t op = words[idx] & 0xFFFFu;
            if (wc == 0 || idx + wc > nwords) break;
            if (op == 17 && wc == 2) { // OpCapability
                uint32_t cap = words[idx + 1];
                if (cap == 5379 || cap == 5301 || cap == 5302 || cap == 5303 || cap == 4423) {
                    words[idx + 1] = 1; // Shader
                }
            } else if (op == 268 && wc == 1) { // OpDemoteToHelperInvocation -> OpKill (252)
                words[idx] = (1u << 16) | 252u;
            }
            idx += wc;
        }
    }

    std::string len_str = std::to_string(spv_bytes.size());
    const char* args[] = {
        "compiler_type", "openglessl",
        "spirv", "true",
        "shader_type", stage.c_str(),
        "spirv_binary_length", len_str.c_str(),
        "spirv_entrypoint_name", "main"
    };

    MaliocInput in{};
    in.shader_source = spv_bytes.data();
    in.argc = 10;
    in.argv = args;
    in.core_name = core.c_str();
    in.core_revision = "r0p0";

    MaliocOutput out{};
    int rc = compile_fn(&in, &out);
    if (out.err_count > 0 && out.errors) {
        for (uint32_t i = 0; i < out.err_count; ++i) {
            if (out.errors[i]) fprintf(stderr, "[malioc error] %s\n", out.errors[i]);
        }
    }
    return rc;
}