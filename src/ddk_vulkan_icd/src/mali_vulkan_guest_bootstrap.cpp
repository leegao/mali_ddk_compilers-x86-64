#include <cwchar>
#include "mali_vulkan_guest_bootstrap.h"
#include "mali_vulkan_icd_surface.h"
#include "mali_bionic_runtime_abi.h"
#include "mali_bionic_kbase_hooks.h"
#include "bionic_stub_dsl.hpp"
#include "lifting/elf_callgraph.h"

#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <csignal>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <poll.h>
#include <semaphore.h>
#include <sys/eventfd.h>
#include <sys/time.h>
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
typedef void (*MaliVkPltFn)(AOTCPUState *cpu);
extern MaliVkPltFn g_aot_plt_table[1024];

const MaliKbaseBackendOps *mali_vulkan_icd_active_backend_ops(void);

__attribute__((weak)) uint64_t aot_get_init_array_count(void) { return 0ULL; }
__attribute__((weak)) void aot_run_dt_init_array_entry(AOTCPUState * /*cpu*/, uint64_t /*idx*/) {}
__attribute__((weak)) uint64_t aot_get_kbase_page_shift_addr(void) { return 0ULL; }
void mali_vk_dispatch_indirect_target(AOTCPUState *cpu, uint64_t pc);
__attribute__((weak)) void aot_unhandled_plt(AOTCPUState *cpu, uint64_t pc) {
    mali_vk_dispatch_indirect_target(cpu, pc);
}

__attribute__((visibility("default"), weak)) uint64_t __mali_guest_malloc(uint64_t size) {
    void *p = std::calloc(1, size ? static_cast<size_t>(size) : 16U);
    return reinterpret_cast<uint64_t>(p);
}

__attribute__((visibility("default"), weak)) uint64_t __mali_guest_calloc(uint64_t n, uint64_t size) {
    void *p = std::calloc(n ? static_cast<size_t>(n) : 1U, size ? static_cast<size_t>(size) : 1U);
    return reinterpret_cast<uint64_t>(p);
}

__attribute__((visibility("default"), weak)) uint64_t __mali_guest_aligned_alloc(uint64_t size, uint64_t align) {
    size_t a = align < sizeof(void *) ? sizeof(void *) : static_cast<size_t>(align);
    size_t s = size ? static_cast<size_t>(size) : 16U;
    void *p = nullptr;
    if (posix_memalign(&p, a, s) != 0) return 0;
    if (p) std::memset(p, 0, s);
    return reinterpret_cast<uint64_t>(p);
}

__attribute__((visibility("default"), weak)) uint64_t __mali_guest_realloc(uint64_t ptr, uint64_t size) {
    if (ptr >= 0x400000000ULL && ptr < 0x600000000ULL) {
        return __mali_guest_malloc(size);
    }
    void *p = std::realloc(reinterpret_cast<void *>(ptr), size ? static_cast<size_t>(size) : 16U);
    return reinterpret_cast<uint64_t>(p);
}

