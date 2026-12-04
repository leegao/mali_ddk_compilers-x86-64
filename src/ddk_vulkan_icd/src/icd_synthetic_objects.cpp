#include "icd_synthetic_objects.hpp"
#include "icd_guest_lifecycle.hpp"
#include "mali_bionic_runtime_abi.h"
#include "mali_kbase_uapi.h"

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <vector>

namespace mali_vk_icd {

namespace {

bool probePhysicalDeviceViaBackend(MaliVkPhysicalDevice &phys) {
    const MaliKbaseBackendOps *ops = activeBackend();
    if (!ops || !ops->open_mali || !ops->ioctl_mali || !ops->close_mali) {
        return false;
    }
    int fd = ops->open_mali("/dev/mali0", O_RDWR | O_CLOEXEC, 0);
    if (fd < 0) {
        return false;
    }

    struct kbase_ioctl_version_check vc = {1, 21};
    if (ops->ioctl_mali(fd, KBASE_IOCTL_VERSION_CHECK, &vc) == 0) {
        phys.kbase_major = vc.major;
        phys.kbase_minor = vc.minor;
    }

    struct kbase_ioctl_set_flags sf = {0};
    ops->ioctl_mali(fd, KBASE_IOCTL_SET_FLAGS, &sf);

    struct kbase_ioctl_get_gpuprops gp = {};
    int prop_sz = ops->ioctl_mali(fd, KBASE_IOCTL_GET_GPUPROPS, &gp);
    if (prop_sz > 0) {
        std::vector<uint8_t> buf(static_cast<size_t>(prop_sz), 0);
        gp.buffer = reinterpret_cast<uint64_t>(buf.data());
        gp.size = static_cast<uint32_t>(buf.size());
        ops->ioctl_mali(fd, KBASE_IOCTL_GET_GPUPROPS, &gp);
    }

    ops->close_mali(fd);
    return true;
}

} // namespace

int32_t mali_vkEnumerateInstanceVersion(uint32_t *pApiVersion) {
    if (!pApiVersion) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    *pApiVersion = (1U << 22) | (3U << 12) | 250U;
    return VK_SUCCESS_LOCAL;
}

int32_t mali_vkEnumerateInstanceExtensionProperties(const char *pLayerName,
                                                    uint32_t *pPropertyCount,
                                                    VkExtensionPropertiesLocal *pProperties) {
    (void)pLayerName;
    static const VkExtensionPropertiesLocal kInstExts[] = {
        {"VK_KHR_surface", 25},
        {"VK_EXT_headless_surface", 1},
        {"VK_KHR_xcb_surface", 6},
        {"VK_KHR_xlib_surface", 6},
        {"VK_KHR_wayland_surface", 6},
        {"VK_KHR_display", 23},
    };
    constexpr uint32_t kCount = 6;
    if (!pPropertyCount) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    if (!pProperties) {
        *pPropertyCount = kCount;
        return VK_SUCCESS_LOCAL;
    }
    uint32_t n = (*pPropertyCount < kCount) ? *pPropertyCount : kCount;
    for (uint32_t i = 0; i < n; ++i) pProperties[i] = kInstExts[i];
    *pPropertyCount = n;
    return (n < kCount) ? VK_INCOMPLETE_LOCAL : VK_SUCCESS_LOCAL;
}

int32_t mali_vkEnumerateDeviceExtensionProperties(void *physicalDevice,
                                                  const char *pLayerName,
                                                  uint32_t *pPropertyCount,
                                                  VkExtensionPropertiesLocal *pProperties) {
    (void)physicalDevice;
    (void)pLayerName;
    static const VkExtensionPropertiesLocal kDevExts[] = {
        {"VK_KHR_swapchain", 70},
    };
    constexpr uint32_t kCount = 1;
    if (!pPropertyCount) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    if (!pProperties) {
        *pPropertyCount = kCount;
        return VK_SUCCESS_LOCAL;
    }
    uint32_t n = (*pPropertyCount < kCount) ? *pPropertyCount : kCount;
    for (uint32_t i = 0; i < n; ++i) pProperties[i] = kDevExts[i];
    *pPropertyCount = n;
    return (n < kCount) ? VK_INCOMPLETE_LOCAL : VK_SUCCESS_LOCAL;
}

int32_t mali_vkCreateInstance(const void *pCreateInfo, const void *pAllocator, void **pInstance) {
    (void)pCreateInfo;
    (void)pAllocator;
    if (!pInstance) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    char prop_val[64] = {};
    mali_bionic_runtime_get_property("ro.hardware.vulkan", prop_val, sizeof(prop_val));
    auto *inst = new MaliVkInstance();
    *pInstance = inst;
    return VK_SUCCESS_LOCAL;
}

void mali_vkDestroyInstance(void *instance, const void *pAllocator) {
    (void)pAllocator;
    delete static_cast<MaliVkInstance *>(instance);
}

int32_t mali_vkEnumeratePhysicalDevices(void *instance, uint32_t *pCount, void **pPhysicalDevices) {
    auto *inst = static_cast<MaliVkInstance *>(instance);
    if (!inst || !pCount) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    if (!pPhysicalDevices) {
        *pCount = 1;
        return VK_SUCCESS_LOCAL;
    }
    if (*pCount == 0) return VK_SUCCESS_LOCAL;
    if (!probePhysicalDeviceViaBackend(inst->phys)) {
        return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    }
    pPhysicalDevices[0] = &inst->phys;
    *pCount = 1;
    return VK_SUCCESS_LOCAL;
}

void mali_vkGetPhysicalDeviceProperties(void *physicalDevice, void *pProperties) {
    auto *phys = static_cast<MaliVkPhysicalDevice *>(physicalDevice);
    auto *props = static_cast<VkPhysicalDevicePropertiesLocal *>(pProperties);
    if (!phys || !props) return;
    std::memset(props, 0, sizeof(*props));
    props->apiVersion = (1U << 22) | (3U << 12) | 250U;
    props->driverVersion = (54U << 22) | (3U << 12);
    props->vendorID = phys->vendor_id;
    props->deviceID = phys->device_id;
    props->deviceType = 1U;
    std::snprintf(props->deviceName, sizeof(props->deviceName),
                  "Mali-Valhall (ddk_vulkan_icd mode=%s kbase v%u.%u)",
                  (MALI_VK_BACKEND_MODE == MALI_VK_BACKEND_KBASE_EMU_DIRECT) ? "kbase_direct" : "uapi_passthrough",
                  phys->kbase_major, phys->kbase_minor);
}

void mali_vkGetPhysicalDeviceFormatProperties(void *physicalDevice, uint32_t format, void *pFormatProperties) {
    (void)physicalDevice;
    (void)format;
    if (!pFormatProperties) return;
    auto *fp = static_cast<uint32_t *>(pFormatProperties);
    constexpr uint32_t kImageFlags = 0x0000DC81U | 0x00000300U | 0x00000080U;
    fp[0] = kImageFlags;
    fp[1] = kImageFlags;
    fp[2] = 0x0000007CU;
}

int32_t mali_vkGetPhysicalDeviceImageFormatProperties(void *physicalDevice, uint32_t format, uint32_t type,
                                                      uint32_t tiling, uint32_t usage, uint32_t flags,
                                                      void *pImageFormatProperties) {
    (void)physicalDevice;
    (void)format;
    (void)type;
    (void)tiling;
    (void)usage;
    (void)flags;
    if (pImageFormatProperties) std::memset(pImageFormatProperties, 0, 32);
    return VK_SUCCESS_LOCAL;
}

void mali_vkGetPhysicalDeviceSparseImageFormatProperties(void *physicalDevice, uint32_t format, uint32_t type,
                                                         uint32_t samples, uint32_t usage, uint32_t tiling,
                                                         uint32_t *pPropertyCount, void *pProperties) {
    (void)physicalDevice;
    (void)format;
    (void)type;
    (void)samples;
    (void)usage;
    (void)tiling;
    (void)pProperties;
    if (pPropertyCount) *pPropertyCount = 0;
}

int32_t mali_vkEnumerateDeviceLayerProperties(void *physicalDevice, uint32_t *pPropertyCount, void *pProperties) {
    (void)physicalDevice;
    (void)pProperties;
    if (pPropertyCount) *pPropertyCount = 0;
    return VK_SUCCESS_LOCAL;
}

void mali_vkGetPhysicalDeviceFeatures(void *physicalDevice, void *pFeatures) {
    (void)physicalDevice;
    if (pFeatures) std::memset(pFeatures, 0, 220);
}

void mali_vkGetPhysicalDeviceQueueFamilyProperties(void *physicalDevice,
                                                   uint32_t *pQueueFamilyPropertyCount,
                                                   VkQueueFamilyPropertiesLocal *pQueueFamilyProperties) {
    (void)physicalDevice;
    if (!pQueueFamilyPropertyCount) return;
    if (!pQueueFamilyProperties) {
        *pQueueFamilyPropertyCount = 1;
        return;
    }
    if (*pQueueFamilyPropertyCount >= 1) {
        pQueueFamilyProperties[0].queueFlags = 0x7U;
        pQueueFamilyProperties[0].queueCount = 4;
        pQueueFamilyProperties[0].timestampValidBits = 64;
        pQueueFamilyProperties[0].minImageTransferGranularity = {1, 1, 1};
        *pQueueFamilyPropertyCount = 1;
    }
}

void mali_vkGetPhysicalDeviceMemoryProperties(void *physicalDevice,
                                              VkPhysicalDeviceMemoryPropertiesLocal *pMemoryProperties) {
    (void)physicalDevice;
    if (!pMemoryProperties) return;
    std::memset(pMemoryProperties, 0, sizeof(*pMemoryProperties));
    pMemoryProperties->memoryHeapCount = 1;
    pMemoryProperties->memoryHeaps[0].size = 2ULL * 1024ULL * 1024ULL * 1024ULL;
    pMemoryProperties->memoryHeaps[0].flags = 1U;
    pMemoryProperties->memoryTypeCount = 1;
    pMemoryProperties->memoryTypes[0].propertyFlags = 0x7U;
    pMemoryProperties->memoryTypes[0].heapIndex = 0;
}

int32_t mali_vkCreateDevice(void *physicalDevice, const void *pCreateInfo,
                            const void *pAllocator, void **pDevice) {
    (void)physicalDevice;
    (void)pCreateInfo;
    (void)pAllocator;
    if (!pDevice) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    const MaliKbaseBackendOps *ops = activeBackend();
    if (!ops || !ops->open_mali || !ops->ioctl_mali) {
        return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    }
    int fd = ops->open_mali("/dev/mali0", O_RDWR | O_CLOEXEC, 0);
    if (fd < 0) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;

    struct kbase_ioctl_version_check vc = {1, 21};
    if (ops->ioctl_mali(fd, KBASE_IOCTL_VERSION_CHECK, &vc) != 0) {
        ops->close_mali(fd);
        return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    }
    struct kbase_ioctl_set_flags sf = {0};
    ops->ioctl_mali(fd, KBASE_IOCTL_SET_FLAGS, &sf);

    union kbase_ioctl_cs_get_glb_iface glb = {};
    ops->ioctl_mali(fd, KBASE_IOCTL_CS_GET_GLB_IFACE, &glb);

    auto *dev = new MaliVkDevice();
    dev->mali_fd = fd;
    dev->default_queue.device = dev;
    *pDevice = dev;
    return VK_SUCCESS_LOCAL;
}

void mali_vkDestroyDevice(void *device, const void *pAllocator) {
    (void)pAllocator;
    auto *dev = static_cast<MaliVkDevice *>(device);
    if (!dev) return;
    const MaliKbaseBackendOps *ops = activeBackend();
    if (dev->ring_host_ptr && dev->ring_size > 0) {
        if (ops && ops->munmap_mali) {
            ops->munmap_mali(dev->ring_host_ptr, dev->ring_size);
        } else {
            munmap(dev->ring_host_ptr, dev->ring_size);
        }
        dev->ring_host_ptr = nullptr;
        dev->ring_size = 0;
    }
    if (dev->mali_fd >= 0 && ops && ops->close_mali) {
        ops->close_mali(dev->mali_fd);
    }
    delete dev;
}

void mali_vkGetDeviceQueue(void *device, uint32_t queueFamilyIndex, uint32_t queueIndex, void **pQueue) {
    auto *dev = static_cast<MaliVkDevice *>(device);
    if (!dev || !pQueue) return;
    dev->default_queue.family_index = queueFamilyIndex;
    dev->default_queue.queue_index = queueIndex;
    *pQueue = &dev->default_queue;
}

int32_t mali_vkDeviceWaitIdle(void *device) {
    (void)device;
    return VK_SUCCESS_LOCAL;
}

int32_t mali_vkQueueWaitIdle(void *queue) {
    (void)queue;
    return VK_SUCCESS_LOCAL;
}

int32_t mali_vkCreateShaderModule(void *device, const VkShaderModuleCreateInfoLocal *pCreateInfo,
                                  const void *pAllocator, uint64_t *pShaderModule) {
    (void)device;
    (void)pAllocator;
    if (!pCreateInfo || !pShaderModule || pCreateInfo->codeSize == 0 || !pCreateInfo->pCode) {
        return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    }
    auto *sm = new MaliVkShaderModule();
    sm->code_size = pCreateInfo->codeSize;
    uint64_t h = 14695981039346656037ULL;
    const auto *bytes = reinterpret_cast<const uint8_t *>(pCreateInfo->pCode);
    for (size_t i = 0; i < pCreateInfo->codeSize; ++i) {
        h ^= bytes[i];
        h *= 1099511628211ULL;
    }
    sm->spirv_hash = h;
    *pShaderModule = reinterpret_cast<uint64_t>(sm);
    return VK_SUCCESS_LOCAL;
}

void mali_vkDestroyShaderModule(void *device, uint64_t shaderModule, const void *pAllocator) {
    (void)device;
    (void)pAllocator;
    delete reinterpret_cast<MaliVkShaderModule *>(shaderModule);
}

int32_t mali_vkCreatePipelineLayout(void *device, const void *pCreateInfo,
                                    const void *pAllocator, uint64_t *pPipelineLayout) {
    (void)device;
    (void)pCreateInfo;
    (void)pAllocator;
    if (!pPipelineLayout) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    *pPipelineLayout = reinterpret_cast<uint64_t>(new MaliVkPipelineLayout());
    return VK_SUCCESS_LOCAL;
}

void mali_vkDestroyPipelineLayout(void *device, uint64_t pipelineLayout, const void *pAllocator) {
    (void)device;
    (void)pAllocator;
    delete reinterpret_cast<MaliVkPipelineLayout *>(pipelineLayout);
}

int32_t mali_vkCreateComputePipelines(void *device, uint64_t pipelineCache, uint32_t createInfoCount,
                                      const VkComputePipelineCreateInfoLocal *pCreateInfos,
                                      const void *pAllocator, uint64_t *pPipelines) {
    (void)device;
    (void)pipelineCache;
    (void)pAllocator;
    if (!pCreateInfos || !pPipelines || createInfoCount == 0) {
        return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    }
    for (uint32_t i = 0; i < createInfoCount; ++i) {
        auto *pipe = new MaliVkComputePipeline();
        auto *sm = reinterpret_cast<MaliVkShaderModule *>(pCreateInfos[i].stage.module);
        if (sm) {
            pipe->shader_hash = sm->spirv_hash;
            pipe->code_size = sm->code_size;
        }
        pPipelines[i] = reinterpret_cast<uint64_t>(pipe);
    }
    return VK_SUCCESS_LOCAL;
}

void mali_vkDestroyPipeline(void *device, uint64_t pipeline, const void *pAllocator) {
    (void)device;
    (void)pAllocator;
    delete reinterpret_cast<MaliVkComputePipeline *>(pipeline);
}

int32_t mali_vkCreateCommandPool(void *device, const void *pCreateInfo,
                                 const void *pAllocator, uint64_t *pCommandPool) {
    (void)pCreateInfo;
    (void)pAllocator;
    auto *dev = static_cast<MaliVkDevice *>(device);
    if (!dev || !pCommandPool) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    auto *pool = new MaliVkCommandPool();
    pool->device = dev;
    *pCommandPool = reinterpret_cast<uint64_t>(pool);
    return VK_SUCCESS_LOCAL;
}

void mali_vkDestroyCommandPool(void *device, uint64_t commandPool, const void *pAllocator) {
    (void)device;
    (void)pAllocator;
    delete reinterpret_cast<MaliVkCommandPool *>(commandPool);
}

int32_t mali_vkAllocateCommandBuffers(void *device, const VkCommandBufferAllocateInfoLocal *pAllocateInfo,
                                      void **pCommandBuffers) {
    auto *dev = static_cast<MaliVkDevice *>(device);
    if (!dev || !pAllocateInfo || !pCommandBuffers) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    for (uint32_t i = 0; i < pAllocateInfo->commandBufferCount; ++i) {
        auto *cb = new MaliVkCommandBuffer();
        cb->device = dev;
        pCommandBuffers[i] = cb;
    }
    return VK_SUCCESS_LOCAL;
}

void mali_vkFreeCommandBuffers(void *device, uint64_t commandPool, uint32_t commandBufferCount,
                               void *const *pCommandBuffers) {
    (void)device;
    (void)commandPool;
    if (!pCommandBuffers) return;
    for (uint32_t i = 0; i < commandBufferCount; ++i) {
        delete static_cast<MaliVkCommandBuffer *>(pCommandBuffers[i]);
    }
}

int32_t mali_vkBeginCommandBuffer(void *commandBuffer, const void *pBeginInfo) {
    (void)pBeginInfo;
    auto *cb = static_cast<MaliVkCommandBuffer *>(commandBuffer);
    if (!cb) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    cb->recorded = false;
    return VK_SUCCESS_LOCAL;
}

void mali_vkCmdBindPipeline(void *commandBuffer, uint32_t pipelineBindPoint, uint64_t pipeline) {
    (void)pipelineBindPoint;
    auto *cb = static_cast<MaliVkCommandBuffer *>(commandBuffer);
    if (!cb) return;
    cb->bound_pipeline = reinterpret_cast<MaliVkComputePipeline *>(pipeline);
}

void mali_vkCmdDispatch(void *commandBuffer, uint32_t gx, uint32_t gy, uint32_t gz) {
    auto *cb = static_cast<MaliVkCommandBuffer *>(commandBuffer);
    if (!cb) return;
    cb->dispatch_x = gx;
    cb->dispatch_y = gy;
    cb->dispatch_z = gz;
}

int32_t mali_vkEndCommandBuffer(void *commandBuffer) {
    auto *cb = static_cast<MaliVkCommandBuffer *>(commandBuffer);
    if (!cb) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    cb->recorded = true;
    return VK_SUCCESS_LOCAL;
}

int32_t mali_vkQueueSubmit(void *queue, uint32_t submitCount, const VkSubmitInfoLocal *pSubmits, uint64_t fence) {
    (void)fence;
    auto *q = static_cast<MaliVkQueue *>(queue);
    if (!q || !q->device) return VK_ERROR_DEVICE_LOST_LOCAL;
    // Emit non-empty Valhall CSF packets into the mapped ring buffer before kicking the doorbell.
    if (!q->device->csf_queue_ready) {
        if (mali_vulkan_icd_exercise_csf_queue(q->device) != 0) {
            return VK_ERROR_DEVICE_LOST_LOCAL;
        }
    }
    if (q->device->ring_host_ptr && q->device->ring_size >= 64) {
        auto *ring64 = reinterpret_cast<uint64_t *>(q->device->ring_host_ptr);
        uint64_t shader_tag = 0x56414c48414c4cULL;
        uint32_t gx = 1, gy = 1, gz = 1;
        if (pSubmits && submitCount > 0 && pSubmits[0].commandBufferCount > 0 && pSubmits[0].pCommandBuffers) {
            auto *cb = static_cast<MaliVkCommandBuffer *>(pSubmits[0].pCommandBuffers[0]);
            if (cb) {
                if (cb->bound_pipeline && cb->bound_pipeline->shader_hash) {
                    shader_tag = cb->bound_pipeline->shader_hash;
                }
                if (cb->dispatch_x) gx = cb->dispatch_x;
                if (cb->dispatch_y) gy = cb->dispatch_y;
                if (cb->dispatch_z) gz = cb->dispatch_z;
            }
        }
        // Valhall CSF command stream packet sequence: MOVE48_NP (0x01), RUN_COMPUTE (0x04), FLUSH_CACHE2 (0x24).
        ring64[0] = (0x01ULL << 56) | (shader_tag & 0x0000ffffffffffffULL);
        ring64[1] = (0x04ULL << 56) | (static_cast<uint64_t>(gx) << 32) | (static_cast<uint64_t>(gy) << 16) | gz;
        ring64[2] = (0x24ULL << 56) | 0x0000000000000011ULL;
    }
    if (mali_vulkan_icd_exercise_csf_queue(q->device) != 0) {
        return VK_ERROR_DEVICE_LOST_LOCAL;
    }
    return VK_SUCCESS_LOCAL;
}

} // namespace mali_vk_icd

