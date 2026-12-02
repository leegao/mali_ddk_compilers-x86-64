#include "mali_jit_api.h"

#include "lifting/aarch64_ir_lifter.h"
#include "lifting/aarch64_mc_decoder.h"
#include "lowering/bionic_llvm_passes.h"
#include "lifting/elf_callgraph.h"
#include "lifting/lifter_config.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <dlfcn.h>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <sys/stat.h>
#include <atomic>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
extern char **environ;
#include <unistd.h>
#include <vector>

#include <llvm-c/Core.h>
#include <llvm-c/IRReader.h>
#include <llvm-c/Target.h>

using namespace mali_bionic;

struct JitLiftResult {
    std::string ir;
    std::string fn_symbol;
    bool ok = false;
};

JitLiftResult liftOneFunction(const ELF64LoaderAndCallGraphPass &loader,
                              const LifterConfig &base_cfg,
                              const std::map<std::string, size_t> &plt_index_map,
                              uint64_t faddr,
                              bool instrument_calls) {
    JitLiftResult res;
    if (!loader.isExecutableRva(faddr)) return res;
    LifterConfig cfg = base_cfg;
    cfg.is_jit_module = true;
    AArch64ToLLVMIRLiftingPass lifter(loader, cfg, plt_index_map, instrument_calls);
    lifter.func_set.clear();
    lifter.func_set.insert(faddr);

    ultrs::llvm_ir::Module M(cfg.prefix + "_jit_" + AArch64ToLLVMIRLiftingPass::hex8(faddr), "x86_64-pc-linux-gnu");
    res.fn_symbol = cfg.prefix + "_sub_" + AArch64ToLLVMIRLiftingPass::hex8(faddr);
    auto *fn = M.create_function(res.fn_symbol, faddr, faddr + 4);
    lifter.liftFunction(faddr, M, fn);
    fn->ssa_values.clear();
    for (auto &bb : fn->blocks) {
        bb->llvm_bb = nullptr;
        for (auto &inst : bb->insts) inst.llvm_inst = nullptr;
    }
    if (fn->llvm_fn) fn->llvm_fn->deleteBody();
    fn->synthetic_ssa_vals.clear();
    std::set<uint64_t> def_set = {faddr};
    lifter.populateModuleHeader(M, def_set, false);
    AArch64ToLLVMIRLiftingPass::runHorizonLoweringPasses(M);
    res.ir = M.serialize();
    res.ok = !res.ir.empty();
    return res;
}

namespace {
struct MaliJitSessionState {
    std::mutex mtx;
    bool initialized = false;
    std::string so_path;
    std::string cache_dir;
    ELF64LoaderAndCallGraphPass loader;
    std::map<std::string, size_t> plt_index_map;
    std::string plt_table_name = "g_aot_plt_table";
    std::vector<void*> loaded_batch_handles;
    std::unordered_map<std::string, void*> loaded_so_by_path;
    std::unordered_map<uint64_t, std::string> cached_rva_to_base;
    uint32_t batch_counter = 0;
};

static MaliJitSessionState &getJitSession() {
    static MaliJitSessionState s;
    return s;
}
} // namespace

