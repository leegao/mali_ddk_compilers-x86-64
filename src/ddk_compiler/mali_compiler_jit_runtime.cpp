#include "mali_icd_internal.h"
#include "generated/r54p3_debug_symbols.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/mman.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern "C" bool mali_dispatch_synth_plt_va(AOTCPUState* cpu, uint64_t target_va);
extern "C" __attribute__((weak)) bool r54p3_try_dispatch_pass_hook(AOTCPUState* cpu, uint64_t target_va);

#ifndef MALI_AOT_NO_JIT
// Runtime On-Demand JIT Dispatcher & Incremental Seed Profile Recorder
namespace {

typedef void (*MaliJitFn)(AOTCPUState*);
typedef int (*PFN_mali_jit_init_session)(const char* so_path, const char* cache_dir);
typedef uint64_t (*PFN_mali_jit_find_func_start)(uint64_t rva);
typedef int (*PFN_mali_jit_get_func_info)(uint64_t rva, const char** out_name, uint32_t* out_size);
typedef int (*PFN_mali_jit_compile_subgraph)(
    uint64_t root_rva,
    int max_batch_funcs,
    int max_depth,
    int (*query_rva_status)(uint64_t rva, void* user),
    void (*on_compiled)(uint64_t rva, void* fn_ptr, const char* fn_name, uint32_t fn_size, void* user),
    void* user);

struct MaliJitFastSlot {
    std::atomic<uint64_t>  va{0};
    std::atomic<MaliJitFn> fn{nullptr};
};

// 131,072-slot (2 MiB) lock-free open-addressed hash table for O(1) JIT dispatch
static constexpr size_t kMaliJitFastCacheSize = 1ULL << 17;
static MaliJitFastSlot g_jit_fast_cache[kMaliJitFastCacheSize];

struct MaliJitProfileEntry {
    uint64_t              rva = 0;
    std::string           name;
    uint32_t              fn_size = 0;
    std::atomic<uint64_t> hits{0};
    std::atomic<uint64_t> first_lr{0};
    std::atomic<uint64_t> caller_rva{0};
};

static std::mutex g_jit_mtx;
static std::mutex& jit_prof_mtx() {
    static auto* m = new std::mutex();
    return *m;
}
static std::unordered_map<uint64_t, std::unique_ptr<MaliJitProfileEntry>>& jit_profile_map() {
    static auto* m = new std::unordered_map<uint64_t, std::unique_ptr<MaliJitProfileEntry>>();
    return *m;
}
static std::unordered_set<uint64_t> g_jit_compiled_rvas;
static std::unordered_set<uint64_t> g_jit_failed_rvas;
static void* g_icd_self_handle = nullptr;
static void* g_jit_lib_handle = nullptr;
static bool  g_jit_lib_tried = false;
static PFN_mali_jit_init_session     g_pfn_jit_init = nullptr;
static PFN_mali_jit_find_func_start  g_pfn_jit_find_start = nullptr;
static PFN_mali_jit_get_func_info    g_pfn_jit_get_info = nullptr;
static PFN_mali_jit_compile_subgraph g_pfn_jit_compile_subgraph = nullptr;
static std::atomic<uint32_t> g_jit_batches_compiled{0};
static std::atomic<uint32_t> g_jit_funcs_compiled{0};
static std::atomic<uint32_t> g_jit_unique_funcs_executed{0};
static std::atomic<uint64_t> g_jit_total_calls_executed{0};

static inline MaliJitFn mali_jit_lookup_fast(uint64_t target_va) {
    uint32_t h = static_cast<uint32_t>(((target_va - IMAGE_BASE) >> 2) * 0x9E3779B1U) & (kMaliJitFastCacheSize - 1);
    for (size_t probe = 0; probe < 16; ++probe) {
        uint32_t slot = (h + probe) & (kMaliJitFastCacheSize - 1);
        uint64_t cur_va = g_jit_fast_cache[slot].va.load(std::memory_order_acquire);
        if (cur_va == target_va) {
            return g_jit_fast_cache[slot].fn.load(std::memory_order_acquire);
        }
        if (cur_va == 0ULL) {
            return nullptr;
        }
    }
    return nullptr;
}

extern "C" void mali_trace_mark_jit_rva(uint32_t rva) __attribute__((weak));

static inline void mali_jit_insert_fast(uint64_t target_va, MaliJitFn fn) {
    if (mali_trace_mark_jit_rva && target_va >= IMAGE_BASE && target_va < IMAGE_BASE + 0x20000000ULL) {
        mali_trace_mark_jit_rva(static_cast<uint32_t>(target_va - IMAGE_BASE));
    }
    if (!fn || target_va == 0) return;
    uint32_t h = static_cast<uint32_t>(((target_va - IMAGE_BASE) >> 2) * 0x9E3779B1U) & (kMaliJitFastCacheSize - 1);
    for (size_t probe = 0; probe < kMaliJitFastCacheSize; ++probe) {
        uint32_t slot = (h + probe) & (kMaliJitFastCacheSize - 1);
        uint64_t cur_va = g_jit_fast_cache[slot].va.load(std::memory_order_relaxed);
        if (cur_va == target_va || cur_va == 0ULL) {
            g_jit_fast_cache[slot].fn.store(fn, std::memory_order_release);
            g_jit_fast_cache[slot].va.store(target_va, std::memory_order_release);
            return;
        }
    }
}

static void mali_jit_ensure_self_global_locked() {
    if (g_icd_self_handle) return;
    Dl_info dli{};
    if (dladdr(reinterpret_cast<void*>(&mali_jit_dispatch), &dli) && dli.dli_fname) {
        g_icd_self_handle = dlopen(dli.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_GLOBAL);
    }
    if (!g_icd_self_handle) {
        g_icd_self_handle = RTLD_DEFAULT;
    }
}

static MaliJitFn mali_jit_lookup_aot_symbol_locked(uint64_t rva) {
    mali_jit_ensure_self_global_locked();
    char sym[32];
    std::snprintf(sym, sizeof(sym), "aot_sub_%08" PRIx64, rva);
    void* p = dlsym(g_icd_self_handle, sym);
    return reinterpret_cast<MaliJitFn>(p);
}

static bool mali_jit_ensure_loaded_locked() {
    if (g_pfn_jit_compile_subgraph) return true;
    if (g_jit_lib_tried) return false;
    g_jit_lib_tried = true;

    const char* dis_env = std::getenv("MALI_AOT_DISABLE_JIT");
    if (dis_env && dis_env[0] && std::strcmp(dis_env, "0") != 0) {
        return false;
    }

    mali_jit_ensure_self_global_locked();

    std::string icd_dir;
    Dl_info dli{};
    if (dladdr(reinterpret_cast<void*>(&mali_jit_dispatch), &dli) && dli.dli_fname) {
        std::string p(dli.dli_fname);
        size_t sl = p.find_last_of('/');
        if (sl != std::string::npos) icd_dir = p.substr(0, sl);
    }

    std::vector<std::string> cands;
    if (const char* env_lib = std::getenv("MALI_AOT_JIT_LIB")) {
        if (env_lib[0]) cands.push_back(env_lib);
    }
    if (!icd_dir.empty()) {
        cands.push_back(icd_dir + "/libmali_jit.so");
        cands.push_back(icd_dir + "/aot/libmali_jit.so");
        cands.push_back(icd_dir + "/../aot/libmali_jit.so");
        cands.push_back(icd_dir + "/../libmali_jit.so");
    }
    cands.push_back("build-x86-64/aot/libmali_jit.so");
    cands.push_back("build-x86-64/libmali_jit.so");
    cands.push_back("./libmali_jit.so");

    for (const auto& c : cands) {
        g_jit_lib_handle = dlopen(c.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (g_jit_lib_handle) break;
    }
    if (!g_jit_lib_handle) {
        std::fprintf(stderr, "[MALI_JIT] Warning: Could not dlopen libmali_jit.so (%s)\n", dlerror());
        return false;
    }

    g_pfn_jit_init = reinterpret_cast<PFN_mali_jit_init_session>(dlsym(g_jit_lib_handle, "mali_jit_init_session"));
    g_pfn_jit_find_start = reinterpret_cast<PFN_mali_jit_find_func_start>(dlsym(g_jit_lib_handle, "mali_jit_find_func_start"));
    g_pfn_jit_get_info = reinterpret_cast<PFN_mali_jit_get_func_info>(dlsym(g_jit_lib_handle, "mali_jit_get_func_info"));
    g_pfn_jit_compile_subgraph = reinterpret_cast<PFN_mali_jit_compile_subgraph>(dlsym(g_jit_lib_handle, "mali_jit_compile_subgraph"));

    if (!g_pfn_jit_init || !g_pfn_jit_compile_subgraph) {
        std::fprintf(stderr, "[MALI_JIT] Warning: libmali_jit.so missing entrypoints\n");
        g_pfn_jit_compile_subgraph = nullptr;
        return false;
    }

    if (g_aot_rt.mapper.loaded_from_embedded && g_aot_rt.mapper.embedded_text_stripped) {
        std::fprintf(stderr,
            "[MALI_JIT] Warning: guest driver was loaded from a .text-stripped embedded image; "
            "JIT disassembly is unavailable (set MALI_AOT_DRIVER_SO to a full on-disk .so or rebuild with MALI_ORACLE_FULL_CLOSURE=OFF).\n");
        g_pfn_jit_compile_subgraph = nullptr;
        return false;
    }
    const char* so_path = !g_aot_rt.mapper.so_path_loaded.empty()
                              ? g_aot_rt.mapper.so_path_loaded.c_str()
                              : mali_oracle::get_ddk_profile().default_so_path;
    const auto& prof = mali_oracle::get_ddk_profile();
    const char* cache_root = std::getenv("MALI_AOT_JIT_CACHE");
    if (!cache_root || !cache_root[0]) cache_root = ".mali_jit_cache";
    mkdir(cache_root, 0755);
    std::string isolated_cache = std::string(cache_root) + "/" + prof.ddk_tag + "_" + prof.build_id_short;
    mkdir(isolated_cache.c_str(), 0755);

    if (g_pfn_jit_init(so_path, isolated_cache.c_str()) != 0) {
        g_pfn_jit_compile_subgraph = nullptr;
        return false;
    }
    return true;
}

static MaliJitProfileEntry* mali_jit_get_or_create_profile_entry(uint64_t rva, const char* fn_name = nullptr, uint32_t fn_size = 0) {
    std::lock_guard<std::mutex> lk(jit_prof_mtx());
    auto& prof_map = jit_profile_map();
    auto it = prof_map.find(rva);
    if (it != prof_map.end()) return it->second.get();

    auto ent = std::make_unique<MaliJitProfileEntry>();
    ent->rva = rva;
    ent->fn_size = fn_size;
    const char* dbg = mali_oracle::get_ddk_profile().has_debug_symbols ? r54p3_lookup_debug_symbol_by_va(IMAGE_BASE + rva) : nullptr;
    if (dbg && dbg[0] && std::strncmp(dbg, "sub_", 4) != 0) {
        ent->name = dbg;
    } else if (fn_name && fn_name[0]) {
        ent->name = fn_name;
    } else if (dbg && dbg[0]) {
        ent->name = dbg;
    } else {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "sub_%08" PRIx64, rva);
        ent->name = buf;
    }
    MaliJitProfileEntry* raw = ent.get();
    prof_map[rva] = std::move(ent);
    return raw;
}

static int jit_query_rva_status_cb(uint64_t rva, void* /*user*/) {
    if (g_jit_compiled_rvas.count(rva)) return 1;
    if (mali_jit_lookup_aot_symbol_locked(rva) != nullptr) return 2;
    return 0;
}

static void jit_on_compiled_cb(uint64_t rva, void* fn_ptr, const char* fn_name, uint32_t fn_size, void* /*user*/) {
    MaliJitFn fn = reinterpret_cast<MaliJitFn>(fn_ptr);
    g_jit_compiled_rvas.insert(rva);
    mali_jit_get_or_create_profile_entry(rva, fn_name, fn_size);
    mali_jit_insert_fast(IMAGE_BASE + rva, fn);
    g_jit_funcs_compiled.fetch_add(1, std::memory_order_relaxed);
}

static MaliJitFn mali_jit_get_or_compile(AOTCPUState* cpu, uint64_t target_va) {
    if (target_va < IMAGE_BASE || target_va >= IMAGE_BASE + 0x04000000ULL) return nullptr;
    uint64_t rva = target_va - IMAGE_BASE;

    std::lock_guard<std::mutex> lk(g_jit_mtx);
    if (MaliJitFn cached = mali_jit_lookup_fast(target_va)) {
        return cached;
    }
    if (g_jit_failed_rvas.count(rva)) {
        return nullptr;
    }

    // Check if symbol is already compiled in r54p3_lifted.o
    if (MaliJitFn aot_fn = mali_jit_lookup_aot_symbol_locked(rva)) {
        mali_jit_insert_fast(target_va, aot_fn);
        return aot_fn;
    }

    // Save/pause DT_INIT_ARRAY SIGSEGV guard during JIT compilation
    sig_atomic_t saved_ia_guard = g_mali_ia_sigsegv_guard;
    g_mali_ia_sigsegv_guard = 0;

    if (!mali_jit_ensure_loaded_locked()) {
        g_mali_ia_sigsegv_guard = saved_ia_guard;
        // Phase 0 fallback: still record the missing function in unhandled_jit.txt
        mali_jit_get_or_create_profile_entry(rva);
        mali_jit_on_enter(cpu, rva);
        g_jit_failed_rvas.insert(rva);
        return nullptr;
    }

    int batch_max = 128;
    if (const char* bm = std::getenv("MALI_AOT_JIT_BATCH_MAX")) {
        if (bm[0]) batch_max = std::max(1, std::atoi(bm));
    } else if (const char* single_env = std::getenv("MALI_AOT_JIT_SINGLE")) {
        if (single_env[0] && std::strcmp(single_env, "0") != 0) batch_max = 1;
    }
    int batch_depth = (batch_max == 1) ? 0 : 3;
    if (const char* bd = std::getenv("MALI_AOT_JIT_DEPTH")) {
        if (bd[0]) batch_depth = std::max(0, std::atoi(bd));
    }

    int count = g_pfn_jit_compile_subgraph(rva, batch_max, batch_depth, &jit_query_rva_status_cb, &jit_on_compiled_cb, nullptr);
    g_mali_ia_sigsegv_guard = saved_ia_guard;

    if (count > 0) {
        g_jit_batches_compiled.fetch_add(1, std::memory_order_relaxed);
    }

    if (MaliJitFn fn = mali_jit_lookup_fast(target_va)) {
        return fn;
    }
    if (g_pfn_jit_find_start) {
        uint64_t fst = g_pfn_jit_find_start(rva);
        if (fst != 0 && fst != rva) {
            if (MaliJitFn fn = mali_jit_lookup_fast(IMAGE_BASE + fst)) {
                mali_jit_insert_fast(target_va, fn);
                return fn;
            }
        }
    }

    g_jit_failed_rvas.insert(rva);
    return nullptr;
}

static void write_merged_seed_file(const char* seed_path, const std::vector<const MaliJitProfileEntry*>& executed) {
    if (!seed_path || !seed_path[0]) return;
    std::map<uint64_t, std::string> seeds;
    bool file_exists = false;
    {
        std::ifstream in(seed_path);
        file_exists = static_cast<bool>(in);
        std::string line;
        while (std::getline(in, line)) {
            size_t p = 0;
            while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) p++;
            if (p >= line.size() || line[p] == '#') continue;
            char* endp = nullptr;
            uint64_t v = std::strtoull(line.c_str() + p, &endp, 0);
            if (endp != line.c_str() + p && v != 0) {
                if (v >= IMAGE_BASE) v -= IMAGE_BASE;
                std::string comment;
                size_t cpos = line.find('#');
                if (cpos != std::string::npos) comment = line.substr(cpos + 1);
                seeds[v] = comment;
            }
        }
    }
    bool set_changed = !file_exists;
    for (const auto* e : executed) {
        if (!seeds.count(e->rva)) {
            seeds[e->rva] = " " + e->name + " (hits=" + std::to_string(e->hits.load(std::memory_order_relaxed)) + ")";
            set_changed = true;
        }
    }
    if (!set_changed) return;
    std::ofstream out(seed_path);
    if (!out) return;
    out << "# Incremental AOT Seed Profile for libGLES_mali.so (" << seeds.size() << " functions)\n";
    out << "# <rva> # <name> (hits)\n";
    for (const auto& kv : seeds) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "0x%08" PRIx64, kv.first);
        out << buf << " #" << (kv.second.empty() ? " seed" : kv.second) << "\n";
    }
}

} // namespace

