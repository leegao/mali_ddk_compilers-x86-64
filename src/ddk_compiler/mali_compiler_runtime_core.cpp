#include "runtime_config.hpp"
#include "compiler_runtime_state.hpp"
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "mali_aot_runtime.hpp"
#include "mali_legacy_icd_handles.hpp"
#include "mali_kbase_uapi.h"
#include "../mali_kbase_abi/mali_kbase_emu.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>
#include "mali_bionic_runtime_abi.h"
#include "mali_kbase_backend_abi.h"
#include "bionic_stat_abi.hpp"
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

uint32_t g_icd_csf_jobs_executed = 0;
int g_icd_kbase_ioctl_calls = 0;
HostVkAllocatorTable g_host_vk_allocators;
thread_local volatile sig_atomic_t g_mali_ia_sigsegv_guard = 0;

bool mali_icd_log_enabled() {
    static int cached = -1;
    if (cached < 0) {
        const char* env = mali_bionic::RuntimeConfig::cached().icd_log ? "1" : nullptr;
        cached = (env && env[0] && env[0] != '0') ? 1 : 0;
    }
    return cached != 0;
}

void mali_icd_log(const char* fmt, ...) {
    if (!mali_icd_log_enabled()) return;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
}

__attribute__((constructor))
void mali_aot_icd_onload() {
    mali_icd_log("[MALI_ICD] libr54p3_vulkan_icd.so loaded into process (PID=%d)!\n", getpid());
}

extern "C" uint64_t bionic_aapcs64_vsnprintf_bridge(uint64_t dst_addr, uint64_t maxlen,
                                                    uint64_t fmt_addr, uint64_t va_addr) {
    char* dst = reinterpret_cast<char*>(dst_addr);
    const char* fmt = reinterpret_cast<const char*>(fmt_addr);
    const void* va = reinterpret_cast<const void*>(va_addr);
    return static_cast<uint64_t>(
        mali_bionic_format_aapcs64_vsnprintf(dst, static_cast<size_t>(maxlen), fmt, va));
}

extern "C" void __mali_stack_chk_fail_diag(AOTCPUState* cpu) {
    std::fprintf(stderr, "[MALI_ICD_ERROR] Bionic __stack_chk_fail! SP=0x%016lx LR=0x%016lx\n",
                 cpu->sp, cpu->x[30]);
    std::abort();
}

uint64_t icdAllocKbaseBo(MaliIcdDevice* dev, uint64_t pages, uint64_t flags) {
    int32_t fd = (dev && dev->mali_fd >= 0) ? dev->mali_fd : 100;
    if (aot_kbase_version_check_csf && aot_kbase_mem_alloc && dev && !dev->kctx_mem.empty()) {
        auto& tctx = maliGetThreadGuestContext();
        GuestStackFrameGuard frame(tctx);
        auto& cpu = tctx.cpu;
        uint64_t* sp_args = reinterpret_cast<uint64_t*>(cpu.sp);
        sp_args[0] = 0;
        sp_args[1] = 0;
        cpu.x[0] = reinterpret_cast<uint64_t>(dev->kctx_mem.data());
        cpu.x[1] = pages;
        cpu.x[2] = pages;
        cpu.x[3] = 0;
        cpu.x[4] = flags;
        cpu.x[5] = 0; /* fixed_address = 0 for r54p3 kbase_mem_alloc (0x01c69c00) */
        cpu.x[6] = 0;
        cpu.x[7] = 0;
        aot_kbase_mem_alloc(&cpu);
        if (cpu.x[0] > 0x1000ULL && cpu.x[0] != ~0ULL) {
            uint64_t va = cpu.x[0] & ~0xFFFULL;
            if ((flags & BASE_MEM_SAME_VA) != 0 && (flags & BASE_MEM_PROT_GPU_EX) == 0 && va < 0x10000000ULL) {
                return bionic_mali_mmap_stub(0, pages * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, static_cast<uint64_t>(fd), va);
            }
            return va;
        }
    }
    uint64_t req[8]{};
    req[0] = pages;
    req[1] = pages;
    req[3] = flags;
    bionic_mali_kbase_ioctl_stub(static_cast<uint64_t>(fd), 0xc040803bU, reinterpret_cast<uint64_t>(req));
    uint64_t cookie_or_va = req[1];
    if ((flags & BASE_MEM_SAME_VA) != 0 && (flags & BASE_MEM_PROT_GPU_EX) == 0) {
        return bionic_mali_mmap_stub(0, pages * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, static_cast<uint64_t>(fd), cookie_or_va);
    }
    return cookie_or_va;
}

