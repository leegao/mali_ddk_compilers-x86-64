#include "mali_vulkan_aapcs64_trampolines.h"
#include "mali_vulkan_icd_surface.h"
#include "mali_aapcs64_auto_thunks.hpp"
#include "runtime_config.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace {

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

    static const bool kTraceCalls = mali_bionic::RuntimeConfig::cached().vk_trace_calls;
    g_slots[slot].invocations.fetch_add(1, std::memory_order_relaxed);
    const std::string &vk_name = g_slots[slot].name;
    if (vk_name == "vkCreateInstance") {
        mali_vulkan_icd_register_host_alloc_callbacks(reinterpret_cast<const void *>(a1));
    } else if (vk_name == "vkDestroyInstance" || vk_name == "vkDestroyDevice") {
        mali_vulkan_icd_register_host_alloc_callbacks(reinterpret_cast<const void *>(a1));
    } else if (vk_name == "vkCreateDevice" || vk_name == "vkAllocateMemory") {
        mali_vulkan_icd_register_host_alloc_callbacks(reinterpret_cast<const void *>(a2));
    } else if (vk_name.rfind("vkCreate", 0) == 0 && vk_name.find("Pipelines") != std::string::npos) {
        mali_vulkan_icd_register_host_alloc_callbacks(reinterpret_cast<const void *>(a4));
    } else if (vk_name.rfind("vkCreate", 0) == 0 || vk_name == "vkFreeMemory" ||
               vk_name.rfind("vkDestroy", 0) == 0) {
        mali_vulkan_icd_register_host_alloc_callbacks(reinterpret_cast<const void *>(a2));
    }
    const int64_t ret = mali_bionic::GuestThreadContext::current().invokeAapcs64Raw12(
        fn, a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11);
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

namespace {
enum class HostAllocCbKind : uint8_t {
    Alloc = 1,
    Realloc = 2,
    Free = 3,
    InternalAlloc = 4,
    InternalFree = 5,
};
struct HostVkAllocationCallbacks {
    void *pUserData;
    void *pfnAllocation;
    void *pfnReallocation;
    void *pfnFree;
    void *pfnInternalAllocation;
    void *pfnInternalFree;
};
std::mutex g_host_cb_mu;
std::unordered_map<uint64_t, HostAllocCbKind> g_host_cb_map;
} // namespace

extern "C" void mali_vulkan_icd_register_host_alloc_callbacks(const void *pAllocator) {
    if (!pAllocator) return;
    const auto *cb = reinterpret_cast<const HostVkAllocationCallbacks *>(pAllocator);
    std::lock_guard<std::mutex> lock(g_host_cb_mu);
    if (cb->pfnAllocation) g_host_cb_map[reinterpret_cast<uint64_t>(cb->pfnAllocation)] = HostAllocCbKind::Alloc;
    if (cb->pfnReallocation) g_host_cb_map[reinterpret_cast<uint64_t>(cb->pfnReallocation)] = HostAllocCbKind::Realloc;
    if (cb->pfnFree) g_host_cb_map[reinterpret_cast<uint64_t>(cb->pfnFree)] = HostAllocCbKind::Free;
    if (cb->pfnInternalAllocation) {
        g_host_cb_map[reinterpret_cast<uint64_t>(cb->pfnInternalAllocation)] = HostAllocCbKind::InternalAlloc;
    }
    if (cb->pfnInternalFree) {
        g_host_cb_map[reinterpret_cast<uint64_t>(cb->pfnInternalFree)] = HostAllocCbKind::InternalFree;
    }
}

extern "C" int mali_vulkan_icd_try_dispatch_host_callback(AOTCPUState *cpu, uint64_t target_va) {
    if (!cpu || target_va == 0) return 0;
    HostAllocCbKind kind{};
    {
        std::lock_guard<std::mutex> lock(g_host_cb_mu);
        auto it = g_host_cb_map.find(target_va);
        if (it == g_host_cb_map.end()) return 0;
        kind = it->second;
    }
    switch (kind) {
    case HostAllocCbKind::Alloc: {
        using Fn = void *(*)(void *, size_t, size_t, int);
        auto fn = reinterpret_cast<Fn>(target_va);
        void *ret = fn(reinterpret_cast<void *>(cpu->x[0]),
                       static_cast<size_t>(cpu->x[1]),
                       static_cast<size_t>(cpu->x[2]),
                       static_cast<int>(cpu->x[3]));
        cpu->x[0] = reinterpret_cast<uint64_t>(ret);
        return 1;
    }
    case HostAllocCbKind::Realloc: {
        using Fn = void *(*)(void *, void *, size_t, size_t, int);
        auto fn = reinterpret_cast<Fn>(target_va);
        void *ret = fn(reinterpret_cast<void *>(cpu->x[0]),
                       reinterpret_cast<void *>(cpu->x[1]),
                       static_cast<size_t>(cpu->x[2]),
                       static_cast<size_t>(cpu->x[3]),
                       static_cast<int>(cpu->x[4]));
        cpu->x[0] = reinterpret_cast<uint64_t>(ret);
        return 1;
    }
    case HostAllocCbKind::Free: {
        using Fn = void (*)(void *, void *);
        auto fn = reinterpret_cast<Fn>(target_va);
        fn(reinterpret_cast<void *>(cpu->x[0]), reinterpret_cast<void *>(cpu->x[1]));
        return 1;
    }
    case HostAllocCbKind::InternalAlloc:
    case HostAllocCbKind::InternalFree: {
        using Fn = void (*)(void *, size_t, int, int);
        auto fn = reinterpret_cast<Fn>(target_va);
        fn(reinterpret_cast<void *>(cpu->x[0]),
           static_cast<size_t>(cpu->x[1]),
           static_cast<int>(cpu->x[2]),
           static_cast<int>(cpu->x[3]));
        return 1;
    }
    }
    return 0;
}