static void mali_jit_dump_profile_impl(bool print_summary) {
    static std::mutex s_dump_mtx;
    std::lock_guard<std::mutex> dump_lk(s_dump_mtx);

    std::vector<const MaliJitProfileEntry*> executed;
    {
        std::lock_guard<std::mutex> lk(jit_prof_mtx());
        for (const auto& kv : jit_profile_map()) {
            if (kv.second->hits.load(std::memory_order_relaxed) > 0) {
                executed.push_back(kv.second.get());
            }
        }
    }
    if (executed.empty()) return;

    std::sort(executed.begin(), executed.end(), [](const MaliJitProfileEntry* a, const MaliJitProfileEntry* b) {
        return a->rva < b->rva;
    });

    const auto& prof = mali_oracle::get_ddk_profile();
    const char* prof_env = std::getenv("MALI_AOT_JIT_PROFILE");
    const char* prof_path = (prof_env && prof_env[0]) ? prof_env : prof.unhandled_jit_path;

    auto write_profile_file = [&](const char* path) {
        // Merge with any existing entries on disk so unhandled_jit.txt is idempotent & cumulative
        struct DiskRow {
            std::string name;
            uint64_t hits = 0;
            uint64_t first_lr = 0;
            uint64_t caller_rva = 0;
        };
        std::map<uint64_t, DiskRow> rows;
        {
            std::ifstream in(path);
            std::string line;
            while (std::getline(in, line)) {
                if (line.empty() || line[0] == '#') continue;
                std::istringstream iss(line);
                std::vector<std::string> toks;
                std::string tok;
                while (iss >> tok) toks.push_back(std::move(tok));
                if (toks.size() >= 5) {
                    uint64_t r = std::strtoull(toks[0].c_str(), nullptr, 0);
                    if (r >= IMAGE_BASE) r -= IMAGE_BASE;
                    if (r != 0 && r < 0x04000000ULL) {
                        uint64_t hits_v = std::strtoull(toks[toks.size() - 3].c_str(), nullptr, 10);
                        uint64_t lr_v = std::strtoull(toks[toks.size() - 2].c_str(), nullptr, 0);
                        uint64_t caller_v = std::strtoull(toks[toks.size() - 1].c_str(), nullptr, 0);
                        std::string name_s = toks[1];
                        for (size_t ti = 2; ti + 3 < toks.size(); ++ti) {
                            name_s += " ";
                            name_s += toks[ti];
                        }
                        rows[r] = {std::move(name_s), hits_v, lr_v, caller_v};
                    }
                }
            }
        }
        for (const auto* e : executed) {
            std::string clean_name = e->name;
            for (char& ch : clean_name) {
                if (ch == '\n' || ch == '\r') ch = ' ';
            }
            rows[e->rva] = {
                std::move(clean_name),
                e->hits.load(std::memory_order_relaxed),
                e->first_lr.load(std::memory_order_relaxed),
                e->caller_rva.load(std::memory_order_relaxed)
            };
        }
        std::ofstream out(path);
        if (!out) return;
        out << "# <rva> <name> <hits> <first_lr> <caller_rva>\n";
        for (const auto& kv : rows) {
            char hdr[32];
            std::snprintf(hdr, sizeof(hdr), "0x%08" PRIx64, kv.first);
            char tail[128];
            std::snprintf(tail, sizeof(tail), " %-8" PRIu64 " 0x%08" PRIx64 " 0x%08" PRIx64 "\n",
                          kv.second.hits, kv.second.first_lr, kv.second.caller_rva);
            out << hdr << ' ' << kv.second.name;
            if (kv.second.name.size() < 40) {
                out << std::string(40 - kv.second.name.size(), ' ');
            }
            out << tail;
        }
    };

    if (prof_path && prof_path[0]) {
        write_profile_file(prof_path);
    }
    if (prof.has_r54p3_icd_bss_init && prof_path && std::strcmp(prof_path, "build-x86-64/unhandled_jit.txt") != 0) {
        write_profile_file("build-x86-64/unhandled_jit.txt");
    }

    const char* auto_seed = std::getenv("MALI_AOT_AUTO_UPDATE_SEEDS");
    if (!auto_seed || std::strcmp(auto_seed, "0") != 0) {
        if (prof.aot_seeds_path && prof.aot_seeds_path[0]) {
            write_merged_seed_file(prof.aot_seeds_path, executed);
        }
    }

    if (print_summary && (mali_icd_log_enabled() || std::getenv("MALI_AOT_JIT_LOG"))) {
        std::fprintf(stderr,
                     "================================================================================\n"
                     " [MALI_JIT] Runtime JIT & Incremental Seed Profile Summary:\n"
                     "   JIT Batches Compiled       : %u\n"
                     "   JIT Functions Compiled     : %u\n"
                     "   Unique JIT Funcs Executed  : %zu\n"
                     "   Total JIT Function Calls   : %" PRIu64 "\n"
                     "   Profile Output             : %s (and aot_seeds.txt)\n"
                     "================================================================================\n",
                     g_jit_batches_compiled.load(),
                     g_jit_funcs_compiled.load(),
                     executed.size(),
                     g_jit_total_calls_executed.load(),
                     prof_path);
    }
}

