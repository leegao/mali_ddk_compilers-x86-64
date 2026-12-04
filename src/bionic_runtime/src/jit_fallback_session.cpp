#include "jit_fallback_session.hpp"
#include "guest_memory_map.h"
#include "aot_so_profiler.hpp"
#include "runtime_config.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <map>
#include <sstream>
#include <sys/stat.h>

extern "C" void mali_trace_mark_jit_rva(uint32_t rva) __attribute__((weak));

namespace mali_bionic {

namespace {

void writeMergedSeedFile(const char *seed_path,
                         uint64_t image_base,
                         const std::vector<const MaliJitProfileEntry *> &executed) {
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
            char *endp = nullptr;
            uint64_t v = std::strtoull(line.c_str() + p, &endp, 0);
            if (endp != line.c_str() + p && v != 0) {
                if (v >= image_base) v -= image_base;
                std::string comment;
                size_t cpos = line.find('#');
                if (cpos != std::string::npos) comment = line.substr(cpos + 1);
                seeds[v] = comment;
            }
        }
    }
    bool set_changed = !file_exists;
    for (const auto *e : executed) {
        if (!seeds.count(e->rva)) {
            seeds[e->rva] = " " + e->name + " (hits=" +
                            std::to_string(e->hits.load(std::memory_order_relaxed)) + ")";
            set_changed = true;
        }
    }
    if (!set_changed) return;
    std::ofstream out(seed_path);
    if (!out) return;
    out << "# Incremental AOT Seed Profile for libGLES_mali.so (" << seeds.size() << " functions)\n";
    out << "# <rva> # <name> (hits)\n";
    for (const auto &kv : seeds) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "0x%08" PRIx64, kv.first);
        out << buf << " #" << (kv.second.empty() ? " seed" : kv.second) << "\n";
    }
}

} // namespace

JitFallbackSession &JitFallbackSession::global() {
    static JitFallbackSession *s_instance = new JitFallbackSession();
    return *s_instance;
}

void JitFallbackSession::configure(const JitSessionConfig &cfg) {
    std::lock_guard<std::mutex> lk(jit_mu_);
    cfg_ = cfg;
    if (cfg_.image_base == 0) cfg_.image_base = mali_bionic::mem::kGuestDriverBase;
    if (cfg_.image_span == 0) cfg_.image_span = 0x04000000ULL;
    if (!cfg_.plt_table_name || !cfg_.plt_table_name[0]) {
        cfg_.plt_table_name = "g_aot_plt_table";
    }
}

void *JitFallbackSession::ensureSelfGlobalLocked() {
    if (self_handle_initialized_) return self_handle_;
    self_handle_initialized_ = true;
    const void *probe_sym = cfg_.self_symbol_addr
                                ? cfg_.self_symbol_addr
                                : reinterpret_cast<const void *>(&mali_aot_dispatch_indirect);
    Dl_info dli{};
    if (dladdr(probe_sym, &dli) && dli.dli_fname && dli.dli_fname[0]) {
        self_handle_ = dlopen(dli.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_GLOBAL);
        if (!self_handle_) {
            self_handle_ = dlopen(dli.dli_fname, RTLD_LAZY | RTLD_NOLOAD);
        }
    }
    if (!self_handle_) {
        // Main executable: dlopen(nullptr, ...) returns a non-null handle to the global symbol table.
        self_handle_ = dlopen(nullptr, RTLD_LAZY | RTLD_NOLOAD);
    }
    if (!self_handle_) {
        self_handle_ = RTLD_DEFAULT;
    }
    return self_handle_;
}

void *JitFallbackSession::ensureSelfGlobal() {
    std::lock_guard<std::mutex> lk(jit_mu_);
    return ensureSelfGlobalLocked();
}

