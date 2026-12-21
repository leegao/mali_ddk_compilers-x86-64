#include "ddk_oracle_main.hpp"
#include "runtime_config.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <execinfo.h>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <signal.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include <vector>

#ifndef CMPBE_CHUNKS_VERSION
#define CMPBE_CHUNKS_VERSION 54
#endif
#include "aot_debug_line.hpp"
#include "bionic_libcxx_string.hpp"
#include "cmpbe_chunks.h"
#include "crash_diagnostics.hpp"
#include "compiler_runtime_state.hpp"
#include "mali_aot_runtime.hpp"
#include "guest_heap_allocator.hpp"
#include "aot_so_profiler.hpp"
#include "ddk_profile.hpp"
#include "valhall_spirv_lifter.hpp"
#include "../mali_kbase_abi/mali_kbase_emu.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include "r54p3_cmpbe_boundary.hpp"
#include "r54p3_pass_hooks.hpp"
#include "trace/trace_classifier.hpp"
#include "trace/trace_emitters.hpp"
#include "trace/trace_model.hpp"
#include "trace/trace_recorder.hpp"

extern "C" {
int host_dispatch_compile_and_deserialize_ex(AOTCPUState* cpu, uint64_t ctx, uint64_t opts,
                                             uint32_t gpu_id,
                                             const void* spv, size_t spv_len,
                                             const char* stage, const char* entrypoint,
                                             uint64_t* c_str_out,
                                             const cmpbe_chunk_MBS2** mbs2_out);

using MaliPltFn = void (*)(AOTCPUState*);
extern MaliPltFn g_aot_plt_table[];
bool aot_patch_plt_by_name(const char* sym_name, MaliPltFn fn);

int mali_kbase_emu_open_direct(const char*, int) { return -1; }
int mali_kbase_emu_close_direct(int) { return 0; }
int mali_kbase_emu_ioctl_direct(int, unsigned long, void*) { return -1; }
void* mali_kbase_emu_mmap_direct(void*, size_t, int, int, int, off_t) { return (void*)-1; }
int mali_kbase_emu_munmap_direct(void*, size_t) { return 0; }
ssize_t mali_kbase_emu_read_direct(int, void*, size_t) { return -1; }
int mali_kbase_emu_poll_direct(void*, unsigned long, int) { return 0; }
int mali_kbase_emu_fstat_direct(int, struct stat*) { return -1; }
int mali_kbase_emu_stat_direct(const char*, struct stat*) { return -1; }
int mali_kbase_emu_access_direct(const char* path, int mode) {
    if (!path || !path[0]) return -1;
    if (std::strncmp(path, "/dev/mali", 9) == 0 ||
        std::strncmp(path, "/vendor/", 8) == 0 ||
        std::strncmp(path, "/system/", 8) == 0) {
        return -1;
    }
    return static_cast<int>(::syscall(SYS_faccessat, AT_FDCWD, path, mode, 0));
}
void mali_kbase_emu_register_csf_job_hook(mali_kbase_emu_csf_job_hook_fn, void*) {}

void __mali_hook_vkQueuePresentKHR(AOTCPUState*) {}
void __mali_hook_vkCreateWaylandSurfaceKHR(AOTCPUState*) {}
void __mali_hook_vkCreateXlibSurfaceKHR(AOTCPUState*) {}
void __mali_hook_vkCreateXcbSurfaceKHR(AOTCPUState*) {}

// Weak fallbacks so full-closure compiler builds never fail linking even if an
// unreferenced Vulkan/kbase path lowered to mali_kbase_backend_*.
__attribute__((weak)) int mali_kbase_backend_open(const char* p, int f, unsigned int /*m*/) { return mali_kbase_emu_open_direct(p, f); }
__attribute__((weak)) int mali_kbase_backend_close(int fd) { return mali_kbase_emu_close_direct(fd); }
__attribute__((weak)) int mali_kbase_backend_ioctl(int fd, unsigned long req, void* arg) { return mali_kbase_emu_ioctl_direct(fd, req, arg); }
__attribute__((weak)) void* mali_kbase_backend_mmap(void* a, size_t l, int p, int fl, int fd, int64_t off) { return mali_kbase_emu_mmap_direct(a, l, p, fl, fd, static_cast<off_t>(off)); }
__attribute__((weak)) int mali_kbase_backend_munmap(void* a, size_t l) { return mali_kbase_emu_munmap_direct(a, l); }
__attribute__((weak)) int mali_kbase_backend_poll(void* fds, unsigned long nfds, int t) { return mali_kbase_emu_poll_direct(fds, nfds, t); }
__attribute__((weak)) int64_t mali_kbase_backend_read(int fd, void* b, size_t n) { return mali_kbase_emu_read_direct(fd, b, n); }
__attribute__((weak)) uint64_t mali_kbase_backend_dmabuf_create(void) { return 0xD1A80F01ULL; }
__attribute__((weak)) int mali_kbase_backend_dmabuf_alloc(uint64_t, const char* heap, size_t len, unsigned int, uint64_t) {
    const char* name = (heap && heap[0]) ? heap : "mali_dmabuf";
    int fd = static_cast<int>(syscall(SYS_memfd_create, name, 0U));
    if (fd >= 0 && len > 0) {
        if (ftruncate(fd, static_cast<off_t>(len)) != 0) {
            close(fd);
            return -1;
        }
    }
    return fd;
}
__attribute__((weak)) int mali_kbase_backend_sync_wait(int, int) { return 0; }
__attribute__((weak)) int mali_kbase_backend_sync_merge(const char*, int fd1, int) { return fd1; }
__attribute__((weak)) void mali_kbase_backend_get_stats(MaliKbaseBackendStats* out_stats) {
    if (out_stats) std::memset(out_stats, 0, sizeof(*out_stats));
}
__attribute__((weak)) void mali_kbase_backend_reset_stats(void) {}
__attribute__((weak)) const MaliKbaseBackendOps* mali_kbase_backend_default_ops(void) {
    return mali_bionic_get_kbase_backend_ops();
}
}