const VkAllocationCallbacks* icdGetSidecarAllocator(const VkAllocationCallbacks* upstream) {
    static std::mutex s_alloc_mtx;
    static std::vector<std::unique_ptr<VkAllocationCallbacks>> s_upstream_copies;
    static std::vector<std::unique_ptr<VkAllocationCallbacks>> s_wrapper_allocs;
    static VkAllocationCallbacks s_default_alloc = []() {
        VkAllocationCallbacks cb{};
        cb.pUserData = nullptr;
        cb.pfnAllocation = icdSidecarVkAlloc;
        cb.pfnReallocation = icdSidecarVkRealloc;
        cb.pfnFree = icdSidecarVkFree;
        return cb;
    }();
    g_host_vk_allocators.registerCallbacks(&s_default_alloc);
    if (!upstream || !upstream->pfnAllocation) {
        return &s_default_alloc;
    }
    std::lock_guard<std::mutex> lk(s_alloc_mtx);
    for (size_t i = 0; i < s_upstream_copies.size(); ++i) {
        const auto& u = *s_upstream_copies[i];
        if (u.pUserData == upstream->pUserData &&
            u.pfnAllocation == upstream->pfnAllocation &&
            u.pfnReallocation == upstream->pfnReallocation &&
            u.pfnFree == upstream->pfnFree) {
            return s_wrapper_allocs[i].get();
        }
    }
    auto ucopy = std::make_unique<VkAllocationCallbacks>(*upstream);
    auto wrap = std::make_unique<VkAllocationCallbacks>(s_default_alloc);
    wrap->pUserData = ucopy.get();
    if (upstream->pfnInternalAllocation) wrap->pfnInternalAllocation = upstream->pfnInternalAllocation;
    if (upstream->pfnInternalFree) wrap->pfnInternalFree = upstream->pfnInternalFree;
    const VkAllocationCallbacks* ret = wrap.get();
    s_upstream_copies.push_back(std::move(ucopy));
    s_wrapper_allocs.push_back(std::move(wrap));
    return ret;
}