extern "C" void mali_jit_on_enter(AOTCPUState* cpu, uint64_t rva) {
    if (rva >= IMAGE_BASE) rva -= IMAGE_BASE;
    MaliJitProfileEntry* ent = mali_jit_get_or_create_profile_entry(rva);
    uint64_t h = ent->hits.fetch_add(1, std::memory_order_relaxed) + 1;
    g_jit_total_calls_executed.fetch_add(1, std::memory_order_relaxed);
    if (h == 1) {
        uint64_t uniq = g_jit_unique_funcs_executed.fetch_add(1, std::memory_order_relaxed) + 1;
        uint64_t raw_lr = cpu ? cpu->x[30] : 0ULL;
        uint64_t lr_rva = (raw_lr >= IMAGE_BASE && raw_lr < IMAGE_BASE + 0x04000000ULL)
                              ? (raw_lr - IMAGE_BASE)
                              : raw_lr;
        uint64_t caller_rva = 0ULL;
        uint32_t depth = aot_so_get_stack_depth();
        if (depth > 0) {
            const AotSoStackFrame* fr = aot_so_get_stack_frame(depth - 1);
            if (fr && fr->fn_va >= IMAGE_BASE && fr->fn_va < IMAGE_BASE + 0x04000000ULL) {
                caller_rva = fr->fn_va - IMAGE_BASE;
            }
        }
        if (caller_rva == 0ULL && lr_rva < 0x04000000ULL) {
            caller_rva = g_pfn_jit_find_start ? g_pfn_jit_find_start(lr_rva) : lr_rva;
        }
        ent->first_lr.store(lr_rva, std::memory_order_relaxed);
        ent->caller_rva.store(caller_rva, std::memory_order_relaxed);
        if ((uniq % 256) == 0) {
            mali_jit_dump_profile_impl(false);
        }

        const char* jit_log = std::getenv("MALI_AOT_JIT_LOG");
        if (jit_log && jit_log[0] && std::strcmp(jit_log, "0") != 0) {
            std::fprintf(stderr, "[MALI_JIT_HIT] rva=0x%08" PRIx64 " name=%s first_lr=0x%08" PRIx64 " caller_rva=0x%08" PRIx64 "\n",
                         rva, ent->name.c_str(), lr_rva, caller_rva);
        }
    }
}

