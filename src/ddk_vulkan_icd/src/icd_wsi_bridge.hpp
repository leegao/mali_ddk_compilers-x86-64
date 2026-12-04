#pragma once

#include "icd_vk_types.hpp"
#include <vector>

namespace mali_vk_icd {

struct MaliVkDevice;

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
