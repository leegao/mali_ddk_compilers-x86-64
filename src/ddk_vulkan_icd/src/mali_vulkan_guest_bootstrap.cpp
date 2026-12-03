#include <cwchar>
#include "mali_vulkan_guest_bootstrap.h"
#include "guest_memory_map.h"
#include "mali_vulkan_icd_surface.h"
#include "mali_bionic_runtime_abi.h"
#include "crash_diagnostics.hpp"
#include "guest_image_bootstrap.hpp"
#include "jit_fallback_session.hpp"
#include "mali_aapcs64_auto_thunks.hpp"
#include "mali_ddk_r54p3_bss_seed.hpp"
#include "mali_guest_image_mapper.hpp"
#include "mali_kbase_backend_abi.h"
#include "guest_heap_allocator.hpp"
#include "aot_so_profiler.hpp"
#include "plt_dispatch_registry.hpp"
#include "runtime_config.hpp"
#include "bionic_stub_dsl.hpp"
#include "elf64_image.hpp"
#if defined(MALI_VULKAN_ICD_HAS_TRACE) && MALI_VULKAN_ICD_HAS_TRACE
#include "trace/trace_classifier.h"
#if __has_include("generated/r54p3_debug_symbols.h")
#include "generated/r54p3_debug_symbols.h"
#define MALI_VK_ICD_HAS_R54P3_DEBUG_SYMS 1
#endif
#include "trace/trace_emitters.h"
#include "trace/trace_model.h"
#include "trace/trace_recorder.h"
#include "aot_so_profiler.hpp"
namespace {
struct VulkanIcdProfilerSymbolRegistrar {
    VulkanIcdProfilerSymbolRegistrar() {
        #if defined(MALI_VK_ICD_HAS_R54P3_DEBUG_SYMS)
        mali_trace_set_debug_symbol_provider(
            &r54p3_lookup_debug_symbol_by_va,
            [](MaliTraceSymbolVisitorFn visitor, void* user) {
                for (size_t i = 0; i < kR54p3DebugSymbolCount; ++i) {
                    visitor(kR54p3DebugSymbols[i].rva, kR54p3DebugSymbols[i].name, user);
                }
            },
            kR54p3DebugSymbolCount);
#endif
        aot_so_profiler_set_symbol_resolver(&mali_trace_lookup_debug_symbol);
    }
};
static VulkanIcdProfilerSymbolRegistrar g_vk_icd_profiler_symbol_registrar;
} // namespace
#include <sys/stat.h>
#endif

#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(MALI_VULKAN_ICD_HAS_LIFTED_AOT) && MALI_VULKAN_ICD_HAS_LIFTED_AOT
#include "r54p3_plt_imports.inc"
#endif

#if defined(MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP) && MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP
#include "r54p3_libcpp_plt_imports.inc"
extern "C" {
#define LIBCPP_FUNC_EXPORT(sym, rva, fn) void fn(AOTCPUState *cpu);
#include "r54p3_libcpp_exports.inc"
#undef LIBCPP_FUNC_EXPORT
void libcpp_run_dt_init_array(AOTCPUState *cpu);
}
#endif

