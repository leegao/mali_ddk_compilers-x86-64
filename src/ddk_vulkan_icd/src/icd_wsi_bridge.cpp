#include "icd_wsi_bridge.hpp"
#include "icd_synthetic_objects.hpp"
#include "icd_guest_lifecycle.hpp"

#include <atomic>

namespace mali_vk_icd {

namespace {

std::atomic<uint64_t> g_wsi_surfaces{0};
std::atomic<uint64_t> g_wsi_swapchains{0};
std::atomic<uint64_t> g_wsi_acquires{0};
std::atomic<uint64_t> g_wsi_presents{0};

constexpr uint64_t kVirtualDisplayHandle = 0xD1500001ULL;
constexpr uint64_t kVirtualDisplayModeHandle = 0xD1500002ULL;

} // namespace

uint32_t mali_vkGetPhysicalDeviceWsiPresentationSupportKHR(void *, uint32_t, void *, uint32_t) {
    return 1U;
}

int32_t mali_vkCreateHeadlessSurfaceEXT(void *instance, const void *pCreateInfo,
                                        const void *pAllocator, uint64_t *pSurface) {
    (void)instance;
    (void)pCreateInfo;
    (void)pAllocator;
    if (!pSurface) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    auto *surf = new VkIcdSurfaceHeadlessLocal();
    surf->platform = 12U;
    surf->magic = 0x48454144U;
    *pSurface = reinterpret_cast<uint64_t>(surf);
    g_wsi_surfaces.fetch_add(1, std::memory_order_relaxed);
    return VK_SUCCESS_LOCAL;
}

void mali_vkDestroySurfaceKHR(void *instance, uint64_t surface, const void *pAllocator) {
    (void)instance;
    (void)pAllocator;
    delete reinterpret_cast<VkIcdSurfaceHeadlessLocal *>(surface);
}

int32_t mali_vkGetPhysicalDeviceSurfaceSupportKHR(void *physicalDevice, uint32_t queueFamilyIndex,
                                                  uint64_t surface, uint32_t *pSupported) {
    (void)physicalDevice;
    (void)queueFamilyIndex;
    (void)surface;
    if (pSupported) *pSupported = 1U;
    return VK_SUCCESS_LOCAL;
}

int32_t mali_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(void *physicalDevice, uint64_t surface,
                                                       VkSurfaceCapabilitiesKHRLocal *pCaps) {
    (void)physicalDevice;
    (void)surface;
    if (!pCaps) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    pCaps->minImageCount = 2;
    pCaps->maxImageCount = 4;
    pCaps->currentExtent = {0xFFFFFFFFU, 0xFFFFFFFFU};
    pCaps->minImageExtent = {1, 1};
    pCaps->maxImageExtent = {4096, 4096};
    pCaps->maxImageArrayLayers = 1;
    pCaps->supportedTransforms = 1U;
    pCaps->currentTransform = 1U;
    pCaps->supportedCompositeAlpha = 1U;
    pCaps->supportedUsageFlags = 0x1FU;
    return VK_SUCCESS_LOCAL;
}

int32_t mali_vkGetPhysicalDeviceSurfaceFormatsKHR(void *physicalDevice, uint64_t surface,
                                                  uint32_t *pFormatCount,
                                                  VkSurfaceFormatKHRLocal *pFormats) {
    (void)physicalDevice;
    (void)surface;
    static const VkSurfaceFormatKHRLocal kFormats[] = {
        {44U, 0U},
        {37U, 0U},
    };
    if (!pFormatCount) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    if (!pFormats) {
        *pFormatCount = 2;
        return VK_SUCCESS_LOCAL;
    }
    uint32_t n = (*pFormatCount < 2) ? *pFormatCount : 2;
    for (uint32_t i = 0; i < n; ++i) pFormats[i] = kFormats[i];
    *pFormatCount = n;
    return (n < 2) ? VK_INCOMPLETE_LOCAL : VK_SUCCESS_LOCAL;
}

int32_t mali_vkGetPhysicalDeviceSurfacePresentModesKHR(void *physicalDevice, uint64_t surface,
                                                       uint32_t *pModeCount, uint32_t *pModes) {
    (void)physicalDevice;
    (void)surface;
    if (!pModeCount) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    if (!pModes) {
        *pModeCount = 1;
        return VK_SUCCESS_LOCAL;
    }
    if (*pModeCount >= 1) {
        pModes[0] = 2U;
        *pModeCount = 1;
    }
    return VK_SUCCESS_LOCAL;
}

int32_t mali_vkCreateSwapchainKHR(void *device, const VkSwapchainCreateInfoKHRLocal *pCreateInfo,
                                  const void *pAllocator, uint64_t *pSwapchain) {
    (void)pAllocator;
    auto *dev = static_cast<MaliVkDevice *>(device);
    if (!dev || !pSwapchain) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    auto *sc = new MaliVkSwapchain();
    sc->device = dev;
    sc->lifted_device = device;
    if (pCreateInfo && pCreateInfo->minImageCount >= 2) {
        sc->image_count = pCreateInfo->minImageCount <= 16 ? pCreateInfo->minImageCount : 16U;
    }
    sc->images.resize(sc->image_count);
    sc->memories.assign(sc->image_count, 0ULL);
    for (uint32_t i = 0; i < sc->image_count; ++i) {
        sc->images[i] = 0x5001ULL + i;
    }
    if (pCreateInfo && pCreateInfo->imageExtent.width > 0 && pCreateInfo->imageExtent.height > 0) {
        sc->extent = pCreateInfo->imageExtent;
    }
    if (icdContext().lifted_dispatch && pCreateInfo) {
        using CreateImageFn = int32_t (*)(void *, const VkImageCreateInfoLocal *, const void *, uint64_t *);
        using GetImgMemReqFn = void (*)(void *, uint64_t, VkMemoryRequirementsLocal *);
        using AllocMemFn = int32_t (*)(void *, const VkMemoryAllocateInfoLocal *, const void *, uint64_t *);
        using BindImgMemFn = int32_t (*)(void *, uint64_t, uint64_t, uint64_t);
        auto fn_ci = reinterpret_cast<CreateImageFn>(icdContext().lifted_dispatch(device, "vkCreateImage"));
        auto fn_mr = reinterpret_cast<GetImgMemReqFn>(icdContext().lifted_dispatch(device, "vkGetImageMemoryRequirements"));
        auto fn_am = reinterpret_cast<AllocMemFn>(icdContext().lifted_dispatch(device, "vkAllocateMemory"));
        auto fn_bm = reinterpret_cast<BindImgMemFn>(icdContext().lifted_dispatch(device, "vkBindImageMemory"));
        if (fn_ci && fn_mr && fn_am && fn_bm) {
            sc->owns_lifted_images = true;
            for (uint32_t i = 0; i < sc->image_count; ++i) {
                VkImageCreateInfoLocal ici{};
                ici.sType = 14U;
                ici.imageType = 1U;
                ici.format = pCreateInfo->imageFormat ? pCreateInfo->imageFormat : 44U;
                ici.extentWidth = sc->extent.width ? sc->extent.width : 500U;
                ici.extentHeight = sc->extent.height ? sc->extent.height : 500U;
                ici.extentDepth = 1U;
                ici.mipLevels = 1U;
                ici.arrayLayers = pCreateInfo->imageArrayLayers ? pCreateInfo->imageArrayLayers : 1U;
                ici.samples = 1U;
                ici.tiling = 0U;
                ici.usage = pCreateInfo->imageUsage ? pCreateInfo->imageUsage : 0x10U;
                ici.sharingMode = 0U;
                ici.initialLayout = 0U;
                uint64_t img = 0;
                if (fn_ci(device, &ici, nullptr, &img) == 0 && img != 0) {
                    VkMemoryRequirementsLocal mr{};
                    fn_mr(device, img, &mr);
                    VkMemoryAllocateInfoLocal mai{};
                    mai.sType = 5U;
                    mai.allocationSize = mr.size ? mr.size : (ici.extentWidth * ici.extentHeight * 4ULL);
                    mai.memoryTypeIndex = mr.memoryTypeBits
                        ? static_cast<uint32_t>(__builtin_ctz(mr.memoryTypeBits))
                        : 0U;
                    uint64_t mem = 0;
                    if (fn_am(device, &mai, nullptr, &mem) == 0 && mem != 0) {
                        fn_bm(device, img, mem, 0ULL);
                        sc->memories[i] = mem;
                    }
                    sc->images[i] = img;
                }
            }
        }
    }
    *pSwapchain = reinterpret_cast<uint64_t>(sc);
    g_wsi_swapchains.fetch_add(1, std::memory_order_relaxed);
    return VK_SUCCESS_LOCAL;
}

void mali_vkDestroySwapchainKHR(void *device, uint64_t swapchain, const void *pAllocator) {
    (void)pAllocator;
    auto *sc = reinterpret_cast<MaliVkSwapchain *>(swapchain);
    if (!sc) return;
    if (sc->owns_lifted_images && icdContext().lifted_dispatch) {
        void *dev = device ? device : sc->lifted_device;
        using DestroyImageFn = void (*)(void *, uint64_t, const void *);
        using FreeMemFn = void (*)(void *, uint64_t, const void *);
        auto fn_di = reinterpret_cast<DestroyImageFn>(icdContext().lifted_dispatch(dev, "vkDestroyImage"));
        auto fn_fm = reinterpret_cast<FreeMemFn>(icdContext().lifted_dispatch(dev, "vkFreeMemory"));
        for (size_t i = 0; i < sc->images.size(); ++i) {
            if (fn_di && sc->images[i]) fn_di(dev, sc->images[i], nullptr);
            if (fn_fm && i < sc->memories.size() && sc->memories[i]) fn_fm(dev, sc->memories[i], nullptr);
        }
    }
    delete sc;
}

int32_t mali_vkGetSwapchainImagesKHR(void *device, uint64_t swapchain,
                                     uint32_t *pSwapchainImageCount, uint64_t *pSwapchainImages) {
    (void)device;
    auto *sc = reinterpret_cast<MaliVkSwapchain *>(swapchain);
    if (!sc || !pSwapchainImageCount) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    if (!pSwapchainImages) {
        *pSwapchainImageCount = sc->image_count;
        return VK_SUCCESS_LOCAL;
    }
    uint32_t n = (*pSwapchainImageCount < sc->image_count) ? *pSwapchainImageCount : sc->image_count;
    for (uint32_t i = 0; i < n; ++i) pSwapchainImages[i] = sc->images[i];
    *pSwapchainImageCount = n;
    return (n < sc->image_count) ? VK_INCOMPLETE_LOCAL : VK_SUCCESS_LOCAL;
}

int32_t mali_vkAcquireNextImageKHR(void *device, uint64_t swapchain, uint64_t timeout,
                                   uint64_t semaphore, uint64_t fence, uint32_t *pImageIndex) {
    (void)timeout;
    auto *sc = reinterpret_cast<MaliVkSwapchain *>(swapchain);
    if (!sc || !pImageIndex) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    *pImageIndex = sc->next_image % sc->image_count;
    sc->next_image++;
    // Signal guest sync primitives via a zero-op queue submit in lifted mode
    // so conformant applications waiting on the acquire fence/semaphore never deadlock.
    if (icdContext().lifted_dispatch && (fence != 0 || semaphore != 0)) {
        void *dev = device ? device : sc->lifted_device;
        using GetQueueFn = void (*)(void *, uint32_t, uint32_t, void **);
        using QueueSubmitFn = int32_t (*)(void *, uint32_t, const VkSubmitInfoLocal *, uint64_t);
        auto fn_gq = reinterpret_cast<GetQueueFn>(icdContext().lifted_dispatch(dev, "vkGetDeviceQueue"));
        auto fn_qs = reinterpret_cast<QueueSubmitFn>(icdContext().lifted_dispatch(dev, "vkQueueSubmit"));
        if (fn_gq && fn_qs) {
            void *q = nullptr;
            fn_gq(dev, 0, 0, &q);
            if (q) {
                if (semaphore != 0) {
                    VkSubmitInfoLocal si{};
                    si.sType = 4U;
                    si.signalSemaphoreCount = 1U;
                    si.pSignalSemaphores = &semaphore;
                    fn_qs(q, 1U, &si, fence);
                } else {
                    fn_qs(q, 0U, nullptr, fence);
                }
            }
        }
    }
    g_wsi_acquires.fetch_add(1, std::memory_order_relaxed);
    return VK_SUCCESS_LOCAL;
}

int32_t mali_vkQueuePresentKHR(void *queue, const VkPresentInfoKHRLocal *pPresentInfo) {
    if (!queue || !pPresentInfo) return VK_ERROR_DEVICE_LOST_LOCAL;
    if (!icdContext().lifted_dispatch) {
        auto *q = static_cast<MaliVkQueue *>(queue);
        if (!q->device) return VK_ERROR_DEVICE_LOST_LOCAL;
        if (mali_vulkan_icd_exercise_csf_queue(q->device) != 0) {
            return VK_ERROR_DEVICE_LOST_LOCAL;
        }
    }
    if (pPresentInfo->pResults) {
        for (uint32_t i = 0; i < pPresentInfo->swapchainCount; ++i) {
            pPresentInfo->pResults[i] = VK_SUCCESS_LOCAL;
        }
    }
    g_wsi_presents.fetch_add(1, std::memory_order_relaxed);
    return VK_SUCCESS_LOCAL;
}

int32_t mali_vkGetPhysicalDeviceDisplayPropertiesKHR(void *physicalDevice,
                                                     uint32_t *pPropertyCount,
                                                     VkDisplayPropertiesKHRLocal *pProperties) {
    (void)physicalDevice;
    if (!pPropertyCount) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    if (!pProperties) {
        *pPropertyCount = 1;
        return VK_SUCCESS_LOCAL;
    }
    if (*pPropertyCount == 0) return VK_INCOMPLETE_LOCAL;
    pProperties[0] = {kVirtualDisplayHandle, "Mali Virtual Display", {500, 500}, {500, 500}, 1U, 0U, 0U};
    *pPropertyCount = 1;
    return VK_SUCCESS_LOCAL;
}

int32_t mali_vkGetPhysicalDeviceDisplayPlanePropertiesKHR(void *physicalDevice,
                                                          uint32_t *pPropertyCount,
                                                          VkDisplayPlanePropertiesKHRLocal *pProperties) {
    (void)physicalDevice;
    if (!pPropertyCount) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    if (!pProperties) {
        *pPropertyCount = 1;
        return VK_SUCCESS_LOCAL;
    }
    if (*pPropertyCount == 0) return VK_INCOMPLETE_LOCAL;
    pProperties[0] = {kVirtualDisplayHandle, 0U};
    *pPropertyCount = 1;
    return VK_SUCCESS_LOCAL;
}

int32_t mali_vkGetDisplayPlaneSupportedDisplaysKHR(void *physicalDevice,
                                                   uint32_t planeIndex,
                                                   uint32_t *pDisplayCount,
                                                   uint64_t *pDisplays) {
    (void)physicalDevice;
    (void)planeIndex;
    if (!pDisplayCount) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    if (!pDisplays) {
        *pDisplayCount = 1;
        return VK_SUCCESS_LOCAL;
    }
    if (*pDisplayCount == 0) return VK_INCOMPLETE_LOCAL;
    pDisplays[0] = kVirtualDisplayHandle;
    *pDisplayCount = 1;
    return VK_SUCCESS_LOCAL;
}

int32_t mali_vkGetDisplayModePropertiesKHR(void *physicalDevice,
                                           uint64_t display,
                                           uint32_t *pPropertyCount,
                                           VkDisplayModePropertiesKHRLocal *pProperties) {
    (void)physicalDevice;
    (void)display;
    if (!pPropertyCount) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    if (!pProperties) {
        *pPropertyCount = 1;
        return VK_SUCCESS_LOCAL;
    }
    if (*pPropertyCount == 0) return VK_INCOMPLETE_LOCAL;
    pProperties[0] = {kVirtualDisplayModeHandle, {500, 500}, 60000U};
    *pPropertyCount = 1;
    return VK_SUCCESS_LOCAL;
}

int32_t mali_vkGetDisplayPlaneCapabilitiesKHR(void *physicalDevice,
                                              uint64_t mode,
                                              uint32_t planeIndex,
                                              VkDisplayPlaneCapabilitiesKHRLocal *pCapabilities) {
    (void)physicalDevice;
    (void)mode;
    (void)planeIndex;
    if (!pCapabilities) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    *pCapabilities = {1U, {0, 0}, {500, 500}, {1, 1}, {500, 500}, {0, 0}, {500, 500}, {1, 1}, {500, 500}};
    return VK_SUCCESS_LOCAL;
}

} // namespace mali_vk_icd

extern "C" {

void mali_vulkan_icd_get_wsi_stats(MaliVulkanWsiStats *out_stats) {
    if (!out_stats) return;
    out_stats->surfaces_created = mali_vk_icd::g_wsi_surfaces.load(std::memory_order_relaxed);
    out_stats->swapchains_created = mali_vk_icd::g_wsi_swapchains.load(std::memory_order_relaxed);
    out_stats->images_acquired = mali_vk_icd::g_wsi_acquires.load(std::memory_order_relaxed);
    out_stats->presents_completed = mali_vk_icd::g_wsi_presents.load(std::memory_order_relaxed);
}

void mali_vulkan_icd_reset_wsi_stats(void) {
    mali_vk_icd::g_wsi_surfaces.store(0, std::memory_order_relaxed);
    mali_vk_icd::g_wsi_swapchains.store(0, std::memory_order_relaxed);
    mali_vk_icd::g_wsi_acquires.store(0, std::memory_order_relaxed);
    mali_vk_icd::g_wsi_presents.store(0, std::memory_order_relaxed);
}

} // extern "C"
