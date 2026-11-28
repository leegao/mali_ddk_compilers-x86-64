#include "diff_case.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unordered_map>

// ABI-compatible with oracle_runtime's AOTCPUState.
struct alignas(16) AOTCPUState {
    uint64_t    x[31]{};
    uint64_t    sp = 0;
    uint64_t    pc = 0;
    uint64_t    tpidr_el0 = 0;
    __uint128_t v[32]{};
};

static_assert(sizeof(AOTCPUState) == sizeof(DiffCPUState),
              "AOTCPUState and DiffCPUState layout must match");

using JitInitFn = int (*)(const char* so_path, const char* cache_dir);
using JitCompileSubgraphFn = int (*)(
    uint64_t root_rva,
    int max_batch_funcs,
    int max_depth,
    int (*query_rva_status)(uint64_t rva, void* user),
    void (*on_compiled)(uint64_t rva, void* fn_ptr, const char* fn_name, uint32_t fn_size, void* user),
    void* user);
using LiftedFn = void (*)(AOTCPUState*);

namespace {

struct UnitContext {
    std::unordered_map<uint64_t, LiftedFn> fn_table;
    JitCompileSubgraphFn compile_fn = nullptr;
    int max_funcs = 16;
    int max_depth = 2;
    uint64_t bump_base = 0x800000000ULL;
    size_t bump_size = 0x04000000ULL; // 64 MiB scratch heap if guest calls malloc
    size_t bump_cursor = 0;
    bool bump_mapped = false;
};

UnitContext g_ctx;

int query_rva_status_cb(uint64_t rva, void* /*user*/) {
    return g_ctx.fn_table.count(rva) ? 1 : 0;
}

void on_compiled_cb(uint64_t rva, void* fn_ptr, const char* /*fn_name*/, uint32_t /*fn_size*/, void* /*user*/) {
    if (fn_ptr) {
        g_ctx.fn_table[rva] = reinterpret_cast<LiftedFn>(fn_ptr);
    }
}

uint64_t unit_bump_alloc(size_t sz, size_t align) {
    if (!g_ctx.bump_mapped) {
        if (!diff_map_fixed(g_ctx.bump_base, g_ctx.bump_size, PROT_READ | PROT_WRITE)) return 0;
        g_ctx.bump_mapped = true;
    }
    if (align < 16) align = 16;
    size_t off = (g_ctx.bump_cursor + align - 1) & ~(align - 1);
    if (off + sz > g_ctx.bump_size) return 0;
    g_ctx.bump_cursor = off + sz;
    return g_ctx.bump_base + off;
}

} // namespace

// Runtime hooks expected by JIT-compiled .so modules (exported via -rdynamic).
extern "C" {

uint64_t g_aot_so_trace_bb_target = 0;

void aot_so_trace_bb(uint64_t /*fn_va*/, uint64_t /*bb_va*/, AOTCPUState* /*cpu*/) {}
void aot_so_trace_fn_enter(uint64_t /*fn_va*/, const char* /*name*/, AOTCPUState* /*cpu*/) {}
void aot_so_trace_fn_exit(uint64_t /*fn_va*/, const char* /*name*/, AOTCPUState* /*cpu*/) {}
void aot_so_warn_jt_miss(uint64_t fn_va, uint64_t br_va, uint64_t idx, uint64_t count) {
    std::fprintf(stderr, "[AOT_UNIT] jt_miss fn=0x%llx br=0x%llx idx=0x%llx count=%llu\n",
                 static_cast<unsigned long long>(fn_va),
                 static_cast<unsigned long long>(br_va),
                 static_cast<unsigned long long>(idx),
                 static_cast<unsigned long long>(count));
}
void mali_jit_on_enter(uint64_t /*rva*/, uint64_t /*lr*/) {}

void mali_aot_indirect_call(AOTCPUState* cpu, uint64_t target_va) {
    if (target_va < DIFF_IMAGE_BASE) {
        std::fprintf(stderr, "[AOT_UNIT] Unhandled external indirect call to 0x%llx\n",
                     static_cast<unsigned long long>(target_va));
        std::exit(2);
    }
    uint64_t rva = target_va - DIFF_IMAGE_BASE;
    auto it = g_ctx.fn_table.find(rva);
    if (it == g_ctx.fn_table.end() && g_ctx.compile_fn) {
        g_ctx.compile_fn(rva, g_ctx.max_funcs, g_ctx.max_depth,
                         query_rva_status_cb, on_compiled_cb, nullptr);
        it = g_ctx.fn_table.find(rva);
    }
    if (it == g_ctx.fn_table.end() || !it->second) {
        std::fprintf(stderr, "[AOT_UNIT] Failed to JIT indirect call target rva=0x%llx\n",
                     static_cast<unsigned long long>(rva));
        std::exit(2);
    }
    it->second(cpu);
}

void mali_aot_dispatch_plt(AOTCPUState* /*cpu*/, const char* sym) {
    std::fprintf(stderr, "[AOT_UNIT] Unhandled PLT call in unit harness: %s\n", sym ? sym : "<null>");
    std::exit(3);
}

uint64_t __mali_guest_malloc(uint64_t sz) { return unit_bump_alloc(sz, 16); }
uint64_t __mali_guest_calloc(uint64_t n, uint64_t sz) {
    uint64_t p = unit_bump_alloc(n * sz, 16);
    if (p && n * sz > 0) std::memset(reinterpret_cast<void*>(p), 0, n * sz);
    return p;
}
uint64_t __mali_guest_realloc(uint64_t old_p, uint64_t sz) {
    uint64_t p = unit_bump_alloc(sz, 16);
    if (p && old_p && sz > 0) std::memcpy(reinterpret_cast<void*>(p), reinterpret_cast<const void*>(old_p), sz);
    return p;
}
uint64_t __mali_guest_aligned_alloc(uint64_t align, uint64_t sz) { return unit_bump_alloc(sz, align); }
void __mali_guest_free(uint64_t /*p*/) {}

} // extern "C"