extern "C" {
const MaliKbaseBackendOps *mali_vulkan_icd_active_backend_ops(void);

__attribute__((weak)) uint64_t aot_get_init_array_count(void) { return 0ULL; }
__attribute__((weak)) void aot_run_dt_init_array_entry(AOTCPUState * /*cpu*/, uint64_t /*idx*/) {}
__attribute__((weak)) uint64_t aot_get_kbase_page_shift_addr(void) { return 0ULL; }
void mali_vk_dispatch_indirect_target(AOTCPUState *cpu, uint64_t pc);
__attribute__((weak)) void aot_unhandled_plt(AOTCPUState *cpu, uint64_t pc) {
    mali_vk_dispatch_indirect_target(cpu, pc);
}

__attribute__((visibility("default"), weak)) uint64_t __mali_guest_malloc(uint64_t size) {
    return GuestHeapAllocator::global().alloc(size ? static_cast<size_t>(size) : 16U, 16U);
}

__attribute__((visibility("default"), weak)) uint64_t __mali_guest_calloc(uint64_t n, uint64_t size) {
    return GuestHeapAllocator::global().calloc(n ? static_cast<size_t>(n) : 1U,
                                               size ? static_cast<size_t>(size) : 1U);
}

__attribute__((visibility("default"), weak)) uint64_t __mali_guest_aligned_alloc(uint64_t size, uint64_t align) {
    size_t a = align < sizeof(void *) ? sizeof(void *) : static_cast<size_t>(align);
    return GuestHeapAllocator::global().alloc(size ? static_cast<size_t>(size) : 16U, a);
}

__attribute__((visibility("default"), weak)) uint64_t __mali_guest_realloc(uint64_t ptr, uint64_t size) {
    if (ptr >= mali_bionic::mem::kGuestDriverBase && ptr < mali_bionic::mem::kGuestPltBase) {
        const size_t req = size ? static_cast<size_t>(size) : 16U;
        const size_t max_avail = static_cast<size_t>(mali_bionic::mem::kGuestPltBase - ptr);
        const size_t copy_len = req < max_avail ? req : max_avail;
        std::fprintf(stderr,
                     "[mali_bionic] WARNING: __mali_guest_realloc(0x%" PRIx64 ", size=%zu) on guest-image pointer; "
                     "allocating fresh buffer and copying %zu bytes\n",
                     ptr, req, copy_len);
        uint64_t dst = __mali_guest_malloc(req);
        if (dst && copy_len > 0) {
            std::memcpy(reinterpret_cast<void *>(dst), reinterpret_cast<const void *>(ptr), copy_len);
        }
        return dst;
    }
    if (ptr == 0 || GuestHeapAllocator::global().owns(ptr)) {
        return GuestHeapAllocator::global().realloc(ptr, size ? static_cast<size_t>(size) : 16U);
    }
    void *p = std::realloc(reinterpret_cast<void *>(ptr), size ? static_cast<size_t>(size) : 16U);
    return reinterpret_cast<uint64_t>(p);
}

__attribute__((visibility("default"), weak)) void __mali_guest_free(uint64_t ptr) {
    if (GuestHeapAllocator::global().owns(ptr)) {
        GuestHeapAllocator::global().free(ptr);
        return;
    }
    if (ptr >= 0x10000ULL && (ptr < mali_bionic::mem::kGuestDriverBase || ptr >= mali_bionic::mem::kGuestPltBase)) {
        std::free(reinterpret_cast<void *>(ptr));
    }
}

__attribute__((visibility("default"), weak)) int64_t __mali_cxa_guard_acquire(uint64_t guard_va) {
    return mali_bionic_cxa_guard_acquire(guard_va);
}

__attribute__((visibility("default"), weak)) void __mali_cxa_guard_release(uint64_t guard_va) {
    mali_bionic_cxa_guard_release(guard_va);
}

__attribute__((visibility("default"), weak)) void __mali_cxa_guard_abort(uint64_t guard_va) {
    mali_bionic_cxa_guard_abort(guard_va);
}

#if defined(MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP) && MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP
MaliAotPltFn g_libcpp_plt_table[LIBCPP_PLT_TABLE_COUNT > 0 ? LIBCPP_PLT_TABLE_COUNT : 1] = {};
#endif
}

