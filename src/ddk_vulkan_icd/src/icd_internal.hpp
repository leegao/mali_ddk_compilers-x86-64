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

struct MaliVkDevice;

struct MaliVkQueue {
    uint64_t loader_magic = kIcdLoaderMagic;
    MaliVkDevice *device = nullptr;
    uint32_t family_index = 0;
    uint32_t queue_index = 0;
};

struct MaliVkPhysicalDevice {
    uint64_t loader_magic = kIcdLoaderMagic;
    uint32_t vendor_id = 0x13b5U;
    uint32_t device_id = 0x10860000U;
    uint32_t kbase_major = 0;
    uint32_t kbase_minor = 0;
};

struct MaliVkInstance {
    uint64_t loader_magic = kIcdLoaderMagic;
    MaliVkPhysicalDevice phys;
};

struct MaliVkDevice {
    uint64_t loader_magic = kIcdLoaderMagic;
    int mali_fd = -1;
    uint64_t ring_gpu_va = 0;
    uint8_t *ring_host_ptr = nullptr;
    size_t ring_size = 0;
    uint8_t csg_handle = 0;
    bool csf_queue_ready = false;
    MaliVkQueue default_queue;
};

struct MaliVkShaderModule {
    uint64_t spirv_hash = 0;
    size_t code_size = 0;
};

struct MaliVkPipelineLayout {
    uint32_t flags = 0;
};

struct MaliVkComputePipeline {
    uint64_t shader_hash = 0;
    size_t code_size = 0;
};

struct MaliVkCommandPool {
    MaliVkDevice *device = nullptr;
};

struct MaliVkCommandBuffer {
    uint64_t loader_magic = kIcdLoaderMagic;
    MaliVkDevice *device = nullptr;
    MaliVkComputePipeline *bound_pipeline = nullptr;
    uint32_t dispatch_x = 0;
    uint32_t dispatch_y = 0;
    uint32_t dispatch_z = 0;
    bool recorded = false;
};

struct MaliVkSwapchain {
    MaliVkDevice *device = nullptr;
    void *lifted_device = nullptr;
    uint32_t image_count = 3;
    uint32_t next_image = 0;
    bool owns_lifted_images = false;
    std::vector<uint64_t> images{0x5001, 0x5002, 0x5003};
    std::vector<uint64_t> memories;
    VkExtent2DLocal extent{256, 256};
};

// Shared backend & lifted-dispatch state (owned by icd_guest_lifecycle.cpp).
extern const MaliKbaseBackendOps *g_registered_ops;
extern MaliVulkanLiftedDispatchFn g_lifted_dispatch;

const MaliKbaseBackendOps *activeBackend();
void ensureLiftedGuestAutoBootstrapped();

int32_t mali_vkCreateInstance_lifted_wrapper(const VkInstanceCreateInfoLocal *pCreateInfo,
                                             const void *pAllocator, void **pInstance);
int32_t mali_vkCreateDevice_lifted_wrapper(void *physicalDevice,
                                           const VkDeviceCreateInfoLocal *pCreateInfo,
                                           const void *pAllocator, void **pDevice);

// Synthetic Vulkan objects & CSF queue submission (icd_synthetic_objects.cpp).
int32_t mali_vkEnumerateInstanceVersion(uint32_t *pApiVersion);
int32_t mali_vkEnumerateInstanceExtensionProperties(const char *pLayerName,
                                                    uint32_t *pPropertyCount,
                                                    VkExtensionPropertiesLocal *pProperties);
int32_t mali_vkEnumerateDeviceExtensionProperties(void *physicalDevice,
                                                  const char *pLayerName,
                                                  uint32_t *pPropertyCount,
                                                  VkExtensionPropertiesLocal *pProperties);
int32_t mali_vkCreateInstance(const void *pCreateInfo, const void *pAllocator, void **pInstance);
void mali_vkDestroyInstance(void *instance, const void *pAllocator);
int32_t mali_vkEnumeratePhysicalDevices(void *instance, uint32_t *pCount, void **pPhysicalDevices);
void mali_vkGetPhysicalDeviceProperties(void *physicalDevice, void *pProperties);
void mali_vkGetPhysicalDeviceFormatProperties(void *physicalDevice, uint32_t format, void *pFormatProperties);
int32_t mali_vkGetPhysicalDeviceImageFormatProperties(void *physicalDevice, uint32_t format, uint32_t type,
                                                      uint32_t tiling, uint32_t usage, uint32_t flags,
                                                      void *pImageFormatProperties);
void mali_vkGetPhysicalDeviceSparseImageFormatProperties(void *physicalDevice, uint32_t format, uint32_t type,
                                                         uint32_t samples, uint32_t usage, uint32_t tiling,
                                                         uint32_t *pPropertyCount, void *pProperties);
int32_t mali_vkEnumerateDeviceLayerProperties(void *physicalDevice, uint32_t *pPropertyCount, void *pProperties);
void mali_vkGetPhysicalDeviceFeatures(void *physicalDevice, void *pFeatures);
void mali_vkGetPhysicalDeviceQueueFamilyProperties(void *physicalDevice,
                                                   uint32_t *pQueueFamilyPropertyCount,
                                                   VkQueueFamilyPropertiesLocal *pQueueFamilyProperties);
void mali_vkGetPhysicalDeviceMemoryProperties(void *physicalDevice,
                                              VkPhysicalDeviceMemoryPropertiesLocal *pMemoryProperties);
int32_t mali_vkCreateDevice(void *physicalDevice, const void *pCreateInfo,
                            const void *pAllocator, void **pDevice);
