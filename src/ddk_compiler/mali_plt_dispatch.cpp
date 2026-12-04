#include "runtime_config.hpp"
#include "mali_icd_internal.hpp"
#include "guest_memory_map.h"
#include "mali_bionic_runtime_abi.h"
#include "bionic_host_callbacks.hpp"
#include "bionic_libcxx_string.hpp"
#include "guest_image_bootstrap.hpp"
#include "plt_dispatch_registry.hpp"
#include "generated/mali_plt_thunks_autogen.h"

#define MALI_PLT_MANIFEST_ENABLE_AOT 1
#define MALI_PLT_MANIFEST_ENABLE_LIBCPP 1
#include "plt_manifest_tables.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

extern "C" {
int32_t __mali_hook_vkCreateXcbSurfaceKHR(void*, void*, void*, void*);
int32_t __mali_hook_vkCreateXlibSurfaceKHR(void*, void*, void*, void*);
int32_t __mali_hook_vkCreateWaylandSurfaceKHR(void*, void*, void*, void*);
int32_t __mali_hook_vkQueuePresentKHR(void*, void*);

int64_t __mali_ahb_stub(int64_t op, int64_t a0, int64_t a1);
void    __mali_stack_chk_fail_diag(AOTCPUState* cpu);
}

namespace {

using mali_bionic::manifest::kAotPltCount;
using mali_bionic::manifest::kAotPltNames;
using mali_bionic::manifest::kLibcppDataExports;
using mali_bionic::manifest::kLibcppFuncExports;
using mali_bionic::manifest::kLibcppPltCount;
using mali_bionic::manifest::kLibcppPltNames;

struct OracleLibcxxStr : mali_bionic::GuestLibcxxString {
    void destroy() {
        mali_bionic::GuestLibcxxString::destroy(&guest_heap_owns, &guest_heap_free);
    }
    void setFromSpan(const char* s, size_t len) {
        mali_bionic::GuestLibcxxString::setFromSpan(
            s, len, &guest_heap_alloc, &guest_heap_owns, &guest_heap_free);
    }
};

static bool oracle_try_libcpp_plt(AOTCPUState* cpu, const char* sym) {
    if (!sym) return false;
    if (std::strcmp(sym, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEPKcm") == 0) {
        auto* s = reinterpret_cast<OracleLibcxxStr*>(cpu->x[0]);
        std::string cur(s->c_str(), s->size());
        cur.append(reinterpret_cast<const char*>(cpu->x[1]), cpu->x[2]);
        s->setFromSpan(cur.data(), cur.size());
        return true;
    }
    if (std::strcmp(sym, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEaSERKS5_") == 0) {
        auto* dst = reinterpret_cast<OracleLibcxxStr*>(cpu->x[0]);
        const auto* src = reinterpret_cast<const OracleLibcxxStr*>(cpu->x[1]);
        if (dst != src) dst->setFromSpan(src->c_str(), src->size());
        return true;
    }
    if (std::strcmp(sym, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6insertEmPKc") == 0) {
        auto* s = reinterpret_cast<OracleLibcxxStr*>(cpu->x[0]);
        std::string cur(s->c_str(), s->size());
        size_t pos = std::min<size_t>(cpu->x[1], cur.size());
        const char* p = reinterpret_cast<const char*>(cpu->x[2]);
        if (p) cur.insert(pos, p);
        s->setFromSpan(cur.data(), cur.size());
        cpu->x[0] = reinterpret_cast<uint64_t>(s);
        return true;
    }
    if (std::strcmp(sym, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6assignEPKcm") == 0) {
        auto* s = reinterpret_cast<OracleLibcxxStr*>(cpu->x[0]);
        s->setFromSpan(reinterpret_cast<const char*>(cpu->x[1]), cpu->x[2]);
        cpu->x[0] = reinterpret_cast<uint64_t>(s);
        return true;
    }
    if (std::strcmp(sym, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6assignEPKc") == 0) {
        auto* s = reinterpret_cast<OracleLibcxxStr*>(cpu->x[0]);
        const char* p = reinterpret_cast<const char*>(cpu->x[1]);
        s->setFromSpan(p, p ? std::strlen(p) : 0);
        cpu->x[0] = reinterpret_cast<uint64_t>(s);
        return true;
    }
    if (std::strcmp(sym, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEPKc") == 0) {
        auto* s = reinterpret_cast<OracleLibcxxStr*>(cpu->x[0]);
        std::string cur(s->c_str(), s->size());
        const char* p = reinterpret_cast<const char*>(cpu->x[1]);
        if (p) cur.append(p);
        s->setFromSpan(cur.data(), cur.size());
        cpu->x[0] = reinterpret_cast<uint64_t>(s);
        return true;
    }
    if (std::strcmp(sym, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE9push_backEc") == 0) {
        auto* s = reinterpret_cast<OracleLibcxxStr*>(cpu->x[0]);
        std::string cur(s->c_str(), s->size());
        cur.push_back(static_cast<char>(cpu->x[1]));
        s->setFromSpan(cur.data(), cur.size());
        return true;
    }
    if (std::strcmp(sym, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7reserveEm") == 0) {
        return true;
    }
    if (std::strcmp(sym, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6resizeEmc") == 0) {
        auto* s = reinterpret_cast<OracleLibcxxStr*>(cpu->x[0]);
        std::string cur(s->c_str(), s->size());
        cur.resize(cpu->x[1], static_cast<char>(cpu->x[2]));
        s->setFromSpan(cur.data(), cur.size());
        return true;
    }
    if (std::strcmp(sym, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEED2Ev") == 0 ||
        std::strcmp(sym, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEED1Ev") == 0) {
        reinterpret_cast<OracleLibcxxStr*>(cpu->x[0])->destroy();
        return true;
    }
    if (std::strcmp(sym, "_ZNSt3__111__call_onceERVmPvPFvS2_E") == 0) {
        volatile uint64_t* flag = reinterpret_cast<volatile uint64_t*>(cpu->x[0]);
        uint64_t arg = cpu->x[1];
        uint64_t fn  = cpu->x[2];
        if (*flag != ~0ULL) {
            *flag = ~0ULL;
            AOTCPUState sub = *cpu;
            sub.x[0] = arg;
            sub.x[30] = mali_bionic::mem::kHleMallocMagic;
            mali_jit_dispatch(&sub, fn);
        }
        return true;
    }
    if (mali_bionic_dispatch_libcxx_sync_plt(sym, cpu)) return true;
    return false;
}

void __mali_report_unhandled_plt(AOTCPUState* cpu, const char* tbl, int idx, const char* sym) {
    static std::mutex s_log_mtx;
    static std::unordered_set<uint64_t> s_logged;
    uint64_t key = (static_cast<uint64_t>(tbl[0]) << 32) | static_cast<uint32_t>(idx);
    if (sym && mali_bionic_dispatch_plt_symbol(sym, cpu)) return;
    if (oracle_try_libcpp_plt(cpu, sym)) return;
    bool first = false;
    {
        std::lock_guard<std::mutex> lk(s_log_mtx);
        first = s_logged.insert(key).second;
    }
    const bool do_trap = ::mali_bionic::RuntimeConfig::fromEnvironment().trap_unhandled_plt;
    if (first || do_trap) {
        std::fprintf(stderr,
                     "[UNHANDLED_PLT] table=%s idx=%d sym='%s' lr=0x%016llx x0=0x%llx x1=0x%llx x2=0x%llx\n",
                     tbl, idx, sym ? sym : "<null>",
                     static_cast<unsigned long long>(cpu->x[30]),
                     static_cast<unsigned long long>(cpu->x[0]),
                     static_cast<unsigned long long>(cpu->x[1]),
                     static_cast<unsigned long long>(cpu->x[2]));
    }
    if (do_trap) {
        std::abort();
    }
    cpu->x[0] = 0;
}

template <int Idx>
void __mali_unhandled_aot_trampoline(AOTCPUState* cpu) {
    __mali_report_unhandled_plt(cpu, "aot", Idx, kAotPltNames[Idx]);
}

template <int Idx>
void __mali_unhandled_libcpp_trampoline(AOTCPUState* cpu) {
    __mali_report_unhandled_plt(cpu, "libcpp", Idx, kLibcppPltNames[Idx]);
}

constexpr size_t kAotSlots = kAotPltCount > 0 ? kAotPltCount : 1;
constexpr size_t kLibcppSlots = kLibcppPltCount > 0 ? kLibcppPltCount : 1;
MaliPltFn g_aot_plt_real[kAotSlots] = {};
MaliPltFn g_libcpp_plt_real[kLibcppSlots] = {};
std::atomic<uint64_t> g_aot_plt_hits[kAotSlots] = {};
std::atomic<uint64_t> g_libcpp_plt_hits[kLibcppSlots] = {};

template <size_t Idx>
void __mali_prof_aot_trampoline(AOTCPUState* cpu) {
    g_aot_plt_hits[Idx].fetch_add(1, std::memory_order_relaxed);
    g_aot_plt_real[Idx](cpu);
}

template <size_t Idx>
void __mali_prof_libcpp_trampoline(AOTCPUState* cpu) {
    g_libcpp_plt_hits[Idx].fetch_add(1, std::memory_order_relaxed);
    g_libcpp_plt_real[Idx](cpu);
}

template <size_t... Is>
void install_unhandled_aot_defaults(std::index_sequence<Is...>, MaliPltFn* tbl) {
    ((tbl[Is] = &__mali_unhandled_aot_trampoline<static_cast<int>(Is)>), ...);
}

template <size_t... Is>
void install_unhandled_libcpp_defaults(std::index_sequence<Is...>, MaliPltFn* tbl) {
    ((tbl[Is] = &__mali_unhandled_libcpp_trampoline<static_cast<int>(Is)>), ...);
}

template <size_t... Is>
void install_aot_plt_profilers(std::index_sequence<Is...>, MaliPltFn* tbl) {
    ((tbl[Is] = &__mali_prof_aot_trampoline<Is>), ...);
}

template <size_t... Is>
void install_libcpp_plt_profilers(std::index_sequence<Is...>, MaliPltFn* tbl) {
    ((tbl[Is] = &__mali_prof_libcpp_trampoline<Is>), ...);
}

void mali_dump_plt_profile() {
    struct Row { const char* tbl; const char* sym; uint64_t hits; };
    std::vector<Row> rows;
    for (size_t i = 0; i < kAotPltCount; ++i) {
        uint64_t h = g_aot_plt_hits[i].load(std::memory_order_relaxed);
        if (h > 0) rows.push_back({"aot", kAotPltNames[i], h});
    }
    for (size_t i = 0; i < kLibcppPltCount; ++i) {
        uint64_t h = g_libcpp_plt_hits[i].load(std::memory_order_relaxed);
        if (h > 0) rows.push_back({"libcpp", kLibcppPltNames[i], h});
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.hits > b.hits; });
    std::fprintf(stderr, "\n=== [MALI_PLT_PROFILE] Top Hot PLT Calls (candidates for isHotInlinePltSym) ===\n");
    for (size_t i = 0; i < std::min<size_t>(rows.size(), 40); ++i) {
        std::fprintf(stderr, "  #%02zu [%s] %10llu  %s\n",
                     i + 1, rows[i].tbl, static_cast<unsigned long long>(rows[i].hits), rows[i].sym);
    }
}

// Compiler-specific / domain-specific thunks not owned by bionic_runtime.
static void thunk_fwrite(AOTCPUState* cpu) {
    size_t r = ::fwrite(reinterpret_cast<const void*>(cpu->x[0]), cpu->x[1], cpu->x[2],
                        reinterpret_cast<FILE*>(cpu->x[3]));
    cpu->x[0] = static_cast<uint64_t>(r);
}
static void thunk_sysconf(AOTCPUState* cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_stubs_sysconf_hook(static_cast<int>(cpu->x[0])));
}
static void thunk_system_property_get(AOTCPUState* cpu) {
    const char* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(cpu->x[0]));
    char* out = reinterpret_cast<char*>(static_cast<uintptr_t>(cpu->x[1]));
    int r = mali_bionic_runtime_get_property(name, out, 92);
    if (r == 0) r = mali_stubs_system_property_get_hook(name, out);
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
static void thunk_system_property_find(AOTCPUState* cpu) {
    const char* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(cpu->x[0]));
    const void* pi = mali_bionic_runtime_find_property(name);
    if (!pi && name) {
        char buf[92]{};
        if (mali_stubs_system_property_get_hook(name, buf) > 0) {
            mali_bionic_runtime_set_property(name, buf);
            pi = mali_bionic_runtime_find_property(name);
        }
    }
    cpu->x[0] = reinterpret_cast<uint64_t>(pi);
}
static void thunk_cached_property_ctor(AOTCPUState* cpu) {
    mali_bionic_cached_property_ctor(
        cpu->x[0], reinterpret_cast<const char*>(static_cast<uintptr_t>(cpu->x[1])));
}
static void thunk_cached_property_get(AOTCPUState* cpu) {
    const char* v = mali_bionic_cached_property_get(
        cpu->x[0], reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(cpu->x[1])));
    cpu->x[0] = reinterpret_cast<uint64_t>(v);
}
static void thunk_property_get(AOTCPUState* cpu) {
    const char* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(cpu->x[0]));
    char* val = reinterpret_cast<char*>(static_cast<uintptr_t>(cpu->x[1]));
    const char* def = reinterpret_cast<const char*>(static_cast<uintptr_t>(cpu->x[2]));
    int r = mali_stubs_system_property_get_hook(name, val);
    if (r == 0 && def && val) {
        std::strncpy(val, def, 91);
        val[91] = '\0';
        r = static_cast<int>(std::strlen(val));
    }
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
static void thunk_property_get_bool(AOTCPUState* cpu) {
    const char* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(cpu->x[0]));
    int def = static_cast<int>(cpu->x[1]);
    char val[92]{};
    int r = mali_stubs_system_property_get_hook(name, val);
    if (r > 0) {
        if (std::strcmp(val, "1") == 0 || std::strcmp(val, "true") == 0) def = 1;
        else if (std::strcmp(val, "0") == 0 || std::strcmp(val, "false") == 0) def = 0;
    }
    cpu->x[0] = static_cast<uint64_t>(def ? 1 : 0);
}
static void thunk_vkCreateXcbSurfaceKHR(AOTCPUState* cpu) {
    int32_t r = __mali_hook_vkCreateXcbSurfaceKHR(
        reinterpret_cast<void*>(cpu->x[0]), reinterpret_cast<void*>(cpu->x[1]),
        reinterpret_cast<void*>(cpu->x[2]), reinterpret_cast<void*>(cpu->x[3]));
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
static void thunk_vkCreateXlibSurfaceKHR(AOTCPUState* cpu) {
    int32_t r = __mali_hook_vkCreateXlibSurfaceKHR(
        reinterpret_cast<void*>(cpu->x[0]), reinterpret_cast<void*>(cpu->x[1]),
        reinterpret_cast<void*>(cpu->x[2]), reinterpret_cast<void*>(cpu->x[3]));
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
static void thunk_vkCreateWaylandSurfaceKHR(AOTCPUState* cpu) {
    int32_t r = __mali_hook_vkCreateWaylandSurfaceKHR(
        reinterpret_cast<void*>(cpu->x[0]), reinterpret_cast<void*>(cpu->x[1]),
        reinterpret_cast<void*>(cpu->x[2]), reinterpret_cast<void*>(cpu->x[3]));
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
static void thunk_vkQueuePresentKHR(AOTCPUState* cpu) {
    int32_t r = __mali_hook_vkQueuePresentKHR(
        reinterpret_cast<void*>(cpu->x[0]), reinterpret_cast<void*>(cpu->x[1]));
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
static void thunk_ahb_alloc(AOTCPUState* cpu) {
    cpu->x[0] = static_cast<uint64_t>(__mali_ahb_stub(1, static_cast<int64_t>(cpu->x[0]), static_cast<int64_t>(cpu->x[1])));
}
static void thunk_ahb_desc(AOTCPUState* cpu) {
    cpu->x[0] = static_cast<uint64_t>(__mali_ahb_stub(2, static_cast<int64_t>(cpu->x[0]), static_cast<int64_t>(cpu->x[1])));
}
static void thunk_ahb_nh(AOTCPUState* cpu) {
    cpu->x[0] = static_cast<uint64_t>(__mali_ahb_stub(3, static_cast<int64_t>(cpu->x[0]), static_cast<int64_t>(cpu->x[1])));
}
static void thunk_ahb_id(AOTCPUState* cpu) {
    cpu->x[0] = static_cast<uint64_t>(__mali_ahb_stub(4, static_cast<int64_t>(cpu->x[0]), static_cast<int64_t>(cpu->x[1])));
}
static void thunk_stack_chk_fail(AOTCPUState* cpu) {
    __mali_stack_chk_fail_diag(cpu);
}
static void thunk_noop0(AOTCPUState* cpu) { cpu->x[0] = 0; }

std::unordered_map<std::string, uint64_t> g_libcpp_func_rvas;
std::unordered_map<std::string, uint64_t> g_libcpp_data_rvas;
std::unordered_map<std::string, uint64_t> g_aot_plt_index_by_name;
std::once_flag g_plt_init_once;

} // namespace

extern "C" {

static_assert(MALI_PLT_TABLE_COUNT <= MALI_AOT_MAX_PLT_SLOTS, "MALI_PLT_TABLE_COUNT exceeds MALI_AOT_MAX_PLT_SLOTS");

MaliPltFn g_libcpp_plt_table[kLibcppSlots] = {};

struct CustomPltDesc { const char* name; MaliPltFn fn; };
static constexpr CustomPltDesc kCustomThunks[] = {
    {"fwrite", &thunk_fwrite},
    {"__fwrite_chk", &thunk_fwrite},
    {"__stack_chk_fail", &thunk_stack_chk_fail},
    {"abort", &thunk_stack_chk_fail},
    {"__assert2", &thunk_stack_chk_fail},
    {"sysconf", &thunk_sysconf},
    {"__system_property_get", &thunk_system_property_get},
    {"__system_property_find", &thunk_system_property_find},
    {"_ZN7android4base14CachedPropertyC1EPKc", &thunk_cached_property_ctor},
    {"_ZN7android4base14CachedProperty3GetEPb", &thunk_cached_property_get},
    {"property_get", &thunk_property_get},
    {"property_get_bool", &thunk_property_get_bool},
    {"vkCreateXcbSurfaceKHR", &thunk_vkCreateXcbSurfaceKHR},
    {"vkCreateXlibSurfaceKHR", &thunk_vkCreateXlibSurfaceKHR},
    {"vkCreateWaylandSurfaceKHR", &thunk_vkCreateWaylandSurfaceKHR},
    {"vkQueuePresentKHR", &thunk_vkQueuePresentKHR},
    {"AHardwareBuffer_allocate", &thunk_ahb_alloc},
    {"AHardwareBuffer_describe", &thunk_ahb_desc},
    {"AHardwareBuffer_getNativeHandle", &thunk_ahb_nh},
    {"AHardwareBuffer_getId", &thunk_ahb_id},
    {"dlsym", &thunk_noop0},
    {"dladdr", &thunk_noop0},
    {"dl_iterate_phdr", &thunk_noop0},
    {"sigaction", &thunk_noop0},
};

void mali_init_plt_tables() {
    std::call_once(g_plt_init_once, []() {
        mali_bionic_set_guest_dispatcher(&aot_indirect_dispatch);

        static const MaliKbaseBackendOps kCompilerKbaseOps = []() {
            MaliKbaseBackendOps ops{};
            ops.open_mali = [](const char* p, int flags, mode_t) { return mali_kbase_emu_open_direct(p, flags); };
            ops.close_mali = [](int fd) { return mali_kbase_emu_close_direct(fd); };
            ops.ioctl_mali = [](int fd, unsigned long req, void* arg) { return mali_kbase_emu_ioctl_direct(fd, req, arg); };
            ops.mmap_mali = [](void* addr, size_t len, int prot, int flags, int fd, off_t off) {
                return mali_kbase_emu_mmap_direct(addr, len, prot, flags, fd, off);
            };
            ops.munmap_mali = [](void* addr, size_t len) { return mali_kbase_emu_munmap_direct(addr, len); };
            ops.read_mali = [](int fd, void* buf, size_t cnt) { return mali_kbase_emu_read_direct(fd, buf, cnt); };
            ops.poll_mali = [](void* fds, unsigned long nfds, int timeout) {
                return mali_kbase_emu_poll_direct(static_cast<struct pollfd*>(fds), nfds, timeout);
            };
            ops.stat_mali = [](const char* p, void* st) {
                return mali_kbase_emu_stat_direct(p, static_cast<struct stat*>(st));
            };
            ops.fstat_mali = [](int fd, void* st) {
                return mali_kbase_emu_fstat_direct(fd, static_cast<struct stat*>(st));
            };
            ops.access_mali = [](const char* p, int mode) { return mali_kbase_emu_access_direct(p, mode); };
            return ops;
        }();

        {
            ::mali_bionic::BionicRuntimeBindings bindings{};
            bindings.allocator.alloc = [](size_t size, size_t align) -> uint64_t {
                return guest_heap_alloc(size, align);
            };
            bindings.allocator.realloc = [](uint64_t ptr, size_t size) -> uint64_t {
                return guest_heap_realloc(ptr, size);
            };
            bindings.allocator.free = [](uint64_t ptr) { guest_heap_free(ptr); };
            bindings.allocator.owns = [](uint64_t ptr) -> bool { return guest_heap_owns(ptr); };
            bindings.kbase_ops = &kCompilerKbaseOps;
            bindings.invoke_guest_va = [](AOTCPUState* cpu, uint64_t target_va) -> bool {
                aot_indirect_dispatch(cpu, target_va);
                return true;
            };
            ::mali_bionic::bindRuntimeCallbacks(bindings);
        }

        MaliPltFn unhandled_aot_defaults[kAotSlots] = {};
        install_unhandled_aot_defaults(std::make_index_sequence<kAotSlots>{}, unhandled_aot_defaults);
        install_unhandled_libcpp_defaults(std::make_index_sequence<kLibcppSlots>{}, g_libcpp_plt_table);

        std::unordered_map<std::string, MaliPltFn> reg;

        // Auto-generated C/POSIX/libm + redirect/noop/alias thunks
        mali_register_autogen_plt_thunks(reg);

        // Unified Bionic libc, POSIX, pthread, semaphore, errno, logcat & C++ stubs
        // owned by bionic_libc_plt_dispatch.cpp + bionic_pthread_futex.cpp.
        static constexpr const char* kUnifiedRuntimeSyms[] = {
            "malloc", "free", "calloc", "realloc", "posix_memalign",
            "strcpy", "__strcpy_chk", "strncpy", "__strncpy_chk", "__strncpy_chk2",
            "memchr", "__memchr_chk", "memcmp", "wmemchr",
            "strchr", "__strchr_chk", "strncat", "__strncat_chk",
            "strcmp", "strncmp", "strnlen", "strstr", "strtod", "strtof", "strtok_r",
            "strtol", "strtoll", "strtoul", "strtoull",
            "snprintf", "__snprintf_chk", "vsnprintf", "__vsnprintf_chk",
            "sprintf", "fprintf", "printf", "vfprintf", "sscanf",
            "write", "__write_chk", "openat", "ppoll", "__ppoll_chk", "fcntl",
            "fopen", "fclose", "fflush", "lseek", "lseek64",
            "opendir", "readdir", "closedir", "readlink", "eventfd",
            "getenv", "getpid", "setpriority", "usleep",
            "newlocale", "uselocale", "freelocale", "mbtowc",
            "localtime", "localtime_r", "strftime",
            "getpwuid", "getpwnam", "prctl", "syscall",
            "pthread_setname_np", "pthread_setschedparam", "DmabufHeapAlloc2",
            "div", "sincosf", "__gnu_strerror_r", "qsort", "__errno",
            "pthread_mutex_init", "pthread_mutex_destroy", "pthread_mutex_lock",
            "pthread_mutex_trylock", "pthread_mutex_unlock",
            "pthread_mutexattr_init", "pthread_mutexattr_destroy", "pthread_mutexattr_settype",
            "pthread_cond_init", "pthread_cond_destroy", "pthread_cond_wait",
            "pthread_cond_timedwait", "pthread_cond_signal", "pthread_cond_broadcast",
            "pthread_rwlock_init", "pthread_rwlock_destroy", "pthread_rwlock_rdlock",
            "pthread_rwlock_wrlock", "pthread_rwlock_unlock",
            "pthread_create", "pthread_join", "pthread_detach", "pthread_once", "pthread_key_create",
            "sem_init", "sem_destroy", "sem_wait", "sem_trywait", "sem_timedwait", "sem_post", "sem_getvalue",
            "__system_property_read_callback", "__android_log_print", "__android_log_write",
            "_ZNSt3__113__hash_memoryEPKvm",
            "_ZN7android8hardware11hidl_stringC1EPKc",
            "_ZN7android8hardware11hidl_stringC1Ev",
            "_ZN7android8hardware11hidl_stringC1ERKS1_",
            "_ZN7android8hardware11hidl_stringaSERKS1_",
            "_ZN7android8hardware11hidl_stringC1ERKNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEE",
            "_ZNK7android8hardware11hidl_stringcvNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEEEv",
        };
        for (const char* sym : kUnifiedRuntimeSyms) {
            if (auto fn = ::mali_bionic::lookupUnifiedLibcStub(sym)) {
                reg[sym] = fn;
            }
        }
        reg["_ZN7android8hardware11hidl_stringD1Ev"] = &thunk_noop0;

        // Lifted libc++_shared.so exported functions & data (St6__ndk1 + St3__1)
        for (const auto& e : kLibcppFuncExports) {
            ::mali_bionic::registerLibcppSymbolWithNdkAlias(e.sym, e.rva, e.fn, &reg, g_libcpp_func_rvas);
        }
        for (const auto& e : kLibcppDataExports) {
            ::mali_bionic::registerLibcppSymbolWithNdkAlias(e.sym, e.rva, nullptr, nullptr, g_libcpp_data_rvas);
        }

        // Compiler/domain-specific overrides
        for (const auto& e : kCustomThunks) {
            reg[e.name] = e.fn;
        }

        ::mali_bionic::GuestImageBootstrap::populatePltSlotTable(
            kAotPltNames, static_cast<int>(kAotPltCount), reg,
            g_aot_plt_table, unhandled_aot_defaults, &g_aot_plt_index_by_name);
        for (size_t i = 0; i < kLibcppPltCount; ++i) {
            auto it = reg.find(kLibcppPltNames[i]);
            if (it != reg.end()) {
                g_libcpp_plt_table[i] = it->second;
            }
        }
        if (::mali_bionic::RuntimeConfig::fromEnvironment().plt_profile) {
            for (size_t i = 0; i < kAotSlots; ++i) g_aot_plt_real[i] = g_aot_plt_table[i];
            for (size_t i = 0; i < kLibcppSlots; ++i) g_libcpp_plt_real[i] = g_libcpp_plt_table[i];
            install_aot_plt_profilers(std::make_index_sequence<kAotSlots>{}, g_aot_plt_table);
            install_libcpp_plt_profilers(std::make_index_sequence<kLibcppSlots>{}, g_libcpp_plt_table);
            std::atexit(mali_dump_plt_profile);
        }
    });
}

} // extern "C"

static constexpr uint64_t SYNTH_GLOB_VA_BASE = 0x600010000ULL;

static void thunk_glob_unified_libc(const char* sym, AOTCPUState* cpu) {
    if (auto fn = ::mali_bionic::lookupUnifiedLibcStub(sym)) {
        fn(cpu);
    }
}
static void thunk_glob_free_unified(AOTCPUState* cpu) { thunk_glob_unified_libc("free", cpu); }
static void thunk_glob_malloc_unified(AOTCPUState* cpu) { thunk_glob_unified_libc("malloc", cpu); }
static void thunk_glob_calloc_unified(AOTCPUState* cpu) { thunk_glob_unified_libc("calloc", cpu); }
static void thunk_glob_realloc_unified(AOTCPUState* cpu) { thunk_glob_unified_libc("realloc", cpu); }

template <double (*Fn)(double)>
static void thunk_libm_d1(AOTCPUState* cpu) {
    double a0 = 0.0; std::memcpy(&a0, &cpu->v[0], 8);
    double r = Fn(a0); std::memcpy(&cpu->v[0], &r, 8);
}
template <double (*Fn)(double, double)>
static void thunk_libm_d2(AOTCPUState* cpu) {
    double a0 = 0.0, a1 = 0.0;
    std::memcpy(&a0, &cpu->v[0], 8); std::memcpy(&a1, &cpu->v[1], 8);
    double r = Fn(a0, a1); std::memcpy(&cpu->v[0], &r, 8);
}

struct SynthGlobEntry { const char* name; MaliPltFn fn; };
static const SynthGlobEntry kSynthGlobEntries[] = {
    {"free", &thunk_glob_free_unified},
    {"malloc", &thunk_glob_malloc_unified},
    {"calloc", &thunk_glob_calloc_unified},
    {"realloc", &thunk_glob_realloc_unified},
    {"acos", &thunk_libm_d1<std::acos>},
    {"asin", &thunk_libm_d1<std::asin>},
    {"atan", &thunk_libm_d1<std::atan>},
    {"atan2", &thunk_libm_d2<std::atan2>},
    {"cosh", &thunk_libm_d1<std::cosh>},
    {"exp", &thunk_libm_d1<std::exp>},
    {"log", &thunk_libm_d1<std::log>},
    {"log10", &thunk_libm_d1<std::log10>},
    {"sinh", &thunk_libm_d1<std::sinh>},
    {"sqrt", &thunk_libm_d1<std::sqrt>},
    {"tan", &thunk_libm_d1<std::tan>},
    {"tanh", &thunk_libm_d1<std::tanh>},
};

extern "C" {

uint64_t mali_resolve_glob_dat_symbol(const char* sym_name, int64_t addend) {
    if (!sym_name || !sym_name[0]) return 0;
    if (std::strcmp(sym_name, "stderr") == 0) return reinterpret_cast<uint64_t>(&stderr);
    if (std::strcmp(sym_name, "stdout") == 0) return reinterpret_cast<uint64_t>(&stdout);
    if (std::strcmp(sym_name, "stdin") == 0) return reinterpret_cast<uint64_t>(&stdin);
    if (std::strcmp(sym_name, "_ZN4aidl7android8hardware8graphics9allocator10IAllocator10descriptorE") == 0) {
        static const char* s_aidl_desc = "android.hardware.graphics.allocator.IAllocator";
        return reinterpret_cast<uint64_t>(&s_aidl_desc);
    }

    auto dit = g_libcpp_data_rvas.find(sym_name);
    if (dit != g_libcpp_data_rvas.end()) {
        return LIBCPP_IMAGE_BASE + dit->second + static_cast<uint64_t>(addend);
    }
    auto fit = g_libcpp_func_rvas.find(sym_name);
    if (fit != g_libcpp_func_rvas.end()) {
        return LIBCPP_IMAGE_BASE + fit->second;
    }
    auto pit = g_aot_plt_index_by_name.find(sym_name);
    if (pit != g_aot_plt_index_by_name.end()) {
        return SYNTH_PLT_VA_BASE + pit->second * 4ULL;
    }
    for (size_t i = 0; i < sizeof(kSynthGlobEntries) / sizeof(kSynthGlobEntries[0]); ++i) {
        if (std::strcmp(sym_name, kSynthGlobEntries[i].name) == 0) {
            return SYNTH_GLOB_VA_BASE + static_cast<uint64_t>(i) * 4ULL;
        }
    }
    return 0;
}

bool mali_dispatch_synth_plt_va(AOTCPUState* cpu, uint64_t target_va) {
    if (target_va >= SYNTH_PLT_VA_BASE &&
        target_va < SYNTH_PLT_VA_BASE + static_cast<uint64_t>(kAotPltCount) * 4ULL &&
        ((target_va - SYNTH_PLT_VA_BASE) & 3ULL) == 0) {
        uint64_t idx = (target_va - SYNTH_PLT_VA_BASE) / 4ULL;
        g_aot_plt_table[idx](cpu);
        return true;
    }
    constexpr size_t kGlobCount = sizeof(kSynthGlobEntries) / sizeof(kSynthGlobEntries[0]);
    if (target_va >= SYNTH_GLOB_VA_BASE &&
        target_va < SYNTH_GLOB_VA_BASE + static_cast<uint64_t>(kGlobCount) * 4ULL &&
        ((target_va - SYNTH_GLOB_VA_BASE) & 3ULL) == 0) {
        uint64_t idx = (target_va - SYNTH_GLOB_VA_BASE) / 4ULL;
        kSynthGlobEntries[idx].fn(cpu);
        return true;
    }
    return false;
}

} // extern "C"