namespace {

constexpr uint64_t kGuestImageBase = mali_bionic::mem::kGuestDriverBase;
constexpr uint64_t kLibcppImageBase = mali_bionic::mem::kGuestLibcppBase;
constexpr uint64_t kHleTlsdescMagic = 0xF000FFF4ULL;
constexpr uint32_t kMaliProfileG615Csf = 0xB883U;

#if defined(MALI_VULKAN_ICD_HAS_LIFTED_AOT) && MALI_VULKAN_ICD_HAS_LIFTED_AOT
const char *kGeneratedPltNames[MALI_PLT_TABLE_COUNT > 0 ? MALI_PLT_TABLE_COUNT : 1] = {
#define MALI_PLT_IMPORT(idx, name) name,
#include "r54p3_plt_imports.inc"
#undef MALI_PLT_IMPORT
};
constexpr size_t kGeneratedPltCount = MALI_PLT_TABLE_COUNT;
#else
const char *kGeneratedPltNames[1] = {nullptr};
constexpr size_t kGeneratedPltCount = 0;
#endif

#if defined(MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP) && MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP
const char *kLibcppPltNames[LIBCPP_PLT_TABLE_COUNT > 0 ? LIBCPP_PLT_TABLE_COUNT : 1] = {
#define LIBCPP_PLT_IMPORT(idx, name) name,
#include "r54p3_libcpp_plt_imports.inc"
#undef LIBCPP_PLT_IMPORT
};
constexpr size_t kLibcppPltCount = LIBCPP_PLT_TABLE_COUNT;

struct LibcppFuncExportDesc {
    const char *sym;
    uint64_t rva;
    MaliAotPltFn fn;
};
const LibcppFuncExportDesc kLibcppFuncExports[] = {
#define LIBCPP_FUNC_EXPORT(sym, rva, fn) {sym, rva, &fn},
#include "r54p3_libcpp_exports.inc"
#undef LIBCPP_FUNC_EXPORT
};

struct LibcppDataExportDesc {
    const char *sym;
    uint64_t rva;
};
const LibcppDataExportDesc kLibcppDataExports[] = {
#define LIBCPP_DATA_EXPORT(sym, rva) {sym, rva},
#include "r54p3_libcpp_exports.inc"
#undef LIBCPP_DATA_EXPORT
};
#endif

std::mutex g_bootstrap_mu;
bool g_bootstrap_done = false;
void *g_self_dl_handle = RTLD_DEFAULT;

MaliVulkanGuestBootstrapResult g_cached_result{};
std::unordered_map<std::string, MaliVulkanLiftedGuestFn> g_bound_guest_fns;
std::atomic<uint64_t> g_unlifted_guest_hits{0};
std::mutex g_unhandled_log_mu;
std::unordered_set<uint64_t> g_unlifted_va_logged;
std::string g_detected_ddk_release;

bool pltTraceEnabled() {
    return mali_bionic::RuntimeConfig::fromEnvironment().stub_trace;
}

void vkJitDumpSeedsOnExit() {
    mali_bionic::JitFallbackSession::global().dumpSeedsIfRequested();
}

void configureVkJitSession(const char *ddk_so_path) {
    static std::once_flag s_atexit_once;
    std::call_once(s_atexit_once, []() { std::atexit(vkJitDumpSeedsOnExit); });
    mali_bionic::JitSessionConfig cfg{};
    cfg.image_base = kGuestImageBase;
    cfg.image_span = 0x10000000ULL;
    if (ddk_so_path && ddk_so_path[0]) {
        cfg.so_path = ddk_so_path;
    } else {
        cfg.so_path = mali_bionic::RuntimeConfig::fromEnvironment().driver_so_path;
#ifdef MALI_VULKAN_ICD_DDK_SO_DEFAULT
        if (cfg.so_path.empty()) cfg.so_path = MALI_VULKAN_ICD_DDK_SO_DEFAULT;
#endif
    }
    cfg.default_cache_dir = ".mali_vk_icd_jit_cache";
#ifdef MALI_VULKAN_ICD_JIT_LIB_PATH
    cfg.compiled_jit_lib_hint = MALI_VULKAN_ICD_JIT_LIB_PATH;
#endif
    cfg.plt_slot_names = kGeneratedPltNames;
    cfg.plt_slot_count = kGeneratedPltCount;
    cfg.plt_table_name = "g_aot_plt_table";
#ifdef MALI_AOT_NO_JIT
    cfg.disable_jit_compile_time = true;
#endif
    cfg.self_symbol_addr = reinterpret_cast<const void *>(&mali_vk_dispatch_indirect_target);
    cfg.default_batch_max = 64;
    cfg.default_batch_depth = 3;
    mali_bionic::JitFallbackSession::global().configure(cfg);
}

bool tryDispatchGuestVa(AOTCPUState *cpu, uint64_t entry_va) {
    if (!cpu) return false;
    if (entry_va == kHleTlsdescMagic) {
        uint64_t tls_slot = cpu->x[0];
        cpu->x[0] = *reinterpret_cast<const uint64_t *>(tls_slot + 8ULL);
        return true;
    }
    if (mali_bionic::PltDispatchRegistry::global().tryDispatchSynthPltVa(cpu, entry_va)) {
        return true;
    }
    if (entry_va >= kGuestImageBase && entry_va < kGuestImageBase + 0x10000000ULL) {
        return mali_aot_dispatch_indirect(cpu, entry_va) != 0;
    }
    if (entry_va >= kLibcppImageBase && entry_va < kLibcppImageBase + 0x10000000ULL) {
        auto &sess = mali_bionic::JitFallbackSession::global();
        if (auto fn = sess.lookupFast(entry_va)) {
            fn(cpu);
            return true;
        }
        if (auto fn = sess.lookupLibcppSymbol(entry_va - kLibcppImageBase)) {
            sess.insertFast(entry_va, fn);
            fn(cpu);
            return true;
        }
        return false;
    }
    return false;
}

void vkGuestEntryDispatcher(AOTCPUState *cpu, uint64_t entry_va) {
    if (cpu && (cpu->sp == 0 || cpu->tpidr_el0 == 0 || cpu->x[30] == 0)) {
        mali_bionic::GuestThreadContext::current().ensureCpuDefaults(cpu);
    }
    (void)tryDispatchGuestVa(cpu, entry_va);
}

uint32_t populateLibcppExportTables() {
    auto &reg = mali_bionic::PltDispatchRegistry::global();
    reg.clearLibcppExports();
    uint32_t count = 0;
#if defined(MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP) && MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP
    for (const auto &e : kLibcppFuncExports) {
        reg.registerLibcppExport(e.sym, e.rva, e.fn, true);
        count++;
    }
    for (const auto &e : kLibcppDataExports) {
        reg.registerLibcppExport(e.sym, e.rva, nullptr, false);
    }
#endif
    return count;
}

std::string resolveLibcppPath(const char *ddk_so_path) {
    const std::string env_path = mali_bionic::RuntimeConfig::fromEnvironment().libcpp_so_path;
    if (!env_path.empty() && ::access(env_path.c_str(), R_OK) == 0) {
        return env_path;
    }
    if (ddk_so_path && ddk_so_path[0]) {
        std::string ddk_str(ddk_so_path);
        size_t slash = ddk_str.find_last_of('/');
        if (slash != std::string::npos) {
            std::string sibling = ddk_str.substr(0, slash + 1) + "libc++_shared.so";
            if (::access(sibling.c_str(), R_OK) == 0) return sibling;
        }
    }
    if (::access("ddk/libc++_shared.so", R_OK) == 0) {
        return std::string("ddk/libc++_shared.so");
    }
    return std::string();
}

bool seedMaliStaticBssPointers(uint8_t *img_base, size_t img_sz, const mali_bionic::MaliDdkBssLayout *layout) {
    uint64_t ps_addr = aot_get_kbase_page_shift_addr();
    if (ps_addr == 0 && layout && layout->kbase_page_shift_off != 0) {
        ps_addr = kGuestImageBase + layout->kbase_page_shift_off;
    }
    if (ps_addr >= kGuestImageBase && ps_addr + 4 <= kGuestImageBase + img_sz) {
        *reinterpret_cast<uint32_t *>(ps_addr) = 12U;
    }
    if (!img_base || !layout || img_sz < layout->min_image_size) {
        return false;
    }

    mali_bionic::MaliGpuDeviceProfile gpu_prof{};
    gpu_prof.product_id = kMaliProfileG615Csf;
    const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
    if (ops && ops->open_mali && ops->ioctl_mali && ops->close_mali) {
        int mfd = ops->open_mali("/dev/mali0", O_RDWR, 0);
        if (mfd >= 0) {
            uint8_t tlv[2048]{};
            struct { uint64_t buffer; uint32_t size; uint32_t flags; } gp{
                reinterpret_cast<uint64_t>(tlv), sizeof(tlv), 0};
            int sz = ops->ioctl_mali(mfd, 0xc0108003UL /* KBASE_IOCTL_GET_GPUPROPS */, &gp);
            if (sz > 0 && sz <= static_cast<int>(sizeof(tlv))) {
                mali_bionic::parseGpuProductIdFromTlv(tlv, static_cast<size_t>(sz), gpu_prof.product_id);
            }
            ops->close_mali(mfd);
        }
    }
    gpu_prof.device_name = mali_bionic::gpuNameForProductId(gpu_prof.product_id);
    mali_bionic::MaliR54p3BssOffsets bss_off{};
    bss_off.min_image_size      = layout->min_image_size;
    bss_off.bss_refcount_off    = layout->ddebug_magic_off;
    bss_off.bss_gpu_count_off   = layout->gpu_count_off;
    bss_off.bss_gpu_tbl_off     = layout->gpu_tbl_ptr_off;
    bss_off.bss_kver_major_off  = layout->gpu_ready_flag_off;
    bss_off.bss_gpu_entry_a_off = layout->gpu_entry_ptr_off;
    bss_off.bss_ddebug_a_off    = layout->ddebug_cfg_ptr1_off;
    bss_off.bss_ddebug_b_off    = layout->ddebug_cfg_ptr2_off;
    bss_off.bss_gpu_entry_b_off = layout->gpu_entry_alias_off;
    return mali_bionic::seedR54p3StaticBss(img_base, img_sz, gpu_prof, bss_off);
}

#if defined(MALI_VULKAN_ICD_HAS_TRACE) && MALI_VULKAN_ICD_HAS_TRACE
std::string g_vk_trace_out_dir;
std::once_flag g_vk_trace_init_once;
mali_trace::TraceClassifier g_vk_trace_classifier;

using LiftedKoTraceSinkFn = void (*)(const char *, const char *, uint64_t, bool, int64_t);
using SetKoTraceSinkFn = void (*)(LiftedKoTraceSinkFn);
std::mutex g_vk_ko_sym_mu;
std::unordered_map<uint32_t, std::string> g_vk_ko_sym_storage;

void vkKoTraceSink(const char *ko_profile, const char *fn_name, uint64_t entry_pc, bool is_enter, int64_t ret_val) {
    (void)ko_profile;
    auto &rec = mali_trace::TraceRecorder::instance();
    if (!rec.is_active()) return;
    const uint32_t synth_rva = 0x0F000000U | (static_cast<uint32_t>(entry_pc) & 0x00FFFFFFU);
    if (is_enter && fn_name && fn_name[0]) {
        std::lock_guard<std::mutex> lk(g_vk_ko_sym_mu);
        auto it = g_vk_ko_sym_storage.find(synth_rva);
        if (it == g_vk_ko_sym_storage.end()) {
            auto ins = g_vk_ko_sym_storage.emplace(synth_rva, std::string("kbase::") + fn_name);
            g_vk_trace_classifier.register_synthetic_symbol(synth_rva, ins.first->second.c_str());
        }
    }
    const uint64_t synthetic_va = mali_bionic::mem::kGuestDriverBase + static_cast<uint64_t>(synth_rva);
    if (is_enter) {
        rec.on_fn_enter(synthetic_va, entry_pc, 0);
    } else {
        (void)ret_val;
        rec.on_fn_exit(synthetic_va);
    }
}

void attachKoTraceSinkIfPresent() {
    auto setter = reinterpret_cast<SetKoTraceSinkFn>(dlsym(RTLD_DEFAULT, "lifted_ko_set_trace_sink"));
    if (setter) setter(&vkKoTraceSink);
}

void vkTraceFlushOnExit() {
    auto setter = reinterpret_cast<SetKoTraceSinkFn>(dlsym(RTLD_DEFAULT, "lifted_ko_set_trace_sink"));
    if (setter) setter(nullptr);
    auto &rec = mali_trace::TraceRecorder::instance();
    if (!rec.is_active()) return;
    rec.stop();
    if (g_vk_trace_out_dir.empty()) return;
    ::mkdir(g_vk_trace_out_dir.c_str(), 0755);
    mali_trace::TraceRunMeta meta{};
    meta.shader_path = "vk_icd";
    meta.stage = "vulkan";
    auto trace = mali_trace::TraceModelBuilder::build(rec, meta);
    const std::string proto_bytes = mali_trace::emit_perfetto_protobuf(trace);
    const std::string out_file = g_vk_trace_out_dir + "/trace.perfetto-trace";
    std::ofstream ofs(out_file, std::ios::binary);
    if (ofs) ofs.write(proto_bytes.data(), static_cast<std::streamsize>(proto_bytes.size()));
}

void maybeInitVkPerfettoTrace() {
    const auto rcfg = mali_bionic::RuntimeConfig::fromEnvironment();
    const bool want_trace = ((rcfg.so_debug_flags & AOT_SO_DEBUG_COMPILER_TRACE) != 0U) ||
                            !rcfg.vk_trace_out.empty();
    if (!want_trace) return;
    static std::mutex trace_start_mu;
    static bool atexit_registered = false;
    std::lock_guard<std::mutex> lk(trace_start_mu);
    auto &rec = mali_trace::TraceRecorder::instance();
    if (!rec.is_active()) {
        g_vk_trace_out_dir = rcfg.vk_trace_out.empty() ? "/tmp/mali_vk_trace" : rcfg.vk_trace_out;
        mali_trace::TraceConfig tcfg{};
        tcfg.enabled = true;
        tcfg.out_dir = g_vk_trace_out_dir;
        tcfg.view_perfetto = true;
        if (g_vk_trace_classifier.table_capacity() == 0) {
            g_vk_trace_classifier.initialize({}, tcfg.include_regex);
        }
        rec.reset();
        rec.start(tcfg, &g_vk_trace_classifier, {});
        aot_so_set_debug_flags(aot_so_get_debug_flags() | AOT_SO_DEBUG_COMPILER_TRACE);
        if (!atexit_registered) {
            std::atexit(vkTraceFlushOnExit);
            atexit_registered = true;
        }
    }
    attachKoTraceSinkIfPresent();
}
#else
void vkTraceFlushOnExit() {}
void maybeInitVkPerfettoTrace() {}
#endif

extern "C" void mali_vulkan_icd_flush_trace(void) {
    vkTraceFlushOnExit();
}

#if defined(MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP) && MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP
void dispatchLibcppPltSlot(size_t idx, AOTCPUState *cpu) {
    const std::string sym = (idx < kLibcppPltCount && kLibcppPltNames[idx]) ? std::string(kLibcppPltNames[idx]) : std::string();
    if (!sym.empty()) {
        if (mali_bionic_dispatch_plt_symbol(sym.c_str(), cpu)) return;
        if (auto fn = mali_bionic::PltDispatchRegistry::global().lookupLibcppFunc(sym)) {
            fn(cpu);
            return;
        }
    }
    mali_bionic::PltDispatchRegistry::global().reportUnhandledPlt("libcpp_plt", idx, sym, cpu);
}

template <size_t Idx>
void libcppPltTrampoline(AOTCPUState *cpu) {
    dispatchLibcppPltSlot(Idx, cpu);
}

template <size_t... Is>
void installLibcppPltTrampolinesImpl(std::index_sequence<Is...>) {
    ((g_libcpp_plt_table[Is] = &libcppPltTrampoline<Is>), ...);
}
#endif

std::string hex8(uint64_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08" PRIx64, v);
    return std::string(buf);
}

} // namespace

