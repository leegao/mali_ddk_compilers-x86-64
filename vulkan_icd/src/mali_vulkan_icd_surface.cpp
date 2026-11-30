#include "mali_vulkan_icd_surface.h"

#include "kbase_emu_ffi.h"
#include "lifting/elf_callgraph.h"
#include "mali_kbase_emu.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

struct GuestSurfaceState {
    std::mutex mu;
    bool loaded = false;
    std::string loaded_so;
    std::unordered_map<std::string, uint64_t> vk_rvas;
};

GuestSurfaceState &guestSurface() {
    static GuestSurfaceState st;
    return st;
}

struct MaliVulkanPhysicalDevice {
    VK_LOADER_DATA loader_data;
    uint32_t gpu_id = 0x10860000U;
    uint32_t l2_features = 0;
    uint64_t shader_present = 0x3ULL;
    uint32_t kbase_ver_major = 1;
    uint32_t kbase_ver_minor = 21;
};

struct MaliVulkanInstance {
    VK_LOADER_DATA loader_data;
    MaliVulkanPhysicalDevice phys_dev;
};

struct MaliVulkanQueue {
    VK_LOADER_DATA loader_data;
    uint32_t family_index = 0;
    uint32_t queue_index = 0;
};

struct MaliVulkanDevice {
    VK_LOADER_DATA loader_data;
    int mali_fd = -1;
    uint32_t csf_glb_version = 0;
    uint32_t csf_group_num = 0;
    MaliVulkanQueue queue0;
};

void decodeGpuPropsBlob(const uint8_t *buf, size_t len, MaliVulkanPhysicalDevice &pd) {
    // Kbase GPU properties blob encodes (key_and_size_u32, value_{1,2,4,8 bytes}) tuples.
    size_t off = 0;
    while (off + 4 <= len) {
        uint32_t hdr = 0;
        std::memcpy(&hdr, buf + off, 4);
        off += 4;
        const uint32_t key = hdr >> 2;
        const uint32_t sz_code = hdr & 3U;
        const size_t val_sz = (sz_code == 0) ? 1U : (sz_code == 1 ? 2U : (sz_code == 2 ? 4U : 8U));
        if (off + val_sz > len) break;
        uint64_t val = 0;
        std::memcpy(&val, buf + off, val_sz);
        off += val_sz;

        if (key == 1U) { // KBASE_GPUPROP_PRODUCT_ID / RAW_GPU_ID
            pd.gpu_id = static_cast<uint32_t>(val);
        } else if (key == 23U) { // KBASE_GPUPROP_L2_FEATURES
            pd.l2_features = static_cast<uint32_t>(val);
        } else if (key == 60U) { // KBASE_GPUPROP_COHERENCY_GROUP_0 / SHADER_PRESENT
            if (val != 0) pd.shader_present = val;
        }
    }
}

bool probeKbaseGpuProps(MaliVulkanPhysicalDevice &pd) {
    const uint64_t fd_u64 = bionic_mali_open_stub(reinterpret_cast<uint64_t>("/dev/mali0"), O_RDWR);
    const int fd = static_cast<int>(fd_u64);
    if (fd < 0) return false;

    struct kbase_ioctl_version_check vc = {1, 21};
    if (bionic_mali_kbase_ioctl_stub(fd, KBASE_IOCTL_VERSION_CHECK, reinterpret_cast<uint64_t>(&vc)) == 0) {
        pd.kbase_ver_major = vc.major;
        pd.kbase_ver_minor = vc.minor;
    }

    struct kbase_ioctl_set_flags sf = {0};
    (void)bionic_mali_kbase_ioctl_stub(fd, KBASE_IOCTL_SET_FLAGS, reinterpret_cast<uint64_t>(&sf));

    struct kbase_ioctl_get_gpuprops gp = {0, 0, 0};
    const int64_t prop_sz = static_cast<int64_t>(
        bionic_mali_kbase_ioctl_stub(fd, KBASE_IOCTL_GET_GPUPROPS, reinterpret_cast<uint64_t>(&gp)));
    if (prop_sz > 0 && prop_sz < 65536) {
        std::vector<uint8_t> blob(static_cast<size_t>(prop_sz), 0);
        gp.buffer = reinterpret_cast<uint64_t>(blob.data());
        gp.size = static_cast<uint32_t>(prop_sz);
        const int64_t got = static_cast<int64_t>(
            bionic_mali_kbase_ioctl_stub(fd, KBASE_IOCTL_GET_GPUPROPS, reinterpret_cast<uint64_t>(&gp)));
        if (got > 0) {
            decodeGpuPropsBlob(blob.data(), static_cast<size_t>(got), pd);
        }
    }

    (void)bionic_mali_close_stub(fd);
    return true;
}