MaliJitFn JitFallbackSession::lookupFast(uint64_t target_va) const {
    const uint64_t base = cfg_.image_base ? cfg_.image_base : mali_bionic::mem::kGuestDriverBase;
    const uint32_t h = static_cast<uint32_t>(((target_va - base) >> 2) * 0x9E3779B1U) &
                       static_cast<uint32_t>(kFastCacheSize - 1);
    for (size_t probe = 0; probe < 16; ++probe) {
        const uint32_t slot = (h + static_cast<uint32_t>(probe)) & static_cast<uint32_t>(kFastCacheSize - 1);
        const uint64_t cur_va = fast_cache_[slot].va.load(std::memory_order_acquire);
        if (cur_va == target_va) {
            return fast_cache_[slot].fn.load(std::memory_order_acquire);
        }
        if (cur_va == 0ULL) {
            return nullptr;
        }
    }
    return nullptr;
}

void JitFallbackSession::insertFast(uint64_t target_va, MaliJitFn fn) {
    const uint64_t base = cfg_.image_base ? cfg_.image_base : mali_bionic::mem::kGuestDriverBase;
    if (mali_trace_mark_jit_rva && target_va >= base && target_va < base + 0x20000000ULL) {
        mali_trace_mark_jit_rva(static_cast<uint32_t>(target_va - base));
    }
    if (!fn || target_va == 0) return;
    const uint32_t h = static_cast<uint32_t>(((target_va - base) >> 2) * 0x9E3779B1U) &
                       static_cast<uint32_t>(kFastCacheSize - 1);
    for (size_t probe = 0; probe < kFastCacheSize; ++probe) {
        const uint32_t slot = (h + static_cast<uint32_t>(probe)) & static_cast<uint32_t>(kFastCacheSize - 1);
        const uint64_t cur_va = fast_cache_[slot].va.load(std::memory_order_relaxed);
        if (cur_va == target_va || cur_va == 0ULL) {
            fast_cache_[slot].fn.store(fn, std::memory_order_release);
            fast_cache_[slot].va.store(target_va, std::memory_order_release);
            return;
        }
    }
}

MaliJitFn JitFallbackSession::lookupAotSymbolLocked(uint64_t rva) {
    void *h = ensureSelfGlobalLocked();
    char sym[40];
    std::snprintf(sym, sizeof(sym), "aot_sub_%08" PRIx64, rva);
    void *p = dlsym(h, sym);
    if (!p && h != RTLD_DEFAULT) {
        p = dlsym(RTLD_DEFAULT, sym);
    }
    return reinterpret_cast<MaliJitFn>(p);
}

MaliJitFn JitFallbackSession::lookupAotSymbol(uint64_t rva) {
    std::lock_guard<std::mutex> lk(jit_mu_);
    return lookupAotSymbolLocked(rva);
}

MaliJitFn JitFallbackSession::lookupLibcppSymbol(uint64_t rva) {
    std::lock_guard<std::mutex> lk(jit_mu_);
    void *h = ensureSelfGlobalLocked();
    char sym[40];
    std::snprintf(sym, sizeof(sym), "libcpp_sub_%08" PRIx64, rva);
    void *p = dlsym(h, sym);
    if (!p && h != RTLD_DEFAULT) {
        p = dlsym(RTLD_DEFAULT, sym);
    }
    return reinterpret_cast<MaliJitFn>(p);
}

