#pragma once

#include "mali_vulkan_icd_surface.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

#ifndef MALI_VK_BACKEND_MODE
#define MALI_VK_BACKEND_MODE MALI_VK_BACKEND_KBASE_EMU_DIRECT
#endif

namespace mali_vk_icd {

constexpr uint64_t kIcdLoaderMagic = 0x01CDC0DEULL;

enum VkResultLocal : int32_t {
    VK_SUCCESS_LOCAL = 0,
    VK_INCOMPLETE_LOCAL = 5,
    VK_ERROR_INITIALIZATION_FAILED_LOCAL = -3,
    VK_ERROR_DEVICE_LOST_LOCAL = -4,
};

struct VkExtensionPropertiesLocal {
    char extensionName[256];
    uint32_t specVersion;
};

struct VkPhysicalDevicePropertiesLocal {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t pipelineCacheUUID[16];
    uint8_t limits_and_sparse[532];
};

struct VkExtent3DLocal {
    uint32_t width;
    uint32_t height;
    uint32_t depth;
};

struct VkExtent2DLocal {
    uint32_t width;
    uint32_t height;
};

struct VkQueueFamilyPropertiesLocal {
    uint32_t queueFlags;
    uint32_t queueCount;
    uint32_t timestampValidBits;
    VkExtent3DLocal minImageTransferGranularity;
};

struct VkMemoryTypeLocal {
    uint32_t propertyFlags;
    uint32_t heapIndex;
};

struct VkMemoryHeapLocal {
    uint64_t size;
    uint32_t flags;
    uint32_t pad;
};

struct VkPhysicalDeviceMemoryPropertiesLocal {
    uint32_t memoryTypeCount;
    VkMemoryTypeLocal memoryTypes[32];
    uint32_t memoryHeapCount;
    VkMemoryHeapLocal memoryHeaps[16];
};

struct VkSurfaceCapabilitiesKHRLocal {
    uint32_t minImageCount;
    uint32_t maxImageCount;
    VkExtent2DLocal currentExtent;
    VkExtent2DLocal minImageExtent;
    VkExtent2DLocal maxImageExtent;
    uint32_t maxImageArrayLayers;
    uint32_t supportedTransforms;
    uint32_t currentTransform;
    uint32_t supportedCompositeAlpha;
    uint32_t supportedUsageFlags;
};

struct VkSurfaceFormatKHRLocal {
    uint32_t format;
    uint32_t colorSpace;
};

struct VkImageCreateInfoLocal {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    uint32_t imageType;
    uint32_t format;
    uint32_t extentWidth;
    uint32_t extentHeight;
    uint32_t extentDepth;
    uint32_t mipLevels;
    uint32_t arrayLayers;
    uint32_t samples;
    uint32_t tiling;
    uint32_t usage;
    uint32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
    uint32_t initialLayout;
};

struct VkMemoryRequirementsLocal {
    uint64_t size;
    uint64_t alignment;
    uint32_t memoryTypeBits;
};

struct VkMemoryAllocateInfoLocal {
    uint32_t sType;
    const void *pNext;
    uint64_t allocationSize;
    uint32_t memoryTypeIndex;
};

struct VkSwapchainCreateInfoKHRLocal {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    uint64_t surface;
    uint32_t minImageCount;
    uint32_t imageFormat;
    uint32_t imageColorSpace;
    VkExtent2DLocal imageExtent;
    uint32_t imageArrayLayers;
    uint32_t imageUsage;
};

struct VkPresentInfoKHRLocal {
    uint32_t sType;
    const void *pNext;
    uint32_t waitSemaphoreCount;
    const uint64_t *pWaitSemaphores;
    uint32_t swapchainCount;
    const uint64_t *pSwapchains;
    const uint32_t *pImageIndices;
    int32_t *pResults;
};

// Matches Khronos ICD loader's `VkIcdSurfaceHeadless` (platform = VK_ICD_WSI_PLATFORM_HEADLESS = 12).
struct VkIcdSurfaceHeadlessLocal {
    uint32_t platform;
    uint32_t magic;
};

struct VkShaderModuleCreateInfoLocal {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    size_t codeSize;
    const uint32_t *pCode;
};

struct VkPipelineShaderStageCreateInfoLocal {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    uint32_t stage;
    uint64_t module;
    const char *pName;
    const void *pSpecializationInfo;
};

struct VkComputePipelineCreateInfoLocal {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    VkPipelineShaderStageCreateInfoLocal stage;
    uint64_t layout;
    uint64_t basePipelineHandle;
    int32_t basePipelineIndex;
};

struct VkCommandBufferAllocateInfoLocal {
    uint32_t sType;
    const void *pNext;
    uint64_t commandPool;
    uint32_t level;
    uint32_t commandBufferCount;
};

struct VkSubmitInfoLocal {
    uint32_t sType;
    const void *pNext;
    uint32_t waitSemaphoreCount;
    const uint64_t *pWaitSemaphores;
    const uint32_t *pWaitDstStageMask;
    uint32_t commandBufferCount;
    void *const *pCommandBuffers;
    uint32_t signalSemaphoreCount;
    const uint64_t *pSignalSemaphores;
};

struct VkInstanceCreateInfoLocal {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    const void *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
};

struct VkDeviceCreateInfoLocal {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    uint32_t queueCreateInfoCount;
    const void *pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
    const void *pEnabledFeatures;
};

struct VkDisplayPropertiesKHRLocal {
    uint64_t display;
    const char *displayName;
    uint32_t physicalDimensions[2];
    uint32_t physicalResolution[2];
    uint32_t supportedTransforms;
    uint32_t planeReorderPossible;
    uint32_t persistentContent;
};

struct VkDisplayPlanePropertiesKHRLocal {
    uint64_t currentDisplay;
    uint32_t currentStackIndex;
};

struct VkDisplayModePropertiesKHRLocal {
    uint64_t displayMode;
    uint32_t visibleRegion[2];
    uint32_t refreshRate;
};

struct VkDisplayPlaneCapabilitiesKHRLocal {
    uint32_t supportedAlpha;
    int32_t minSrcPosition[2];
    int32_t maxSrcPosition[2];
    uint32_t minSrcExtent[2];
    uint32_t maxSrcExtent[2];
    int32_t minDstPosition[2];
    int32_t maxDstPosition[2];
    uint32_t minDstExtent[2];
    uint32_t maxDstExtent[2];
};


} // namespace mali_vk_icd
