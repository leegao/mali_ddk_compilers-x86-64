#pragma once

#include "icd_vk_types.hpp"

namespace mali_vk_icd {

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

} // namespace mali_vk_icd