extern "C" void mali_jit_dump_profile() {
    mali_jit_dump_profile_impl(true);
}

__attribute__((destructor))
static void mali_jit_auto_dump_on_exit() {
    mali_jit_dump_profile();
}

static bool mali_jit_try_dispatch(AOTCPUState* cpu, uint64_t target_va) {
    if (target_va >= IMAGE_BASE && target_va < IMAGE_BASE + 0x04000000ULL) {
        if (MaliJitFn fn = mali_jit_lookup_fast(target_va)) {
            fn(cpu);
            return true;
        }
        if (MaliJitFn fn = mali_jit_get_or_compile(cpu, target_va)) {
            fn(cpu);
            return true;
        }
    }
    return false;
}

extern "C" void mali_jit_dispatch(AOTCPUState* cpu, uint64_t target_va) {
    if (mali_jit_try_dispatch(cpu, target_va)) return;
    aot_unhandled_plt(cpu, target_va);
}


#else
extern "C" void mali_jit_on_enter(AOTCPUState*, uint64_t) {}
extern "C" void mali_jit_dump_profile() {}
extern "C" void mali_jit_dispatch(AOTCPUState* cpu, uint64_t target_va) {
    aot_unhandled_plt(cpu, target_va);
}
#endif // MALI_AOT_NO_JIT