extern "C" int mali_vulkan_icd_exercise_csf_queue(void *vk_device) {
    auto *dev = static_cast<mali_vk_icd::MaliVkDevice *>(vk_device);
    const MaliKbaseBackendOps *ops = mali_vk_icd::activeBackend();
    if (!dev || dev->mali_fd < 0 || !ops || !ops->ioctl_mali) {
        return -1;
    }

    if (!dev->csf_queue_ready) {
        union kbase_ioctl_mem_alloc ma = {};
        ma.in.va_pages = 4;
        ma.in.commit_pages = 4;
        ma.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR |
                      BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA;
        if (ops->ioctl_mali(dev->mali_fd, KBASE_IOCTL_MEM_ALLOC, &ma) != 0 || ma.out.gpu_va == 0) {
            return -2;
        }
        dev->ring_gpu_va = ma.out.gpu_va;
        dev->ring_size = 4096U;
        if (ops->mmap_mali) {
            void *mapped = ops->mmap_mali(nullptr, dev->ring_size, PROT_READ | PROT_WRITE,
                                          MAP_SHARED, dev->mali_fd, static_cast<int64_t>(dev->ring_gpu_va));
            if (mapped && mapped != MAP_FAILED) {
                dev->ring_host_ptr = static_cast<uint8_t *>(mapped);
            }
        }

        struct kbase_ioctl_cs_queue_register qr = {};
        qr.buffer_gpu_addr = dev->ring_gpu_va;
        qr.buffer_size = 4096;
        qr.priority = 1;
        if (ops->ioctl_mali(dev->mali_fd, KBASE_IOCTL_CS_QUEUE_REGISTER, &qr) != 0) {
            return -3;
        }

        union kbase_ioctl_cs_queue_group_create_1_6 cg = {};
        cg.in.tiler_mask = 1;
        cg.in.fragment_mask = 1;
        cg.in.compute_mask = 1;
        cg.in.cs_min = 1;
        cg.in.priority = 1;
        if (ops->ioctl_mali(dev->mali_fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE, &cg) != 0) {
            return -4;
        }
        dev->csg_handle = cg.out.group_handle;
        dev->csf_queue_ready = true;
    }

    struct kbase_ioctl_cs_queue_kick kick = {};
    kick.buffer_gpu_addr = dev->ring_gpu_va;
    if (ops->ioctl_mali(dev->mali_fd, KBASE_IOCTL_CS_QUEUE_KICK, &kick) != 0) {
        return -5;
    }
    return 0;
}