extern "C" {

bool mali_bionic_invoke_guest_va(AOTCPUState *cpu, uint64_t target_va) {
    return tryDispatchGuestVa(cpu, target_va);
}

void mali_vk_dispatch_indirect_target(AOTCPUState *cpu, uint64_t pc) {
    if (tryDispatchGuestVa(cpu, pc)) return;
    g_unlifted_guest_hits.fetch_add(1, std::memory_order_relaxed);
    if (pltTraceEnabled()) {
        bool first = false;
        {
            std::lock_guard<std::mutex> lk(g_unhandled_log_mu);
            first = g_unlifted_va_logged.insert(pc).second;
        }
        if (first) {
            uint64_t rva = (pc >= kGuestImageBase && pc < kGuestImageBase + 0x10000000ULL)
                               ? (pc - kGuestImageBase)
                               : ((pc >= kLibcppImageBase && pc < kLibcppImageBase + 0x10000000ULL)
                                      ? (pc - kLibcppImageBase)
                                      : pc);
            std::fprintf(stderr,
                         "[vk_guest_indirect] unlifted target_va=0x%" PRIx64 " rva=0x%08" PRIx64
                         " x0=0x%" PRIx64 " lr=0x%" PRIx64 "\n",
                         pc, rva, cpu ? cpu->x[0] : 0ULL, cpu ? cpu->x[30] : 0ULL);
        }
    }
    if (cpu) cpu->x[0] = 0;
}

__attribute__((visibility("default")))
void mali_jit_on_enter(AOTCPUState *cpu, uint64_t rva) {
#ifndef MALI_AOT_NO_JIT
    mali_bionic::JitFallbackSession::global().recordEnter(cpu, rva);
#else
    (void)cpu;
    (void)rva;
#endif
}

void mali_jit_dispatch(AOTCPUState *cpu, uint64_t target_va) {
    mali_vk_dispatch_indirect_target(cpu, target_va);
}

int64_t mali_vulkan_icd_invoke_guest_fn(MaliVulkanLiftedGuestFn fn,
                                        uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                        uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
    return mali_bionic::GuestThreadContext::current().invokeAapcs64Raw12(
        fn, a0, a1, a2, a3, a4, a5, a6, a7);
}

int mali_vulkan_icd_init_lifted_guest(const char *ddk_so_path,
                                      MaliVulkanGuestBootstrapResult *out_res) {
    std::lock_guard<std::mutex> lk(g_bootstrap_mu);
    maybeInitVkPerfettoTrace();
    if (g_bootstrap_done) {
        if (out_res) *out_res = g_cached_result;
        return g_cached_result.ok ? 0 : -1;
    }

    MaliVulkanGuestBootstrapResult res{};
#if defined(MALI_VULKAN_ICD_HAS_LIFTED_AOT) && MALI_VULKAN_ICD_HAS_LIFTED_AOT
    res.has_lifted_aot = 1;
#else
    res.has_lifted_aot = 0;
#endif

    if (!ddk_so_path || ddk_so_path[0] == '\0') {
        if (out_res) *out_res = res;
        return -1;
    }

    // Verify GNU Build-ID if MALI_AOT_EXPECTED_BUILD_ID is requested.
    std::string actual_bid;
    std::string bid_err;
    const std::string expected_bid_str = mali_bionic::RuntimeConfig::fromEnvironment().expected_build_id;
    const char *expected_bid = expected_bid_str.empty() ? nullptr : expected_bid_str.c_str();
    if (!mali_bionic::GuestImageBootstrap::verifyGuestBuildId(
            ddk_so_path, expected_bid, false, &actual_bid, &bid_err)) {
        std::fprintf(stderr, "%s\n", bid_err.c_str());
        if (out_res) *out_res = res;
        return -1;
    }

    auto &plt_reg = mali_bionic::PltDispatchRegistry::global();
    res.libcpp_exports_bound = populateLibcppExportTables();

    // Map sibling libc++_shared.so at 0x500000000 if present on disk.
    std::unordered_map<std::string, uint64_t> libcpp_elf_syms;
    const std::string libcpp_path = resolveLibcppPath(ddk_so_path);
    if (!libcpp_path.empty()) {
        mali_bionic::elf::Elf64Image libcpp_loader;
        std::string libcpp_err;
        if (mali_bionic::elf::Elf64Image::loadFromFile(libcpp_path, libcpp_loader, libcpp_err)) {
            void *libcpp_mapped = MaliIcdImageMapper::mapLinearImage(kLibcppImageBase, libcpp_loader.elf);
            if (libcpp_mapped) {
                mali_bionic::GuestImageBootstrap::rebaseRelativeDataSlots(
                    libcpp_mapped, libcpp_loader.elf.size(), kLibcppImageBase,
                    libcpp_loader.relocated_data_slots);
                for (const auto &gd : libcpp_loader.glob_dat_relocs) {
                    if (gd.r_offset + 8 > libcpp_loader.elf.size()) continue;
                    uint64_t val = 0;
                    if (void *host_sym = mali_bionic::PltDispatchRegistry::resolveHostGlobDatSymbol(gd.sym_name)) {
                        val = reinterpret_cast<uint64_t>(host_sym);
                    } else {
                        auto it = libcpp_loader.addr_by_name.find(gd.sym_name);
                        if (it != libcpp_loader.addr_by_name.end()) {
                            val = kLibcppImageBase + it->second;
                        }
                    }
                    std::memcpy(static_cast<uint8_t *>(libcpp_mapped) + gd.r_offset, &val, sizeof(val));
                }
                for (const auto &kv : libcpp_loader.addr_by_name) {
                    libcpp_elf_syms[kv.first] = kv.second;
                    size_t p = kv.first.find("St6__ndk1");
                    if (p != std::string::npos) {
                        std::string a = kv.first;
                        a.replace(p, 9, "St3__1");
                        libcpp_elf_syms[a] = kv.second;
                    }
                }
                res.libcpp_mapped = 1;
                res.libcpp_image_base = kLibcppImageBase;
            }
        }
    }

    mali_bionic::elf::Elf64Image loader;
    std::string drv_err;
    if (!mali_bionic::elf::Elf64Image::loadFromFile(ddk_so_path, loader, drv_err)) {
        if (out_res) *out_res = res;
        return -1;
    }
    mali_bionic::elf::MaliHalDiscovery hal_info;
    mali_bionic::elf::discoverMaliHalEntries(loader, hal_info);

    const size_t img_sz = loader.elf.size();
    const size_t map_sz = (img_sz > 0x04000000ULL) ? img_sz : 0x04000000ULL;
    void *mapped = MaliIcdImageMapper::mapLinearImage(kGuestImageBase, loader.elf, map_sz);
    if (!mapped) {
        if (out_res) *out_res = res;
        return -1;
    }

    res.image_base = kGuestImageBase;
    res.image_size = img_sz;
    res.relative_relocs_applied = mali_bionic::GuestImageBootstrap::rebaseRelativeDataSlots(
        mapped, img_sz, kGuestImageBase, loader.relocated_data_slots);

    // Install shared PLT dispatch trampolines and bind slot names before GLOB_DAT resolution.
    plt_reg.installDefaultTrampolines();
#if defined(MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP) && MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP
    installLibcppPltTrampolinesImpl(std::make_index_sequence<kLibcppPltCount>{});
#endif
    if (kGeneratedPltCount > 0) {
        res.plt_slots_bound = static_cast<uint32_t>(plt_reg.bindSlotNames(kGeneratedPltNames, kGeneratedPltCount));
        res.plt_slots_total = static_cast<uint32_t>(kGeneratedPltCount);
    } else {
        std::vector<const char *> syms;
        syms.reserve(loader.plt_map.size());
        for (const auto &kv : loader.plt_map) syms.push_back(kv.second.c_str());
        res.plt_slots_bound = static_cast<uint32_t>(plt_reg.bindSlotNames(syms.data(), syms.size()));
        res.plt_slots_total = static_cast<uint32_t>(syms.size());
    }

    // Apply R_AARCH64_GLOB_DAT relocations into the mapped libGLES_mali.so image.
    uint32_t glob_applied = 0;
    for (const auto &gd : loader.glob_dat_relocs) {
        if (gd.r_offset + 8 > img_sz) continue;
        uint64_t val = 0;
        if (void *host_sym = mali_bionic::PltDispatchRegistry::resolveHostGlobDatSymbol(gd.sym_name)) {
            val = reinterpret_cast<uint64_t>(host_sym);
        } else if (auto it = loader.addr_by_name.find(gd.sym_name); it != loader.addr_by_name.end()) {
            val = kGuestImageBase + it->second;
        } else if (res.libcpp_mapped) {
            if (uint64_t drva = plt_reg.lookupLibcppDataRva(gd.sym_name)) {
                val = kLibcppImageBase + drva;
            } else if (uint64_t frva = plt_reg.lookupLibcppFuncRva(gd.sym_name)) {
                val = kLibcppImageBase + frva;
            } else if (auto eit = libcpp_elf_syms.find(gd.sym_name); eit != libcpp_elf_syms.end()) {
                val = kLibcppImageBase + eit->second;
            } else if (int64_t pidx = plt_reg.lookupPltIndex(gd.sym_name); pidx >= 0) {
                val = mali_bionic::kSynthPltVaBase + static_cast<uint64_t>(pidx) * 4ULL;
            }
        }
        std::memcpy(static_cast<uint8_t *>(mapped) + gd.r_offset, &val, sizeof(val));
        glob_applied++;
    }
    res.glob_dat_relocs_applied = glob_applied;

    {
        std::ifstream raw_in(ddk_so_path, std::ios::binary);
        if (raw_in) {
            std::vector<uint8_t> raw_elf((std::istreambuf_iterator<char>(raw_in)),
                                         std::istreambuf_iterator<char>());
            (void)mali_bionic::GuestImageBootstrap::applyTlsDescRelocations(mapped, img_sz, raw_elf);
        }
    }

    // Seed static BSS device discovery and ddebug tables before .init_array.
    g_detected_ddk_release = mali_bionic::GuestImageBootstrap::detectMaliDdkRelease(loader.elf);
    const mali_bionic::MaliDdkBssLayout *ddk_layout =
        mali_bionic::GuestImageBootstrap::lookupDdkBssLayout(g_detected_ddk_release);
    res.bss_seeded = seedMaliStaticBssPointers(static_cast<uint8_t *>(mapped), map_sz, ddk_layout) ? 1U : 0U;

    // Resolve own shared library handle and register guest dispatcher for pthread_once/pthread_create.
    configureVkJitSession(ddk_so_path);
    g_self_dl_handle = mali_bionic::JitFallbackSession::global().ensureSelfGlobal();
    mali_bionic_set_guest_dispatcher(&vkGuestEntryDispatcher);
    mali_bionic_set_kbase_backend_ops(mali_vulkan_icd_active_backend_ops());
    maybeInitVkPerfettoTrace();

    // Run lifted libc++_shared.so and libGLES_mali.so .init_array constructors under shared SIGSEGV guard.
    {
        AOTCPUState ia_cpu{};
        mali_bionic::GuestThreadContext::current().ensureCpuDefaults(&ia_cpu);
        mali_bionic::InitArrayRunConfig ia_cfg{};
#if defined(MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP) && MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP
        ia_cfg.run_libcpp = (res.libcpp_mapped != 0);
        ia_cfg.run_libcpp_fn = [](AOTCPUState *c) { libcpp_run_dt_init_array(c); };
#endif
        ia_cfg.run_driver = true;
        ia_cfg.driver_entry_count = aot_get_init_array_count();
        ia_cfg.run_driver_entry_fn = [](AOTCPUState *c, uint64_t idx) { aot_run_dt_init_array_entry(c, idx); };
        ia_cfg.reset_stack_fn = [](AOTCPUState &c) {
            c = AOTCPUState{};
            mali_bionic::GuestThreadContext::current().ensureCpuDefaults(&c);
        };
        ia_cfg.log_tag = "MALI_VK_ICD";
        const auto ia_res = mali_bionic::GuestImageBootstrap::runGuardedInitArray(ia_cpu, ia_cfg);
        res.init_array_total = ia_res.total;
        res.init_array_succeeded = ia_res.succeeded;
        res.init_array_skipped = ia_res.skipped;
    }

    mali_bionic::GuestImageBootstrap::seedR54p3FormatTable(
        static_cast<uint8_t *>(mapped), img_sz, map_sz, ddk_layout);
    {
        MaliBionicCrashContext cctx{};
        std::snprintf(cctx.ddk_tag, sizeof(cctx.ddk_tag), "%s",
                      g_detected_ddk_release.empty() ? "vulkan_icd" : g_detected_ddk_release.c_str());
        std::snprintf(cctx.so_path, sizeof(cctx.so_path), "%s", ddk_so_path);
        std::snprintf(cctx.build_id, sizeof(cctx.build_id), "%s",
                      actual_bid.empty() ? "<none>" : actual_bid.c_str());
        std::snprintf(cctx.expected_build_id, sizeof(cctx.expected_build_id), "%s",
                      (expected_bid && expected_bid[0]) ? expected_bid : "<any>");
        cctx.image_base = kGuestImageBase;
        cctx.libcpp_base = kLibcppImageBase;
        cctx.image_mapped = 1;
        cctx.libcpp_mapped = res.libcpp_mapped ? 1 : 0;
        mali_bionic_set_crash_context(&cctx);
        mali_bionic_install_crash_handler();
    }

    void *self_handle = g_self_dl_handle;
    res.vk_entrypoints_discovered = static_cast<uint32_t>(hal_info.vk_dispatch_entries.size());
    uint32_t bound_count = 0;
    for (const auto &entry : hal_info.vk_dispatch_entries) {
        const std::string sym = "aot_sub_" + hex8(entry.second);
        void *fn_ptr = dlsym(self_handle, sym.c_str());
        if (!fn_ptr && self_handle != RTLD_DEFAULT) {
            fn_ptr = dlsym(RTLD_DEFAULT, sym.c_str());
        }
        if (fn_ptr) {
            auto lifted_fn = reinterpret_cast<MaliVulkanLiftedGuestFn>(fn_ptr);
            g_bound_guest_fns[entry.first] = lifted_fn;
            if (mali_vulkan_icd_register_guest_trampoline(entry.first.c_str(), lifted_fn) == 0) {
                bound_count++;
            }
        }
    }
    res.vk_trampolines_bound = bound_count;
    res.ok = 1;

    g_cached_result = res;
    g_bootstrap_done = true;
    if (out_res) *out_res = res;
    return 0;
}

int mali_vulkan_icd_is_lifted_guest_ready(void) {
    std::lock_guard<std::mutex> lk(g_bootstrap_mu);
    return (g_bootstrap_done && g_cached_result.ok) ? 1 : 0;
}

MaliVulkanLiftedGuestFn mali_vulkan_icd_get_guest_entrypoint_fn(const char *vk_name) {
    if (!vk_name) return nullptr;
    std::lock_guard<std::mutex> lk(g_bootstrap_mu);
    auto it = g_bound_guest_fns.find(vk_name);
    return (it != g_bound_guest_fns.end()) ? it->second : nullptr;
}

uint64_t mali_vulkan_icd_get_unhandled_plt_hits(void) {
    return mali_bionic::PltDispatchRegistry::global().unhandledHits();
}

uint64_t mali_vulkan_icd_get_unlifted_guest_hits(void) {
    return g_unlifted_guest_hits.load(std::memory_order_relaxed);
}

const char *mali_vulkan_icd_get_detected_ddk_release(void) {
    return g_detected_ddk_release.c_str();
}

} // extern "C"