std::vector<uint32_t> ValhallISAToSpirvTranslator::translateObjcToSpirv(
    const uint64_t*, size_t, std::vector<ValhallDecodedInstr>*) {
    return {};
}

namespace {

struct LibcxxString : mali_bionic::GuestLibcxxString {
    void destroy() {
        mali_bionic::GuestLibcxxString::destroy(&guest_heap_owns, &guest_heap_free);
    }
    void setFromSpan(const char* src, size_t len) {
        mali_bionic::GuestLibcxxString::setFromSpan(
            src, len, &guest_heap_alloc, &guest_heap_owns, &guest_heap_free);
    }
};

void shim_str_append_n(AOTCPUState* st) {
    auto* s = reinterpret_cast<LibcxxString*>(st->x[0]);
    std::string cur = s->toStdString();
    cur.append(reinterpret_cast<const char*>(st->x[1]), st->x[2]);
    s->setFromSpan(cur.data(), cur.size());
}

void shim_str_assign_str(AOTCPUState* st) {
    auto* dst = reinterpret_cast<LibcxxString*>(st->x[0]);
    const auto* src = reinterpret_cast<const LibcxxString*>(st->x[1]);
    if (dst != src) dst->setFromSpan(src->c_str(), src->size());
}

void shim_new_aligned(AOTCPUState* st) {
    size_t sz = std::max<size_t>(st->x[0], 16);
    size_t align = std::max<size_t>(st->x[1], sizeof(void*));
    st->x[0] = guest_heap_alloc(sz, align);
}

unsigned g_watchdog_seconds = 0;

void on_watchdog_or_sample(int sig, siginfo_t* /*si*/, void* ucv) {
    const bool is_watchdog = (sig == SIGALRM);
    if (is_watchdog) {
        std::fprintf(stderr, "\n[AOT_WATCHDOG] Timed out after %us (possible infinite loop in lifted code)\n",
                     g_watchdog_seconds);
    } else {
        std::fprintf(stderr, "\n[AOT_SAMPLE] Live stack/PC snapshot (SIGUSR1)\n");
    }

    uint64_t hint_fn_rva = 0;
    if (ucv) {
        auto* uc = reinterpret_cast<ucontext_t*>(ucv);
        void* rip_ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]));
        Dl_info dli{};
        const char* sname = (dladdr(rip_ptr, &dli) && dli.dli_sname) ? dli.dli_sname : "<unknown>";
        auto loc = mali_bionic::debug_line::resolve_host_pc(rip_ptr);
        if (loc.found && loc.is_guest_rva) {
            std::fprintf(stderr, "[GUEST_LOC] RIP=%p (%s) -> %s guest_rva=0x%08llx (va=0x%llx)\n",
                         rip_ptr, sname, loc.file,
                         static_cast<unsigned long long>(loc.guest_rva),
                         static_cast<unsigned long long>(IMAGE_BASE + loc.guest_rva));
        } else if (loc.found) {
            std::fprintf(stderr, "[GUEST_LOC] RIP=%p (%s) -> %s:%u:%u\n",
                         rip_ptr, sname, loc.file, loc.line, loc.column);
        } else {
            std::fprintf(stderr, "[GUEST_LOC] RIP=%p (%s)\n", rip_ptr, sname);
        }
        if (std::strncmp(sname, "aot_sub_", 8) == 0) {
            hint_fn_rva = std::strtoull(sname + 8, nullptr, 16);
        }
    }

    void* bt[32];
    int n = backtrace(bt, 32);
    for (int i = 0; i < n; ++i) {
        Dl_info dli{};
        const char* sname = (dladdr(bt[i], &dli) && dli.dli_sname) ? dli.dli_sname : "<unknown>";
        uintptr_t off = (dli.dli_saddr) ? (reinterpret_cast<uintptr_t>(bt[i]) - reinterpret_cast<uintptr_t>(dli.dli_saddr)) : 0;
        if (hint_fn_rva == 0 && std::strncmp(sname, "aot_sub_", 8) == 0) {
            hint_fn_rva = std::strtoull(sname + 8, nullptr, 16);
        }
        auto loc = mali_bionic::debug_line::resolve_host_pc(bt[i]);
        if (loc.found && loc.is_guest_rva) {
            std::fprintf(stderr, "  #%d %s+0x%lx [%p] [guest_rva=0x%08llx]\n",
                         i, sname, static_cast<unsigned long>(off), bt[i],
                         static_cast<unsigned long long>(loc.guest_rva));
        } else if (loc.found) {
            std::fprintf(stderr, "  #%d %s+0x%lx [%p] [%s:%u]\n",
                         i, sname, static_cast<unsigned long>(off), bt[i], loc.file, loc.line);
        } else {
            std::fprintf(stderr, "  #%d %s+0x%lx [%p]\n",
                         i, sname, static_cast<unsigned long>(off), bt[i]);
        }
    }

    if (is_watchdog) {
        aot_so_dump_ring(stderr);
        aot_so_dump_bb_ring(stderr);
        if (hint_fn_rva != 0 && g_aot_so_trace_bb_target == 0) {
            std::fprintf(stderr,
                "[AOT_WATCHDOG] Next step: rerun with AOT_SO_TRACE_BB=0x%llx AOT_SO_WATCHDOG_S=%u "
                "and inspect with bionic2llvm --dump-fn ddk/libGLES_mali.so 0x%llx\n",
                static_cast<unsigned long long>(hint_fn_rva),
                g_watchdog_seconds,
                static_cast<unsigned long long>(hint_fn_rva));
        }
        _exit(124);
    }
}