VKAPI_ATTR VkResult VKAPI_CALL mali_vkEnumerateInstanceVersion(uint32_t *pApiVersion) {
    if (!pApiVersion) return VK_ERROR_INITIALIZATION_FAILED;
    *pApiVersion = VK_MAKE_API_VERSION(0, 1, 3, 250);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL mali_vkEnumerateInstanceExtensionProperties(
    const char *pLayerName, uint32_t *pPropertyCount, VkExtensionProperties *pProperties) {
    (void)pLayerName;
    static const VkExtensionProperties kExts[] = {
        {"VK_KHR_surface", 25},
        {"VK_KHR_get_physical_device_properties2", 2},
        {"VK_KHR_external_memory_capabilities", 1},
        {"VK_KHR_external_semaphore_capabilities", 1},
    };
    const uint32_t total = static_cast<uint32_t>(sizeof(kExts) / sizeof(kExts[0]));
    if (!pPropertyCount) return VK_ERROR_INITIALIZATION_FAILED;
    if (!pProperties) {
        *pPropertyCount = total;
        return VK_SUCCESS;
    }
    const uint32_t n = (*pPropertyCount < total) ? *pPropertyCount : total;
    for (uint32_t i = 0; i < n; ++i) pProperties[i] = kExts[i];
    *pPropertyCount = n;
    return (n < total) ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL mali_vkEnumerateInstanceLayerProperties(
    uint32_t *pPropertyCount, VkLayerProperties *pProperties) {
    (void)pProperties;
    if (!pPropertyCount) return VK_ERROR_INITIALIZATION_FAILED;
    *pPropertyCount = 0;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL mali_vkCreateInstance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance) {
    (void)pCreateInfo;
    (void)pAllocator;
    if (!pInstance) return VK_ERROR_INITIALIZATION_FAILED;

    auto *inst = new MaliVulkanInstance();
    set_loader_magic_value(inst);
    set_loader_magic_value(&inst->phys_dev);
    probeKbaseGpuProps(inst->phys_dev);

    *pInstance = reinterpret_cast<VkInstance>(inst);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL mali_vkDestroyInstance(
    VkInstance instance, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    delete reinterpret_cast<MaliVulkanInstance *>(instance);
}

VKAPI_ATTR VkResult VKAPI_CALL mali_vkEnumeratePhysicalDevices(
    VkInstance instance, uint32_t *pPhysicalDeviceCount, VkPhysicalDevice *pPhysicalDevices) {
    auto *inst = reinterpret_cast<MaliVulkanInstance *>(instance);
    if (!inst || !pPhysicalDeviceCount) return VK_ERROR_INITIALIZATION_FAILED;
    if (!pPhysicalDevices) {
        *pPhysicalDeviceCount = 1;
        return VK_SUCCESS;
    }
    if (*pPhysicalDeviceCount == 0) return VK_INCOMPLETE;
    pPhysicalDevices[0] = reinterpret_cast<VkPhysicalDevice>(&inst->phys_dev);
    *pPhysicalDeviceCount = 1;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL mali_vkGetPhysicalDeviceProperties(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties *pProperties) {
    auto *pd = reinterpret_cast<MaliVulkanPhysicalDevice *>(physicalDevice);
    if (!pd || !pProperties) return;
    std::memset(pProperties, 0, sizeof(*pProperties));
    pProperties->apiVersion = VK_MAKE_API_VERSION(0, 1, 3, 250);
    pProperties->driverVersion = VK_MAKE_VERSION(54, 3, 0);
    pProperties->vendorID = 0x13B5U; // ARM Ltd.
    pProperties->deviceID = pd->gpu_id;
    pProperties->deviceType = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    std::snprintf(pProperties->deviceName, VK_MAX_PHYSICAL_DEVICE_NAME_SIZE,
                  "Mali-Valhall (Lifted r54p3 ICD via kbase_emu v%u.%u)",
                  pd->kbase_ver_major, pd->kbase_ver_minor);
    pProperties->limits.maxImageDimension2D = 16384;
    pProperties->limits.maxComputeWorkGroupInvocations = 1024;
}

VKAPI_ATTR void VKAPI_CALL mali_vkGetPhysicalDeviceProperties2(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2 *pProperties) {
    if (!pProperties) return;
    mali_vkGetPhysicalDeviceProperties(physicalDevice, &pProperties->properties);
}

VKAPI_ATTR void VKAPI_CALL mali_vkGetPhysicalDeviceQueueFamilyProperties(
    VkPhysicalDevice physicalDevice, uint32_t *pQueueFamilyPropertyCount,
    VkQueueFamilyProperties *pQueueFamilyProperties) {
    (void)physicalDevice;
    if (!pQueueFamilyPropertyCount) return;
    if (!pQueueFamilyProperties) {
        *pQueueFamilyPropertyCount = 1;
        return;
    }
    if (*pQueueFamilyPropertyCount > 0) {
        pQueueFamilyProperties[0].queueFlags =
            VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
        pQueueFamilyProperties[0].queueCount = 1;
        pQueueFamilyProperties[0].timestampValidBits = 64;
        pQueueFamilyProperties[0].minImageTransferGranularity = {1, 1, 1};
        *pQueueFamilyPropertyCount = 1;
    }
}

VKAPI_ATTR void VKAPI_CALL mali_vkGetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties *pMemoryProperties) {
    (void)physicalDevice;
    if (!pMemoryProperties) return;
    std::memset(pMemoryProperties, 0, sizeof(*pMemoryProperties));
    pMemoryProperties->memoryHeapCount = 1;
    pMemoryProperties->memoryHeaps[0].size = 2ULL * 1024ULL * 1024ULL * 1024ULL;
    pMemoryProperties->memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    pMemoryProperties->memoryTypeCount = 1;
    pMemoryProperties->memoryTypes[0].heapIndex = 0;
    pMemoryProperties->memoryTypes[0].propertyFlags =
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
}

VKAPI_ATTR VkResult VKAPI_CALL mali_vkCreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDevice *pDevice) {
    (void)physicalDevice;
    (void)pCreateInfo;
    (void)pAllocator;
    if (!pDevice) return VK_ERROR_INITIALIZATION_FAILED;

    const int fd = static_cast<int>(
        bionic_mali_open_stub(reinterpret_cast<uint64_t>("/dev/mali0"), O_RDWR));
    if (fd < 0) return VK_ERROR_INITIALIZATION_FAILED;

    struct kbase_ioctl_version_check vc = {1, 21};
    if (bionic_mali_kbase_ioctl_stub(fd, KBASE_IOCTL_VERSION_CHECK, reinterpret_cast<uint64_t>(&vc)) != 0) {
        (void)bionic_mali_close_stub(fd);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    struct kbase_ioctl_set_flags sf = {0};
    (void)bionic_mali_kbase_ioctl_stub(fd, KBASE_IOCTL_SET_FLAGS, reinterpret_cast<uint64_t>(&sf));

    union kbase_ioctl_cs_get_glb_iface glb;
    std::memset(&glb, 0, sizeof(glb));
    (void)bionic_mali_kbase_ioctl_stub(fd, KBASE_IOCTL_CS_GET_GLB_IFACE, reinterpret_cast<uint64_t>(&glb));

    auto *dev = new MaliVulkanDevice();
    set_loader_magic_value(dev);
    set_loader_magic_value(&dev->queue0);
    dev->mali_fd = fd;
    dev->csf_glb_version = glb.out.glb_version;
    dev->csf_group_num = glb.out.group_num;

    *pDevice = reinterpret_cast<VkDevice>(dev);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL mali_vkDestroyDevice(
    VkDevice device, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    auto *dev = reinterpret_cast<MaliVulkanDevice *>(device);
    if (!dev) return;
    if (dev->mali_fd >= 0) {
        (void)bionic_mali_close_stub(dev->mali_fd);
        dev->mali_fd = -1;
    }
    delete dev;
}

VKAPI_ATTR void VKAPI_CALL mali_vkGetDeviceQueue(
    VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue *pQueue) {
    auto *dev = reinterpret_cast<MaliVulkanDevice *>(device);
    if (!dev || !pQueue) return;
    dev->queue0.family_index = queueFamilyIndex;
    dev->queue0.queue_index = queueIndex;
    *pQueue = reinterpret_cast<VkQueue>(&dev->queue0);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mali_vkGetDeviceProcAddr(VkDevice device, const char *pName) {
    (void)device;
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(mali_vkGetDeviceProcAddr);
    if (std::strcmp(pName, "vkDestroyDevice") == 0) return reinterpret_cast<PFN_vkVoidFunction>(mali_vkDestroyDevice);
    if (std::strcmp(pName, "vkGetDeviceQueue") == 0) return reinterpret_cast<PFN_vkVoidFunction>(mali_vkGetDeviceQueue);
    return nullptr;
}

} // namespace

extern "C" {

__attribute__((visibility("default")))
size_t mali_vulkan_icd_discover_guest_surface(const char *so_path) {
    auto &st = guestSurface();
    std::lock_guard<std::mutex> lock(st.mu);
    std::string path = so_path ? so_path : "";
    if (path.empty()) {
        if (const char *env = std::getenv("MALI_DDK_LIB")) path = env;
        else path = "ddk/libGLES_mali.so";
    }
    if (st.loaded && st.loaded_so == path) {
        return st.vk_rvas.size();
    }

    mali_bionic::ELF64LoaderAndCallGraphPass loader;
    loader.cmpbe_only = false;
    if (!loader.loadAndPrepareOnly(path, 0x400000000ULL, false)) {
        return 0;
    }

    st.vk_rvas.clear();
    for (const auto &entry : loader.vk_dispatch_entries) {
        st.vk_rvas[entry.first] = entry.second;
    }
    st.loaded = true;
    st.loaded_so = path;
    return st.vk_rvas.size();
}

__attribute__((visibility("default")))
size_t mali_vulkan_icd_get_discovered_entrypoint_count(void) {
    auto &st = guestSurface();
    std::lock_guard<std::mutex> lock(st.mu);
    return st.vk_rvas.size();
}

__attribute__((visibility("default")))
uint64_t mali_vulkan_icd_lookup_guest_rva(const char *vk_name) {
    if (!vk_name) return 0;
    auto &st = guestSurface();
    std::lock_guard<std::mutex> lock(st.mu);
    auto it = st.vk_rvas.find(vk_name);
    return (it != st.vk_rvas.end()) ? it->second : 0ULL;
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion) {
    if (!pSupportedVersion) return VK_ERROR_INITIALIZATION_FAILED;
    if (*pSupportedVersion > 5U) *pSupportedVersion = 5U;
    return VK_SUCCESS;
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName) {
    (void)instance;
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vk_icdGetInstanceProcAddr") == 0 ||
        std::strcmp(pName, "vkGetInstanceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(vk_icdGetInstanceProcAddr);
    }
    if (std::strcmp(pName, "vkEnumerateInstanceVersion") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(mali_vkEnumerateInstanceVersion);
    if (std::strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(mali_vkEnumerateInstanceExtensionProperties);
    if (std::strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(mali_vkEnumerateInstanceLayerProperties);
    if (std::strcmp(pName, "vkCreateInstance") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(mali_vkCreateInstance);
    if (std::strcmp(pName, "vkDestroyInstance") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(mali_vkDestroyInstance);
    if (std::strcmp(pName, "vkEnumeratePhysicalDevices") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(mali_vkEnumeratePhysicalDevices);
    if (std::strcmp(pName, "vkGetPhysicalDeviceProperties") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(mali_vkGetPhysicalDeviceProperties);
    if (std::strcmp(pName, "vkGetPhysicalDeviceProperties2") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(mali_vkGetPhysicalDeviceProperties2);
    if (std::strcmp(pName, "vkGetPhysicalDeviceQueueFamilyProperties") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(mali_vkGetPhysicalDeviceQueueFamilyProperties);
    if (std::strcmp(pName, "vkGetPhysicalDeviceMemoryProperties") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(mali_vkGetPhysicalDeviceMemoryProperties);
    if (std::strcmp(pName, "vkCreateDevice") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(mali_vkCreateDevice);
    if (std::strcmp(pName, "vkDestroyDevice") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(mali_vkDestroyDevice);
    if (std::strcmp(pName, "vkGetDeviceQueue") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(mali_vkGetDeviceQueue);
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(mali_vkGetDeviceProcAddr);
    return nullptr;
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *pName) {
    return vk_icdGetInstanceProcAddr(instance, pName);
}

} // extern "C"