extern "C" void aot_unhandled_plt(AOTCPUState* cpu, uint64_t target_va) {
    if (target_va == mali_oracle::kSynthCtxMallocVA) {
        cpu->x[0] = guest_heap_alloc(static_cast<size_t>(cpu->x[0]), 16);
        return;
    }
    if (target_va == mali_oracle::kSynthCtxFreeVA) {
        guest_heap_free(cpu->x[0]);
        cpu->x[0] = 0;
        return;
    }
    if (target_va >= 0x7FFE0000ULL && target_va < 0x7FFE2000ULL &&
        r54p3_try_dispatch_pass_hook && r54p3_try_dispatch_pass_hook(cpu, target_va)) {
        return;
    }
    if (target_va >= LIBCPP_IMAGE_BASE && target_va < LIBCPP_IMAGE_BASE + 0x00400000ULL) {
        static thread_local int s_libcpp_depth = 0;
        if (s_libcpp_depth < 64) {
            struct Guard { int& d; Guard(int& x) : d(x) { ++d; } ~Guard() { --d; } } g(s_libcpp_depth);
            libcpp_indirect_dispatch(cpu, target_va);
            return;
        }
    }
    if (target_va >= IMAGE_BASE && target_va < IMAGE_BASE + 0x04000000ULL) {
        // Cross-DSO callbacks (e.g. libc++_shared.so std::__call_once -> libGLES_mali.so) and
        // address-taken lifted functions outside the primary indirect switch table: resolve
        // directly against exported aot_sub_<rva> symbols in the AOT binary (O(1) cached).
        using AotFn = void (*)(AOTCPUState*);
        static std::mutex s_dlsym_mu;
        static std::unordered_map<uint64_t, AotFn> s_dlsym_cache;
        AotFn fn = nullptr;
        {
            std::lock_guard<std::mutex> lk(s_dlsym_mu);
            auto it = s_dlsym_cache.find(target_va);
            if (it != s_dlsym_cache.end()) {
                fn = it->second;
            } else {
                char sym[40];
                std::snprintf(sym, sizeof(sym), "aot_sub_%08" PRIx64, target_va - IMAGE_BASE);
                fn = reinterpret_cast<AotFn>(::dlsym(RTLD_DEFAULT, sym));
                s_dlsym_cache.emplace(target_va, fn);
            }
        }
        if (fn) {
            fn(cpu);
            return;
        }
    }
#ifndef MALI_AOT_NO_JIT
    if (mali_jit_try_dispatch(cpu, target_va)) {
        return;
    }
#endif
    if (mali_dispatch_synth_plt_va(cpu, target_va)) {
        return;
    }
    if (mali_oracle::get_ddk_profile().has_r54p3_icd_bss_init) {
    if (target_va == IMAGE_BASE + 0x01c650d0ULL) {
        // cctx hash-table malloc callback (0x01c650d0: bti c; mov x0, x1; b malloc@PLT)
        size_t sz = static_cast<size_t>(cpu->x[1] ? cpu->x[1] : cpu->x[0]);
        void* p = std::calloc(1, std::max<size_t>(sz, 64));
        cpu->x[0] = reinterpret_cast<uint64_t>(p);
        return;
    }
    if (target_va == IMAGE_BASE + 0x01c650e0ULL) {
        // cctx hash-table free callback (0x01c650e0: bti c; b free@PLT)
        if (guest_heap_owns(cpu->x[0])) {
            guest_heap_free(cpu->x[0]);
        } else if (cpu->x[0] >= 0x10000ULL && cpu->x[0] < IMAGE_BASE) {
            std::free(reinterpret_cast<void*>(cpu->x[0]));
        }
        cpu->x[0] = 0;
        return;
    }
    if (target_va == IMAGE_BASE + 0x01c9ecb0ULL) {
        // Delegate indirect call to lifted cmpbe_v2_compile_multiple_shaders
        aot_cmpbe_v2_compile_multiple_shaders(cpu);
        return;
    }
    if (target_va == IMAGE_BASE + 0x01c9ec50ULL) {
        aot_cmpbe_v2_compile_single_shader(cpu);
        return;
    }
    if (target_va == IMAGE_BASE + 0x01c680b0ULL) {
        // cmemp_hoard_back_hmem_alloc(x0, x1=hunk*, x2=out_size*)
        auto* hunk = reinterpret_cast<uint64_t*>(cpu->x[1]);
        auto* out_sz = reinterpret_cast<uint64_t*>(cpu->x[2]);
        uint64_t sz = hunk[2];
        uint64_t p = guest_heap_alloc(std::max<size_t>(sz, 16));
        if (p) {
            hunk[1] = p;
            hunk[3] = p;
            if (out_sz) *out_sz = sz;
            cpu->x[0] = 0;
        } else {
            hunk[1] = 0;
            hunk[2] = 0;
            hunk[3] = 0;
            if (out_sz) *out_sz = 0;
            cpu->x[0] = 2;
        }
        return;
    }
    if (target_va == IMAGE_BASE + 0x01c68110ULL || target_va == IMAGE_BASE + 0x01c68130ULL) {
        // cmemp_hoard_back_hmem_commit / query
        auto* hunk = reinterpret_cast<uint64_t*>(cpu->x[1]);
        auto* out_sz = reinterpret_cast<uint64_t*>(cpu->x[2]);
        if (out_sz) *out_sz = hunk[2];
        cpu->x[0] = 0;
        return;
    }
    if (target_va == IMAGE_BASE + 0x01c68150ULL) {
        // cmemp_hoard_back_hmem_free(x0, x1=hunk*)
        auto* hunk = reinterpret_cast<uint64_t*>(cpu->x[1]);
        if (hunk && guest_heap_owns(hunk[1])) {
            guest_heap_free(hunk[1]);
            hunk[1] = 0;
            hunk[3] = 0;
        }
        cpu->x[0] = 0;
        return;
    }
    if (target_va == IMAGE_BASE + 0x01c68160ULL) {
        // cmemp_hoard_back_hmem_map
        auto* hunk = reinterpret_cast<uint64_t*>(cpu->x[1]);
        auto* out_map = reinterpret_cast<uint64_t*>(cpu->x[2]);
        if (out_map) {
            out_map[1] = hunk[1];
            out_map[2] = 0;
        }
        cpu->x[0] = 0;
        return;
    }
    if (target_va == IMAGE_BASE + 0x01c68180ULL ||
        target_va == IMAGE_BASE + 0x01c68190ULL ||
        target_va == IMAGE_BASE + 0x01c681a0ULL) {
        cpu->x[0] = 0;
        return;
    }
    if (target_va == IMAGE_BASE + 0x01c67af0ULL && aot_kbase_mem_alloc) {
        // cmemp_hoard_back_base_alloc(x0=kctx, x1=hunk*, x2=out_commit_sz*, x3=extent, x4=flags)
        auto* hunk = reinterpret_cast<uint64_t*>(cpu->x[1]);
        auto* out_sz = reinterpret_cast<uint64_t*>(cpu->x[2]);
        uint64_t va_pages = std::max<uint64_t>(1ULL, (hunk[2] + 4095ULL) >> 12);
        uint64_t commit_pages = out_sz ? ((std::max<uint64_t>(1ULL, *out_sz) + 4095ULL) >> 12) : va_pages;
        uint64_t flags = cpu->x[4] & 0xFFFF00003FFFFFFFULL;
        cpu->x[1] = va_pages;
        cpu->x[2] = commit_pages;
        cpu->x[3] = 0;
        cpu->x[4] = flags & ~0x10000ULL;
        cpu->x[5] = 0;
        cpu->x[6] = 0;
        cpu->x[7] = 0;
        aot_kbase_mem_alloc(cpu);
        uint64_t raw_va = cpu->x[0];
        hunk[3] = raw_va;
        if (raw_va == 0 || raw_va == ~0ULL) {
            hunk[1] = 0;
            hunk[2] = 0;
            if (out_sz) *out_sz = 0;
            cpu->x[0] = 3;
        } else {
            hunk[1] = raw_va & ~0xFFFULL;
            hunk[2] = va_pages << 12;
            if (out_sz) *out_sz = commit_pages << 12;
            cpu->x[0] = 0;
        }
        return;
    }
    if (target_va == IMAGE_BASE + 0x01c67c20ULL || target_va == IMAGE_BASE + 0x01c67c90ULL) {
        auto* hunk = reinterpret_cast<uint64_t*>(cpu->x[1]);
        auto* out_sz = reinterpret_cast<uint64_t*>(cpu->x[2]);
        if (out_sz) *out_sz = hunk[2];
        cpu->x[0] = 0;
        return;
    }
    if (target_va == IMAGE_BASE + 0x01ae2980ULL ||
        target_va == IMAGE_BASE + 0x01ae2220ULL ||
        target_va == IMAGE_BASE + 0x01c35540ULL ||
        (target_va >= IMAGE_BASE + 0x01c67ac0ULL && target_va <= IMAGE_BASE + 0x01c67ff0ULL)) {
        // Indirectly-called internal helpers not yet lifted in r54p3_lifted.o
        cpu->x[0] = 0;
        return;
    }
    } // has_r54p3_icd_bss_init
    if (g_host_vk_allocators.tryDispatch(cpu, target_va)) {
        return;
    }
    std::fprintf(stderr, "[MALI_ICD_ERROR] Unhandled indirect/PLT target VA: 0x%016lx LR=0x%016lx\n",
                 target_va, cpu->x[30]);
    std::abort();
}