void add_csv_tokens(const std::string& csv, std::unordered_set<std::string>& dst) {
    std::istringstream iss(csv);
    std::string tok;
    while (std::getline(iss, tok, ',')) {
        if (!tok.empty()) dst.insert(tok);
    }
}

void print_usage(const char* argv0, const mali_bionic::oracle::OracleArchHooks& hooks) {
    std::cerr
        << "Usage: " << argv0 << " --spirv <shader.spv> [options]\n"
        << "Options:\n"
        << "  --spirv <path>            Input SPIR-V binary (also accepted as positional arg)\n"
        << "  --stage <stage>           auto (default) | vertex | fragment | compute | tesc | tese | geom\n"
        << "  --entry <name>            Override SPIR-V entry point name (default: auto-detected)\n"
        << "  --core <name>             " << (hooks.core_help ? hooks.core_help : "GPU core") << "\n"
        << "  --gpu-id <hex>            Explicit Mali GPU ID (default: 0x1c0000)\n"
        << "  --emit <mode>             isa (default) | isa-objc | isa-bin | lir | lir-full | ll | llvm-ir |\n"
        << "                            isa-ir | bisect | equiv-bundle | all\n"
        << "  --pass <name>             Filter emitted IR to a single pass name\n"
        << "  --stop-at <name>          Stop compilation after pass <name> and emit its IR\n"
        << "  --enable-pass <p[,p..]>   Enable specific pass(es)\n"
        << "  --disable-pass <p[,p..]>  Disable specific pass(es)\n"
        << "  --passes <p[,p..]>        Run only the specified pass(es) (driver defaults otherwise)\n"
        << "  --list-passes             Print all hookable LIR/NewPM/Valhall-MIR pass names\n"
        << "  -o, --out <path>          Output path (for --emit isa-bin or --emit equiv-bundle)\n"
        << "  --dump-equiv-json <path>  Write valhall2vulkan-compatible equivalence bundle JSON\n"
        << "  --mbs2                    Print deserialized MBS2 C struct text\n"
        << "  --dump-mbs2 <path>        Write deserialized MBS2 C struct text to file\n"
        << "  --no-normalize-spv        Disable SPIR-V capability normalization\n"
        << "  --timeout <sec>           Internal SIGALRM watchdog timeout in seconds\n"
        << "  --trace-out <dir>         Enable mali-trace and write views into <dir>/\n"
        << "  --trace-views <csv>       perfetto,perfetto-json,flat,summary,dot,all (default: perfetto,flat,summary,dot)\n"
        << "  --trace-filter <preset>   minimal | standard (default) | verbose\n"
        << "  --trace-perfetto-json     Also emit Chrome Trace Event JSON (trace.trace.json)\n"
        << "  --trace-flat-format <fmt> text (default) | json (NDJSON)\n"
        << "  --trace-max-events <N>    Max recorded events cap (default: 2000000)\n"
        << "  --trace-include-regex <r> Promote matching Tier-3 symbols to Tier 1\n"
        << "  --dot-max-nodes <N>       Max vertices in View 4 DOT graph (default: 150)\n"
        << "  --dot-merge-passes        Merge vertices by fn RVA across passes in View 4\n"
        << "  --trace-ra                Log Oracle RAGreedy enqueueImpl/selectOrSplit decisions (google_r54p3)\n"
        << "  --trace-ra=verbose        Same as --trace-ra with segment ranges and split details\n"
        << "  --trace-ra-out <path>     Write --trace-ra log to <path> instead of stderr\n"
        << "  --dump-vrm                Dump VirtRegMap (%vreg -> phys) after RAGreedy (google_r54p3)\n"
        << "  --dump-vrm-out <path>     Write --dump-vrm output to <path> instead of stderr\n"
        << "  --trace-split             Log RAGreedy split/evict details (implies --trace-ra=verbose)\n"
        << "  --trace-sched             Log PostMachineScheduler pickNode decisions (google_r54p3)\n"
        << "  --trace-sched-out <path>  Write --trace-sched log to <path> instead of stderr\n";
}

} // namespace