bool JitFallbackSession::ensureLoadedLocked() {
    if (jit_ready_ && pfn_compile_subgraph_) return true;
    if (jit_lib_tried_) return false;
    jit_lib_tried_ = true;

    if (cfg_.disable_jit_compile_time) return false;
    const RuntimeConfig rcfg = RuntimeConfig::cached();
    if (rcfg.disable_jit) return false;

    ensureSelfGlobalLocked();

    std::string self_dir;
    const void *probe_sym = cfg_.self_symbol_addr
                                ? cfg_.self_symbol_addr
                                : reinterpret_cast<const void *>(&mali_aot_dispatch_indirect);
    Dl_info dli{};
    if (dladdr(probe_sym, &dli) && dli.dli_fname) {
        std::string p(dli.dli_fname);
        size_t sl = p.find_last_of('/');
        if (sl != std::string::npos) self_dir = p.substr(0, sl);
    }

    std::vector<std::string> cands;
    if (!rcfg.jit_lib_path.empty()) cands.push_back(rcfg.jit_lib_path);
    if (!cfg_.compiled_jit_lib_hint.empty()) cands.push_back(cfg_.compiled_jit_lib_hint);
    if (!self_dir.empty()) {
        cands.push_back(self_dir + "/libmali_jit.so");
        cands.push_back(self_dir + "/aot/libmali_jit.so");
        cands.push_back(self_dir + "/../aot/libmali_jit.so");
        cands.push_back(self_dir + "/../libmali_jit.so");
    }
    cands.push_back("build-x86-64/aot/libmali_jit.so");
    cands.push_back("build-x86-64/libmali_jit.so");
    cands.push_back("./build/libmali_jit.so");
    cands.push_back("./libmali_jit.so");
    cands.push_back("libmali_jit.so");

    for (const auto &c : cands) {
        jit_lib_handle_ = dlopen(c.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (jit_lib_handle_) break;
    }
    if (!jit_lib_handle_) {
        if (rcfg.icd_log || rcfg.jit_log) {
            std::fprintf(stderr, "[MALI_JIT] Warning: Could not dlopen libmali_jit.so (%s)\n", dlerror());
        }
        return false;
    }

    pfn_init_ = reinterpret_cast<PFN_init_session>(dlsym(jit_lib_handle_, "mali_jit_init_session"));
    pfn_init_ex_ = reinterpret_cast<PFN_init_session_ex>(dlsym(jit_lib_handle_, "mali_jit_init_session_ex"));
    pfn_find_start_ = reinterpret_cast<PFN_find_func_start>(dlsym(jit_lib_handle_, "mali_jit_find_func_start"));
    pfn_get_info_ = reinterpret_cast<PFN_get_func_info>(dlsym(jit_lib_handle_, "mali_jit_get_func_info"));
    pfn_compile_subgraph_ = reinterpret_cast<PFN_compile_subgraph>(
        dlsym(jit_lib_handle_, "mali_jit_compile_subgraph"));

    if (!pfn_compile_subgraph_ || (!pfn_init_ && !pfn_init_ex_)) {
        std::fprintf(stderr, "[MALI_JIT] Warning: libmali_jit.so missing entrypoints\n");
        pfn_compile_subgraph_ = nullptr;
        return false;
    }

    if (cfg_.embedded_text_stripped) {
        std::fprintf(stderr,
                     "[MALI_JIT] Warning: guest driver was loaded from a .text-stripped embedded image; "
                     "JIT disassembly is unavailable (set MALI_AOT_DRIVER_SO to a full on-disk .so).\n");
        pfn_compile_subgraph_ = nullptr;
        return false;
    }

    std::string so_path = cfg_.so_path;
    if (so_path.empty()) so_path = rcfg.driver_so_path;
    if (so_path.empty()) so_path = "ddk/libGLES_mali.so";

    std::string cache_dir = !rcfg.jit_cache_dir.empty()
                                ? rcfg.jit_cache_dir
                                : (!cfg_.default_cache_dir.empty() ? cfg_.default_cache_dir : ".mali_jit_cache");
    ::mkdir(cache_dir.c_str(), 0755);

    int rc = -1;
    if (cfg_.plt_slot_names && cfg_.plt_slot_count > 0 && pfn_init_ex_) {
        rc = pfn_init_ex_(so_path.c_str(), cache_dir.c_str(),
                          cfg_.plt_slot_names, cfg_.plt_slot_count, cfg_.plt_table_name);
    } else if (pfn_init_) {
        rc = pfn_init_(so_path.c_str(), cache_dir.c_str());
    } else if (pfn_init_ex_) {
        rc = pfn_init_ex_(so_path.c_str(), cache_dir.c_str(), nullptr, 0, cfg_.plt_table_name);
    }
    if (rc != 0) {
        pfn_compile_subgraph_ = nullptr;
        return false;
    }

    jit_ready_ = true;
    return true;
}

MaliJitProfileEntry *JitFallbackSession::getOrCreateProfileEntry(uint64_t rva,
                                                                 const char *fn_name,
                                                                 uint32_t fn_size) {
    std::lock_guard<std::mutex> lk(prof_mu_);
    auto it = profile_map_.find(rva);
    if (it != profile_map_.end()) return it->second.get();

    auto ent = std::make_unique<MaliJitProfileEntry>();
    ent->rva = rva;
    ent->fn_size = fn_size;
    const uint64_t base = cfg_.image_base ? cfg_.image_base : mali_bionic::mem::kGuestDriverBase;
    const char *dbg = cfg_.debug_symbol_resolver ? cfg_.debug_symbol_resolver(base + rva) : nullptr;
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
    MaliJitProfileEntry *raw = ent.get();
    profile_map_[rva] = std::move(ent);
    return raw;
}

int JitFallbackSession::queryRvaStatusCb(uint64_t rva, void *user) {
    auto *self = static_cast<JitFallbackSession *>(user);
    if (self->compiled_rvas_.count(rva)) return 1;
    if (self->lookupAotSymbolLocked(rva) != nullptr) return 2;
    return 0;
}

void JitFallbackSession::onCompiledCb(uint64_t rva,
                                      void *fn_ptr,
                                      const char *fn_name,
                                      uint32_t fn_size,
                                      void *user) {
    auto *self = static_cast<JitFallbackSession *>(user);
    auto fn = reinterpret_cast<MaliJitFn>(fn_ptr);
    if (!fn) return;
    self->compiled_rvas_.insert(rva);
    self->getOrCreateProfileEntry(rva, fn_name, fn_size);
    const uint64_t base = self->cfg_.image_base ? self->cfg_.image_base : mali_bionic::mem::kGuestDriverBase;
    self->insertFast(base + rva, fn);
    self->funcs_compiled_.fetch_add(1, std::memory_order_relaxed);
}

MaliJitFn JitFallbackSession::getOrCompile(AOTCPUState *cpu, uint64_t target_va) {
    const uint64_t base = cfg_.image_base ? cfg_.image_base : mali_bionic::mem::kGuestDriverBase;
    const uint64_t span = cfg_.image_span ? cfg_.image_span : 0x04000000ULL;
    if (target_va < base || target_va >= base + span) return nullptr;
    const uint64_t rva = target_va - base;

    std::lock_guard<std::mutex> lk(jit_mu_);
    if (MaliJitFn cached = lookupFast(target_va)) {
        return cached;
    }
    if (failed_rvas_.count(rva)) {
        return nullptr;
    }

    if (MaliJitFn aot_fn = lookupAotSymbolLocked(rva)) {
        insertFast(target_va, aot_fn);
        return aot_fn;
    }

    if (cfg_.on_before_compile) cfg_.on_before_compile();
    const bool loaded = ensureLoadedLocked();
    if (!loaded) {
        if (cfg_.on_after_compile) cfg_.on_after_compile();
        recordEnter(cpu, rva);
        failed_rvas_.insert(rva);
        return nullptr;
    }

    const RuntimeConfig rcfg = RuntimeConfig::cached();
    const int batch_max = rcfg.jit_batch_max_explicit ? rcfg.jit_batch_max : cfg_.default_batch_max;
    const int batch_depth = rcfg.jit_depth_explicit
                                ? rcfg.jit_depth
                                : ((batch_max == 1) ? 0 : cfg_.default_batch_depth);

    const int count = pfn_compile_subgraph_(
        rva, batch_max, batch_depth, &queryRvaStatusCb, &onCompiledCb, this);
    if (cfg_.on_after_compile) cfg_.on_after_compile();

    if (count > 0) {
        batches_compiled_.fetch_add(1, std::memory_order_relaxed);
    }

    if (MaliJitFn fn = lookupFast(target_va)) {
        return fn;
    }
    if (pfn_find_start_) {
        const uint64_t fst = pfn_find_start_(rva);
        if (fst != 0 && fst != rva) {
            if (MaliJitFn fn = lookupFast(base + fst)) {
                insertFast(target_va, fn);
                return fn;
            }
        }
    }

    failed_rvas_.insert(rva);
    return nullptr;
}

bool JitFallbackSession::tryDispatch(AOTCPUState *cpu, uint64_t target_va) {
    const uint64_t base = cfg_.image_base ? cfg_.image_base : mali_bionic::mem::kGuestDriverBase;
    const uint64_t span = cfg_.image_span ? cfg_.image_span : 0x04000000ULL;
    if (target_va >= base && target_va < base + span) {
        if (MaliJitFn fn = lookupFast(target_va)) {
            fn(cpu);
            return true;
        }
        if (MaliJitFn fn = getOrCompile(cpu, target_va)) {
            fn(cpu);
            return true;
        }
    }
    return false;
}

void JitFallbackSession::recordEnter(AOTCPUState *cpu, uint64_t rva, const char *fn_name, uint32_t fn_size) {
    const uint64_t base = cfg_.image_base ? cfg_.image_base : mali_bionic::mem::kGuestDriverBase;
    const uint64_t span = cfg_.image_span ? cfg_.image_span : 0x04000000ULL;
    if (rva >= base) rva -= base;
    MaliJitProfileEntry *ent = getOrCreateProfileEntry(rva, fn_name, fn_size);
    const uint64_t h = ent->hits.fetch_add(1, std::memory_order_relaxed) + 1;
    total_calls_executed_.fetch_add(1, std::memory_order_relaxed);
    if (h == 1) {
        unique_funcs_executed_.fetch_add(1, std::memory_order_relaxed);
        const uint64_t raw_lr = cpu ? cpu->x[30] : 0ULL;
        const uint64_t lr_rva = (raw_lr >= base && raw_lr < base + span) ? (raw_lr - base) : raw_lr;
        uint64_t caller_rva = 0ULL;
        const uint32_t depth = aot_so_get_stack_depth();
        if (depth > 0) {
            const AotSoStackFrame *fr = aot_so_get_stack_frame(depth - 1);
            if (fr && fr->fn_va >= base && fr->fn_va < base + span) {
                caller_rva = fr->fn_va - base;
            }
        }
        if (caller_rva == 0ULL && lr_rva < span) {
            caller_rva = pfn_find_start_ ? pfn_find_start_(lr_rva) : lr_rva;
        }
        ent->first_lr.store(lr_rva, std::memory_order_relaxed);
        ent->caller_rva.store(caller_rva, std::memory_order_relaxed);

        if (RuntimeConfig::cached().jit_log) {
            std::fprintf(stderr,
                         "[MALI_JIT_HIT] rva=0x%08" PRIx64 " name=%s first_lr=0x%08" PRIx64
                         " caller_rva=0x%08" PRIx64 "\n",
                         rva, ent->name.c_str(), lr_rva, caller_rva);
        }
    }
}

void JitFallbackSession::dumpSeedsIfRequested() {
    const RuntimeConfig rcfg = RuntimeConfig::cached();
    if (rcfg.dump_seeds_path.empty()) return;
    std::lock_guard<std::mutex> lk(jit_mu_);
    if (compiled_rvas_.empty()) return;
    std::ofstream out(rcfg.dump_seeds_path, std::ios::app);
    if (!out) return;
    for (uint64_t rva : compiled_rvas_) {
        char line[32];
        std::snprintf(line, sizeof(line), "0x%08" PRIx64 "\n", rva);
        out << line;
    }
}

void JitFallbackSession::dumpProfile(const char *default_profile_path,
                                     const char *fallback_profile_path,
                                     const char *auto_seeds_path,
                                     bool print_summary) {
    std::lock_guard<std::mutex> dump_lk(dump_mu_);
    const uint64_t base = cfg_.image_base ? cfg_.image_base : mali_bionic::mem::kGuestDriverBase;
    const uint64_t span = cfg_.image_span ? cfg_.image_span : 0x04000000ULL;

    std::vector<const MaliJitProfileEntry *> executed;
    {
        std::lock_guard<std::mutex> lk(prof_mu_);
        for (const auto &kv : profile_map_) {
            if (kv.second->hits.load(std::memory_order_relaxed) > 0) {
                executed.push_back(kv.second.get());
            }
        }
    }
    if (executed.empty()) return;

    std::sort(executed.begin(), executed.end(), [](const MaliJitProfileEntry *a, const MaliJitProfileEntry *b) {
        return a->rva < b->rva;
    });

    const RuntimeConfig rcfg = RuntimeConfig::cached();
    const char *prof_path = !rcfg.jit_profile_path.empty() ? rcfg.jit_profile_path.c_str() : default_profile_path;

    auto write_profile_file = [&](const char *path) {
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
                    if (r >= base) r -= base;
                    if (r != 0 && r < span) {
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
        for (const auto *e : executed) {
            std::string clean_name = e->name;
            for (char &ch : clean_name) {
                if (ch == '\n' || ch == '\r') ch = ' ';
            }
            rows[e->rva] = {
                std::move(clean_name),
                e->hits.load(std::memory_order_relaxed),
                e->first_lr.load(std::memory_order_relaxed),
                e->caller_rva.load(std::memory_order_relaxed),
            };
        }
        std::ofstream out(path);
        if (!out) return;
        out << "# <rva> <name> <hits> <first_lr> <caller_rva>\n";
        for (const auto &kv : rows) {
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
    if (fallback_profile_path && fallback_profile_path[0] &&
        (!prof_path || std::strcmp(prof_path, fallback_profile_path) != 0)) {
        write_profile_file(fallback_profile_path);
    }

    if (rcfg.auto_update_seeds && auto_seeds_path && auto_seeds_path[0]) {
        writeMergedSeedFile(auto_seeds_path, base, executed);
    }

    if (print_summary && (rcfg.icd_log || rcfg.jit_log)) {
        std::fprintf(stderr,
                     "================================================================================\n"
                     " [MALI_JIT] Runtime JIT & Incremental Seed Profile Summary:\n"
                     "   JIT Batches Compiled       : %u\n"
                     "   JIT Functions Compiled     : %u\n"
                     "   Unique JIT Funcs Executed  : %zu\n"
                     "   Total JIT Function Calls   : %" PRIu64 "\n"
                     "   Profile Output             : %s\n"
                     "================================================================================\n",
                     batches_compiled_.load(),
                     funcs_compiled_.load(),
                     executed.size(),
                     total_calls_executed_.load(),
                     prof_path ? prof_path : "<none>");
    }
}

JitSessionStats JitFallbackSession::getStats() const {
    JitSessionStats st{};
    st.batches_compiled = batches_compiled_.load(std::memory_order_relaxed);
    st.funcs_compiled = funcs_compiled_.load(std::memory_order_relaxed);
    st.unique_funcs_executed = unique_funcs_executed_.load(std::memory_order_relaxed);
    st.total_calls_executed = total_calls_executed_.load(std::memory_order_relaxed);
    return st;
}

void JitFallbackSession::resetFailedCache() {
    std::lock_guard<std::mutex> lk(jit_mu_);
    failed_rvas_.clear();
    jit_lib_tried_ = false;
}

} // namespace mali_bionic

extern "C" int mali_aot_dispatch_indirect(AOTCPUState *cpu, uint64_t target_va) {
    return mali_bionic::JitFallbackSession::global().tryDispatch(cpu, target_va) ? 1 : 0;
}
