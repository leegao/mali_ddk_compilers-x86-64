#include "mali_vulkan_guest_bootstrap.h"
#include "mali_vulkan_icd_surface.h"
#include "mali_bionic_runtime_abi.h"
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

__attribute__((weak)) uint64_t __mali_guest_malloc(uint64_t size) {
    void *p = std::calloc(1, size ? static_cast<size_t>(size) : 16U);
    return reinterpret_cast<uint64_t>(p);
}

__attribute__((weak)) uint64_t __mali_guest_realloc(uint64_t ptr, uint64_t size) {
    if (ptr >= 0x400000000ULL && ptr < 0x600000000ULL) {
        return __mali_guest_malloc(size);
    }
    void *p = std::realloc(reinterpret_cast<void *>(ptr), size ? static_cast<size_t>(size) : 16U);
    return reinterpret_cast<uint64_t>(p);
}

__attribute__((weak)) void __mali_guest_free(uint64_t ptr) {
    if (ptr >= 0x10000ULL && (ptr < 0x400000000ULL || ptr >= 0x600000000ULL)) {
        std::free(reinterpret_cast<void *>(ptr));
    }
}

#if defined(MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP) && MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP
MaliVkPltFn g_libcpp_plt_table[LIBCPP_PLT_TABLE_COUNT > 0 ? LIBCPP_PLT_TABLE_COUNT : 1] = {};
#endif
}