extern "C" {

__attribute__((visibility("default")))
int mali_jit_init_session(const char *so_path, const char *cache_dir) {
    return mali_jit_init_session_ex(so_path, cache_dir, nullptr, 0, "g_aot_plt_table");
}

__attribute__((visibility("default")))
int mali_jit_init_session_ex(
    const char *so_path,
    const char *cache_dir,
    const char *const *plt_slot_names,
    size_t plt_slot_count,
    const char *plt_table_name) {
    auto &sess = getJitSession();
    std::lock_guard<std::mutex> lk(sess.mtx);
    if (sess.initialized) return 0;
    sess.plt_table_name = (plt_table_name && plt_table_name[0]) ? plt_table_name : "g_aot_plt_table";

    LLVMInitializeX86TargetInfo();
    LLVMInitializeX86Target();
    LLVMInitializeX86TargetMC();
    LLVMInitializeX86AsmPrinter();
    LLVMInitializeX86AsmParser();

    sess.so_path = (so_path && so_path[0]) ? so_path : "ddk/libGLES_mali.so";
    sess.cache_dir = (cache_dir && cache_dir[0]) ? cache_dir : ".mali_jit_cache";
    ::mkdir(sess.cache_dir.c_str(), 0755);
    if (char *resolved = ::realpath(sess.cache_dir.c_str(), nullptr)) {
        sess.cache_dir = resolved;
        std::free(resolved);
    }

    // Validate persistent JIT cache against current libGLES_mali.so + host binary.
    // Using /proc/self/exe ensures rebuilding panthor_r54p3_oracle (e.g. with new
    // aot_seeds.txt) invalidates stale batches while repeated invocations of the
    // same binary reuse the cache cleanly.
    {
        std::string cur_stamp;
        struct stat so_st {};
        if (::stat(sess.so_path.c_str(), &so_st) == 0) {
            cur_stamp = std::to_string(so_st.st_size) + ":" + std::to_string(so_st.st_mtime);
        }
        struct stat exe_st {};
        if (::stat("/proc/self/exe", &exe_st) == 0) {
            cur_stamp += "|exe:" + std::to_string(exe_st.st_size) + ":" + std::to_string(exe_st.st_mtime);
        }
        uint64_t plt_hash = 14695981039346656037ULL;
        for (char c : sess.plt_table_name) {
            plt_hash ^= static_cast<uint8_t>(c);
            plt_hash *= 1099511628211ULL;
        }
        if (plt_slot_names && plt_slot_count > 0) {
            for (size_t i = 0; i < plt_slot_count; ++i) {
                const char *s = plt_slot_names[i] ? plt_slot_names[i] : "";
                for (; *s; ++s) {
                    plt_hash ^= static_cast<uint8_t>(*s);
                    plt_hash *= 1099511628211ULL;
                }
                plt_hash ^= 0xFFULL;
                plt_hash *= 1099511628211ULL;
            }
        }
        cur_stamp += "|plt:" + sess.plt_table_name + ":" + std::to_string(plt_slot_count) + ":" + std::to_string(plt_hash);
        std::string stamp_file = sess.cache_dir + "/.aot_stamp";
        std::string prev_stamp;
        {
            std::ifstream sp_in(stamp_file);
            if (sp_in) std::getline(sp_in, prev_stamp);
        }
        if (!cur_stamp.empty() && cur_stamp != prev_stamp) {
            if (DIR *dp = ::opendir(sess.cache_dir.c_str())) {
                while (struct dirent *de = ::readdir(dp)) {
                    if (std::strncmp(de->d_name, "jit_rva_", 8) == 0 ||
                        std::strncmp(de->d_name, "jit_batch_", 10) == 0) {
                        std::string full = sess.cache_dir + "/" + de->d_name;
                        std::remove(full.c_str());
                    }
                }
                ::closedir(dp);
            }
            std::string tmp_stamp = stamp_file + ".tmp." + std::to_string(::getpid());
            {
                std::ofstream sp_out(tmp_stamp);
                if (sp_out) sp_out << cur_stamp << "\n";
            }
            std::rename(tmp_stamp.c_str(), stamp_file.c_str());
        }
    }

    // Build reverse index mapping every cached member RVA -> its batch base path
    // so hitting a non-root member of an already-cached batch still hits cache.
    sess.cached_rva_to_base.clear();
    if (DIR *dp = ::opendir(sess.cache_dir.c_str())) {
        while (struct dirent *de = ::readdir(dp)) {
            std::string fname = de->d_name;
            if (fname.size() > 14 && fname.rfind("jit_rva_", 0) == 0 &&
                fname.compare(fname.size() - 6, 6, ".funcs") == 0) {
                std::string stem = fname.substr(0, fname.size() - 6);
                std::string base = sess.cache_dir + "/" + stem;
                std::string so_cand = base + ".so";
                struct stat so_st_chk {};
                if (::stat(so_cand.c_str(), &so_st_chk) != 0 || !S_ISREG(so_st_chk.st_mode)) continue;
                std::ifstream fin(base + ".funcs");
                std::string line;
                while (std::getline(fin, line)) {
                    if (line.empty()) continue;
                    uint64_t faddr = std::strtoull(line.c_str(), nullptr, 16);
                    if (faddr != 0) {
                        sess.cached_rva_to_base.emplace(faddr, base);
                    }
                }
            }
        }
        ::closedir(dp);
    }

    if (!sess.loader.loadAndPrepareOnly(sess.so_path, 0x400000000ULL, false)) {
        fprintf(stderr, "[MALI_JIT] Failed to load ELF64 image from %s\n", sess.so_path.c_str());
        return -1;
    }

    sess.plt_index_map.clear();
    if (plt_slot_names && plt_slot_count > 0) {
        for (size_t i = 0; i < plt_slot_count; ++i) {
            if (plt_slot_names[i] && plt_slot_names[i][0]) {
                sess.plt_index_map[plt_slot_names[i]] = i;
            }
        }
    } else {
        std::set<std::string> non_hot_syms;
        for (const auto &kv : sess.loader.closure_plts) {
            if (!isHotInlinePltSym(kv.second)) non_hot_syms.insert(kv.second);
        }
        size_t idx = 0;
        for (const auto &sym : non_hot_syms) {
            sess.plt_index_map[sym] = idx++;
        }
    }
    sess.initialized = true;
    return 0;
}

__attribute__((visibility("default")))
uint64_t mali_jit_find_func_start(uint64_t rva) {
    auto &sess = getJitSession();
    if (!sess.initialized) return rva;
    uint64_t fst = sess.loader.findFuncStart(rva);
    return fst ? fst : rva;
}

__attribute__((visibility("default")))
int mali_jit_get_func_info(uint64_t rva, const char **out_name, uint32_t *out_size) {
    auto &sess = getJitSession();
    if (!sess.initialized) return -1;
    uint64_t fst = sess.loader.findFuncStart(rva);
    uint64_t key = (fst != 0 && sess.loader.func_by_addr.count(fst)) ? fst : rva;
    if (sess.loader.func_by_addr.count(key)) {
        const auto &p = sess.loader.func_by_addr.at(key);
        if (out_name) *out_name = p.first.c_str();
        if (out_size) *out_size = static_cast<uint32_t>(p.second);
        return 0;
    }
    if (out_name) *out_name = nullptr;
    if (out_size) *out_size = static_cast<uint32_t>(sess.loader.getFuncExtent(rva));
    return 0;
}

// query_rva_status(rva, user) returns:
//   0 = not compiled yet (neither AOT nor JIT)
//   1 = already JIT-compiled in a previous batch
//   2 = already AOT-compiled in r54p3_lifted.o
__attribute__((visibility("default")))
int mali_jit_compile_subgraph(
    uint64_t root_rva,
    int max_batch_funcs,
    int max_depth,
    int (*query_rva_status)(uint64_t rva, void *user),
    void (*on_compiled)(uint64_t rva, void *fn_ptr, const char *fn_name, uint32_t fn_size, void *user),
    void *user) {
    auto &sess = getJitSession();
    std::lock_guard<std::mutex> lk(sess.mtx);
    if (!sess.initialized) return -1;

    auto t0 = std::chrono::steady_clock::now();
    if (max_batch_funcs < 1) max_batch_funcs = 1;
    if (max_depth < 0) max_depth = 0;

    // Fast path: reuse persistent cached .so via direct root_rva or reverse member index.
    const char *no_cache_env = std::getenv("MALI_AOT_JIT_NO_CACHE");
    const char *jit_log_env = std::getenv("MALI_AOT_JIT_LOG");
    const char *icd_log_env = std::getenv("MALI_AOT_ICD_LOG");
    const bool log_jit = (jit_log_env && jit_log_env[0] && std::strcmp(jit_log_env, "0") != 0) ||
                         (icd_log_env && icd_log_env[0] && std::strcmp(icd_log_env, "0") != 0);
    if (!no_cache_env || std::strcmp(no_cache_env, "1") != 0) {
        std::vector<std::string> candidate_bases;
        std::string direct_base = sess.cache_dir + "/jit_rva_" + AArch64ToLLVMIRLiftingPass::hex8(root_rva);
        candidate_bases.push_back(direct_base);
        auto it_idx = sess.cached_rva_to_base.find(root_rva);
        if (it_idx != sess.cached_rva_to_base.end() && it_idx->second != direct_base) {
            candidate_bases.push_back(it_idx->second);
        }
        uint64_t fst_cand = sess.loader.findFuncStart(root_rva);
        if (fst_cand != 0 && fst_cand != root_rva) {
            auto it_fst = sess.cached_rva_to_base.find(fst_cand);
            if (it_fst != sess.cached_rva_to_base.end()) {
                candidate_bases.push_back(it_fst->second);
            }
        }
        for (const std::string &base : candidate_bases) {
            std::string cached_so = base + ".so";
            std::string cached_fn = base + ".funcs";
            std::ifstream fn_in(cached_fn);
            struct stat cached_so_st {};
            bool so_ok = (::stat(cached_so.c_str(), &cached_so_st) == 0 && S_ISREG(cached_so_st.st_mode));
            if (!fn_in || !so_ok) {
                if (log_jit) {
                    fprintf(stderr, "[MALI_JIT] Cache MISS probe (root=0x%08" PRIx64 "): base=%s fn_ok=%d so_ok=%d\n",
                            root_rva, base.c_str(), fn_in ? 1 : 0, so_ok ? 1 : 0);
                }
                continue;
            }
            void *dlh = nullptr;
            auto hit = sess.loaded_so_by_path.find(cached_so);
            if (hit != sess.loaded_so_by_path.end()) {
                dlh = hit->second;
            } else {
                dlh = dlopen(cached_so.c_str(), RTLD_NOW | RTLD_LOCAL);
                if (!dlh) {
                    if (log_jit) {
                        fprintf(stderr, "[MALI_JIT] Cache dlopen failed for %s: %s\n",
                                cached_so.c_str(), dlerror());
                    }
                    continue;
                }
                sess.loaded_batch_handles.push_back(dlh);
                sess.loaded_so_by_path[cached_so] = dlh;
            }
            int reg = 0;
            bool resolved_root = false;
            std::string line;
            while (std::getline(fn_in, line)) {
                if (line.empty()) continue;
                uint64_t faddr = std::strtoull(line.c_str(), nullptr, 16);
                if (faddr == 0) continue;
                if (faddr == root_rva || (fst_cand != 0 && faddr == fst_cand)) {
                    resolved_root = true;
                }
                if (query_rva_status && query_rva_status(faddr, user) != 0) continue;
                std::string sym = "aot_sub_" + AArch64ToLLVMIRLiftingPass::hex8(faddr);
                void *fn_ptr = dlsym(dlh, sym.c_str());
                if (fn_ptr && on_compiled) {
                    const char *fname = nullptr;
                    uint32_t fsz = 0;
                    mali_jit_get_func_info(faddr, &fname, &fsz);
                    on_compiled(faddr, fn_ptr, fname ? fname : sym.c_str(), fsz, user);
                    reg++;
                }
            }
            if (reg > 0 && resolved_root) {
                if (log_jit) {
                    auto t1 = std::chrono::steady_clock::now();
                    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
                    fprintf(stderr, "[MALI_JIT] Cache HIT (root=0x%08" PRIx64 ", %d funcs) <- %s in %.2f ms\n",
                            root_rva, reg, cached_so.c_str(), ms);
                }
                return reg;
            }
            if (log_jit) {
                fprintf(stderr, "[MALI_JIT] Cache candidate rejected (root=0x%08" PRIx64 "): base=%s reg=%d resolved_root=%d\n",
                        root_rva, base.c_str(), reg, resolved_root ? 1 : 0);
            }
        }
    }

    std::vector<uint64_t> batch_funcs;
    std::set<uint64_t> batch_set;
    std::set<uint64_t> aot_known;
    std::set<uint64_t> scanned_vtables;
    std::deque<std::pair<uint64_t, int>> q;

    uint64_t relro_lo = 0, relro_hi = 0;
    if (sess.loader.sections.count(".data.rel.ro")) {
        relro_lo = sess.loader.sections[".data.rel.ro"].offset;
        relro_hi = relro_lo + sess.loader.sections[".data.rel.ro"].size;
    }

    auto try_enqueue = [&](uint64_t cand, int d) {
        if (!sess.loader.isExecutableRva(cand) || sess.loader.plt_map.count(cand)) return;
        if (batch_set.count(cand)) return;
        if (query_rva_status) {
            int st = query_rva_status(cand, user);
            if (st == 2) {
                aot_known.insert(cand);
                return;
            }
            if (st == 1) {
                return;
            }
        }
        if (static_cast<int>(batch_funcs.size()) >= max_batch_funcs) return;
        batch_set.insert(cand);
        batch_funcs.push_back(cand);
        q.push_back({cand, d});
    };

    auto seed_vtable_slots = [&](uint64_t base_addr, int d) {
        if (base_addr == 0 || (base_addr & 7ULL) != 0 || sess.loader.isExecutableRva(base_addr)) return;
        if (!scanned_vtables.insert(base_addr).second) return;
        if (sess.loader.relocated_data_slots.count(base_addr)) {
            uint64_t first_ptr = readU64(sess.loader.elf, base_addr) & 0xFFFFFFFFFFFFULL;
            if (sess.loader.func_by_addr.count(first_ptr)) {
                for (uint64_t slot = base_addr; slot < base_addr + 0x400ULL && slot + 8 <= sess.loader.elf.size(); slot += 8) {
                    if (!sess.loader.relocated_data_slots.count(slot)) break;
                    uint64_t ptr = readU64(sess.loader.elf, slot) & 0xFFFFFFFFFFFFULL;
                    if (!sess.loader.func_by_addr.count(ptr)) break;
                    try_enqueue(ptr, d);
                }
                return;
            }
        }
        if (base_addr >= relro_lo && base_addr < relro_hi) {
            for (uint64_t slot = base_addr; slot < std::min<uint64_t>(relro_hi, base_addr + 0x800ULL) && slot + 8 <= sess.loader.elf.size(); slot += 8) {
                if (!sess.loader.relocated_data_slots.count(slot)) continue;
                uint64_t ptr = readU64(sess.loader.elf, slot) & 0xFFFFFFFFFFFFULL;
                if (sess.loader.func_by_addr.count(ptr)) {
                    try_enqueue(ptr, d);
                }
            }
        }
    };

    uint64_t root_fst = sess.loader.findFuncStart(root_rva);
    if (sess.loader.isExecutableRva(root_rva)) {
        batch_set.insert(root_rva);
        batch_funcs.push_back(root_rva);
        q.push_back({root_rva, 0});
    }
    if (root_fst != 0 && root_fst != root_rva && sess.loader.isExecutableRva(root_fst)) {
        try_enqueue(root_fst, 0);
    }
    if (batch_funcs.empty()) return -1;

    while (!q.empty()) {
        auto [faddr, depth] = q.front();
        q.pop_front();
        uint64_t fsize = sess.loader.getFuncExtent(faddr);
        std::map<unsigned, uint64_t> regs_page;
        for (uint64_t off = 0; off < fsize; off += 4) {
            uint64_t pc = faddr + off;
            const uint32_t insn = readU32(sess.loader.elf, pc);
            const auto d = AArch64MCDecoder::instance().decode(pc, insn);
            if ((d.kind == AArch64OpcodeKind::BranchLink || d.kind == AArch64OpcodeKind::BranchUncond) &&
                d.has_branch_target) {
                const uint64_t target = d.branch_target;
                if (!sess.loader.plt_map.count(target) &&
                    (d.kind == AArch64OpcodeKind::BranchLink || !(target >= faddr && target < faddr + fsize))) {
                    uint64_t tst = sess.loader.findFuncStart(target);
                    uint64_t cand = tst ? tst : target;
                    if (depth < max_depth) {
                        try_enqueue(cand, depth + 1);
                    } else if (query_rva_status && query_rva_status(cand, user) == 2) {
                        aot_known.insert(cand);
                    }
                }
            } else if (((insn >> 24) & 0x1F) == 0x10) {
                unsigned sf = (insn >> 31) & 1;
                unsigned rd = insn & 0x1F;
                int64_t imm = sext64(((insn >> 5) & 0x7FFFFU) << 2 | ((insn >> 29) & 3U), 21);
                if (sf == 0) {
                    uint64_t tgt = static_cast<uint64_t>(static_cast<int64_t>(pc) + imm);
                    if (sess.loader.func_by_addr.count(tgt) && depth < max_depth) {
                        try_enqueue(tgt, depth + 1);
                    }
                } else {
                    regs_page[rd] = (pc & ~0xFFFULL) + static_cast<uint64_t>(imm << 12);
                }
            } else if (((insn >> 22) & 0x3FF) == 0x244) {
                unsigned rn = (insn >> 5) & 0x1F;
                uint64_t imm12 = (insn >> 10) & 0xFFF;
                if (regs_page.count(rn)) {
                    uint64_t tgt = regs_page[rn] + imm12;
                    if (sess.loader.func_by_addr.count(tgt) && depth < max_depth) {
                        try_enqueue(tgt, depth + 1);
                    } else if (depth < max_depth) {
                        seed_vtable_slots(tgt, depth + 1);
                    }
                }
            } else if ((insn & 0xFFC00000U) == 0xF9400000U) {
                unsigned rn = (insn >> 5) & 0x1F;
                uint64_t imm12 = ((insn >> 10) & 0xFFFULL) << 3;
                if (regs_page.count(rn)) {
                    uint64_t got_addr = regs_page[rn] + imm12;
                    if (got_addr + 8 <= sess.loader.elf.size()) {
                        uint64_t ptr_val = readU64(sess.loader.elf, got_addr) & 0xFFFFFFFFFFFFULL;
                        if (sess.loader.func_by_addr.count(ptr_val) && depth < max_depth) {
                            try_enqueue(ptr_val, depth + 1);
                        } else if (depth < max_depth) {
                            seed_vtable_slots(ptr_val, depth + 1);
                        }
                    }
                }
            }
        }
    }

    // Only coalesce immediate neighbors if explicitly requested via MALI_AOT_JIT_SPATIAL=1
    if (const char *sp_env = std::getenv("MALI_AOT_JIT_SPATIAL")) {
        if (sp_env[0] == '1' && max_batch_funcs > 1) {
            uint64_t anchor = root_fst ? root_fst : root_rva;
            const auto &fstarts = sess.loader.sorted_fstarts;
            auto it = std::lower_bound(fstarts.begin(), fstarts.end(), anchor);
            for (; it != fstarts.end() && static_cast<int>(batch_funcs.size()) < std::min(max_batch_funcs, 16); ++it) {
                if (*it > anchor + 0x800ULL) break;
                try_enqueue(*it, max_depth);
            }
        }
    }

    uint32_t bid = ++sess.batch_counter;
    char base_name[128];
    std::snprintf(base_name, sizeof(base_name), "jit_rva_%08" PRIx64, root_rva);
    std::string so_path = sess.cache_dir + "/" + base_name + ".so";
    std::string funcs_path = sess.cache_dir + "/" + base_name + ".funcs";

    LifterConfig cfg;
    cfg.is_libcpp = false;
    cfg.prefix = "aot";
    cfg.plt_table_name = sess.plt_table_name;
    cfg.image_base = 0x400000000ULL;
    cfg.is_jit_module = true;
    cfg.aot_known_funcs = std::move(aot_known);

    bool inst_calls = true;
    if (const char *env_ic = std::getenv("MALI_AOT_INSTRUMENT_CALLS")) {
        if (std::strcmp(env_ic, "0") == 0) inst_calls = false;
    }

    bool verbose = false;
    if (const char *v_env = std::getenv("MALI_AOT_JIT_VERBOSE")) {
        if (v_env[0] && std::strcmp(v_env, "0") != 0) verbose = true;
    }

    // Partition batch_funcs across up to 8 parallel codegen slices for multi-core JIT speed
    size_t n_slices = 1;
    if (batch_funcs.size() >= 64) n_slices = 8;
    else if (batch_funcs.size() >= 16) n_slices = 4;
    else if (batch_funcs.size() >= 4) n_slices = 2;

    std::vector<std::string> slice_irs(n_slices);
    std::vector<std::string> slice_objs(n_slices);
    int total_lifted_insns = 0;

    for (size_t s = 0; s < n_slices; ++s) {
        std::vector<uint64_t> sub_funcs;
        std::set<uint64_t> sub_set;
        for (size_t i = s; i < batch_funcs.size(); i += n_slices) {
            sub_funcs.push_back(batch_funcs[i]);
            sub_set.insert(batch_funcs[i]);
        }
        AArch64ToLLVMIRLiftingPass lifter(sess.loader, cfg, sess.plt_index_map, inst_calls);
        lifter.func_set = batch_set;
        char mod_name[160];
        std::snprintf(mod_name, sizeof(mod_name), "%s_s%zu", base_name, s);
        ultrs::llvm_ir::Module M(mod_name, "x86_64-pc-linux-gnu");
        for (uint64_t faddr : sub_funcs) {
            auto *fn = M.create_function(cfg.prefix + "_sub_" + AArch64ToLLVMIRLiftingPass::hex8(faddr), faddr, faddr + 4);
            lifter.liftFunction(faddr, M, fn);
            fn->ssa_values.clear();
            for (auto &bb : fn->blocks) {
                bb->llvm_bb = nullptr;
                for (auto &inst : bb->insts) inst.llvm_inst = nullptr;
            }
            if (fn->llvm_fn) fn->llvm_fn->deleteBody();
            fn->synthetic_ssa_vals.clear();
        }
        lifter.populateModuleHeader(M, sub_set, false);
        AArch64ToLLVMIRLiftingPass::runHorizonLoweringPasses(M);
        slice_irs[s] = M.serialize();
        slice_objs[s] = sess.cache_dir + "/" + mod_name + ".p" + std::to_string(::getpid()) + ".o";
        total_lifted_insns += lifter.stats.total_instructions;
    }

    auto compile_one_slice = [&](size_t s) -> int {
        const std::string &ir_str = slice_irs[s];
        if (ir_str.empty()) return 1;
        LLVMContextRef C = LLVMContextCreate();
        LLVMMemoryBufferRef memBuf = LLVMCreateMemoryBufferWithMemoryRange(
            ir_str.data(), ir_str.size(), base_name, 0);
        LLVMModuleRef llvm_mod = nullptr;
        char *errMsg = nullptr;
        if (LLVMParseIRInContext(C, memBuf, &llvm_mod, &errMsg) != 0) {
            fprintf(stderr, "[MALI_JIT] LLVM IR Parse Error (%s): %s\n", base_name, errMsg ? errMsg : "unknown");
            if (errMsg) LLVMDisposeMessage(errMsg);
            LLVMContextDispose(C);
            return 1;
        }
        int crc = runLoweringAndCodegenOnModule(llvm_mod, slice_objs[s].c_str(), false, true, nullptr, !verbose, true);
        LLVMDisposeModule(llvm_mod);
        LLVMContextDispose(C);
        return crc;
    };

    if (n_slices == 1) {
        if (compile_one_slice(0) != 0) return -1;
    } else {
        // Use std::thread with independent per-slice LLVMContextRef instances
        // instead of fork() while holding sess.mtx (unsafe in multi-threaded hosts).
        std::atomic<bool> any_failed{false};
        std::vector<std::thread> workers;
        workers.reserve(n_slices);
        for (size_t s = 0; s < n_slices; ++s) {
            workers.emplace_back([&, s]() {
                if (compile_one_slice(s) != 0) {
                    any_failed.store(true, std::memory_order_relaxed);
                }
            });
        }
        for (auto &w : workers) w.join();
        if (any_failed.load(std::memory_order_relaxed)) return -1;
    }

    // Link PIC .o slices into a temporary shared library via posix_spawnp
    // (avoiding fork() + heap allocations in a multi-threaded host process)
    // and atomically rename into place.
    std::string pid_suffix = ".tmp." + std::to_string(::getpid());
    std::string so_tmp = so_path + pid_suffix;
    std::string funcs_tmp = funcs_path + pid_suffix;
    std::vector<char *> ld_args;
    ld_args.reserve(slice_objs.size() + 6);
    ld_args.push_back(const_cast<char *>("ld"));
    ld_args.push_back(const_cast<char *>("-shared"));
    ld_args.push_back(const_cast<char *>("--hash-style=gnu"));
    ld_args.push_back(const_cast<char *>("-o"));
    ld_args.push_back(const_cast<char *>(so_tmp.c_str()));
    for (const auto &o : slice_objs) ld_args.push_back(const_cast<char *>(o.c_str()));
    ld_args.push_back(nullptr);
    pid_t ld_pid = -1;
    if (posix_spawnp(&ld_pid, "ld", nullptr, nullptr, ld_args.data(), environ) != 0) {
        return -1;
    }
    int ld_status = 0;
    if (waitpid(ld_pid, &ld_status, 0) <= 0 || !WIFEXITED(ld_status) || WEXITSTATUS(ld_status) != 0) {
        std::remove(so_tmp.c_str());
        fprintf(stderr, "[MALI_JIT] ld -shared failed for %s\n", so_path.c_str());
        return -1;
    }
    const char *keep_o = std::getenv("MALI_AOT_JIT_KEEP_OBJ");
    if (!keep_o || std::strcmp(keep_o, "1") != 0) {
        for (const auto &o : slice_objs) std::remove(o.c_str());
    }
    if (std::rename(so_tmp.c_str(), so_path.c_str()) != 0) {
        std::remove(so_tmp.c_str());
        fprintf(stderr, "[MALI_JIT] rename(%s -> %s) failed\n", so_tmp.c_str(), so_path.c_str());
        return -1;
    }

    void *dlh = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!dlh) {
        fprintf(stderr, "[MALI_JIT] dlopen(%s) failed: %s\n", so_path.c_str(), dlerror());
        return -1;
    }
    sess.loaded_batch_handles.push_back(dlh);
    sess.loaded_so_by_path[so_path] = dlh;

    std::string batch_base = sess.cache_dir + "/" + base_name;
    int registered = 0;
    {
        std::ofstream fn_out(funcs_tmp);
        for (uint64_t faddr : batch_funcs) {
            std::string sym = cfg.prefix + "_sub_" + AArch64ToLLVMIRLiftingPass::hex8(faddr);
            void *fn_ptr = dlsym(dlh, sym.c_str());
            if (fn_ptr) {
                if (fn_out) fn_out << AArch64ToLLVMIRLiftingPass::hex8(faddr) << "\n";
                sess.cached_rva_to_base[faddr] = batch_base;
                if (on_compiled) {
                    const char *fname = nullptr;
                    uint32_t fsz = 0;
                    mali_jit_get_func_info(faddr, &fname, &fsz);
                    on_compiled(faddr, fn_ptr, fname ? fname : sym.c_str(), fsz, user);
                }
                registered++;
            }
        }
    }
    std::rename(funcs_tmp.c_str(), funcs_path.c_str());

    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const char *jit_log = std::getenv("MALI_AOT_JIT_LOG");
    const char *icd_log = std::getenv("MALI_AOT_ICD_LOG");
    if ((jit_log && jit_log[0] != '0') || (icd_log && icd_log[0] != '0')) {
        fprintf(stderr, "[MALI_JIT] Compiled batch #%u (root=0x%08" PRIx64 ", %d funcs, %d insns, %zu slices) -> %s in %.2f ms\n",
                bid, root_rva, registered, total_lifted_insns, n_slices, so_path.c_str(), ms);
    }
    return registered;
}

} // extern "C"