__attribute__((visibility("default"), weak)) void __mali_guest_free(uint64_t ptr) {
    if (ptr >= 0x10000ULL && (ptr < 0x400000000ULL || ptr >= 0x600000000ULL)) {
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
MaliVkPltFn g_libcpp_plt_table[LIBCPP_PLT_TABLE_COUNT > 0 ? LIBCPP_PLT_TABLE_COUNT : 1] = {};
#endif
}

namespace {

constexpr uint64_t kGuestImageBase = 0x400000000ULL;
constexpr uint64_t kLibcppImageBase = 0x500000000ULL;
constexpr uint64_t kSynthPltVaBase = 0x600000000ULL;
constexpr uint64_t kHleTlsdescMagic = 0xF000FFF4ULL;
constexpr uint64_t kTlsDataBaseOffset = 0x100ULL;
const char *g_guest_progname = "mali_vk_client";
const char *g_aidl_allocator_desc = "android.hardware.graphics.allocator.IAllocator";
constexpr size_t kBootstrapStackSize = 1024U * 1024U;
constexpr size_t kBootstrapTlsSize = 65536U;
constexpr uint64_t kTlsCanaryMagic = 0x544c5343414e4152ULL;
constexpr uint64_t kSentinelLr = 0xdeadbeefcafebabeULL;
constexpr size_t kMaxPltSlots = 1024U;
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
    MaliVkPltFn fn;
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
std::unordered_map<std::string, MaliVkPltFn> g_libcpp_func_exports;
std::unordered_map<std::string, uint64_t> g_libcpp_data_rvas;
std::unordered_map<std::string, uint64_t> g_libcpp_func_rvas;
std::string g_plt_slot_names[kMaxPltSlots];
std::atomic<uint64_t> g_unhandled_plt_hits{0};
std::atomic<uint64_t> g_unlifted_guest_hits{0};
std::mutex g_unhandled_log_mu;
std::unordered_set<std::string> g_unhandled_logged;
std::unordered_set<uint64_t> g_unlifted_va_logged;
std::mutex g_va_cache_mu;
std::unordered_map<uint64_t, MaliVulkanLiftedGuestFn> g_resolved_va_cache;
std::string g_detected_ddk_release;

struct MaliDdkBssLayout {
    const char *release_prefix;
    uint64_t min_image_size;
    uint64_t fmt_rodata_src;
    uint64_t fmt_dst_scratch;
    uint64_t fmt_table_bytes;
    uint64_t fmt_max_bw_off;
    uint64_t fmt_max_bh_off;
    uint64_t fmt_max_layers_off;
    uint64_t fmt_table_ptr_off;
    uint64_t gpu_count_off;
    uint64_t gpu_tbl_ptr_off;
    uint64_t gpu_ready_flag_off;
    uint64_t gpu_entry_ptr_off;
    uint64_t ddebug_magic_off;
    uint64_t ddebug_cfg_ptr1_off;
    uint64_t ddebug_cfg_ptr2_off;
    uint64_t gpu_entry_alias_off;
    uint64_t kbase_page_shift_off;
};

constexpr MaliDdkBssLayout kKnownDdkBssLayouts[] = {
    {
        "r54p3-",
        0x03150000ULL,
        0x003ff0e0ULL,
        0x03fd0000ULL,
        0x3b48ULL,
        0x0314158cULL,
        0x03141590ULL,
        0x03141594ULL,
        0x031462a0ULL,
        0x0314d170ULL,
        0x0314d178ULL,
        0x0314d180ULL,
        0x0314d190ULL,
        0x0314d1c0ULL,
        0x0314d1c8ULL,
        0x0314d1f0ULL,
        0x0314d9d0ULL,
        0x0313b940ULL,
    },
};

std::string detectMaliDdkRelease(const std::vector<uint8_t> &elf_bytes) {
    const uint8_t *d = elf_bytes.data();
    const size_t n = elf_bytes.size();
    for (size_t i = 0; i + 12 < n; ++i) {
        if (d[i] == 'r' &&
            d[i + 1] >= '3' && d[i + 1] <= '6' &&
            d[i + 2] >= '0' && d[i + 2] <= '9' &&
            d[i + 3] == 'p' &&
            d[i + 4] >= '0' && d[i + 4] <= '9' &&
            d[i + 5] == '-') {
            if (i > 0 && d[i - 1] != 0 && d[i - 1] != ' ' && d[i - 1] != ':') continue;
            size_t end = i + 6;
            while (end < n && end < i + 24 &&
                   ((d[end] >= '0' && d[end] <= '9') ||
                    (d[end] >= 'a' && d[end] <= 'z') ||
                    (d[end] >= 'A' && d[end] <= 'Z'))) {
                end++;
            }
            if (end >= i + 10) {
                return std::string(reinterpret_cast<const char *>(d + i), end - i);
            }
        }
    }
    return std::string();
}

const MaliDdkBssLayout *lookupDdkBssLayout(const std::string &release) {
    for (const auto &layout : kKnownDdkBssLayouts) {
        if (release.rfind(layout.release_prefix, 0) == 0) {
            return &layout;
        }
    }
    return nullptr;
}
uint64_t g_host_stack_chk_guard = kTlsCanaryMagic;

sigjmp_buf g_ia_jmp_buf;
volatile sig_atomic_t g_ia_guard_active = 0;

void initArraySigsegvHandler(int /*sig*/) {
    if (g_ia_guard_active) {
        siglongjmp(g_ia_jmp_buf, 1);
    }
    std::signal(SIGSEGV, SIG_DFL);
    std::raise(SIGSEGV);
}

bool pltTraceEnabled() {
    const char *e1 = std::getenv("MALI_KBASE_STUB_TRACE");
    const char *e2 = std::getenv("MALI_BIONIC_STUB_TRACE");
    return (e1 && e1[0] == '1') || (e2 && e2[0] == '1');
}


#ifndef MALI_AOT_NO_JIT
typedef int (*PFN_mali_jit_init_session_ex)(
    const char *so_path,
    const char *cache_dir,
    const char *const *plt_slot_names,
    size_t plt_slot_count,
    const char *plt_table_name);
typedef int (*PFN_mali_jit_compile_subgraph)(
    uint64_t root_rva,
    int max_batch_funcs,
    int max_depth,
    int (*query_rva_status)(uint64_t rva, void *user),
    void (*on_compiled)(uint64_t rva, void *fn_ptr, const char *fn_name, uint32_t fn_size, void *user),
    void *user);

std::mutex g_vk_jit_mu;
bool g_vk_jit_tried = false;
bool g_vk_jit_ready = false;
void *g_vk_jit_dl = nullptr;
PFN_mali_jit_init_session_ex g_vk_jit_init_ex = nullptr;
PFN_mali_jit_compile_subgraph g_vk_jit_compile = nullptr;
std::unordered_set<uint64_t> g_vk_jit_compiled_rvas;
std::unordered_set<uint64_t> g_vk_jit_failed_rvas;
std::atomic<uint64_t> g_vk_jit_funcs_compiled{0};
std::string g_vk_jit_so_path;

void vkJitDumpSeedsOnExit() {
    const char *dump_path = std::getenv("MALI_AOT_DUMP_SEEDS");
    if (!dump_path || !dump_path[0]) return;
    std::lock_guard<std::mutex> lk(g_vk_jit_mu);
    if (g_vk_jit_compiled_rvas.empty()) return;
    std::ofstream out(dump_path, std::ios::app);
    if (!out) return;
    for (uint64_t rva : g_vk_jit_compiled_rvas) {
        char line[32];
        std::snprintf(line, sizeof(line), "0x%08" PRIx64 "\n", rva);
        out << line;
    }
}

bool vkJitEnsureInitializedLocked() {
    if (g_vk_jit_ready) return true;
    if (g_vk_jit_tried) return false;
    g_vk_jit_tried = true;

    const char *no_jit = std::getenv("MALI_AOT_NO_JIT");
    if (no_jit && std::strcmp(no_jit, "1") == 0) return false;

    // Promote our own DSO to RTLD_GLOBAL so JIT batch .so files resolve g_aot_plt_table
    // and lifted aot_sub_* symbols when loaded by Khronos libvulkan.so.1.
    Dl_info self_dli{};
    if (dladdr(reinterpret_cast<void *>(&mali_vk_dispatch_indirect_target), &self_dli) && self_dli.dli_fname) {
        (void)dlopen(self_dli.dli_fname, RTLD_NOW | RTLD_GLOBAL | RTLD_NOLOAD);
    }

    std::vector<std::string> cands;
    if (const char *env_jit = std::getenv("MALI_JIT_LIB"); env_jit && env_jit[0]) {
        cands.emplace_back(env_jit);
    }
#ifdef MALI_VULKAN_ICD_JIT_LIB_PATH
    cands.emplace_back(MALI_VULKAN_ICD_JIT_LIB_PATH);
#endif
    cands.emplace_back("libmali_jit.so");
    cands.emplace_back("./build/libmali_jit.so");
    cands.emplace_back("../libmali_jit.so");
    cands.emplace_back("../../libmali_jit.so");

    for (const auto &c : cands) {
        g_vk_jit_dl = dlopen(c.c_str(), RTLD_LAZY | RTLD_LOCAL);
        if (g_vk_jit_dl) break;
    }
    if (!g_vk_jit_dl) return false;

    g_vk_jit_init_ex = reinterpret_cast<PFN_mali_jit_init_session_ex>(
        dlsym(g_vk_jit_dl, "mali_jit_init_session_ex"));
    g_vk_jit_compile = reinterpret_cast<PFN_mali_jit_compile_subgraph>(
        dlsym(g_vk_jit_dl, "mali_jit_compile_subgraph"));
    if (!g_vk_jit_init_ex || !g_vk_jit_compile) return false;

    std::string so_path = g_vk_jit_so_path;
    if (so_path.empty()) {
        if (const char *e = std::getenv("MALI_DDK_LIB"); e && e[0]) so_path = e;
    }
#ifdef MALI_VULKAN_ICD_DDK_SO_DEFAULT
    if (so_path.empty()) so_path = MALI_VULKAN_ICD_DDK_SO_DEFAULT;
#endif
    if (so_path.empty()) so_path = "ddk/libGLES_mali.so";

    const char *cache_dir = std::getenv("MALI_VK_ICD_JIT_CACHE");
    if (!cache_dir || !cache_dir[0]) cache_dir = std::getenv("MALI_AOT_JIT_CACHE");
    if (!cache_dir || !cache_dir[0]) cache_dir = ".mali_vk_icd_jit_cache";

    int rc = g_vk_jit_init_ex(so_path.c_str(), cache_dir,
                              kGeneratedPltNames, kGeneratedPltCount,
                              "g_aot_plt_table");
    if (rc != 0) return false;

    std::atexit(vkJitDumpSeedsOnExit);
    g_vk_jit_ready = true;
    return true;
}

int vkJitQueryRvaStatus(uint64_t rva, void * /*user*/) {
    if (g_vk_jit_compiled_rvas.count(rva)) return 1;
    char sym[40];
    std::snprintf(sym, sizeof(sym), "aot_sub_%08" PRIx64, rva);
    void *fn = dlsym(g_self_dl_handle, sym);
    if (!fn && g_self_dl_handle != RTLD_DEFAULT) fn = dlsym(RTLD_DEFAULT, sym);
    return fn ? 2 : 0;
}

void vkJitOnCompiled(uint64_t rva, void *fn_ptr, const char * /*fn_name*/, uint32_t /*fn_size*/, void * /*user*/) {
    if (!fn_ptr) return;
    g_vk_jit_compiled_rvas.insert(rva);
    g_vk_jit_funcs_compiled.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_va_cache_mu);
    g_resolved_va_cache[kGuestImageBase + rva] = reinterpret_cast<MaliVulkanLiftedGuestFn>(fn_ptr);
}

MaliVulkanLiftedGuestFn tryJitCompileGuestRva(uint64_t rva) {
    std::lock_guard<std::mutex> lk(g_vk_jit_mu);
    if (g_vk_jit_failed_rvas.count(rva)) return nullptr;
    if (!vkJitEnsureInitializedLocked()) return nullptr;
    int compiled = g_vk_jit_compile(rva, 64, 3, &vkJitQueryRvaStatus, &vkJitOnCompiled, nullptr);
    if (compiled > 0) {
        std::lock_guard<std::mutex> clk(g_va_cache_mu);
        auto it = g_resolved_va_cache.find(kGuestImageBase + rva);
        if (it != g_resolved_va_cache.end() && it->second) {
            return it->second;
        }
    }
    g_vk_jit_failed_rvas.insert(rva);
    return nullptr;
}
#endif

bool tryDispatchGuestVa(AOTCPUState *cpu, uint64_t entry_va) {
    if (!cpu) return false;
    if (entry_va == kHleTlsdescMagic) {
        uint64_t tls_slot = cpu->x[0];
        cpu->x[0] = *reinterpret_cast<const uint64_t *>(tls_slot + 8ULL);
        return true;
    }
    if (entry_va >= kSynthPltVaBase && entry_va < kSynthPltVaBase + kMaxPltSlots * 4ULL &&
        ((entry_va - kSynthPltVaBase) & 3ULL) == 0ULL) {
        size_t idx = static_cast<size_t>((entry_va - kSynthPltVaBase) / 4ULL);
        if (g_aot_plt_table[idx]) {
            g_aot_plt_table[idx](cpu);
            return true;
        }
    }
    char sym[40];
    if (entry_va >= kLibcppImageBase && entry_va < kLibcppImageBase + 0x10000000ULL) {
        uint64_t rva = entry_va - kLibcppImageBase;
        std::snprintf(sym, sizeof(sym), "libcpp_sub_%08" PRIx64, rva);
    } else if (entry_va >= kGuestImageBase && entry_va < kGuestImageBase + 0x10000000ULL) {
        uint64_t rva = entry_va - kGuestImageBase;
        std::snprintf(sym, sizeof(sym), "aot_sub_%08" PRIx64, rva);
    } else {
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(g_va_cache_mu);
        auto it = g_resolved_va_cache.find(entry_va);
        if (it != g_resolved_va_cache.end()) {
            if (!it->second) return false;
            it->second(cpu);
            return true;
        }
    }
    void *fn = dlsym(g_self_dl_handle, sym);
    if (!fn && g_self_dl_handle != RTLD_DEFAULT) fn = dlsym(RTLD_DEFAULT, sym);
    auto typed_fn = reinterpret_cast<MaliVulkanLiftedGuestFn>(fn);
#ifndef MALI_AOT_NO_JIT
    if (!typed_fn && entry_va >= kGuestImageBase && entry_va < kGuestImageBase + 0x10000000ULL) {
        typed_fn = tryJitCompileGuestRva(entry_va - kGuestImageBase);
    }
#endif
    {
        std::lock_guard<std::mutex> lk(g_va_cache_mu);
        g_resolved_va_cache[entry_va] = typed_fn;
    }
    if (typed_fn) {
        typed_fn(cpu);
        return true;
    }
    return false;
}

void vkGuestEntryDispatcher(AOTCPUState *cpu, uint64_t entry_va) {
    if (cpu && (cpu->sp == 0 || cpu->tpidr_el0 == 0)) {
        struct ThreadFallbackGuestMem {
            uint8_t *stack = nullptr;
            uint8_t *tls = nullptr;
            ~ThreadFallbackGuestMem() {
                if (stack && stack != MAP_FAILED) ::munmap(stack, kBootstrapStackSize);
                if (tls && tls != MAP_FAILED) ::munmap(tls, kBootstrapTlsSize);
            }
            void ensure() {
                if (!stack) {
                    stack = static_cast<uint8_t *>(
                        ::mmap(nullptr, kBootstrapStackSize, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
                }
                if (!tls) {
                    tls = static_cast<uint8_t *>(
                        ::mmap(nullptr, kBootstrapTlsSize, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
                    if (tls && tls != MAP_FAILED) {
                        std::memset(tls, 0, kBootstrapTlsSize);
                        uint64_t canary = kTlsCanaryMagic;
                        std::memcpy(tls + 0x28, &canary, sizeof(canary));
                    }
                }
            }
        };
        thread_local ThreadFallbackGuestMem t_mem;
        t_mem.ensure();
        if (cpu->sp == 0 && t_mem.stack && t_mem.stack != MAP_FAILED) {
            cpu->sp = reinterpret_cast<uint64_t>(t_mem.stack + kBootstrapStackSize - 64U);
        }
        if (cpu->tpidr_el0 == 0 && t_mem.tls && t_mem.tls != MAP_FAILED) {
            cpu->tpidr_el0 = reinterpret_cast<uint64_t>(t_mem.tls);
        }
        if (cpu->x[30] == 0) {
            cpu->x[30] = kSentinelLr;
        }
    }
    (void)tryDispatchGuestVa(cpu, entry_va);
}

void registerLibcppAlias(const char *sym, uint64_t rva, MaliVkPltFn fn, bool is_func) {
    std::string s(sym);
    if (is_func && fn) {
        g_libcpp_func_exports[s] = fn;
        g_libcpp_func_rvas[s] = rva;
    } else {
        g_libcpp_data_rvas[s] = rva;
    }
    size_t pos = s.find("St6__ndk1");
    if (pos != std::string::npos) {
        std::string alias = s;
        alias.replace(pos, 9, "St3__1");
        if (is_func && fn) {
            g_libcpp_func_exports[alias] = fn;
            g_libcpp_func_rvas[alias] = rva;
        } else {
            g_libcpp_data_rvas[alias] = rva;
        }
    }
}

uint32_t populateLibcppExportTables() {
    g_libcpp_func_exports.clear();
    g_libcpp_data_rvas.clear();
    g_libcpp_func_rvas.clear();
#if defined(MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP) && MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP
    for (const auto &e : kLibcppFuncExports) {
        registerLibcppAlias(e.sym, e.rva, e.fn, true);
    }
    for (const auto &e : kLibcppDataExports) {
        registerLibcppAlias(e.sym, e.rva, nullptr, false);
    }
#endif
    return static_cast<uint32_t>(g_libcpp_func_exports.size());
}

std::string resolveLibcppPath(const char *ddk_so_path) {
    const char *env_path = std::getenv("MALI_AOT_LIBCPP_SO");
    if (env_path && env_path[0] && ::access(env_path, R_OK) == 0) {
        return std::string(env_path);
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

void *mapGuestElfImage(uint64_t target_base, const std::vector<uint8_t> &elf_bytes, size_t min_map_size = 0) {
    const size_t img_sz = elf_bytes.size();
    const size_t map_sz = (min_map_size > img_sz) ? min_map_size : img_sz;
    void *mapped = ::mmap(reinterpret_cast<void *>(target_base), map_sz,
                          PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (mapped == MAP_FAILED) {
        if (errno == EEXIST) {
            mapped = reinterpret_cast<void *>(target_base);
        } else {
            mapped = ::mmap(reinterpret_cast<void *>(target_base), map_sz,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        }
    }
    if (mapped == MAP_FAILED) return nullptr;
    std::memset(mapped, 0, map_sz);
    std::memcpy(mapped, elf_bytes.data(), img_sz);
    return mapped;
}


uint32_t applyTlsDescRelocations(void *mapped, size_t img_sz, const std::vector<uint8_t> &raw_elf) {
    if (!mapped || raw_elf.size() < 64) return 0;
    const uint8_t *e = raw_elf.data();
    uint64_t shoff = 0;
    uint16_t shentsize = 0, shnum = 0;
    std::memcpy(&shoff, e + 40, 8);
    std::memcpy(&shentsize, e + 58, 2);
    std::memcpy(&shnum, e + 60, 2);
    if (!shoff || !shentsize || !shnum || shoff + static_cast<uint64_t>(shentsize) * shnum > raw_elf.size()) {
        return 0;
    }
    auto readSLEB = [](const uint8_t *buf, size_t len, size_t &pos) -> int64_t {
        int64_t res = 0;
        int shift = 0;
        uint8_t b = 0;
        while (pos < len) {
            b = buf[pos++];
            res |= static_cast<int64_t>(b & 0x7FU) << shift;
            shift += 7;
            if ((b & 0x80U) == 0) break;
        }
        if (shift < 64 && (b & 0x40U)) res |= (~0LL << shift);
        return res;
    };
    uint32_t applied = 0;
    uint8_t *base = static_cast<uint8_t *>(mapped);
    for (uint16_t i = 0; i < shnum; ++i) {
        const uint8_t *sh = e + shoff + static_cast<size_t>(i) * shentsize;
        uint32_t sh_type = 0;
        uint64_t sh_offset = 0, sh_size = 0;
        std::memcpy(&sh_type, sh + 4, 4);
        std::memcpy(&sh_offset, sh + 24, 8);
        std::memcpy(&sh_size, sh + 32, 8);
        if (sh_offset + sh_size > raw_elf.size()) continue;
        if (sh_type == 4U /* SHT_RELA */) {
            for (size_t p = sh_offset; p + 24 <= sh_offset + sh_size; p += 24) {
                uint64_t r_offset = 0, r_info = 0;
                int64_t r_addend = 0;
                std::memcpy(&r_offset, e + p, 8);
                std::memcpy(&r_info, e + p + 8, 8);
                std::memcpy(&r_addend, e + p + 16, 8);
                uint32_t r_type = static_cast<uint32_t>(r_info & 0xFFFFFFFFU);
                if (r_type == 1031U /* R_AARCH64_TLSDESC */ && r_offset + 16 <= img_sz) {
                    auto *slot = reinterpret_cast<uint64_t *>(base + r_offset);
                    slot[0] = kHleTlsdescMagic;
                    slot[1] = kTlsDataBaseOffset + static_cast<uint64_t>(r_addend);
                    applied++;
                }
            }
        } else if (sh_type == 0x60000002U /* SHT_ANDROID_RELA */ && sh_size > 4 &&
                   std::memcmp(e + sh_offset, "APS2", 4) == 0) {
            const uint8_t *aps2 = e + sh_offset;
            size_t pos = 4;
            int64_t total = readSLEB(aps2, sh_size, pos);
            int64_t cur_off = readSLEB(aps2, sh_size, pos);
            int64_t cur_addend = 0;
            int64_t done = 0;
            while (done < total && pos < sh_size) {
                int64_t gsize = readSLEB(aps2, sh_size, pos);
                int64_t gflags = readSLEB(aps2, sh_size, pos);
                int64_t goff_delta = (gflags & 2) ? readSLEB(aps2, sh_size, pos) : 0;
                int64_t ginfo = (gflags & 1) ? readSLEB(aps2, sh_size, pos) : 0;
                if ((gflags & 8) && (gflags & 4)) cur_addend += readSLEB(aps2, sh_size, pos);
                if (!(gflags & 8)) cur_addend = 0;
                for (int64_t g = 0; g < gsize && done < total; ++g, ++done) {
                    cur_off += (gflags & 2) ? goff_delta : readSLEB(aps2, sh_size, pos);
                    uint64_t r_info = (gflags & 1) ? static_cast<uint64_t>(ginfo)
                                                   : static_cast<uint64_t>(readSLEB(aps2, sh_size, pos));
                    if ((gflags & 8) && !(gflags & 4)) cur_addend += readSLEB(aps2, sh_size, pos);
                    uint32_t r_type = static_cast<uint32_t>(r_info & 0xFFFFFFFFU);
                    if (r_type == 1031U && cur_off >= 0 && static_cast<uint64_t>(cur_off) + 16 <= img_sz) {
                        auto *slot = reinterpret_cast<uint64_t *>(base + static_cast<uint64_t>(cur_off));
                        slot[0] = kHleTlsdescMagic;
                        slot[1] = kTlsDataBaseOffset + static_cast<uint64_t>(cur_addend);
                        applied++;
                    }
                }
            }
        }
    }
    return applied;
}

uint32_t rebaseRelativeDataSlots(void *mapped, size_t img_sz, uint64_t base_va,
                                 const std::set<uint64_t> &slots) {
    uint8_t *bytes = static_cast<uint8_t *>(mapped);
    uint32_t rebased = 0;
    for (uint64_t slot : slots) {
        if (slot + 8 > img_sz) continue;
        uint64_t val = 0;
        std::memcpy(&val, bytes + slot, sizeof(val));
        if (val != 0 && val < base_va) {
            val += base_va;
            std::memcpy(bytes + slot, &val, sizeof(val));
            rebased++;
        }
    }
    return rebased;
}

void seedMaliFormatTable(uint8_t *img_base, size_t img_sz, size_t map_sz, const MaliDdkBssLayout *layout) {
    if (!img_base || !layout) return;
    const size_t kFormatTableBytes = static_cast<size_t>(layout->fmt_table_bytes);
    constexpr size_t kFormatStride = 56ULL;
    const size_t kFormatCount = kFormatTableBytes / kFormatStride;
    if (img_sz < layout->fmt_rodata_src + kFormatTableBytes || map_sz < layout->fmt_dst_scratch + kFormatTableBytes) {
        return;
    }
    uint8_t *cfg_blob = img_base + layout->fmt_dst_scratch;
    std::memcpy(cfg_blob, img_base + layout->fmt_rodata_src, kFormatTableBytes);
    uint32_t max_bw = *reinterpret_cast<uint32_t *>(img_base + layout->fmt_max_bw_off);
    if (max_bw == 0U) {
        max_bw = 8192U;
        *reinterpret_cast<uint32_t *>(img_base + layout->fmt_max_bw_off) = max_bw;
    }
    if (*reinterpret_cast<uint32_t *>(img_base + layout->fmt_max_bh_off) == 0U) {
        *reinterpret_cast<uint32_t *>(img_base + layout->fmt_max_bh_off) = 4096U;
    }
    if (*reinterpret_cast<uint32_t *>(img_base + layout->fmt_max_layers_off) == 0U) {
        *reinterpret_cast<uint32_t *>(img_base + layout->fmt_max_layers_off) = 16U;
    }
    for (size_t idx = 0; idx < kFormatCount; ++idx) {
        int8_t *sc_byte = reinterpret_cast<int8_t *>(cfg_blob + idx * kFormatStride + 32);
        if (*sc_byte < 0) {
            uint32_t bpp = static_cast<uint8_t>(*sc_byte) & 0x7FU;
            uint32_t mask = (max_bw >= (bpp << 9)) ? 5U : 1U;
            if (max_bw >= (bpp << 10)) mask |= 0x08U;
            if (max_bw >= (bpp << 11)) mask |= 0x10U;
            *reinterpret_cast<uint8_t *>(sc_byte) = static_cast<uint8_t>(mask);
        }
    }
    cfg_blob[704] = static_cast<uint8_t>(cfg_blob[704] | 0x0FU);
    cfg_blob[7368] = static_cast<uint8_t>(cfg_blob[7368] | 0x0FU);
    *reinterpret_cast<uint64_t *>(img_base + layout->fmt_table_ptr_off) = reinterpret_cast<uint64_t>(cfg_blob);
}

/**
 * Seeds the static Mali r54p3 BSS device discovery and ddebug tables at
 * offsets `0x0314d170..0x0314d9d0` (mirroring `mali_icd_internal.h:1311-1402`)
 * so `vkCreateInstance` and `vulkan::physical_device::initialize` observe a
 * valid Valhall CSF device entry.
 */
bool seedMaliStaticBssPointers(uint8_t *img_base, size_t img_sz, const MaliDdkBssLayout *layout) {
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

    uint8_t *bss_scratch = img_base + img_sz - 0x10000ULL;
    std::memset(bss_scratch, 0, 0x8000ULL);

    uint64_t ddebug_cfg_va = reinterpret_cast<uint64_t>(bss_scratch);
    uint64_t gpu_tbl_va = reinterpret_cast<uint64_t>(bss_scratch + 0x2000ULL);
    uint64_t gpu_entry_va = reinterpret_cast<uint64_t>(bss_scratch + 0x2100ULL);
    uint64_t dev_list_va = reinterpret_cast<uint64_t>(bss_scratch + 0x2800ULL);
    char *gpu_name_va = reinterpret_cast<char *>(bss_scratch + 0x2900ULL);
    std::snprintf(gpu_name_va, 64, "Arm Mali-G615");

    uint32_t gpu_product_id = kMaliProfileG615Csf;
    const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
    if (ops && ops->open_mali && ops->ioctl_mali && ops->close_mali) {
        int mfd = ops->open_mali("/dev/mali0", O_RDWR, 0);
        if (mfd >= 0) {
            uint8_t tlv[2048]{};
            struct {
                uint64_t buffer;
                uint32_t size;
                uint32_t flags;
            } gp{reinterpret_cast<uint64_t>(tlv), sizeof(tlv), 0};
            int sz = ops->ioctl_mali(mfd, 0xc0108003UL /* KBASE_IOCTL_GET_GPUPROPS */, &gp);
            if (sz > 0 && sz <= static_cast<int>(sizeof(tlv))) {
                size_t off = 0;
                while (off + 4 <= static_cast<size_t>(sz)) {
                    uint32_t hdr = 0;
                    std::memcpy(&hdr, tlv + off, 4);
                    off += 4;
                    uint32_t prop_id = hdr >> 2;
                    uint32_t vlen = 1U << (hdr & 3U);
                    if (off + vlen > static_cast<size_t>(sz)) break;
                    if (prop_id == 1U && vlen == 4U) {
                        std::memcpy(&gpu_product_id, tlv + off, 4);
                        break;
                    }
                    off += vlen;
                }
            }
            ops->close_mali(mfd);
        }
    }

    char *dev_node_va = reinterpret_cast<char *>(bss_scratch + 0x2940ULL);
    uint64_t *dev_node_ptr_cell = reinterpret_cast<uint64_t *>(bss_scratch + 0x2960ULL);
    std::snprintf(dev_node_va, 32, "/dev/mali0");
    *dev_node_ptr_cell = reinterpret_cast<uint64_t>(dev_node_va);

    *reinterpret_cast<uint64_t *>(gpu_entry_va + 0x00) = reinterpret_cast<uint64_t>(dev_node_ptr_cell);
    *reinterpret_cast<uint64_t *>(gpu_entry_va + 0x08) = reinterpret_cast<uint64_t>(gpu_name_va);
    *reinterpret_cast<uint16_t *>(gpu_entry_va + 0x10) = 0U;
    *reinterpret_cast<uint16_t *>(gpu_entry_va + 0x12) = 0U;
    *reinterpret_cast<uint16_t *>(gpu_entry_va + 0x14) = 1U;
    *reinterpret_cast<uint16_t *>(gpu_entry_va + 0x16) = 0U;
    *reinterpret_cast<uint16_t *>(gpu_entry_va + 0x1a) = static_cast<uint16_t>(gpu_product_id & 0xFFFFU);
    *reinterpret_cast<uint16_t *>(gpu_entry_va + 0x1c) = static_cast<uint16_t>((gpu_product_id >> 16) & 0xFFFFU);
    *reinterpret_cast<uint32_t *>(gpu_entry_va + 0x20) = 0x0b080a02U;
    *reinterpret_cast<uint32_t *>(gpu_entry_va + 0x24) = 0x0b000002U;
    *reinterpret_cast<uint32_t *>(gpu_entry_va + 0x28) = 0x000b080aU;
    *reinterpret_cast<uint32_t *>(gpu_entry_va + 0x6c) = 64U;
    *reinterpret_cast<uint64_t *>(gpu_entry_va + 0x98) = (8ULL << 30);
    *reinterpret_cast<uint16_t *>(gpu_entry_va + 0xa0) = 4U;
    *reinterpret_cast<uint32_t *>(gpu_entry_va + 0x90) = 2U;

    for (uint64_t i = 0; i < 8; ++i) {
        reinterpret_cast<uint64_t *>(gpu_tbl_va)[i] = gpu_entry_va;
    }

    *reinterpret_cast<uint32_t *>(ddebug_cfg_va + 0xac8) = 1U;
    *reinterpret_cast<uint32_t *>(ddebug_cfg_va + 0xae0) = 0U;
    *reinterpret_cast<uint32_t *>(ddebug_cfg_va + 0xaf8) = 0U;
    *reinterpret_cast<uint32_t *>(ddebug_cfg_va + 0xb10) = 15U;

    *reinterpret_cast<uint64_t *>(dev_list_va + 0) = 1ULL;
    *reinterpret_cast<uint64_t *>(dev_list_va + 8) = dev_list_va + 16ULL;
    *reinterpret_cast<uint32_t *>(dev_list_va + 16) = 0U;
    *reinterpret_cast<uint64_t *>(ddebug_cfg_va + 0xc00) = dev_list_va;
    *reinterpret_cast<uint64_t *>(ddebug_cfg_va + 0x1020ULL) = 10000ULL;

    uint64_t *gpu_name_ptr_cell = reinterpret_cast<uint64_t *>(bss_scratch + 0x2980ULL);
    *gpu_name_ptr_cell = reinterpret_cast<uint64_t>(gpu_name_va);
    *reinterpret_cast<uint64_t *>(ddebug_cfg_va + 0x1320ULL) = reinterpret_cast<uint64_t>(gpu_name_ptr_cell);
    *reinterpret_cast<uint8_t *>(ddebug_cfg_va + 0x1331ULL) = 1U;
    *reinterpret_cast<uint64_t *>(ddebug_cfg_va + 0x1338ULL) = reinterpret_cast<uint64_t>(gpu_name_ptr_cell);
    *reinterpret_cast<uint8_t *>(ddebug_cfg_va + 0x1349ULL) = 1U;

    *reinterpret_cast<uint32_t *>(img_base + layout->ddebug_magic_off) = 0x10000U;
    *reinterpret_cast<uint64_t *>(img_base + layout->gpu_count_off) = 8ULL;
    *reinterpret_cast<uint64_t *>(img_base + layout->gpu_tbl_ptr_off) = gpu_tbl_va;
    *reinterpret_cast<uint32_t *>(img_base + layout->gpu_ready_flag_off) = 1U;
    *reinterpret_cast<uint64_t *>(img_base + layout->gpu_entry_ptr_off) = gpu_entry_va;
    *reinterpret_cast<uint64_t *>(img_base + layout->ddebug_cfg_ptr1_off) = ddebug_cfg_va;
    *reinterpret_cast<uint64_t *>(img_base + layout->ddebug_cfg_ptr2_off) = ddebug_cfg_va;
    *reinterpret_cast<uint64_t *>(img_base + layout->gpu_entry_alias_off) = gpu_entry_va;
    return true;
}

int vkKbaseIsMaliFd(int fd) { return fd >= 10000 ? 1 : 0; }

int vkKbaseOpen(const char *path, int flags, unsigned int mode) {
    const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
    if (!ops || !ops->open_mali) return -1;
    int mfd = ops->open_mali(path, flags, mode);
    if (pltTraceEnabled()) std::fprintf(stderr, "[vk_guest_mali] open('%s') -> fd=%d\n", path, mfd);
    return mfd;
}

int vkKbaseClose(int fd) {
    const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
    return (ops && ops->close_mali) ? ops->close_mali(fd) : ::close(fd);
}

int vkKbaseIoctl(int fd, unsigned long req, void *arg) {
    const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
    if (!ops || !ops->ioctl_mali) return -1;
    int rc = ops->ioctl_mali(fd, req, arg);
    if (pltTraceEnabled()) std::fprintf(stderr, "[vk_guest_mali] ioctl(fd=%d, req=0x%lx) -> %d\n", fd, req, rc);
    return rc;
}

void *vkKbaseMmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off) {
    const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
    return (ops && ops->mmap_mali) ? ops->mmap_mali(addr, len, prot, flags, fd, off) : MAP_FAILED;
}

int vkKbaseMunmap(void *addr, size_t len) {
    const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
    return (ops && ops->munmap_mali) ? ops->munmap_mali(addr, len) : ::munmap(addr, len);
}

int vkKbasePoll(void *fds, unsigned long nfds, int timeout_ms) {
    const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
    return (ops && ops->poll_mali) ? ops->poll_mali(fds, nfds, timeout_ms) : 0;
}

int64_t vkKbaseRead(int fd, void *buf, size_t count) {
    const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
    return (ops && ops->read_mali) ? ops->read_mali(fd, buf, count) : 0;
}

uint64_t vkKbaseDmabufCreate(void) {
    const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
    return (ops && ops->dmabuf_create_allocator) ? ops->dmabuf_create_allocator() : 0xD8A80001ULL;
}

int vkKbaseDmabufAlloc(uint64_t allocator, const char *heap, size_t len, unsigned int fd_flags, uint64_t heap_flags) {
    const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
    return (ops && ops->dmabuf_alloc) ? ops->dmabuf_alloc(allocator, heap, len, fd_flags, heap_flags) : -1;
}

int vkKbaseSyncWait(int fd, int timeout_ms) {
    const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
    return (ops && ops->sync_wait) ? ops->sync_wait(fd, timeout_ms) : 0;
}

int vkKbaseSyncMerge(const char *name, int fd1, int fd2) {
    const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
    return (ops && ops->sync_merge) ? ops->sync_merge(name, fd1, fd2) : ::dup(fd1);
}

const MaliBionicKbaseHooks kVkKbaseHooks = {
    vkKbaseIsMaliFd,
    vkKbaseOpen,
    vkKbaseClose,
    vkKbaseIoctl,
    vkKbaseMmap,
    vkKbaseMunmap,
    vkKbasePoll,
    vkKbaseRead,
    nullptr,
    nullptr,
    nullptr,
    vkKbaseDmabufCreate,
    vkKbaseDmabufAlloc,
    vkKbaseSyncWait,
    vkKbaseSyncMerge,
};

void logUnhandledPlt(const char *tag, size_t idx, const std::string &sym, AOTCPUState *cpu) {
    g_unhandled_plt_hits.fetch_add(1, std::memory_order_relaxed);
    if (pltTraceEnabled()) {
        bool first = false;
        {
            std::lock_guard<std::mutex> lk(g_unhandled_log_mu);
            std::string key = std::string(tag) + ":" + (sym.empty() ? ("slot_" + std::to_string(idx)) : sym);
            first = g_unhandled_logged.insert(key).second;
        }
        if (first) {
            std::fprintf(stderr,
                         "[%s] unhandled slot=%zu sym='%s' x0=0x%" PRIx64 " lr=0x%" PRIx64 "\n",
                         tag, idx, sym.empty() ? "<unnamed>" : sym.c_str(),
                         cpu ? cpu->x[0] : 0ULL, cpu ? cpu->x[30] : 0ULL);
        }
    }
    if (cpu) cpu->x[0] = 0;
}

void dispatchVkPltSlot(size_t idx, AOTCPUState *cpu) {
    const std::string &sym = (idx < kMaxPltSlots) ? g_plt_slot_names[idx] : std::string();
    if (!sym.empty()) {
        if (mali_bionic_dispatch_plt_symbol(sym.c_str(), cpu)) return;
        auto it = g_libcpp_func_exports.find(sym);
        if (it != g_libcpp_func_exports.end() && it->second) {
            it->second(cpu);
            return;
        }
        if (mali_bionic_dispatch_libcxx_sync_plt(sym.c_str(), cpu)) {
            return;
        }
    }
    logUnhandledPlt("vk_guest_plt", idx, sym, cpu);
}

template <size_t Idx>
void vkPltTrampoline(AOTCPUState *cpu) {
    dispatchVkPltSlot(Idx, cpu);
}

template <size_t... Is>
void installPltTrampolinesImpl(std::index_sequence<Is...>) {
    ((g_aot_plt_table[Is] = &vkPltTrampoline<Is>), ...);
}

#if defined(MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP) && MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP
void dispatchLibcppPltSlot(size_t idx, AOTCPUState *cpu) {
    const std::string sym = (idx < kLibcppPltCount && kLibcppPltNames[idx]) ? std::string(kLibcppPltNames[idx]) : std::string();
    if (!sym.empty()) {
        if (mali_bionic_dispatch_plt_symbol(sym.c_str(), cpu)) return;
        auto it = g_libcpp_func_exports.find(sym);
        if (it != g_libcpp_func_exports.end() && it->second) {
            it->second(cpu);
            return;
        }
    }
    logUnhandledPlt("libcpp_plt", idx, sym, cpu);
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

void *resolveHostGlobDatSymbol(const std::string &sym) {
    if (sym == "__stack_chk_guard") return &g_host_stack_chk_guard;
    if (sym == "__progname") return &g_guest_progname;
    if (sym == "_ZN4aidl7android8hardware8graphics9allocator10IAllocator10descriptorE") return &g_aidl_allocator_desc;
    if (sym == "stdin") return &stdin;
    if (sym == "stdout") return &stdout;
    if (sym == "stderr") return &stderr;
    if (sym == "environ") return &environ;
    return nullptr;
}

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
void mali_jit_on_enter(AOTCPUState * /*cpu*/, uint64_t rva) {
#ifndef MALI_AOT_NO_JIT
    (void)rva;
#endif
}

void mali_jit_dispatch(AOTCPUState *cpu, uint64_t target_va) {
    mali_vk_dispatch_indirect_target(cpu, target_va);
}

int64_t mali_vulkan_icd_invoke_guest_fn(MaliVulkanLiftedGuestFn fn,
                                        uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                        uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
    if (!fn) return 0;
    struct LocalGuestStack {
        uint8_t *stack = nullptr;
        uint8_t *tls = nullptr;
        LocalGuestStack() {
            stack = static_cast<uint8_t *>(
                ::mmap(nullptr, kBootstrapStackSize, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
            tls = static_cast<uint8_t *>(
                ::mmap(nullptr, kBootstrapTlsSize, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
            if (tls && tls != MAP_FAILED) {
                std::memset(tls, 0, kBootstrapTlsSize);
                uint64_t canary = kTlsCanaryMagic;
                std::memcpy(tls + 0x28, &canary, sizeof(canary));
            }
        }
        ~LocalGuestStack() {
            if (stack && stack != MAP_FAILED) ::munmap(stack, kBootstrapStackSize);
            if (tls && tls != MAP_FAILED) ::munmap(tls, kBootstrapTlsSize);
        }
    };
    thread_local LocalGuestStack t_stack;

    AOTCPUState cpu{};
    cpu.x[0] = a0;
    cpu.x[1] = a1;
    cpu.x[2] = a2;
    cpu.x[3] = a3;
    cpu.x[4] = a4;
    cpu.x[5] = a5;
    cpu.x[6] = a6;
    cpu.x[7] = a7;
    cpu.x[30] = kSentinelLr;
    if (t_stack.stack && t_stack.stack != MAP_FAILED) {
        cpu.sp = reinterpret_cast<uint64_t>(t_stack.stack + kBootstrapStackSize - 64U);
    }
    if (t_stack.tls && t_stack.tls != MAP_FAILED) {
        cpu.tpidr_el0 = reinterpret_cast<uint64_t>(t_stack.tls);
    }
    fn(&cpu);
    return static_cast<int64_t>(cpu.x[0]);
}

int mali_vulkan_icd_init_lifted_guest(const char *ddk_so_path,
                                      MaliVulkanGuestBootstrapResult *out_res) {
    std::lock_guard<std::mutex> lk(g_bootstrap_mu);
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

    // Populate lifted libc++_shared.so export tables (St6__ndk1 + St3__1 aliases).
    res.libcpp_exports_bound = populateLibcppExportTables();

    // Map sibling libc++_shared.so at 0x500000000 if present on disk.
    std::unordered_map<std::string, uint64_t> libcpp_elf_syms;
    const std::string libcpp_path = resolveLibcppPath(ddk_so_path);
    if (!libcpp_path.empty()) {
        mali_bionic::ELF64LoaderAndCallGraphPass libcpp_loader;
        if (libcpp_loader.loadAndPrepareOnly(libcpp_path.c_str(), kLibcppImageBase, false)) {
            void *libcpp_mapped = mapGuestElfImage(kLibcppImageBase, libcpp_loader.elf);
            if (libcpp_mapped) {
                rebaseRelativeDataSlots(libcpp_mapped, libcpp_loader.elf.size(), kLibcppImageBase,
                                        libcpp_loader.relocated_data_slots);
                for (const auto &gd : libcpp_loader.glob_dat_relocs) {
                    if (gd.r_offset + 8 > libcpp_loader.elf.size()) continue;
                    uint64_t val = 0;
                    if (void *host_sym = resolveHostGlobDatSymbol(gd.sym_name)) {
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

    mali_bionic::ELF64LoaderAndCallGraphPass loader;
    if (!loader.loadAndPrepareOnly(ddk_so_path, kGuestImageBase, false)) {
        if (out_res) *out_res = res;
        return -1;
    }

    const size_t img_sz = loader.elf.size();
    const size_t map_sz = (img_sz > 0x04000000ULL) ? img_sz : 0x04000000ULL;
    void *mapped = mapGuestElfImage(kGuestImageBase, loader.elf, map_sz);
    if (!mapped) {
        if (out_res) *out_res = res;
        return -1;
    }

    res.image_base = kGuestImageBase;
    res.image_size = img_sz;
    res.relative_relocs_applied = rebaseRelativeDataSlots(mapped, img_sz, kGuestImageBase,
                                                          loader.relocated_data_slots);

    // Apply R_AARCH64_GLOB_DAT relocations into the mapped libGLES_mali.so image.
    uint32_t glob_applied = 0;
    for (const auto &gd : loader.glob_dat_relocs) {
        if (gd.r_offset + 8 > img_sz) continue;
        uint64_t val = 0;
        if (void *host_sym = resolveHostGlobDatSymbol(gd.sym_name)) {
            val = reinterpret_cast<uint64_t>(host_sym);
        } else if (auto it = loader.addr_by_name.find(gd.sym_name); it != loader.addr_by_name.end()) {
            val = kGuestImageBase + it->second;
        } else if (res.libcpp_mapped) {
            if (auto dit = g_libcpp_data_rvas.find(gd.sym_name); dit != g_libcpp_data_rvas.end()) {
                val = kLibcppImageBase + dit->second;
            } else if (auto fit = g_libcpp_func_rvas.find(gd.sym_name); fit != g_libcpp_func_rvas.end()) {
                val = kLibcppImageBase + fit->second;
            } else if (auto eit = libcpp_elf_syms.find(gd.sym_name); eit != libcpp_elf_syms.end()) {
                val = kLibcppImageBase + eit->second;
            } else if (kGeneratedPltCount > 0) {
                for (size_t pi = 0; pi < kGeneratedPltCount && pi < kMaxPltSlots; ++pi) {
                    if (kGeneratedPltNames[pi] && gd.sym_name == kGeneratedPltNames[pi]) {
                        val = kSynthPltVaBase + static_cast<uint64_t>(pi) * 4ULL;
                        break;
                    }
                }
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
            (void)applyTlsDescRelocations(mapped, img_sz, raw_elf);
        }
    }

    // Seed static BSS device discovery and ddebug tables before .init_array.
    g_detected_ddk_release = detectMaliDdkRelease(loader.elf);
    const MaliDdkBssLayout *ddk_layout = lookupDdkBssLayout(g_detected_ddk_release);
    res.bss_seeded = seedMaliStaticBssPointers(static_cast<uint8_t *>(mapped), map_sz, ddk_layout) ? 1U : 0U;

    // Install PLT dispatch trampolines for libGLES_mali.so and libc++_shared.so.
    installPltTrampolinesImpl(std::make_index_sequence<kMaxPltSlots>{});
#if defined(MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP) && MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP
    installLibcppPltTrampolinesImpl(std::make_index_sequence<kLibcppPltCount>{});
#endif
    size_t plt_bound = 0;
    if (kGeneratedPltCount > 0) {
        const size_t limit = (kGeneratedPltCount < kMaxPltSlots) ? kGeneratedPltCount : kMaxPltSlots;
        for (size_t i = 0; i < limit; ++i) {
            if (kGeneratedPltNames[i]) {
                g_plt_slot_names[i] = kGeneratedPltNames[i];
                plt_bound++;
            }
        }
        res.plt_slots_total = static_cast<uint32_t>(kGeneratedPltCount);
    } else {
        std::vector<std::string> syms;
        for (const auto &kv : loader.plt_map) syms.push_back(kv.second);
        const size_t limit = (syms.size() < kMaxPltSlots) ? syms.size() : kMaxPltSlots;
        for (size_t i = 0; i < limit; ++i) {
            g_plt_slot_names[i] = syms[i];
            plt_bound++;
        }
        res.plt_slots_total = static_cast<uint32_t>(syms.size());
    }
    res.plt_slots_bound = static_cast<uint32_t>(plt_bound);

    // Resolve own shared library handle and register guest dispatcher for pthread_once/pthread_create.
    g_self_dl_handle = RTLD_DEFAULT;
    {
        Dl_info self_info{};
        if (dladdr(reinterpret_cast<const void *>(&mali_vulkan_icd_init_lifted_guest), &self_info) != 0 &&
            self_info.dli_fname) {
            if (void *h = dlopen(self_info.dli_fname, RTLD_LAZY | RTLD_NOLOAD)) {
                g_self_dl_handle = h;
            }
        }
    }
    mali_bionic_set_guest_dispatcher(&vkGuestEntryDispatcher);
    mali_bionic_set_kbase_hooks(&kVkKbaseHooks);
#ifndef MALI_AOT_NO_JIT
    if (ddk_so_path && ddk_so_path[0]) g_vk_jit_so_path = ddk_so_path;
#endif

    // Run lifted libc++_shared.so and libGLES_mali.so .init_array constructors under SIGSEGV guard.
    uint64_t ia_count = aot_get_init_array_count();
    res.init_array_total = static_cast<uint32_t>(ia_count);
    if (ia_count > 0 || res.libcpp_mapped) {
        struct sigaction sa_new{}, sa_old{};
        sa_new.sa_handler = &initArraySigsegvHandler;
        sa_new.sa_flags = SA_NODEFER;
        sigemptyset(&sa_new.sa_mask);
        sigaction(SIGSEGV, &sa_new, &sa_old);

        uint8_t *ia_stack = static_cast<uint8_t *>(
            ::mmap(nullptr, kBootstrapStackSize, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        uint8_t *ia_tls = static_cast<uint8_t *>(
            ::mmap(nullptr, kBootstrapTlsSize, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (ia_tls && ia_tls != MAP_FAILED) {
            std::memset(ia_tls, 0, kBootstrapTlsSize);
            uint64_t canary = kTlsCanaryMagic;
            std::memcpy(ia_tls + 0x28, &canary, sizeof(canary));
        }

#if defined(MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP) && MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP
        if (res.libcpp_mapped) {
            AOTCPUState lcpu{};
            lcpu.x[30] = kSentinelLr;
            if (ia_stack && ia_stack != MAP_FAILED) {
                lcpu.sp = reinterpret_cast<uint64_t>(ia_stack + kBootstrapStackSize - 64U);
            }
            if (ia_tls && ia_tls != MAP_FAILED) {
                lcpu.tpidr_el0 = reinterpret_cast<uint64_t>(ia_tls);
            }
            g_ia_guard_active = 1;
            if (sigsetjmp(g_ia_jmp_buf, 1) == 0) {
                libcpp_run_dt_init_array(&lcpu);
            }
            g_ia_guard_active = 0;
        }
#endif

        volatile uint32_t ia_ok = 0;
        volatile uint32_t ia_skip = 0;
        for (volatile uint64_t i = 0; i < ia_count; ) {
            AOTCPUState cpu{};
            cpu.x[30] = kSentinelLr;
            if (ia_stack && ia_stack != MAP_FAILED) {
                cpu.sp = reinterpret_cast<uint64_t>(ia_stack + kBootstrapStackSize - 64U);
            }
            if (ia_tls && ia_tls != MAP_FAILED) {
                cpu.tpidr_el0 = reinterpret_cast<uint64_t>(ia_tls);
            }
            g_ia_guard_active = 1;
            if (sigsetjmp(g_ia_jmp_buf, 1) == 0) {
                aot_run_dt_init_array_entry(&cpu, i);
                g_ia_guard_active = 0;
                uint32_t ok = ia_ok; ia_ok = ok + 1;
            } else {
                g_ia_guard_active = 0;
                uint32_t s = ia_skip; ia_skip = s + 1;
            }
            uint64_t nxt = i + 1; i = nxt;
        }
        res.init_array_succeeded = ia_ok;
        res.init_array_skipped = ia_skip;

        if (ia_stack && ia_stack != MAP_FAILED) ::munmap(ia_stack, kBootstrapStackSize);
        if (ia_tls && ia_tls != MAP_FAILED) ::munmap(ia_tls, kBootstrapTlsSize);
        sigaction(SIGSEGV, &sa_old, nullptr);
    }
    seedMaliFormatTable(static_cast<uint8_t *>(mapped), img_sz, map_sz, ddk_layout);

    void *self_handle = g_self_dl_handle;
    res.vk_entrypoints_discovered = static_cast<uint32_t>(loader.vk_dispatch_entries.size());
    uint32_t bound_count = 0;
    for (const auto &entry : loader.vk_dispatch_entries) {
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
    return g_unhandled_plt_hits.load(std::memory_order_relaxed);
}

uint64_t mali_vulkan_icd_get_unlifted_guest_hits(void) {
    return g_unlifted_guest_hits.load(std::memory_order_relaxed);
}

const char *mali_vulkan_icd_get_detected_ddk_release(void) {
    return g_detected_ddk_release.c_str();
}

} // extern "C"