int main(int argc, char** argv) {
    DiffArgs args;
    if (!diff_parse_args(argc, argv, &args)) return 1;
    if (!args.jit_lib_path) {
        std::fprintf(stderr, "Required for aot_unit_runner: --jit-lib <path/to/libmali_jit.so>\n");
        return 1;
    }

    g_ctx.max_funcs = args.max_funcs;
    g_ctx.max_depth = args.max_depth;

    if (!diff_map_elf_so(args.so_path, DIFF_IMAGE_BASE, /*allow_exec=*/false)) return 1;
    if (!diff_setup_guest_memory(&args)) return 1;

    void* jit_dl = dlopen(args.jit_lib_path, RTLD_NOW | RTLD_LOCAL);
    if (!jit_dl) {
        std::fprintf(stderr, "[AOT_UNIT] dlopen(%s) failed: %s\n", args.jit_lib_path, dlerror());
        return 1;
    }
    auto init_fn = reinterpret_cast<JitInitFn>(dlsym(jit_dl, "mali_jit_init_session"));
    g_ctx.compile_fn = reinterpret_cast<JitCompileSubgraphFn>(dlsym(jit_dl, "mali_jit_compile_subgraph"));
    if (!init_fn || !g_ctx.compile_fn) {
        std::fprintf(stderr, "[AOT_UNIT] Missing mali_jit_* symbols in %s\n", args.jit_lib_path);
        return 1;
    }

    const char* cache_dir = args.cache_dir ? args.cache_dir : ".diff_jit_cache";
    if (init_fn(args.so_path, cache_dir) != 0) {
        std::fprintf(stderr, "[AOT_UNIT] mali_jit_init_session failed\n");
        return 1;
    }

    int n = g_ctx.compile_fn(args.rva, args.max_funcs, args.max_depth,
                             query_rva_status_cb, on_compiled_cb, nullptr);
    auto it = g_ctx.fn_table.find(args.rva);
    if (n < 0 || it == g_ctx.fn_table.end() || !it->second) {
        std::fprintf(stderr, "[AOT_UNIT] Failed to compile rva=0x%llx (rc=%d)\n",
                     static_cast<unsigned long long>(args.rva), n);
        return 1;
    }

    AOTCPUState cpu{};
    std::memcpy(&cpu, &args.init_cpu, sizeof(cpu));
    cpu.pc = DIFF_IMAGE_BASE + args.rva;

    it->second(&cpu);

    DiffCPUState out{};
    std::memcpy(&out, &cpu, sizeof(out));
    diff_write_json_result(stdout, "aot", args.rva, &out, &args);
    return 0;
}