// Unified /dev/mali0 and DMA-BUF syscall shims routed through MaliKbaseBackendOps
// (falling back to the weak mali_kbase_emu_*_direct symbols for standalone compiler oracles).
namespace {

int compilerDefaultOpen(const char* path, int flags, unsigned int /*mode*/) {
    return mali_kbase_emu_open_direct(path, flags);
}
int compilerDefaultClose(int fd) { return mali_kbase_emu_close_direct(fd); }
int compilerDefaultIoctl(int fd, unsigned long req, void* arg) {
    return mali_kbase_emu_ioctl_direct(fd, req, arg);
}
void* compilerDefaultMmap(void* addr, size_t len, int prot, int flags, int fd, int64_t off) {
    return mali_kbase_emu_mmap_direct(addr, len, prot, flags, fd, static_cast<off_t>(off));
}
int compilerDefaultMunmap(void* addr, size_t len) { return mali_kbase_emu_munmap_direct(addr, len); }
int compilerDefaultPoll(void* fds, unsigned long nfds, int timeout_ms) {
    return mali_kbase_emu_poll_direct(fds, nfds, timeout_ms);
}
int64_t compilerDefaultRead(int fd, void* buf, size_t count) {
    return mali_kbase_emu_read_direct(fd, buf, count);
}
uint64_t compilerDefaultDmabufCreate(void) { return 0xD1A80F01ULL; }
int compilerDefaultDmabufAlloc(uint64_t /*allocator*/, const char* /*heap*/, size_t len,
                               unsigned int /*fd_flags*/, uint64_t /*heap_flags*/) {
    size_t sz = len ? len : 4096U;
    int fd = memfd_create("mali_dmabuf_heap", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, static_cast<off_t>(sz)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int compilerDefaultSyncWait(int /*fd*/, int /*timeout_ms*/) { return 0; }
int compilerDefaultSyncMerge(const char* /*name*/, int fd1, int /*fd2*/) { return fd1; }
void compilerDefaultGetStats(MaliKbaseBackendStats* out_stats) {
    if (out_stats) std::memset(out_stats, 0, sizeof(*out_stats));
}
void compilerDefaultResetStats(void) {}
int compilerDefaultIsMaliFd(int fd) { return (fd >= 1000 && fd < 2000) ? 1 : 0; }
int compilerDefaultFstat(int fd, void* st) {
    return mali_kbase_emu_fstat_direct(fd, static_cast<struct stat*>(st));
}
int compilerDefaultStat(const char* path, void* st) {
    return mali_kbase_emu_stat_direct(path, static_cast<struct stat*>(st));
}
int compilerDefaultAccess(const char* path, int mode) {
    return mali_kbase_emu_access_direct(path, mode);
}

const MaliKbaseBackendOps kCompilerDefaultKbaseOps = {
    MALI_KBASE_BACKEND_ABI_VERSION,
    "compiler-kbase-default",
    compilerDefaultOpen,
    compilerDefaultClose,
    compilerDefaultIoctl,
    compilerDefaultMmap,
    compilerDefaultMunmap,
    compilerDefaultPoll,
    compilerDefaultRead,
    compilerDefaultDmabufCreate,
    compilerDefaultDmabufAlloc,
    compilerDefaultSyncWait,
    compilerDefaultSyncMerge,
    compilerDefaultGetStats,
    compilerDefaultResetStats,
    compilerDefaultIsMaliFd,
    compilerDefaultFstat,
    compilerDefaultStat,
    compilerDefaultAccess,
};

const MaliKbaseBackendOps* activeCompilerKbaseOps() {
    if (const MaliKbaseBackendOps* registered = mali_bionic_get_kbase_backend_ops()) {
        return registered;
    }
    return &kCompilerDefaultKbaseOps;
}

} // namespace

extern "C" const MaliKbaseBackendOps* mali_compiler_active_kbase_ops(void) {
    return activeCompilerKbaseOps();
}

extern "C" uint64_t bionic_mali_open_stub(uint64_t path_addr, uint64_t flags) {
    const MaliKbaseBackendOps* ops = activeCompilerKbaseOps();
    int fd = ops->open_mali
        ? ops->open_mali(reinterpret_cast<const char*>(path_addr), static_cast<int>(flags), 0)
        : -1;
    return (fd >= 0) ? static_cast<uint64_t>(fd) : static_cast<uint64_t>(-1LL);
}

extern "C" uint64_t bionic_mali_close_stub(uint64_t fd) {
    const MaliKbaseBackendOps* ops = activeCompilerKbaseOps();
    int rc = ops->close_mali ? ops->close_mali(static_cast<int>(fd)) : -1;
    return static_cast<uint64_t>(static_cast<int64_t>(rc));
}

extern "C" uint64_t bionic_mali_kbase_ioctl_stub(uint64_t fd, uint64_t cmd, uint64_t arg_addr) {
    g_icd_kbase_ioctl_calls++;
    const MaliKbaseBackendOps* ops = activeCompilerKbaseOps();
    int rc = ops->ioctl_mali
        ? ops->ioctl_mali(static_cast<int>(fd), static_cast<unsigned long>(cmd), reinterpret_cast<void*>(arg_addr))
        : -1;
    return (rc == 0) ? 0ULL : static_cast<uint64_t>(static_cast<int64_t>(rc));
}

extern "C" uint64_t bionic_mali_mmap_stub(uint64_t addr, uint64_t length, uint64_t prot,
                                          uint64_t flags, uint64_t fd, uint64_t offset) {
    const MaliKbaseBackendOps* ops = activeCompilerKbaseOps();
    void* p = ops->mmap_mali
        ? ops->mmap_mali(reinterpret_cast<void*>(addr), static_cast<size_t>(length),
                         static_cast<int>(prot), static_cast<int>(flags),
                         static_cast<int>(fd), static_cast<int64_t>(offset))
        : MAP_FAILED;
    return reinterpret_cast<uint64_t>(p);
}

extern "C" uint64_t bionic_mali_munmap_stub(uint64_t addr, uint64_t length) {
    const MaliKbaseBackendOps* ops = activeCompilerKbaseOps();
    int rc = ops->munmap_mali
        ? ops->munmap_mali(reinterpret_cast<void*>(addr), static_cast<size_t>(length))
        : -1;
    return static_cast<uint64_t>(static_cast<int64_t>(rc));
}

extern "C" uint64_t bionic_mali_read_stub(uint64_t fd, uint64_t buf_addr, uint64_t count) {
    const MaliKbaseBackendOps* ops = activeCompilerKbaseOps();
    int64_t rc = ops->read_mali
        ? ops->read_mali(static_cast<int>(fd), reinterpret_cast<void*>(buf_addr), static_cast<size_t>(count))
        : -1;
    return static_cast<uint64_t>(rc);
}

extern "C" uint64_t bionic_mali_poll_stub(uint64_t fds_addr, uint64_t nfds, uint64_t timeout) {
    const MaliKbaseBackendOps* ops = activeCompilerKbaseOps();
    int rc = ops->poll_mali
        ? ops->poll_mali(reinterpret_cast<void*>(fds_addr), static_cast<unsigned long>(nfds), static_cast<int>(timeout))
        : -1;
    return static_cast<uint64_t>(static_cast<int64_t>(rc));
}

extern "C" uint64_t bionic_mali_fstat_stub(uint64_t fd, uint64_t buf_addr) {
    const MaliKbaseBackendOps* ops = activeCompilerKbaseOps();
    if (ops->fstat_mali) {
        int rc = ops->fstat_mali(static_cast<int>(fd), reinterpret_cast<void*>(buf_addr));
        return (rc == 0) ? 0ULL : static_cast<uint64_t>(-1LL);
    }
    struct stat st{};
    int rc = ops->fstat_mali ? ops->fstat_mali(static_cast<int>(fd), &st) : -1;
    if (rc == 0 && buf_addr) {
        mali_bionic::writeAarch64BionicStat(reinterpret_cast<void*>(buf_addr), st);
    }
    return (rc == 0) ? 0ULL : static_cast<uint64_t>(-1LL);
}

extern "C" uint64_t bionic_mali_stat_stub(uint64_t path_addr, uint64_t buf_addr) {
    const MaliKbaseBackendOps* ops = activeCompilerKbaseOps();
    if (ops->stat_mali) {
        int rc = ops->stat_mali(reinterpret_cast<const char*>(path_addr), reinterpret_cast<void*>(buf_addr));
        return (rc == 0) ? 0ULL : static_cast<uint64_t>(-1LL);
    }
    struct stat st{};
    int rc = ops->stat_mali ? ops->stat_mali(reinterpret_cast<const char*>(path_addr), &st) : -1;
    if (rc == 0 && buf_addr) {
        mali_bionic::writeAarch64BionicStat(reinterpret_cast<void*>(buf_addr), st);
    }
    return (rc == 0) ? 0ULL : static_cast<uint64_t>(-1LL);
}

extern "C" uint64_t bionic_mali_access_stub(uint64_t path_addr, uint64_t mode) {
    const MaliKbaseBackendOps* ops = activeCompilerKbaseOps();
    int rc = ops->access_mali
        ? ops->access_mali(reinterpret_cast<const char*>(path_addr), static_cast<int>(mode))
        : -1;
    return (rc == 0) ? 0ULL : static_cast<uint64_t>(-1LL);
}

extern "C" uint64_t bionic_mali_create_dmabuf_heap_allocator_stub(void) {
    const MaliKbaseBackendOps* ops = activeCompilerKbaseOps();
    return ops->dmabuf_create_allocator ? ops->dmabuf_create_allocator() : 0xD1A80F01ULL;
}

extern "C" uint64_t bionic_mali_dmabuf_heap_alloc2_stub(uint64_t alloc, uint64_t heap_name, uint64_t len,
                                                        uint64_t heap_flags, uint64_t fd_flags) {
    const MaliKbaseBackendOps* ops = activeCompilerKbaseOps();
    int fd = ops->dmabuf_alloc
        ? ops->dmabuf_alloc(alloc, reinterpret_cast<const char*>(heap_name), static_cast<size_t>(len),
                            static_cast<unsigned int>(fd_flags), heap_flags)
        : compilerDefaultDmabufAlloc(alloc, reinterpret_cast<const char*>(heap_name), static_cast<size_t>(len),
                                     static_cast<unsigned int>(fd_flags), heap_flags);
    return (fd >= 0) ? static_cast<uint64_t>(fd) : static_cast<uint64_t>(-1LL);
}
