#include "mali_vulkan_aapcs64_trampolines.h"
#include "mali_vulkan_icd_surface.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <unordered_map>
#include <utility>

namespace {

constexpr size_t kGuestStackSize = 1024U * 1024U; // 1 MiB per host thread
constexpr size_t kGuestTlsSize = 65536U;
constexpr uint64_t kSentinelLr = 0xdeadbeefcafebabeULL;
constexpr uint64_t kTlsCanaryMagic = 0x544c5343414e4152ULL;

struct ThreadGuestContext {
    uint8_t *stack_base = nullptr;
    uint8_t *tls_base = nullptr;
    bool initialized = false;

    void ensureInitialized() {
        if (initialized) return;
        stack_base = static_cast<uint8_t *>(
            mmap(nullptr, kGuestStackSize, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        tls_base = static_cast<uint8_t *>(
            mmap(nullptr, kGuestTlsSize, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (tls_base && tls_base != MAP_FAILED) {
            std::memset(tls_base, 0, kGuestTlsSize);
            // Bionic LP64 stack protector canary lives at TPIDR_EL0 + 0x28.
            uint64_t canary = kTlsCanaryMagic;
            std::memcpy(tls_base + 0x28, &canary, sizeof(canary));
        }
        initialized = true;
    }

    ~ThreadGuestContext() {
        if (stack_base && stack_base != MAP_FAILED) {
            munmap(stack_base, kGuestStackSize);
        }
        if (tls_base && tls_base != MAP_FAILED) {
            munmap(tls_base, kGuestTlsSize);
        }
    }
};

thread_local ThreadGuestContext t_guest_ctx;

struct TrampolineSlot {
    std::atomic<MaliVulkanLiftedGuestFn> guest_fn{nullptr};
    std::atomic<uint64_t> invocations{0};
    std::string name;
};

TrampolineSlot g_slots[MALI_VULKAN_MAX_GUEST_TRAMPOLINES];
std::mutex g_registry_mu;
std::unordered_map<std::string, uint32_t> g_name_to_slot;
uint32_t g_next_slot = 0;

int64_t invokeSlot(size_t slot,
                   uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                   uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
                   uint64_t a8, uint64_t a9, uint64_t a10, uint64_t a11) {
    MaliVulkanLiftedGuestFn fn = g_slots[slot].guest_fn.load(std::memory_order_acquire);
    if (!fn) return 0;

    t_guest_ctx.ensureInitialized();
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
    if (t_guest_ctx.stack_base && t_guest_ctx.stack_base != MAP_FAILED) {
        // Reserve 32 bytes (16-byte aligned) at SP for AAPCS64 stack arguments a8..a11
        // (needed by 9-10 arg Vulkan 1.3 commands such as vkCmdPipelineBarrier / vkCmdBlitImage).
        uint8_t *sp_ptr = t_guest_ctx.stack_base + kGuestStackSize - 96U;
        auto *stack_args = reinterpret_cast<uint64_t *>(sp_ptr);
        stack_args[0] = a8;
        stack_args[1] = a9;
        stack_args[2] = a10;
        stack_args[3] = a11;
        cpu.sp = reinterpret_cast<uint64_t>(sp_ptr);
    }
    if (t_guest_ctx.tls_base && t_guest_ctx.tls_base != MAP_FAILED) {
        cpu.tpidr_el0 = reinterpret_cast<uint64_t>(t_guest_ctx.tls_base);
    }

    static const bool kTraceCalls = []() {
        const char *e = std::getenv("MALI_VK_TRACE_CALLS");
        return e && e[0] == '1';
    }();
    g_slots[slot].invocations.fetch_add(1, std::memory_order_relaxed);
    fn(&cpu);
    int64_t ret = static_cast<int64_t>(cpu.x[0]);
    if (kTraceCalls) {
        std::fprintf(stderr, "[vk_trampoline] %s(0x%llx, 0x%llx, 0x%llx, 0x%llx) -> %lld\n",
                     g_slots[slot].name.c_str(),
                     (unsigned long long)a0, (unsigned long long)a1,
                     (unsigned long long)a2, (unsigned long long)a3,
                     (long long)ret);
    }
    return ret;
}

template <size_t Slot>
int64_t aapcs64TrampolineEntry(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                               uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
                               uint64_t a8, uint64_t a9, uint64_t a10, uint64_t a11) {
    return invokeSlot(Slot, a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11);
}

using RawTrampolineFn = int64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t, uint64_t, uint64_t, uint64_t);

template <size_t... Is>
constexpr auto makeTrampolineTable(std::index_sequence<Is...>) {
    struct Table {
        RawTrampolineFn entries[sizeof...(Is)];
    };
    return Table{{&aapcs64TrampolineEntry<Is>...}};
}

constexpr auto kTrampolineTable =
    makeTrampolineTable(std::make_index_sequence<MALI_VULKAN_MAX_GUEST_TRAMPOLINES>{});

} // namespace

extern "C" {

int mali_vulkan_icd_is_native_wsi_command(const char *pName) {
    if (!pName) return 0;
    static const char *const kNativeWsiNames[] = {
        "vkCreateHeadlessSurfaceEXT",
        "vkCreateXcbSurfaceKHR",
        "vkCreateXlibSurfaceKHR",
        "vkCreateWaylandSurfaceKHR",
        "vkCreateDisplayPlaneSurfaceKHR",
        "vkGetPhysicalDeviceXcbPresentationSupportKHR",
        "vkGetPhysicalDeviceXlibPresentationSupportKHR",
        "vkGetPhysicalDeviceWaylandPresentationSupportKHR",
        "vkGetPhysicalDeviceDisplayPropertiesKHR",
        "vkGetPhysicalDeviceDisplayPlanePropertiesKHR",
        "vkGetDisplayPlaneSupportedDisplaysKHR",
        "vkGetDisplayModePropertiesKHR",
        "vkGetDisplayPlaneCapabilitiesKHR",
        "vkDestroySurfaceKHR",
        "vkGetPhysicalDeviceSurfaceSupportKHR",
        "vkGetPhysicalDeviceSurfaceCapabilitiesKHR",
        "vkGetPhysicalDeviceSurfaceFormatsKHR",
        "vkGetPhysicalDeviceSurfacePresentModesKHR",
        "vkCreateSwapchainKHR",
        "vkDestroySwapchainKHR",
        "vkGetSwapchainImagesKHR",
        "vkAcquireNextImageKHR",
        "vkQueuePresentKHR",
    };
    for (const char *n : kNativeWsiNames) {
        if (std::strcmp(pName, n) == 0) return 1;
    }
    return 0;
}

int mali_vulkan_icd_register_guest_trampoline(const char *vk_name,
                                              MaliVulkanLiftedGuestFn fn) {
    if (!vk_name || vk_name[0] == '\0' || !fn) return -1;
    std::lock_guard<std::mutex> lock(g_registry_mu);
    auto it = g_name_to_slot.find(vk_name);
    uint32_t slot = 0;
    if (it != g_name_to_slot.end()) {
        slot = it->second;
    } else {
        if (g_next_slot >= MALI_VULKAN_MAX_GUEST_TRAMPOLINES) return -1;
        slot = g_next_slot++;
        g_name_to_slot.emplace(vk_name, slot);
    }
    g_slots[slot].name = vk_name;
    g_slots[slot].guest_fn.store(fn, std::memory_order_release);
    return 0;
}

void mali_vulkan_icd_clear_guest_trampolines(void) {
    std::lock_guard<std::mutex> lock(g_registry_mu);
    for (uint32_t i = 0; i < MALI_VULKAN_MAX_GUEST_TRAMPOLINES; ++i) {
        g_slots[i].guest_fn.store(nullptr, std::memory_order_release);
        g_slots[i].invocations.store(0, std::memory_order_relaxed);
    }
    g_name_to_slot.clear();
    g_next_slot = 0;
}

uint32_t mali_vulkan_icd_get_guest_trampoline_count(void) {
    std::lock_guard<std::mutex> lock(g_registry_mu);
    return g_next_slot;
}

uint64_t mali_vulkan_icd_get_guest_trampoline_invocations(const char *vk_name) {
    if (!vk_name) return 0;
    std::lock_guard<std::mutex> lock(g_registry_mu);
    auto it = g_name_to_slot.find(vk_name);
    if (it == g_name_to_slot.end()) return 0;
    return g_slots[it->second].invocations.load(std::memory_order_relaxed);
}

void *mali_vulkan_icd_resolve_guest_trampoline(void *handle, const char *pName) {
    (void)handle;
    if (!pName || mali_vulkan_icd_is_native_wsi_command(pName)) return nullptr;
    std::lock_guard<std::mutex> lock(g_registry_mu);
    auto it = g_name_to_slot.find(pName);
    if (it == g_name_to_slot.end()) return nullptr;
    if (!g_slots[it->second].guest_fn.load(std::memory_order_acquire)) return nullptr;
    return reinterpret_cast<void *>(kTrampolineTable.entries[it->second]);
}

void mali_vulkan_icd_bind_default_aapcs64_trampolines(void) {
    mali_vulkan_icd_bind_lifted_dispatch(&mali_vulkan_icd_resolve_guest_trampoline);
}

} // extern "C"