void mali_vkDestroyDevice(void *device, const void *pAllocator);
void mali_vkGetDeviceQueue(void *device, uint32_t queueFamilyIndex, uint32_t queueIndex, void **pQueue);
int32_t mali_vkDeviceWaitIdle(void *device);
int32_t mali_vkQueueWaitIdle(void *queue);
int32_t mali_vkCreateShaderModule(void *device, const VkShaderModuleCreateInfoLocal *pCreateInfo,
                                  const void *pAllocator, uint64_t *pShaderModule);
void mali_vkDestroyShaderModule(void *device, uint64_t shaderModule, const void *pAllocator);
int32_t mali_vkCreatePipelineLayout(void *device, const void *pCreateInfo,
                                    const void *pAllocator, uint64_t *pPipelineLayout);
void mali_vkDestroyPipelineLayout(void *device, uint64_t pipelineLayout, const void *pAllocator);
int32_t mali_vkCreateComputePipelines(void *device, uint64_t pipelineCache, uint32_t createInfoCount,
                                      const VkComputePipelineCreateInfoLocal *pCreateInfos,
                                      const void *pAllocator, uint64_t *pPipelines);
void mali_vkDestroyPipeline(void *device, uint64_t pipeline, const void *pAllocator);
int32_t mali_vkCreateCommandPool(void *device, const void *pCreateInfo,
                                 const void *pAllocator, uint64_t *pCommandPool);
void mali_vkDestroyCommandPool(void *device, uint64_t commandPool, const void *pAllocator);
int32_t mali_vkAllocateCommandBuffers(void *device, const VkCommandBufferAllocateInfoLocal *pAllocateInfo,
                                      void **pCommandBuffers);
void mali_vkFreeCommandBuffers(void *device, uint64_t commandPool, uint32_t commandBufferCount,
                               void *const *pCommandBuffers);
int32_t mali_vkBeginCommandBuffer(void *commandBuffer, const void *pBeginInfo);
void mali_vkCmdBindPipeline(void *commandBuffer, uint32_t pipelineBindPoint, uint64_t pipeline);
void mali_vkCmdDispatch(void *commandBuffer, uint32_t gx, uint32_t gy, uint32_t gz);
int32_t mali_vkEndCommandBuffer(void *commandBuffer);
int32_t mali_vkQueueSubmit(void *queue, uint32_t submitCount, const VkSubmitInfoLocal *pSubmits, uint64_t fence);

// Native WSI surface, swapchain & virtual display bridge (icd_wsi_bridge.cpp).
uint32_t mali_vkGetPhysicalDeviceWsiPresentationSupportKHR(void *, uint32_t, void *, uint32_t);
int32_t mali_vkCreateHeadlessSurfaceEXT(void *instance, const void *pCreateInfo,
                                        const void *pAllocator, uint64_t *pSurface);
void mali_vkDestroySurfaceKHR(void *instance, uint64_t surface, const void *pAllocator);
int32_t mali_vkGetPhysicalDeviceSurfaceSupportKHR(void *physicalDevice, uint32_t queueFamilyIndex,
                                                  uint64_t surface, uint32_t *pSupported);
int32_t mali_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(void *physicalDevice, uint64_t surface,
                                                       VkSurfaceCapabilitiesKHRLocal *pCaps);
int32_t mali_vkGetPhysicalDeviceSurfaceFormatsKHR(void *physicalDevice, uint64_t surface,
                                                  uint32_t *pFormatCount,
                                                  VkSurfaceFormatKHRLocal *pFormats);
int32_t mali_vkGetPhysicalDeviceSurfacePresentModesKHR(void *physicalDevice, uint64_t surface,
                                                       uint32_t *pModeCount, uint32_t *pModes);
int32_t mali_vkCreateSwapchainKHR(void *device, const VkSwapchainCreateInfoKHRLocal *pCreateInfo,
                                  const void *pAllocator, uint64_t *pSwapchain);
void mali_vkDestroySwapchainKHR(void *device, uint64_t swapchain, const void *pAllocator);
int32_t mali_vkGetSwapchainImagesKHR(void *device, uint64_t swapchain,
                                     uint32_t *pSwapchainImageCount, uint64_t *pSwapchainImages);
int32_t mali_vkAcquireNextImageKHR(void *device, uint64_t swapchain, uint64_t timeout,
                                   uint64_t semaphore, uint64_t fence, uint32_t *pImageIndex);
int32_t mali_vkQueuePresentKHR(void *queue, const VkPresentInfoKHRLocal *pPresentInfo);
int32_t mali_vkGetPhysicalDeviceDisplayPropertiesKHR(void *physicalDevice,
                                                     uint32_t *pPropertyCount,
                                                     VkDisplayPropertiesKHRLocal *pProperties);
int32_t mali_vkGetPhysicalDeviceDisplayPlanePropertiesKHR(void *physicalDevice,
                                                          uint32_t *pPropertyCount,
                                                          VkDisplayPlanePropertiesKHRLocal *pProperties);
int32_t mali_vkGetDisplayPlaneSupportedDisplaysKHR(void *physicalDevice,
                                                   uint32_t planeIndex,
                                                   uint32_t *pDisplayCount,
                                                   uint64_t *pDisplays);
int32_t mali_vkGetDisplayModePropertiesKHR(void *physicalDevice,
                                           uint64_t display,
                                           uint32_t *pPropertyCount,
                                           VkDisplayModePropertiesKHRLocal *pProperties);
int32_t mali_vkGetDisplayPlaneCapabilitiesKHR(void *physicalDevice,
                                              uint64_t mode,
                                              uint32_t planeIndex,
                                              VkDisplayPlaneCapabilitiesKHRLocal *pCapabilities);

} // namespace mali_vk_icd
