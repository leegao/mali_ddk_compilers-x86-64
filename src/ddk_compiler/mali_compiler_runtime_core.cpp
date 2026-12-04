#include "runtime_config.hpp"
#include "mali_icd_internal.hpp"
#include "mali_bionic_runtime_abi.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

uint32_t g_icd_csf_jobs_executed = 0;
int g_icd_kbase_ioctl_calls = 0;
HostVkAllocatorTable g_host_vk_allocators;
volatile sig_atomic_t g_mali_ia_sigsegv_guard = 0;

bool mali_icd_log_enabled() {
    static int cached = -1;
    if (cached < 0) {
        const char* env = mali_bionic::RuntimeConfig::fromEnvironment().icd_log ? "1" : nullptr;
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
