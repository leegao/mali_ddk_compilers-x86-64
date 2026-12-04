#include "mali_vulkan_icd_surface.h"
#include "runtime_config.hpp"
#include "mali_vulkan_aapcs64_trampolines.h"
#include "mali_vulkan_guest_bootstrap.h"
#include <mutex>
#include <vector>
#include "mali_bionic_runtime_abi.h"
#include "aot_so_profiler.hpp"
#include "crash_diagnostics.hpp"
#include "jit_fallback_session.hpp"
#include "plt_dispatch_registry.hpp"
#include "mali_kbase_uapi.h"
#include "elf64_image.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

#ifndef MALI_VK_BACKEND_MODE
#define MALI_VK_BACKEND_MODE MALI_VK_BACKEND_KBASE_EMU_DIRECT
#endif

namespace {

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

// Matches Khronos ICD loader's `VkIcdSurfaceHeadless` (platform = VK_ICD_WSI_PLATFORM_HEADLESS = 12)
struct VkIcdSurfaceHeadlessLocal {
    uint32_t platform;
    uint32_t magic;
};

const MaliKbaseBackendOps *g_registered_ops = nullptr;
MaliVulkanLiftedDispatchFn g_lifted_dispatch = nullptr;

std::atomic<uint64_t> g_wsi_surfaces{0};
std::atomic<uint64_t> g_wsi_swapchains{0};
std::atomic<uint64_t> g_wsi_acquires{0};
std::atomic<uint64_t> g_wsi_presents{0};

int posix_open_mali(const char *path, int flags, unsigned int mode) {
    return ::open(path, flags, mode);
}
int posix_close_mali(int fd) { return ::close(fd); }
int posix_ioctl_mali(int fd, unsigned long req, void *arg) { return ::ioctl(fd, req, arg); }
void *posix_mmap_mali(void *addr, size_t len, int prot, int flags, int fd, int64_t off) {
    return ::mmap(addr, len, prot, flags, fd, static_cast<off_t>(off));
}
int posix_munmap_mali(void *addr, size_t len) { return ::munmap(addr, len); }

const MaliKbaseBackendOps g_posix_uapi_ops = {
    MALI_KBASE_BACKEND_ABI_VERSION,
    "posix-uapi-passthrough",
    posix_open_mali,
    posix_close_mali,
    posix_ioctl_mali,
    posix_mmap_mali,
    posix_munmap_mali,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
};

const MaliKbaseBackendOps *activeBackend() {
    if (g_registered_ops) {
        return g_registered_ops;
    }
#if MALI_VK_BACKEND_MODE == MALI_VK_BACKEND_KBASE_EMU_DIRECT
    return mali_kbase_backend_default_ops();
#else
    return &g_posix_uapi_ops;
#endif
}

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
    (void)physicalDevice; (void)format;
    if (!pFormatProperties) return;
    auto *fp = static_cast<uint32_t *>(pFormatProperties);
    // SAMPLED_IMAGE | COLOR_ATTACHMENT | COLOR_ATTACHMENT_BLEND | DEPTH_STENCIL_ATTACHMENT |
    // BLIT_SRC | BLIT_DST | SAMPLED_IMAGE_FILTER_LINEAR | TRANSFER_SRC | TRANSFER_DST
    constexpr uint32_t kImageFlags = 0x0000DC81U | 0x00000300U | 0x00000080U;
    fp[0] = kImageFlags; // linearTilingFeatures
    fp[1] = kImageFlags; // optimalTilingFeatures
    fp[2] = 0x0000007CU; // bufferFeatures (VERTEX/UNIFORM/STORAGE_TEXEL)
}

int32_t mali_vkGetPhysicalDeviceImageFormatProperties(void *physicalDevice, uint32_t format, uint32_t type,
                                                      uint32_t tiling, uint32_t usage, uint32_t flags,
                                                      void *pImageFormatProperties) {
    (void)physicalDevice; (void)format; (void)type; (void)tiling; (void)usage; (void)flags;
    if (pImageFormatProperties) std::memset(pImageFormatProperties, 0, 32);
    return VK_SUCCESS_LOCAL;
}