namespace mali_bionic::oracle {

int run_ddk_oracle_main(int argc, char** argv, const OracleArchHooks& hooks) {
    mali_bionic_install_crash_handler();

    struct sigaction wa{};
    wa.sa_sigaction = on_watchdog_or_sample;
    wa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&wa.sa_mask);
    sigaction(SIGALRM, &wa, nullptr);
    sigaction(SIGUSR1, &wa, nullptr);

    const int wd_sec = mali_bionic::RuntimeConfig::cached().watchdog_seconds;
    if (wd_sec > 0) {
        g_watchdog_seconds = static_cast<unsigned>(wd_sec);
        alarm(g_watchdog_seconds);
    }

    std::string spirv_path;
    std::string stage_str = "auto";
    std::string entry_override;
    std::string dump_mbs2_path;
    std::string dump_equiv_path;
    std::string out_path;
    bool print_mbs2 = false;
    bool normalize_spv = true;
    uint32_t gpu_id = mali_bionic::oracle::get_ddk_profile().default_gpu_id;
    mali_bionic::r54p3::PassHookConfig hook_cfg;
    mali_bionic::trace::TraceConfig trace_cfg;
    std::string trace_views_csv = "perfetto,flat,summary,dot";

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            print_usage(argv[0], hooks);
            return 0;
        } else if (a == "--list-passes") {
            mali_bionic::r54p3::list_hookable_passes(stdout);
            return 0;
        } else if (a == "--spirv" && i + 1 < argc) spirv_path = argv[++i];
        else if (a == "--stage" && i + 1 < argc) stage_str = argv[++i];
        else if (a == "--entry" && i + 1 < argc) entry_override = argv[++i];
        else if (a == "--core" && i + 1 < argc) {
            if (hooks.core_name_to_gpu_id) gpu_id = hooks.core_name_to_gpu_id(argv[++i]);
            else ++i;
        } else if (a == "--gpu-id" && i + 1 < argc) gpu_id = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));
        else if (a == "--emit" && i + 1 < argc) hook_cfg.emit_mode = argv[++i];
        else if (a == "--pass" && i + 1 < argc) hook_cfg.filter_pass = argv[++i];
        else if (a == "--stop-at" && i + 1 < argc) hook_cfg.stop_at_pass = argv[++i];
        else if (a == "--disable-pass" && i + 1 < argc) add_csv_tokens(argv[++i], hook_cfg.disabled_passes);
        else if (a == "--enable-pass" && i + 1 < argc) add_csv_tokens(argv[++i], hook_cfg.enabled_passes);
        else if (a == "--passes" && i + 1 < argc) {
            hook_cfg.has_explicit_pass_list = true;
            add_csv_tokens(argv[++i], hook_cfg.explicit_passes);
        } else if ((a == "-o" || a == "--out") && i + 1 < argc) out_path = argv[++i];
        else if (a == "--dump-equiv-json" && i + 1 < argc) dump_equiv_path = argv[++i];
        else if (a == "--mbs2") print_mbs2 = true;
        else if (a == "--dump-mbs2" && i + 1 < argc) dump_mbs2_path = argv[++i];
        else if (a == "--no-normalize-spv") normalize_spv = false;
        else if (a == "--lib" && i + 1 < argc) { ++i; }
        else if (a == "--timeout" && i + 1 < argc) {
            unsigned long sec = std::strtoul(argv[++i], nullptr, 10);
            if (sec > 0) {
                g_watchdog_seconds = static_cast<unsigned>(sec);
                alarm(g_watchdog_seconds);
            }
        } else if (a == "--trace-out" && i + 1 < argc) {
            trace_cfg.out_dir = argv[++i];
            trace_cfg.enabled = true;
        } else if (a == "--trace-views" && i + 1 < argc) {
            trace_views_csv = argv[++i];
        } else if (a == "--trace-filter" && i + 1 < argc) {
            std::string fp = argv[++i];
            if (fp == "minimal") trace_cfg.filter_preset = mali_bionic::trace::TraceFilterPreset::Minimal;
            else if (fp == "verbose") trace_cfg.filter_preset = mali_bionic::trace::TraceFilterPreset::Verbose;
            else trace_cfg.filter_preset = mali_bionic::trace::TraceFilterPreset::Standard;
        } else if (a == "--trace-perfetto-json") {
            trace_cfg.view_perfetto_json = true;
        } else if (a == "--trace-flat-format" && i + 1 < argc) {
            std::string ff = argv[++i];
            trace_cfg.flat_json_format = (ff == "json" || ff == "ndjson");
        } else if (a == "--trace-max-events" && i + 1 < argc) {
            trace_cfg.max_events = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
        } else if (a == "--trace-include-regex" && i + 1 < argc) {
            trace_cfg.include_regex = argv[++i];
        } else if (a == "--dot-max-nodes" && i + 1 < argc) {
            trace_cfg.dot_max_nodes = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
        } else if (a == "--dot-merge-passes") {
            trace_cfg.dot_merge_passes = true;
        } else if (a == "--trace-ra") {
            hook_cfg.trace_ra = true;
        } else if (a == "--trace-ra=verbose") {
            hook_cfg.trace_ra = true;
            hook_cfg.trace_ra_verbose = true;
        } else if (a == "--trace-ra-out" && i + 1 < argc) {
            hook_cfg.trace_ra = true;
            hook_cfg.trace_ra_out = argv[++i];
        } else if (a == "--dump-vrm") {
            hook_cfg.dump_vrm = true;
        } else if (a == "--dump-vrm-out" && i + 1 < argc) {
            hook_cfg.dump_vrm = true;
            hook_cfg.dump_vrm_out = argv[++i];
        } else if (a == "--trace-split") {
            hook_cfg.trace_split = true;
            hook_cfg.trace_ra = true;
            hook_cfg.trace_ra_verbose = true;
        } else if (a == "--trace-sched") {
            hook_cfg.trace_sched = true;
        } else if (a == "--trace-sched-out" && i + 1 < argc) {
            hook_cfg.trace_sched = true;
            hook_cfg.trace_sched_out = argv[++i];
        } else if (spirv_path.empty() && !a.empty() && a[0] != '-') {
            spirv_path = a;
        }
    }

    if (spirv_path.empty()) {
        print_usage(argv[0], hooks);
        return 1;
    }

    std::ifstream in(spirv_path, std::ios::binary);
    if (!in) {
        std::cerr << "ERROR: cannot open " << spirv_path << "\n";
        return 1;
    }
    std::vector<uint8_t> spv((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    auto spv_meta = mali_bionic::r54p3::inspect_spirv(spv.data(), spv.size());
    if (stage_str == "auto" || stage_str.empty()) {
        stage_str = spv_meta.valid ? spv_meta.stage : "compute";
    }
    std::string entrypoint = !entry_override.empty() ? entry_override : spv_meta.entry_point;
    if (normalize_spv) {
        mali_bionic::r54p3::normalize_spirv_capabilities(spv);
    }

    auto& rt = g_aot_rt;
    if (!rt.ensureInitialized()) {
        std::cerr << "ERROR: panthor2kbase AOT runtime failed to load libGLES_mali.so\n";
        return 1;
    }

    // Patch libc++ PLT entries by symbol name (works across r54p3, r44p1, and future DDKs)
    aot_patch_plt_by_name("_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEPKcm", shim_str_append_n);
    aot_patch_plt_by_name("_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6assignERKS5_", shim_str_assign_str);
    aot_patch_plt_by_name("_ZnwmSt11align_val_t", shim_new_aligned);

    mali_bionic::trace::TraceClassifier trace_classifier;
    if (trace_cfg.enabled) {
        std::unordered_set<std::string> views;
        add_csv_tokens(trace_views_csv, views);
        const bool all_views = views.count("all") > 0;
        if (all_views || views.count("perfetto")) trace_cfg.view_perfetto = true;
        if (all_views || views.count("perfetto-json")) trace_cfg.view_perfetto_json = true;
        if (all_views || views.count("flat")) trace_cfg.view_flat = true;
        if (all_views || views.count("summary")) trace_cfg.view_summary = true;
        if (all_views || views.count("dot")) trace_cfg.view_dot = true;

        auto catalog = mali_bionic::r54p3::get_hooked_pass_catalog();
        trace_classifier.initialize(catalog, trace_cfg.include_regex);
        mali_bionic::trace::TraceRecorder::instance().start(trace_cfg, &trace_classifier, catalog);
        aot_so_set_debug_flags(aot_so_get_debug_flags() | AOT_SO_DEBUG_COMPILER_TRACE);
        hook_cfg.enable_trace = true;
    }

    const auto& ddk_prof = mali_bionic::oracle::get_ddk_profile();
    if (ddk_prof.has_pass_hooks) {
        mali_bionic::r54p3::install_pass_hooks(hook_cfg, rt.mapper.base);
    }

    alignas(16) uint8_t opts[256]{};
    alignas(16) uint8_t ctx[512]{};
    *reinterpret_cast<uint64_t*>(ctx + ddk_prof.ctx_malloc_offset) =
        ddk_prof.rva_ctx_malloc ? (ddk_prof.image_base + ddk_prof.rva_ctx_malloc) : mali_bionic::oracle::kSynthCtxMallocVA;
    *reinterpret_cast<uint64_t*>(ctx + ddk_prof.ctx_free_offset) =
        ddk_prof.rva_ctx_free ? (ddk_prof.image_base + ddk_prof.rva_ctx_free) : mali_bionic::oracle::kSynthCtxFreeVA;
    *reinterpret_cast<uint32_t*>(ctx + ddk_prof.ctx_gpu_id_offset) = gpu_id;
    ctx[0x64] = 1;
    ctx[ddk_prof.ctx_spirv_flag_offset] = 1;

    uint64_t c_str_ptr = 0;
    const cmpbe_chunk_MBS2* mbs2_struct = nullptr;
    AOTCPUState st = rt.cpu;
    int rc = host_dispatch_compile_and_deserialize_ex(
        &st,
        reinterpret_cast<uint64_t>(ctx),
        reinterpret_cast<uint64_t>(opts),
        gpu_id,
        spv.data(), spv.size(),
        stage_str.c_str(),
        entrypoint.c_str(),
        &c_str_ptr,
        &mbs2_struct);

    if (ddk_prof.has_pass_hooks) mali_bionic::r54p3::uninstall_pass_hooks(rt.mapper.base);

    auto finalize_and_emit_trace = [&](uint32_t isa_insns) {
        if (!trace_cfg.enabled) return;
        aot_so_set_debug_flags(aot_so_get_debug_flags() & ~AOT_SO_DEBUG_COMPILER_TRACE);
        auto& rec = mali_bionic::trace::TraceRecorder::instance();
        rec.stop();
        mali_bionic::trace::TraceRunMeta meta{};
        meta.shader_path = spirv_path;
        meta.stage = stage_str;
        meta.gpu_id = gpu_id;
        meta.isa_insns = isa_insns;
        meta.stopped_early = mali_bionic::r54p3::was_stopped_early();
        auto model = mali_bionic::trace::TraceModelBuilder::build(rec, meta);
        std::string err;
        if (!mali_bionic::trace::emit_configured_views(model, trace_cfg, &err)) {
            std::cerr << "[mali-trace] ERROR: " << err << "\n";
        } else {
            std::cerr << "[mali-trace] Wrote views to " << trace_cfg.out_dir
                      << " (passes=" << model.passes.size()
                      << ", slices=" << model.slices.size()
                      << ", records=" << model.total_records
                      << ", noise_suppressed=" << model.suppressed_noise_calls
                      << ", dropped=" << model.dropped_records << ")\n";
        }
    };

    if (mali_bionic::r54p3::was_stopped_early()) {
        finalize_and_emit_trace(0);
        return 0;
    }

    const std::string& mode = hook_cfg.emit_mode;
    const bool emit_isa_text = (mode == "isa" || mode == "isa-objc" || mode == "bisect" || mode == "all");
    const bool emit_isa_bin = (mode == "isa-bin");
    const bool emit_equiv = (mode == "equiv-bundle" || !dump_equiv_path.empty());

    if (emit_isa_text || mode == "isa-bin") {
        std::cout << "=== [panthor2kbase AOT+JIT " << ddk_prof.ddk_tag << " Oracle] rc=" << rc
                  << " stage=" << stage_str
                  << " c_str=0x" << std::hex << c_str_ptr
                  << " mbs2=0x" << reinterpret_cast<uint64_t>(mbs2_struct) << std::dec << " ===\n";
    }

    if (rc == 0 && (c_str_ptr || mbs2_struct)) {
        const char* c_str = c_str_ptr ? reinterpret_cast<const char*>(c_str_ptr) : "";
        std::string mbs2_c(c_str);
        size_t mbs2_len = mbs2_c.size();
        if (!dump_mbs2_path.empty() && !mbs2_c.empty()) {
            std::ofstream mbs2_out(dump_mbs2_path, std::ios::binary);
            if (mbs2_out) {
                mbs2_out.write(mbs2_c.data(), static_cast<std::streamsize>(mbs2_len));
                std::cout << "=== [Dumped MBS2 Execution Context: " << dump_mbs2_path
                          << " (" << mbs2_len << " bytes)] ===\n";
            }
        }
        if ((print_mbs2 || mode == "isa-objc" || mode == "all") && !mbs2_c.empty()) {
            std::cout << "=== [STAGE: MBS2 Deserialized C Struct] ===\n" << mbs2_c << "\n";
        }

        if (emit_equiv && mbs2_struct) {
            std::string bundle = mali_bionic::r54p3::build_equiv_bundle_json(spirv_path, stage_str, gpu_id, mbs2_struct);
            std::string target = !dump_equiv_path.empty() ? dump_equiv_path : out_path;
            if (!target.empty()) {
                std::ofstream bout(target, std::ios::binary);
                if (bout) bout << bundle;
            } else {
                std::cout << bundle;
            }
        }

        const cmpbe_chunk_CMMN* cmmn = nullptr;
        if (mbs2_struct) {
            if (mbs2_struct->cfra) cmmn = &mbs2_struct->cfra->cmmn;
            else if (mbs2_struct->cver) cmmn = &mbs2_struct->cver->cmmn;
            else if (mbs2_struct->ccom) cmmn = &mbs2_struct->ccom->cmmn;
            else if (mbs2_struct->ctsc) cmmn = &mbs2_struct->ctsc->cmmn;
            else if (mbs2_struct->ctse) cmmn = &mbs2_struct->ctse->cmmn;
            else if (mbs2_struct->cgeo) cmmn = &mbs2_struct->cgeo->cmmn;
        }

        const char* arch_label = hooks.arch_name ? hooks.arch_name : "Valhall";
        if (cmmn && cmmn->ebin && cmmn->nof_ebin > 0) {
            if (emit_isa_bin) {
                std::string bin_path = !out_path.empty() ? out_path : (spirv_path + ".bin");
                const auto& ob = cmmn->ebin[0].bytecode;
                if (ob.byte_code && ob.size >= 8) {
                    std::ofstream bout(bin_path, std::ios::binary);
                    if (bout) {
                        bout.write(reinterpret_cast<const char*>(ob.byte_code),
                                   static_cast<std::streamsize>(ob.size));
                        std::cout << "=== [Wrote " << arch_label << " ISA Binary: " << bin_path
                                  << " (" << ob.size << " bytes / " << (ob.size / 8) << " instructions)] ===\n";
                    }
                }
            }
            if (emit_isa_text && hooks.disassemble_shader) {
                for (uint32_t ei = 0; ei < cmmn->nof_ebin; ++ei) {
                    const auto& ob = cmmn->ebin[ei].bytecode;
                    if (ob.byte_code && ob.size >= 8) {
                        std::cout << "=== [" << arch_label << " ISA (OBJC " << ob.size
                                  << " bytes / " << (ob.size / 8) << " instructions)] ===\n";
                        hooks.disassemble_shader(stdout, ob.byte_code, ob.size, true, cmmn);
                    }
                }
            }
        }
        uint32_t isa_insns = 0;
        if (cmmn && cmmn->ebin && cmmn->nof_ebin > 0 && cmmn->ebin[0].bytecode.size >= 8) {
            isa_insns = static_cast<uint32_t>(cmmn->ebin[0].bytecode.size / 8);
        }
        finalize_and_emit_trace(isa_insns);
        return 0;
    }
    finalize_and_emit_trace(0);
    return (rc == 0) ? 0 : 1;
}

} // namespace mali_bionic::oracle