extern "C" void aot_host_hle_dispatch(AOTCPUState* cpu, uint64_t target_va) {
    if (target_va == HLE_MALLOC_MAGIC) {
        size_t sz = static_cast<size_t>(cpu->x[1]);
        void* p = std::calloc(1, std::max<size_t>(sz, 16));
        cpu->x[0] = reinterpret_cast<uint64_t>(p);
        return;
    }
    if (target_va == HLE_FREE_MAGIC) {
        void* p = reinterpret_cast<void*>(cpu->x[1]);
        std::free(p);
        cpu->x[0] = 0;
        return;
    }
    if (target_va == HLE_VK_ALLOC_MAGIC) {
        size_t sz = static_cast<size_t>(cpu->x[1]);
        size_t align = std::max<size_t>(static_cast<size_t>(cpu->x[2]), sizeof(void*));
        void* p = nullptr;
        if (posix_memalign(&p, align, std::max<size_t>(sz, 16)) == 0 && p) {
            std::memset(p, 0, std::max<size_t>(sz, 16));
        }
        cpu->x[0] = reinterpret_cast<uint64_t>(p);
        return;
    }
    if (target_va == HLE_VK_FREE_MAGIC) {
        void* p = reinterpret_cast<void*>(cpu->x[1]);
        std::free(p);
        cpu->x[0] = 0;
        return;
    }
    if (target_va == HLE_TLSDESC_MAGIC) {
        uint64_t tls_ptr = cpu->x[0];
        cpu->x[0] = *reinterpret_cast<const uint64_t*>(tls_ptr + 8);
        return;
    }
    aot_indirect_dispatch(cpu, target_va);
}