void mali_vkGetPhysicalDeviceSparseImageFormatProperties(void *physicalDevice, uint32_t format, uint32_t type,
                                                         uint32_t samples, uint32_t usage, uint32_t tiling,
                                                         uint32_t *pPropertyCount, void *pProperties) {
    (void)physicalDevice; (void)format; (void)type; (void)samples; (void)usage; (void)tiling; (void)pProperties;
    if (pPropertyCount) *pPropertyCount = 0;
}

int32_t mali_vkEnumerateDeviceLayerProperties(void *physicalDevice, uint32_t *pPropertyCount, void *pProperties) {
    (void)physicalDevice; (void)pProperties;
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
        pQueueFamilyProperties[0].queueFlags = 0x7U; // GRAPHICS | COMPUTE | TRANSFER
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
    pMemoryProperties->memoryHeaps[0].flags = 1U; // DEVICE_LOCAL
    pMemoryProperties->memoryTypeCount = 1;
    pMemoryProperties->memoryTypes[0].propertyFlags = 0x7U; // DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT
    pMemoryProperties->memoryTypes[0].heapIndex = 0;
}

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
    surf->platform = 12U; // VK_ICD_WSI_PLATFORM_HEADLESS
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
        {44U, 0U}, // VK_FORMAT_B8G8R8A8_UNORM, SRGB_NONLINEAR
        {37U, 0U}, // VK_FORMAT_R8G8B8A8_UNORM, SRGB_NONLINEAR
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
        pModes[0] = 2U; // VK_PRESENT_MODE_FIFO_KHR
        *pModeCount = 1;
    }
    return VK_SUCCESS_LOCAL;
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
    if (g_lifted_dispatch && pCreateInfo) {
        using CreateImageFn = int32_t (*)(void *, const VkImageCreateInfoLocal *, const void *, uint64_t *);
        using GetImgMemReqFn = void (*)(void *, uint64_t, VkMemoryRequirementsLocal *);
        using AllocMemFn = int32_t (*)(void *, const VkMemoryAllocateInfoLocal *, const void *, uint64_t *);
        using BindImgMemFn = int32_t (*)(void *, uint64_t, uint64_t, uint64_t);
        auto fn_ci = reinterpret_cast<CreateImageFn>(g_lifted_dispatch(device, "vkCreateImage"));
        auto fn_mr = reinterpret_cast<GetImgMemReqFn>(g_lifted_dispatch(device, "vkGetImageMemoryRequirements"));
        auto fn_am = reinterpret_cast<AllocMemFn>(g_lifted_dispatch(device, "vkAllocateMemory"));
        auto fn_bm = reinterpret_cast<BindImgMemFn>(g_lifted_dispatch(device, "vkBindImageMemory"));
        if (fn_ci && fn_mr && fn_am && fn_bm) {
            sc->owns_lifted_images = true;
            for (uint32_t i = 0; i < sc->image_count; ++i) {
                VkImageCreateInfoLocal ici{};
                ici.sType = 14U; /* VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO */
                ici.imageType = 1U; /* VK_IMAGE_TYPE_2D */
                ici.format = pCreateInfo->imageFormat ? pCreateInfo->imageFormat : 44U;
                ici.extentWidth = sc->extent.width ? sc->extent.width : 500U;
                ici.extentHeight = sc->extent.height ? sc->extent.height : 500U;
                ici.extentDepth = 1U;
                ici.mipLevels = 1U;
                ici.arrayLayers = pCreateInfo->imageArrayLayers ? pCreateInfo->imageArrayLayers : 1U;
                ici.samples = 1U; /* VK_SAMPLE_COUNT_1_BIT */
                ici.tiling = 0U;  /* VK_IMAGE_TILING_OPTIMAL */
                ici.usage = pCreateInfo->imageUsage ? pCreateInfo->imageUsage : 0x10U;
                ici.sharingMode = 0U;
                ici.initialLayout = 0U;
                uint64_t img = 0;
                if (fn_ci(device, &ici, nullptr, &img) == 0 && img != 0) {
                    VkMemoryRequirementsLocal mr{};
                    fn_mr(device, img, &mr);
                    VkMemoryAllocateInfoLocal mai{};
                    mai.sType = 5U; /* VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO */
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
    if (sc->owns_lifted_images && g_lifted_dispatch) {
        void *dev = device ? device : sc->lifted_device;
        using DestroyImageFn = void (*)(void *, uint64_t, const void *);
        using FreeMemFn = void (*)(void *, uint64_t, const void *);
        auto fn_di = reinterpret_cast<DestroyImageFn>(g_lifted_dispatch(dev, "vkDestroyImage"));
        auto fn_fm = reinterpret_cast<FreeMemFn>(g_lifted_dispatch(dev, "vkFreeMemory"));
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
    if (g_lifted_dispatch && (fence != 0 || semaphore != 0)) {
        void *dev = device ? device : sc->lifted_device;
        using GetQueueFn = void (*)(void *, uint32_t, uint32_t, void **);
        using QueueSubmitFn = int32_t (*)(void *, uint32_t, const VkSubmitInfoLocal *, uint64_t);
        auto fn_gq = reinterpret_cast<GetQueueFn>(g_lifted_dispatch(dev, "vkGetDeviceQueue"));
        auto fn_qs = reinterpret_cast<QueueSubmitFn>(g_lifted_dispatch(dev, "vkQueueSubmit"));
        if (fn_gq && fn_qs) {
            void *q = nullptr;
            fn_gq(dev, 0, 0, &q);
            if (q) {
                if (semaphore != 0) {
                    VkSubmitInfoLocal si{};
                    si.sType = 4U; /* VK_STRUCTURE_TYPE_SUBMIT_INFO */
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
    if (!g_lifted_dispatch) {
        auto *q = static_cast<MaliVkQueue *>(queue);
        if (!q->device) return VK_ERROR_DEVICE_LOST_LOCAL;
        // Drive a real CSF doorbell kick into the backend on every presented frame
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
        // Valhall CSF command stream packet sequence: MOVE48_NP (0x01), RUN_COMPUTE (0x04), FLUSH_CACHE2 (0x24)
        ring64[0] = (0x01ULL << 56) | (shader_tag & 0x0000ffffffffffffULL);
        ring64[1] = (0x04ULL << 56) | (static_cast<uint64_t>(gx) << 32) | (static_cast<uint64_t>(gy) << 16) | gz;
        ring64[2] = (0x24ULL << 56) | 0x0000000000000011ULL;
    }
    if (mali_vulkan_icd_exercise_csf_queue(q->device) != 0) {
        return VK_ERROR_DEVICE_LOST_LOCAL;
    }
    return VK_SUCCESS_LOCAL;
}




void *mali_vkGetDeviceProcAddr(void *device, const char *pName) {
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<void *>(&mali_vkGetDeviceProcAddr);
    // Keep VK_KHR_swapchain native even when guest AAPCS64 trampolines are bound.
    if (std::strcmp(pName, "vkCreateSwapchainKHR") == 0) return reinterpret_cast<void *>(&mali_vkCreateSwapchainKHR);
    if (std::strcmp(pName, "vkDestroySwapchainKHR") == 0) return reinterpret_cast<void *>(&mali_vkDestroySwapchainKHR);
    if (std::strcmp(pName, "vkGetSwapchainImagesKHR") == 0) return reinterpret_cast<void *>(&mali_vkGetSwapchainImagesKHR);
    if (std::strcmp(pName, "vkAcquireNextImageKHR") == 0) return reinterpret_cast<void *>(&mali_vkAcquireNextImageKHR);
    if (std::strcmp(pName, "vkQueuePresentKHR") == 0) return reinterpret_cast<void *>(&mali_vkQueuePresentKHR);

    // Delegate core device commands to lifted guest trampolines first when bound.
    if (g_lifted_dispatch && !mali_vulkan_icd_is_native_wsi_command(pName)) {
        if (void *lifted = g_lifted_dispatch(device, pName)) return lifted;
    }
    if (std::strcmp(pName, "vkDestroyDevice") == 0) return reinterpret_cast<void *>(&mali_vkDestroyDevice);
    if (std::strcmp(pName, "vkGetDeviceQueue") == 0) return reinterpret_cast<void *>(&mali_vkGetDeviceQueue);
    if (std::strcmp(pName, "vkDeviceWaitIdle") == 0) return reinterpret_cast<void *>(&mali_vkDeviceWaitIdle);
    if (std::strcmp(pName, "vkQueueWaitIdle") == 0) return reinterpret_cast<void *>(&mali_vkQueueWaitIdle);
    if (std::strcmp(pName, "vkCreateShaderModule") == 0) return reinterpret_cast<void *>(&mali_vkCreateShaderModule);
    if (std::strcmp(pName, "vkDestroyShaderModule") == 0) return reinterpret_cast<void *>(&mali_vkDestroyShaderModule);
    if (std::strcmp(pName, "vkCreatePipelineLayout") == 0) return reinterpret_cast<void *>(&mali_vkCreatePipelineLayout);
    if (std::strcmp(pName, "vkDestroyPipelineLayout") == 0) return reinterpret_cast<void *>(&mali_vkDestroyPipelineLayout);
    if (std::strcmp(pName, "vkCreateComputePipelines") == 0) return reinterpret_cast<void *>(&mali_vkCreateComputePipelines);
    if (std::strcmp(pName, "vkDestroyPipeline") == 0) return reinterpret_cast<void *>(&mali_vkDestroyPipeline);
    if (std::strcmp(pName, "vkCreateCommandPool") == 0) return reinterpret_cast<void *>(&mali_vkCreateCommandPool);
    if (std::strcmp(pName, "vkDestroyCommandPool") == 0) return reinterpret_cast<void *>(&mali_vkDestroyCommandPool);
    if (std::strcmp(pName, "vkAllocateCommandBuffers") == 0) return reinterpret_cast<void *>(&mali_vkAllocateCommandBuffers);
    if (std::strcmp(pName, "vkFreeCommandBuffers") == 0) return reinterpret_cast<void *>(&mali_vkFreeCommandBuffers);
    if (std::strcmp(pName, "vkBeginCommandBuffer") == 0) return reinterpret_cast<void *>(&mali_vkBeginCommandBuffer);
    if (std::strcmp(pName, "vkCmdBindPipeline") == 0) return reinterpret_cast<void *>(&mali_vkCmdBindPipeline);
    if (std::strcmp(pName, "vkCmdDispatch") == 0) return reinterpret_cast<void *>(&mali_vkCmdDispatch);
    if (std::strcmp(pName, "vkEndCommandBuffer") == 0) return reinterpret_cast<void *>(&mali_vkEndCommandBuffer);
    if (std::strcmp(pName, "vkQueueSubmit") == 0) return reinterpret_cast<void *>(&mali_vkQueueSubmit);
    return nullptr;
}

} // namespace

extern "C" {

int mali_vulkan_icd_register_backend(const MaliKbaseBackendOps *ops) {
    if (ops && ops->abi_version != MALI_KBASE_BACKEND_ABI_VERSION) {
        return -1;
    }
    g_registered_ops = ops;
    return 0;
}

void mali_vulkan_icd_bind_lifted_dispatch(MaliVulkanLiftedDispatchFn fn) {
    g_lifted_dispatch = fn;
}

const MaliKbaseBackendOps *mali_vulkan_icd_active_backend_ops(void) {
    return activeBackend();
}

int mali_vulkan_icd_get_backend_mode(void) {
    return MALI_VK_BACKEND_MODE;
}

void mali_vulkan_icd_get_wsi_stats(MaliVulkanWsiStats *out_stats) {
    if (!out_stats) return;
    out_stats->surfaces_created = g_wsi_surfaces.load(std::memory_order_relaxed);
    out_stats->swapchains_created = g_wsi_swapchains.load(std::memory_order_relaxed);
    out_stats->images_acquired = g_wsi_acquires.load(std::memory_order_relaxed);
    out_stats->presents_completed = g_wsi_presents.load(std::memory_order_relaxed);
}

void mali_vulkan_icd_reset_wsi_stats(void) {
    g_wsi_surfaces.store(0, std::memory_order_relaxed);
    g_wsi_swapchains.store(0, std::memory_order_relaxed);
    g_wsi_acquires.store(0, std::memory_order_relaxed);
    g_wsi_presents.store(0, std::memory_order_relaxed);
}

int mali_vulkan_icd_discover_guest_surface(const char *ddk_so_path,
                                           MaliVulkanGuestSurfaceInfo *out_info) {
    if (!ddk_so_path || !out_info) return -1;
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->backend_mode = MALI_VK_BACKEND_MODE;

    mali_bionic::elf::Elf64Image img;
    std::string err;
    if (!mali_bionic::elf::Elf64Image::loadFromFile(ddk_so_path, img, err)) {
        return -2;
    }
    mali_bionic::elf::MaliHalDiscovery hal;
    mali_bionic::elf::discoverMaliHalEntries(img, hal);
    out_info->total_vk_entrypoints = static_cast<uint32_t>(hal.vk_dispatch_entries.size());
    for (const auto &[name, addr] : hal.vk_dispatch_entries) {
        if (name == "vkCreateInstance") out_info->vk_create_instance_vaddr = addr;
        else if (name == "vkCreateDevice") out_info->vk_create_device_vaddr = addr;
        else if (name == "vkQueueSubmit") out_info->vk_queue_submit_vaddr = addr;
    }
    return 0;
}

int mali_vulkan_icd_exercise_csf_queue(void *vk_device) {
    auto *dev = static_cast<MaliVkDevice *>(vk_device);
    const MaliKbaseBackendOps *ops = activeBackend();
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

int32_t mali_vkCreateDevice_lifted_wrapper(void *physicalDevice,
                                           const VkDeviceCreateInfoLocal *pCreateInfo,
                                           const void *pAllocator, void **pDevice) {
    using CreateDevFn = int32_t (*)(void *, const VkDeviceCreateInfoLocal *, const void *, void **);
    void *raw = g_lifted_dispatch ? g_lifted_dispatch(physicalDevice, "vkCreateDevice") : nullptr;
    if (!raw) {
        return mali_vkCreateDevice(physicalDevice, pCreateInfo, pAllocator, pDevice);
    }
    auto fn = reinterpret_cast<CreateDevFn>(raw);
    if (!pCreateInfo || pCreateInfo->enabledExtensionCount == 0 || !pCreateInfo->ppEnabledExtensionNames) {
        return fn(physicalDevice, pCreateInfo, pAllocator, pDevice);
    }
    VkDeviceCreateInfoLocal filtered = *pCreateInfo;
    std::vector<const char *> kept;
    kept.reserve(pCreateInfo->enabledExtensionCount);
    for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i) {
        const char *ext = pCreateInfo->ppEnabledExtensionNames[i];
        if (ext && std::strcmp(ext, "VK_KHR_swapchain") != 0) {
            kept.push_back(ext);
        }
    }
    filtered.enabledExtensionCount = static_cast<uint32_t>(kept.size());
    filtered.ppEnabledExtensionNames = kept.empty() ? nullptr : kept.data();
    return fn(physicalDevice, &filtered, pAllocator, pDevice);
}

bool isHostOnlyWsiInstanceExt(const char *ext) {
    if (!ext) return false;
    return std::strcmp(ext, "VK_KHR_display") == 0 ||
           std::strcmp(ext, "VK_EXT_headless_surface") == 0 ||
           std::strcmp(ext, "VK_KHR_xcb_surface") == 0 ||
           std::strcmp(ext, "VK_KHR_xlib_surface") == 0 ||
           std::strcmp(ext, "VK_KHR_wayland_surface") == 0;
}

int32_t mali_vkCreateInstance_lifted_wrapper(const VkInstanceCreateInfoLocal *pCreateInfo,
                                             const void *pAllocator, void **pInstance) {
    using CreateInstFn = int32_t (*)(const VkInstanceCreateInfoLocal *, const void *, void **);
    void *raw = g_lifted_dispatch ? g_lifted_dispatch(nullptr, "vkCreateInstance") : nullptr;
    if (!raw) {
        return mali_vkCreateInstance(pCreateInfo, pAllocator, pInstance);
    }
    auto fn = reinterpret_cast<CreateInstFn>(raw);
    if (!pCreateInfo || pCreateInfo->enabledExtensionCount == 0 || !pCreateInfo->ppEnabledExtensionNames) {
        return fn(pCreateInfo, pAllocator, pInstance);
    }
    VkInstanceCreateInfoLocal filtered = *pCreateInfo;
    std::vector<const char *> kept;
    kept.reserve(pCreateInfo->enabledExtensionCount);
    for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i) {
        const char *ext = pCreateInfo->ppEnabledExtensionNames[i];
        if (!isHostOnlyWsiInstanceExt(ext)) {
            kept.push_back(ext);
        }
    }
    filtered.enabledExtensionCount = static_cast<uint32_t>(kept.size());
    filtered.ppEnabledExtensionNames = kept.empty() ? nullptr : kept.data();
    return fn(&filtered, pAllocator, pInstance);
}

std::once_flag g_auto_bootstrap_once;
void ensureLiftedGuestAutoBootstrapped() {
    const auto rcfg_auto = mali_bionic::RuntimeConfig::fromEnvironment();
    if (rcfg_auto.vulkan_icd_auto_bootstrap_override == 0) {
        return;
    }
#if !(defined(MALI_VULKAN_ICD_HAS_LIFTED_AOT) && MALI_VULKAN_ICD_HAS_LIFTED_AOT)
    if (!rcfg_auto.vulkan_icd_auto_bootstrap) {
        return;
    }
#endif
    std::call_once(g_auto_bootstrap_once, [&rcfg_auto]() {
        if (g_lifted_dispatch != nullptr) return;
        const char *ddk_path = rcfg_auto.vulkan_icd_ddk_so.empty() ? nullptr : rcfg_auto.vulkan_icd_ddk_so.c_str();
        if (!ddk_path || !ddk_path[0]) {
#ifdef MALI_VULKAN_ICD_DDK_SO_DEFAULT
            if (MALI_VULKAN_ICD_DDK_SO_DEFAULT[0] != '\0' && ::access(MALI_VULKAN_ICD_DDK_SO_DEFAULT, R_OK) == 0) {
                ddk_path = MALI_VULKAN_ICD_DDK_SO_DEFAULT;
            }
#endif
        }
        if (!ddk_path || !ddk_path[0]) {
            ddk_path = "ddk/libGLES_mali.so";
        }
        MaliVulkanGuestBootstrapResult res{};
        if (mali_vulkan_icd_init_lifted_guest(ddk_path, &res) == 0 && res.ok) {
            mali_vulkan_icd_bind_default_aapcs64_trampolines();
        }
    });
}

int32_t vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion) {
    ensureLiftedGuestAutoBootstrapped();
    if (!pSupportedVersion) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    if (*pSupportedVersion > 5U) *pSupportedVersion = 5U;
    return VK_SUCCESS_LOCAL;
}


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

constexpr uint64_t kVirtualDisplayHandle = 0xD1500001ULL;
constexpr uint64_t kVirtualDisplayModeHandle = 0xD1500002ULL;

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

void *vk_icdGetInstanceProcAddr(void *instance, const char *pName) {
    ensureLiftedGuestAutoBootstrapped();
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) return reinterpret_cast<void *>(&vk_icdGetInstanceProcAddr);
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<void *>(&mali_vkGetDeviceProcAddr);
    if (std::strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) {
        return reinterpret_cast<void *>(&mali_vkEnumerateInstanceExtensionProperties);
    }
    if (std::strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0) {
        return reinterpret_cast<void *>(&mali_vkEnumerateDeviceExtensionProperties);
    }
    if (g_lifted_dispatch && std::strcmp(pName, "vkCreateInstance") == 0) {
        return reinterpret_cast<void *>(&mali_vkCreateInstance_lifted_wrapper);
    }
    if (g_lifted_dispatch && std::strcmp(pName, "vkCreateDevice") == 0) {
        return reinterpret_cast<void *>(&mali_vkCreateDevice_lifted_wrapper);
    }
    // Delegate core instance/device commands to lifted guest trampolines first when bound,
    // while keeping VK_EXT_headless_surface, VK_KHR_display, and VK_KHR_swapchain native below.
    if (g_lifted_dispatch && !mali_vulkan_icd_is_native_wsi_command(pName)) {
        if (void *lifted = g_lifted_dispatch(instance, pName)) return lifted;
    }
    if (std::strcmp(pName, "vkEnumerateInstanceVersion") == 0) return reinterpret_cast<void *>(&mali_vkEnumerateInstanceVersion);
    if (std::strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) return reinterpret_cast<void *>(&mali_vkEnumerateInstanceExtensionProperties);
    if (std::strcmp(pName, "vkCreateInstance") == 0) return reinterpret_cast<void *>(&mali_vkCreateInstance);
    if (std::strcmp(pName, "vkDestroyInstance") == 0) return reinterpret_cast<void *>(&mali_vkDestroyInstance);
    if (std::strcmp(pName, "vkEnumeratePhysicalDevices") == 0) return reinterpret_cast<void *>(&mali_vkEnumeratePhysicalDevices);
    if (std::strcmp(pName, "vkGetPhysicalDeviceProperties") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceProperties);
    if (std::strcmp(pName, "vkGetPhysicalDeviceFormatProperties") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceFormatProperties);
    if (std::strcmp(pName, "vkGetPhysicalDeviceImageFormatProperties") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceImageFormatProperties);
    if (std::strcmp(pName, "vkGetPhysicalDeviceSparseImageFormatProperties") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceSparseImageFormatProperties);
    if (std::strcmp(pName, "vkEnumerateDeviceLayerProperties") == 0) return reinterpret_cast<void *>(&mali_vkEnumerateDeviceLayerProperties);
    if (std::strcmp(pName, "vkGetPhysicalDeviceFeatures") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceFeatures);
    if (std::strcmp(pName, "vkGetPhysicalDeviceQueueFamilyProperties") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceQueueFamilyProperties);
    if (std::strcmp(pName, "vkGetPhysicalDeviceMemoryProperties") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceMemoryProperties);
    if (std::strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0) return reinterpret_cast<void *>(&mali_vkEnumerateDeviceExtensionProperties);
    if (std::strcmp(pName, "vkCreateHeadlessSurfaceEXT") == 0) return reinterpret_cast<void *>(&mali_vkCreateHeadlessSurfaceEXT);
    if (std::strcmp(pName, "vkCreateXcbSurfaceKHR") == 0) return reinterpret_cast<void *>(&mali_vkCreateHeadlessSurfaceEXT);
    if (std::strcmp(pName, "vkCreateXlibSurfaceKHR") == 0) return reinterpret_cast<void *>(&mali_vkCreateHeadlessSurfaceEXT);
    if (std::strcmp(pName, "vkCreateWaylandSurfaceKHR") == 0) return reinterpret_cast<void *>(&mali_vkCreateHeadlessSurfaceEXT);
    if (std::strcmp(pName, "vkCreateDisplayPlaneSurfaceKHR") == 0) return reinterpret_cast<void *>(&mali_vkCreateHeadlessSurfaceEXT);
    if (std::strcmp(pName, "vkGetPhysicalDeviceDisplayPropertiesKHR") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceDisplayPropertiesKHR);
    if (std::strcmp(pName, "vkGetPhysicalDeviceDisplayPlanePropertiesKHR") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceDisplayPlanePropertiesKHR);
    if (std::strcmp(pName, "vkGetDisplayPlaneSupportedDisplaysKHR") == 0) return reinterpret_cast<void *>(&mali_vkGetDisplayPlaneSupportedDisplaysKHR);
    if (std::strcmp(pName, "vkGetDisplayModePropertiesKHR") == 0) return reinterpret_cast<void *>(&mali_vkGetDisplayModePropertiesKHR);
    if (std::strcmp(pName, "vkGetDisplayPlaneCapabilitiesKHR") == 0) return reinterpret_cast<void *>(&mali_vkGetDisplayPlaneCapabilitiesKHR);
    if (std::strcmp(pName, "vkGetPhysicalDeviceXcbPresentationSupportKHR") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceWsiPresentationSupportKHR);
    if (std::strcmp(pName, "vkGetPhysicalDeviceXlibPresentationSupportKHR") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceWsiPresentationSupportKHR);
    if (std::strcmp(pName, "vkGetPhysicalDeviceWaylandPresentationSupportKHR") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceWsiPresentationSupportKHR);
    if (std::strcmp(pName, "vkDestroySurfaceKHR") == 0) return reinterpret_cast<void *>(&mali_vkDestroySurfaceKHR);
    if (std::strcmp(pName, "vkGetPhysicalDeviceSurfaceSupportKHR") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceSurfaceSupportKHR);
    if (std::strcmp(pName, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    if (std::strcmp(pName, "vkGetPhysicalDeviceSurfaceFormatsKHR") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceSurfaceFormatsKHR);
    if (std::strcmp(pName, "vkGetPhysicalDeviceSurfacePresentModesKHR") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceSurfacePresentModesKHR);
    if (std::strcmp(pName, "vkCreateDevice") == 0) return reinterpret_cast<void *>(&mali_vkCreateDevice);
    if (void *dev_fn = mali_vkGetDeviceProcAddr(instance, pName)) return dev_fn;
    return nullptr;
}

void *vk_icdGetPhysicalDeviceProcAddr(void *instance, const char *pName) {
    return vk_icdGetInstanceProcAddr(instance, pName);
}

} // extern "C"

extern "C" {

// UAPI passthrough hooks for Android DMA-BUF / sync_file calls lowered by
// `bionic2llvm --plugin=ddk_vulkan_icd --backend-mode=uapi`. Marked weak so
// external LD_PRELOAD interposers or host runtimes can override them cleanly.
__attribute__((visibility("default"), weak))
uint64_t mali_kbase_uapi_hook_CreateDmabufHeapAllocator(void) {
    const MaliKbaseBackendOps *ops = activeBackend();
    if (ops && ops->dmabuf_create_allocator) return ops->dmabuf_create_allocator();
    return 1ULL;
}

__attribute__((visibility("default"), weak))
int mali_kbase_uapi_hook_DmabufHeapAlloc2(uint64_t allocator,
                                          const char *heap,
                                          size_t len,
                                          unsigned int fd_flags,
                                          uint64_t heap_flags) {
    const MaliKbaseBackendOps *ops = activeBackend();
    if (ops && ops->dmabuf_alloc) {
        return ops->dmabuf_alloc(allocator, heap, len, fd_flags, heap_flags);
    }
    return -1;
}

__attribute__((visibility("default"), weak))
int mali_kbase_uapi_hook_sync_wait(int fd, int timeout_ms) {
    const MaliKbaseBackendOps *ops = activeBackend();
    if (ops && ops->sync_wait) return ops->sync_wait(fd, timeout_ms);
    return 0;
}

__attribute__((visibility("default"), weak))
int mali_kbase_uapi_hook_sync_merge(const char *name, int fd1, int fd2) {
    const MaliKbaseBackendOps *ops = activeBackend();
    if (ops && ops->sync_merge) return ops->sync_merge(name, fd1, fd2);
    return fd1;
}

// Canonical `g_aot_plt_table` and `__mali_unhandled_plt_stub` are linked from `mali_bionic_runtime`.

// Force-link the shared `aot_so_profiler` runtime from `libmali_bionic_runtime.a`
// into the ICD DSO so dynamically loaded JIT slices and AOT objects resolve the
// real `MALI_SO_DEBUG_FLAGS` / `AOT_SO_*` profiler symbols instead of no-op stubs.
__attribute__((used))
static void *const kForceLinkAotSoProfilerSyms[] = {
    reinterpret_cast<void *>(&aot_so_trace_fn_enter),
    reinterpret_cast<void *>(&aot_so_trace_fn_exit),
    reinterpret_cast<void *>(&aot_so_trace_bb),
    reinterpret_cast<void *>(&aot_so_warn_jt_miss),
    reinterpret_cast<void *>(&aot_so_get_debug_flags),
    reinterpret_cast<void *>(&g_aot_so_trace_bb_target),
    reinterpret_cast<void *>(&aot_so_dump_stacktrace),
    reinterpret_cast<void *>(&mali_bionic_set_crash_context),
    reinterpret_cast<void *>(&mali_bionic_install_crash_handler),
    reinterpret_cast<void *>(&mali_aot_dispatch_indirect),
    reinterpret_cast<void *>(&g_aot_plt_table[0]),
    reinterpret_cast<void *>(&__mali_unhandled_plt_stub),
    reinterpret_cast<void *>(&aot_patch_plt_by_name),
#if defined(MALI_VULKAN_ICD_HAS_TRACE) && MALI_VULKAN_ICD_HAS_TRACE
    reinterpret_cast<void *>(&mali_trace_on_fn_enter),
    reinterpret_cast<void *>(&mali_trace_on_fn_exit),
#endif
};

} // extern "C"