namespace {

constexpr uint64_t kGuestImageBase = 0x400000000ULL;
constexpr uint64_t kLibcppImageBase = 0x500000000ULL;
constexpr uint64_t kSynthPltVaBase = 0x600000000ULL;
const char *g_guest_progname = "mali_vk_client";
const char *g_aidl_allocator_desc = "android.hardware.graphics.allocator.IAllocator";
constexpr size_t kBootstrapStackSize = 1024U * 1024U;
constexpr size_t kBootstrapTlsSize = 4096U;
constexpr uint64_t kTlsCanaryMagic = 0x544c5343414e4152ULL;
constexpr uint64_t kSentinelLr = 0xdeadbeefcafebabeULL;
constexpr size_t kMaxPltSlots = 1024U;
constexpr uint32_t kMaliProfileG615Csf = 0x10860000U;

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
std::mutex g_unhandled_log_mu;
std::unordered_set<std::string> g_unhandled_logged;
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

bool tryDispatchGuestVa(AOTCPUState *cpu, uint64_t entry_va) {
    if (!cpu) return false;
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
    void *fn = dlsym(g_self_dl_handle, sym);
    if (!fn && g_self_dl_handle != RTLD_DEFAULT) fn = dlsym(RTLD_DEFAULT, sym);
    if (fn) {
        reinterpret_cast<MaliVulkanLiftedGuestFn>(fn)(cpu);
        return true;
    }
    return false;
}

void vkGuestEntryDispatcher(AOTCPUState *cpu, uint64_t entry_va) {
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

void seedMaliFormatTable(uint8_t *img_base, size_t img_sz, size_t map_sz) {
    constexpr size_t kFormatTableBytes = 0x3b48ULL;
    constexpr size_t kFormatStride = 56ULL;
    constexpr size_t kFormatCount = kFormatTableBytes / kFormatStride;
    if (!img_base || img_sz < 0x003ff0e0ULL + kFormatTableBytes || map_sz < 0x03fd0000ULL + kFormatTableBytes) {
        return;
    }
    uint8_t *cfg_blob = img_base + 0x03fd0000ULL;
    std::memcpy(cfg_blob, img_base + 0x003ff0e0ULL, kFormatTableBytes);
    uint32_t max_bw = *reinterpret_cast<uint32_t *>(img_base + 0x0314158cULL);
    if (max_bw == 0U) {
        max_bw = 8192U;
        *reinterpret_cast<uint32_t *>(img_base + 0x0314158cULL) = max_bw;
    }
    if (*reinterpret_cast<uint32_t *>(img_base + 0x03141590ULL) == 0U) {
        *reinterpret_cast<uint32_t *>(img_base + 0x03141590ULL) = 4096U;
    }
    if (*reinterpret_cast<uint32_t *>(img_base + 0x03141594ULL) == 0U) {
        *reinterpret_cast<uint32_t *>(img_base + 0x03141594ULL) = 16U;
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
    *reinterpret_cast<uint64_t *>(img_base + 0x031462a0ULL) = reinterpret_cast<uint64_t>(cfg_blob);
}

/**
 * Seeds the static Mali r54p3 BSS device discovery and ddebug tables at
 * offsets `0x0314d170..0x0314d9d0` (mirroring `mali_icd_internal.h:1311-1402`)
 * so `vkCreateInstance` and `vulkan::physical_device::initialize` observe a
 * valid Valhall CSF device entry.
 */
bool seedMaliStaticBssPointers(uint8_t *img_base, size_t img_sz) {
    uint64_t ps_addr = aot_get_kbase_page_shift_addr();
    if (ps_addr >= kGuestImageBase && ps_addr + 4 <= kGuestImageBase + img_sz) {
        *reinterpret_cast<uint32_t *>(ps_addr) = 12U;
    }
    if (!img_base || img_sz < 0x03150000ULL) {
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

    *reinterpret_cast<uint32_t *>(img_base + 0x0314d1c0ULL) = 0x10000U;
    *reinterpret_cast<uint64_t *>(img_base + 0x0314d170ULL) = 8ULL;
    *reinterpret_cast<uint64_t *>(img_base + 0x0314d178ULL) = gpu_tbl_va;
    *reinterpret_cast<uint32_t *>(img_base + 0x0314d180ULL) = 1U;
    *reinterpret_cast<uint64_t *>(img_base + 0x0314d190ULL) = gpu_entry_va;
    *reinterpret_cast<uint64_t *>(img_base + 0x0314d1c8ULL) = ddebug_cfg_va;
    *reinterpret_cast<uint64_t *>(img_base + 0x0314d1f0ULL) = ddebug_cfg_va;
    *reinterpret_cast<uint64_t *>(img_base + 0x0314d9d0ULL) = gpu_entry_va;
    return true;
}

bool isValidGuestPtr(uint64_t p) {
    return p >= 0x1000000ULL && p < 0x0000800000000000ULL;
}

bool dispatchCoreLibcPlt(const std::string &sym, AOTCPUState *cpu) {
    if (!cpu) return false;

    if (sym == "malloc" || sym == "_Znwm" || sym == "_Znam") {
        size_t sz = static_cast<size_t>(cpu->x[0]);
        cpu->x[0] = reinterpret_cast<uint64_t>(std::calloc(1, sz ? sz : 16));
        return true;
    }
    if (sym == "_ZnwmSt11align_val_t") {
        size_t sz = static_cast<size_t>(cpu->x[0]);
        size_t align = static_cast<size_t>(cpu->x[1]);
        if (align < sizeof(void *)) align = sizeof(void *);
        void *p = nullptr;
        if (posix_memalign(&p, align, sz ? sz : 16) == 0 && p) std::memset(p, 0, sz ? sz : 16);
        cpu->x[0] = reinterpret_cast<uint64_t>(p);
        return true;
    }
    if (sym == "_ZdlPvmSt11align_val_t" || sym == "free" || sym == "_ZdlPv" || sym == "_ZdaPv" || sym == "_ZdlPvm") {
        __mali_guest_free(cpu->x[0]);
        return true;
    }
    if (sym == "calloc") {
        size_t n = static_cast<size_t>(cpu->x[0]);
        size_t sz = static_cast<size_t>(cpu->x[1]);
        cpu->x[0] = reinterpret_cast<uint64_t>(std::calloc(n ? n : 1, sz ? sz : 1));
        return true;
    }
    if (sym == "realloc") {
        cpu->x[0] = __mali_guest_realloc(cpu->x[0], cpu->x[1]);
        return true;
    }
    if (sym == "posix_memalign") {
        void **out = reinterpret_cast<void **>(cpu->x[0]);
        size_t align = static_cast<size_t>(cpu->x[1]);
        size_t sz = static_cast<size_t>(cpu->x[2]);
        if (align < sizeof(void *)) align = sizeof(void *);
        int rc = out ? posix_memalign(out, align, sz ? sz : 16) : EINVAL;
        if (rc == 0 && out && *out) std::memset(*out, 0, sz ? sz : 16);
        cpu->x[0] = static_cast<uint64_t>(rc);
        return true;
    }
    if (sym == "__strcpy_chk" || sym == "strcpy") {
        char *dst = reinterpret_cast<char *>(cpu->x[0]);
        const char *src = reinterpret_cast<const char *>(cpu->x[1]);
        if (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1])) std::strcpy(dst, src);
        return true;
    }
    if (sym == "__strncpy_chk" || sym == "__strncpy_chk2" || sym == "strncpy") {
        char *dst = reinterpret_cast<char *>(cpu->x[0]);
        const char *src = reinterpret_cast<const char *>(cpu->x[1]);
        size_t n = static_cast<size_t>(cpu->x[2]);
        if (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1]) && n) std::strncpy(dst, src, n);
        return true;
    }
    if (sym == "strstr") {
        const char *h = reinterpret_cast<const char *>(cpu->x[0]);
        const char *n = reinterpret_cast<const char *>(cpu->x[1]);
        cpu->x[0] = reinterpret_cast<uint64_t>(
            (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1])) ? std::strstr(h, n) : nullptr);
        return true;
    }
    if (sym == "__strchr_chk" || sym == "strchr") {
        const char *s = reinterpret_cast<const char *>(cpu->x[0]);
        int c = static_cast<int>(cpu->x[1]);
        cpu->x[0] = reinterpret_cast<uint64_t>(isValidGuestPtr(cpu->x[0]) ? std::strchr(s, c) : nullptr);
        return true;
    }
    if (sym == "memchr" || sym == "__memchr_chk") {
        const void *s = reinterpret_cast<const void *>(cpu->x[0]);
        int c = static_cast<int>(cpu->x[1]);
        size_t n = static_cast<size_t>(cpu->x[2]);
        cpu->x[0] = reinterpret_cast<uint64_t>(isValidGuestPtr(cpu->x[0]) ? std::memchr(s, c, n) : nullptr);
        return true;
    }
    if (sym == "memcpy" || sym == "__memcpy_chk") {
        void *dst = reinterpret_cast<void *>(cpu->x[0]);
        const void *src = reinterpret_cast<const void *>(cpu->x[1]);
        size_t n = static_cast<size_t>(cpu->x[2]);
        if (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1]) && n) std::memcpy(dst, src, n);
        return true;
    }
    if (sym == "memmove" || sym == "__memmove_chk") {
        void *dst = reinterpret_cast<void *>(cpu->x[0]);
        const void *src = reinterpret_cast<const void *>(cpu->x[1]);
        size_t n = static_cast<size_t>(cpu->x[2]);
        if (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1]) && n) std::memmove(dst, src, n);
        return true;
    }
    if (sym == "memset" || sym == "__memset_chk") {
        void *dst = reinterpret_cast<void *>(cpu->x[0]);
        int c = static_cast<int>(cpu->x[1]);
        size_t n = static_cast<size_t>(cpu->x[2]);
        if (isValidGuestPtr(cpu->x[0]) && n) std::memset(dst, c, n);
        return true;
    }
    if (sym == "memcmp") {
        const void *a = reinterpret_cast<const void *>(cpu->x[0]);
        const void *b = reinterpret_cast<const void *>(cpu->x[1]);
        size_t n = static_cast<size_t>(cpu->x[2]);
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>((isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1])) ? std::memcmp(a, b, n) : 0));
        return true;
    }
    if (sym == "strlen" || sym == "__strlen_chk") {
        const char *s = reinterpret_cast<const char *>(cpu->x[0]);
        cpu->x[0] = (s && reinterpret_cast<uintptr_t>(s) >= 0x1000000ULL) ? static_cast<uint64_t>(std::strlen(s)) : 0ULL;
        return true;
    }
    if (sym == "strnlen") {
        const char *s = reinterpret_cast<const char *>(cpu->x[0]);
        size_t maxlen = static_cast<size_t>(cpu->x[1]);
        cpu->x[0] = isValidGuestPtr(cpu->x[0]) ? static_cast<uint64_t>(::strnlen(s, maxlen)) : 0ULL;
        return true;
    }
    if (sym == "usleep") {
        cpu->x[0] = 0;
        return true;
    }
    if (sym == "fwrite" || sym == "__fwrite_chk") {
        cpu->x[0] = cpu->x[2];
        return true;
    }
    if (sym == "vsnprintf" || sym == "__vsnprintf_chk") {
        char *dst = reinterpret_cast<char *>(cpu->x[0]);
        size_t sz = static_cast<size_t>(cpu->x[1]);
        const char *fmt = reinterpret_cast<const char *>(sym == "__vsnprintf_chk" ? cpu->x[4] : cpu->x[2]);
        if (dst && sz) {
            if (fmt) {
                std::strncpy(dst, fmt, sz - 1);
                dst[sz - 1] = '\0';
                cpu->x[0] = static_cast<uint64_t>(std::strlen(dst));
            } else {
                dst[0] = '\0';
                cpu->x[0] = 0;
            }
        } else {
            cpu->x[0] = 0;
        }
        return true;
    }
    if (sym == "strcmp") {
        const char *a = reinterpret_cast<const char *>(cpu->x[0]);
        const char *b = reinterpret_cast<const char *>(cpu->x[1]);
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>((a && b && reinterpret_cast<uintptr_t>(a) >= 0x1000000ULL && reinterpret_cast<uintptr_t>(b) >= 0x1000000ULL) ? std::strcmp(a, b) : 0));
        return true;
    }
    if (sym == "strncmp") {
        const char *a = reinterpret_cast<const char *>(cpu->x[0]);
        const char *b = reinterpret_cast<const char *>(cpu->x[1]);
        size_t n = static_cast<size_t>(cpu->x[2]);
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>((a && b && reinterpret_cast<uintptr_t>(a) >= 0x1000000ULL && reinterpret_cast<uintptr_t>(b) >= 0x1000000ULL) ? std::strncmp(a, b, n) : 0));
        return true;
    }
    if (sym == "snprintf" || sym == "__snprintf_chk") {
        char *dst = reinterpret_cast<char *>(cpu->x[0]);
        size_t sz = static_cast<size_t>(cpu->x[1]);
        const char *fmt = reinterpret_cast<const char *>(sym == "__snprintf_chk" ? cpu->x[4] : cpu->x[2]);
        if (dst && sz && fmt && reinterpret_cast<uintptr_t>(fmt) >= 0x1000000ULL) {
            // Safe bounded copy of format template (avoids crashing on AAPCS64 stack varargs or %s pointers).
            std::strncpy(dst, fmt, sz - 1);
            dst[sz - 1] = '\0';
            cpu->x[0] = static_cast<uint64_t>(std::strlen(dst));
        } else {
            if (dst && sz) dst[0] = '\0';
            cpu->x[0] = 0;
        }
        return true;
    }
    if (sym == "fflush") {
        cpu->x[0] = 0;
        return true;
    }
    if (sym == "write" || sym == "__write_chk") {
        int fd = static_cast<int>(cpu->x[0]);
        const void *buf = reinterpret_cast<const void *>(cpu->x[1]);
        size_t cnt = static_cast<size_t>(cpu->x[2]);
        ssize_t r = (isValidGuestPtr(cpu->x[1]) && fd >= 0 && fd < 10000) ? ::write(fd, buf, cnt) : static_cast<ssize_t>(cnt);
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
        return true;
    }
    if (sym == "read" || sym == "__read_chk") {
        int fd = static_cast<int>(cpu->x[0]);
        void *buf = reinterpret_cast<void *>(cpu->x[1]);
        size_t cnt = static_cast<size_t>(cpu->x[2]);
        ssize_t r = (isValidGuestPtr(cpu->x[1]) && fd >= 0 && fd < 10000) ? ::read(fd, buf, cnt) : 0;
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
        return true;
    }
    if (sym == "newlocale" || sym == "uselocale" || sym == "freelocale") {
        cpu->x[0] = 0;
        return true;
    }
    if (sym == "mbtowc") {
        cpu->x[0] = 0;
        return true;
    }
    if (sym == "eventfd") {
        int fd = ::eventfd(static_cast<unsigned int>(cpu->x[0]), static_cast<int>(cpu->x[1]));
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(fd));
        return true;
    }
    if (sym == "pthread_setschedparam" || sym == "setpriority") {
        cpu->x[0] = 0;
        return true;
    }
    if (sym == "poll" || sym == "__poll_chk" || sym == "ppoll" || sym == "__ppoll_chk") {
        auto *fds = reinterpret_cast<struct pollfd *>(cpu->x[0]);
        nfds_t nfds = static_cast<nfds_t>(cpu->x[1]);
        int timeout_ms = (sym == "poll" || sym == "__poll_chk") ? static_cast<int>(cpu->x[2]) : 1;
        if (timeout_ms < 0 || timeout_ms > 5) timeout_ms = 5;
        if (fds && isValidGuestPtr(cpu->x[0]) && nfds > 0 && nfds <= 64) {
            struct pollfd local_fds[64];
            for (nfds_t i = 0; i < nfds; ++i) {
                local_fds[i] = fds[i];
                local_fds[i].revents = 0;
                if (local_fds[i].fd >= 10000) {
                    local_fds[i].fd = -1;
                }
            }
            int r = ::poll(local_fds, nfds, timeout_ms);
            for (nfds_t i = 0; i < nfds; ++i) {
                fds[i].revents = local_fds[i].revents;
            }
            cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
        } else {
            cpu->x[0] = 0;
        }
        return true;
    }
    if (sym == "sem_init" || sym == "sem_wait" || sym == "sem_trywait" ||
        sym == "sem_timedwait" || sym == "sem_post" || sym == "sem_destroy" || sym == "sem_getvalue") {
        static std::mutex s_sem_mu;
        static std::unordered_map<uint64_t, sem_t *> s_sems;
        uint64_t key = cpu->x[0];
        auto get_sem = [&](bool create, unsigned int init_val) -> sem_t * {
            std::lock_guard<std::mutex> lk(s_sem_mu);
            auto it = s_sems.find(key);
            if (it != s_sems.end()) return it->second;
            if (!create) return nullptr;
            auto *s = new sem_t();
            sem_init(s, 0, init_val);
            s_sems[key] = s;
            return s;
        };
        if (sym == "sem_init") {
            get_sem(true, static_cast<unsigned int>(cpu->x[2]));
            cpu->x[0] = 0;
        } else if (sym == "sem_post") {
            sem_t *s = get_sem(true, 0);
            cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(sem_post(s)));
        } else if (sym == "sem_wait") {
            sem_t *s = get_sem(true, 0);
            cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(sem_wait(s)));
        } else if (sym == "sem_trywait") {
            sem_t *s = get_sem(true, 0);
            cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(sem_trywait(s)));
        } else if (sym == "sem_timedwait") {
            sem_t *s = get_sem(true, 0);
            auto *ts = reinterpret_cast<const struct timespec *>(cpu->x[1]);
            int r = (ts && isValidGuestPtr(cpu->x[1])) ? sem_timedwait(s, ts) : sem_trywait(s);
            cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
        } else if (sym == "sem_destroy") {
            std::lock_guard<std::mutex> lk(s_sem_mu);
            auto it = s_sems.find(key);
            if (it != s_sems.end()) {
                sem_destroy(it->second);
                delete it->second;
                s_sems.erase(it);
            }
            cpu->x[0] = 0;
        } else {
            sem_t *s = get_sem(false, 0);
            int v = 0;
            if (s) sem_getvalue(s, &v);
            if (isValidGuestPtr(cpu->x[1])) *reinterpret_cast<int *>(cpu->x[1]) = v;
            cpu->x[0] = 0;
        }
        return true;
    }
    if (sym == "getenv") {
        const char *k = reinterpret_cast<const char *>(cpu->x[0]);
        cpu->x[0] = reinterpret_cast<uint64_t>(isValidGuestPtr(cpu->x[0]) ? std::getenv(k) : nullptr);
        return true;
    }
    if (sym == "getpid") {
        cpu->x[0] = static_cast<uint64_t>(::getpid());
        return true;
    }
    if (sym == "sysconf") {
        int name = static_cast<int>(cpu->x[0]);
        long v = (name == 39 /* _SC_PAGESIZE on Bionic */ || name == _SC_PAGESIZE)
                     ? 4096L
                     : ::sysconf(name);
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(v));
        return true;
    }
    if (sym == "gettimeofday") {
        auto *tv = reinterpret_cast<struct timeval *>(cpu->x[0]);
        cpu->x[0] = isValidGuestPtr(cpu->x[0]) ? static_cast<uint64_t>(::gettimeofday(tv, nullptr)) : 0ULL;
        return true;
    }
    if (sym == "__system_property_get" || sym == "property_get") {
        char *dst = reinterpret_cast<char *>(cpu->x[1]);
        if (dst && isValidGuestPtr(reinterpret_cast<uint64_t>(dst))) dst[0] = '\0';
        cpu->x[0] = 0;
        return true;
    }
    if (sym == "property_get_bool") {
        cpu->x[0] = cpu->x[1];
        return true;
    }
    if (sym == "__android_log_print" || sym == "__android_log_write") {
        cpu->x[0] = 0;
        return true;
    }
    if (sym == "open" || sym == "open64" || sym == "__open_2" || sym == "openat") {
        bool is_openat = (sym == "openat");
        const char *path = reinterpret_cast<const char *>(is_openat ? cpu->x[1] : cpu->x[0]);
        int flags = static_cast<int>(is_openat ? cpu->x[2] : cpu->x[1]);
        unsigned int mode = static_cast<unsigned int>(is_openat ? cpu->x[3] : cpu->x[2]);
        if (path && isValidGuestPtr(reinterpret_cast<uint64_t>(path)) && std::strstr(path, "mali") != nullptr) {
            const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
            if (ops && ops->open_mali) {
                int mfd = ops->open_mali(path, flags, mode);
                if (pltTraceEnabled()) std::fprintf(stderr, "[vk_guest_mali] open('%s') -> fd=%d\n", path, mfd);
                cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(mfd));
                return true;
            }
        }
        int fd = -1;
        if (path && isValidGuestPtr(reinterpret_cast<uint64_t>(path))) {
            fd = is_openat ? ::openat(static_cast<int>(cpu->x[0]), path, flags, mode) : ::open(path, flags, mode);
        }
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(fd));
        return true;
    }
    if (sym == "close") {
        int fd = static_cast<int>(cpu->x[0]);
        const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
        if (fd >= 10000 && ops && ops->close_mali) {
            cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(ops->close_mali(fd)));
            return true;
        }
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(::close(fd)));
        return true;
    }
    if (sym == "ioctl") {
        int fd = static_cast<int>(cpu->x[0]);
        unsigned long req = static_cast<unsigned long>(cpu->x[1]);
        void *arg = reinterpret_cast<void *>(cpu->x[2]);
        const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
        if (fd >= 10000 && ops && ops->ioctl_mali) {
            int irc = ops->ioctl_mali(fd, req, arg);
            if (pltTraceEnabled()) std::fprintf(stderr, "[vk_guest_mali] ioctl(fd=%d, req=0x%lx) -> %d\n", fd, req, irc);
            cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(irc));
            return true;
        }
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(::ioctl(fd, req, arg)));
        return true;
    }
    if (sym == "mmap" || sym == "mmap64") {
        void *addr = reinterpret_cast<void *>(cpu->x[0]);
        size_t len = static_cast<size_t>(cpu->x[1]);
        int prot = static_cast<int>(cpu->x[2]);
        int flags = static_cast<int>(cpu->x[3]);
        int fd = static_cast<int>(cpu->x[4]);
        int64_t off = static_cast<int64_t>(cpu->x[5]);
        const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
        if (fd >= 10000 && ops && ops->mmap_mali) {
            cpu->x[0] = reinterpret_cast<uint64_t>(ops->mmap_mali(addr, len, prot, flags, fd, off));
            return true;
        }
        cpu->x[0] = reinterpret_cast<uint64_t>(::mmap(addr, len, prot, flags, fd, static_cast<off_t>(off)));
        return true;
    }
    if (sym == "munmap") {
        void *addr = reinterpret_cast<void *>(cpu->x[0]);
        size_t len = static_cast<size_t>(cpu->x[1]);
        const MaliKbaseBackendOps *ops = mali_vulkan_icd_active_backend_ops();
        if (ops && ops->munmap_mali) {
            cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(ops->munmap_mali(addr, len)));
            return true;
        }
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(::munmap(addr, len)));
        return true;
    }
    if (sym == "fcntl") {
        int fd = static_cast<int>(cpu->x[0]);
        if (fd >= 10000) {
            cpu->x[0] = 0;
            return true;
        }
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(::fcntl(fd, static_cast<int>(cpu->x[1]), cpu->x[2])));
        return true;
    }
    if (sym == "readlink") {
        const char *p = reinterpret_cast<const char *>(cpu->x[0]);
        char *buf = reinterpret_cast<char *>(cpu->x[1]);
        size_t sz = static_cast<size_t>(cpu->x[2]);
        ssize_t r = (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1]) && sz)
                        ? ::readlink(p, buf, sz)
                        : -1;
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
        return true;
    }
    if (sym == "fstat" || sym == "fstat64") {
        int fd = static_cast<int>(cpu->x[0]);
        uint8_t *st = reinterpret_cast<uint8_t *>(cpu->x[1]);
        if (fd >= 10000 && st && isValidGuestPtr(cpu->x[1])) {
            std::memset(st, 0, 128);
            uint32_t mode = static_cast<uint32_t>(S_IFCHR | 0666);
            uint32_t nlink = 1U;
            uint64_t rdev = (10ULL << 8);
            std::memcpy(st + 16, &mode, sizeof(mode));
            std::memcpy(st + 20, &nlink, sizeof(nlink));
            std::memcpy(st + 40, &rdev, sizeof(rdev));
            cpu->x[0] = 0;
            return true;
        }
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(-1));
        return true;
    }
    if (sym == "stat" || sym == "stat64") {
        const char *p = reinterpret_cast<const char *>(cpu->x[0]);
        uint8_t *st = reinterpret_cast<uint8_t *>(cpu->x[1]);
        if (p && isValidGuestPtr(cpu->x[0]) && std::strstr(p, "mali") != nullptr &&
            st && isValidGuestPtr(cpu->x[1])) {
            std::memset(st, 0, 128);
            uint32_t mode = static_cast<uint32_t>(S_IFCHR | 0666);
            uint32_t nlink = 1U;
            uint64_t rdev = (10ULL << 8);
            std::memcpy(st + 16, &mode, sizeof(mode));
            std::memcpy(st + 20, &nlink, sizeof(nlink));
            std::memcpy(st + 40, &rdev, sizeof(rdev));
            cpu->x[0] = 0;
            return true;
        }
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(-1));
        return true;
    }
    if (sym == "access") {
        const char *path = reinterpret_cast<const char *>(cpu->x[0]);
        if (path && isValidGuestPtr(reinterpret_cast<uint64_t>(path)) && std::strstr(path, "mali") != nullptr) {
            cpu->x[0] = 0;
            return true;
        }
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>((path && isValidGuestPtr(reinterpret_cast<uint64_t>(path))) ? ::access(path, static_cast<int>(cpu->x[1])) : -1));
        return true;
    }
    if (sym == "_ZNSt3__113__hash_memoryEPKvm") {
        const uint8_t *p = reinterpret_cast<const uint8_t *>(cpu->x[0]);
        size_t len = static_cast<size_t>(cpu->x[1]);
        uint64_t h = 14695981039346656037ULL;
        if (p) {
            for (size_t i = 0; i < len; ++i) {
                h ^= static_cast<uint64_t>(p[i]);
                h *= 1099511628211ULL;
            }
        }
        cpu->x[0] = h;
        return true;
    }
    if (sym == "_ZN7android8hardware11hidl_stringC1EPKc") {
        uint64_t *dst = reinterpret_cast<uint64_t *>(cpu->x[0]);
        const char *str = reinterpret_cast<const char *>(cpu->x[1]);
        if (dst) {
            dst[0] = reinterpret_cast<uint64_t>(str ? str : "");
            uint32_t len = str ? static_cast<uint32_t>(std::strlen(str)) : 0U;
            dst[1] = static_cast<uint64_t>(len);
        }
        return true;
    }
    if (sym == "_ZN7android8hardware11hidl_stringD1Ev") {
        return true;
    }
    return false;
}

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
        if (dispatchCoreLibcPlt(sym, cpu)) return;
        auto it = g_libcpp_func_exports.find(sym);
        if (it != g_libcpp_func_exports.end() && it->second) {
            it->second(cpu);
            return;
        }
        if (sym.find("_ZNSt3__115recursive_mutex") == 0 ||
            sym.find("_ZNSt3__15mutex") == 0 ||
            sym.find("_ZNSt3__119__shared_mutex_base") == 0 ||
            sym.find("_ZNSt3__118condition_variable") == 0) {
            if (cpu) cpu->x[0] = 0;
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
        if (dispatchCoreLibcPlt(sym, cpu)) return;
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

void mali_vk_dispatch_indirect_target(AOTCPUState *cpu, uint64_t pc) {
    if (tryDispatchGuestVa(cpu, pc)) return;
    if (pltTraceEnabled()) {
        std::fprintf(stderr, "[vk_guest_indirect] unlifted target_va=0x%" PRIx64 " x0=0x%" PRIx64 " lr=0x%" PRIx64 "\n",
                     pc, cpu ? cpu->x[0] : 0ULL, cpu ? cpu->x[30] : 0ULL);
    }
    if (cpu) cpu->x[0] = 0;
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

    // Seed static BSS device discovery and ddebug tables before .init_array.
    res.bss_seeded = seedMaliStaticBssPointers(static_cast<uint8_t *>(mapped), map_sz) ? 1U : 0U;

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
    seedMaliFormatTable(static_cast<uint8_t *>(mapped), img_sz, map_sz);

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

} // extern "C"