MaliAotGlobalRuntime g_aot_rt;

MaliThreadGuestContext& maliGetThreadGuestContext() {
    thread_local MaliThreadGuestContext tctx;
    tctx.ensureAllocated(reinterpret_cast<uint64_t>(g_aot_rt.tls_mem));
    return tctx;
}

struct MaliBionicPthreadLaunchArg {
    uint64_t guest_fn_va;
    uint64_t guest_arg;
};

static void* mali_bionic_pthread_trampoline(void* raw) {
    auto* launch = static_cast<MaliBionicPthreadLaunchArg*>(raw);
    uint64_t fn_va = launch->guest_fn_va;
    uint64_t arg   = launch->guest_arg;
    delete launch;

    if (!fn_va) return nullptr;

    constexpr size_t kThreadStackSize = 1ULL << 20; // 1 MiB
    uint8_t* stack = static_cast<uint8_t*>(mmap(nullptr, kThreadStackSize,
                                                PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (!stack || stack == MAP_FAILED) return nullptr;
    uint8_t* tls   = static_cast<uint8_t*>(mmap(nullptr, 4096,
                                                PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    AOTCPUState tcpu{};
    tcpu.sp        = reinterpret_cast<uint64_t>(stack + kThreadStackSize - 0x1000);
    tcpu.x[29]     = tcpu.sp;
    tcpu.tpidr_el0 = (tls && tls != MAP_FAILED) ? reinterpret_cast<uint64_t>(tls) : 0ULL;
    tcpu.x[0]      = arg;
    tcpu.x[30]     = 0xDEAD0000ULL;
    if (tls && tls != MAP_FAILED) {
        *reinterpret_cast<uint64_t*>(tls + 0x28) = BIONIC_STACK_GUARD_CANARY;
    }

    aot_indirect_dispatch(&tcpu, fn_va);
    uint64_t ret = tcpu.x[0];
    munmap(stack, kThreadStackSize);
    if (tls && tls != MAP_FAILED) munmap(tls, 4096);
    return reinterpret_cast<void*>(ret);
}

extern "C" {
__attribute__((visibility("default"), weak, used))
int __mali_bionic_pthread_create(uint64_t thread_out_va, uint64_t /*attr_va*/, uint64_t start_routine_va, uint64_t arg) {
    pthread_t host_tid = 0;
    auto* launch = new MaliBionicPthreadLaunchArg{start_routine_va, arg};
    int rc = pthread_create(&host_tid, nullptr, &mali_bionic_pthread_trampoline, launch);
    if (rc != 0) {
        delete launch;
        return rc;
    }
    if (thread_out_va) {
        *reinterpret_cast<uint64_t*>(thread_out_va) = static_cast<uint64_t>(host_tid);
    }
    return 0;
}

__attribute__((visibility("default"), weak, used))
int __mali_bionic_pthread_join(uint64_t thread_val, uint64_t retval_out_va) {
    void* ret = nullptr;
    int rc = pthread_join(static_cast<pthread_t>(thread_val), retval_out_va ? &ret : nullptr);
    if (rc == 0 && retval_out_va) {
        *reinterpret_cast<uint64_t*>(retval_out_va) = reinterpret_cast<uint64_t>(ret);
    }
    return rc;
}

__attribute__((visibility("default"), weak, used))
int __mali_bionic_pthread_detach(uint64_t thread_val) {
    return pthread_detach(static_cast<pthread_t>(thread_val));
}

__attribute__((visibility("default"), weak, used))
uint64_t __mali_unhandled_plt_stub(AOTCPUState* /*cpu*/) {
    return 0;
}

} // extern "C"

std::mutex   g_icd_mutex;
IcdBufferMap g_buffers;
IcdImageMap  g_images;

// Helper: Allocate a /dev/mali0 BO via AOT aot_kbase_mem_alloc or ioctl
