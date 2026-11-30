#include "mali_vulkan_icd_surface.h"
#include "mali_bionic_runtime_abi.h"
#include "mali_kbase_uapi.h"
#include "lifting/elf_callgraph.h"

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
    VK_ERROR_INITIALIZATION_FAILED_LOCAL = -3,
    VK_ERROR_DEVICE_LOST_LOCAL = -4,
};

struct VkPhysicalDevicePropertiesLocal {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t pipelineCacheUUID[16];
    uint8_t limits_and_sparse[600];
};

const MaliKbaseBackendOps *g_registered_ops = nullptr;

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
    uint8_t csg_handle = 0;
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
    *pDevice = dev;
    return VK_SUCCESS_LOCAL;
}

void mali_vkDestroyDevice(void *device, const void *pAllocator) {
    (void)pAllocator;
    auto *dev = static_cast<MaliVkDevice *>(device);
    if (!dev) return;
    const MaliKbaseBackendOps *ops = activeBackend();
    if (dev->mali_fd >= 0 && ops && ops->close_mali) {
        ops->close_mali(dev->mali_fd);
    }
    delete dev;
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

int mali_vulkan_icd_get_backend_mode(void) {
    return MALI_VK_BACKEND_MODE;
}

int mali_vulkan_icd_discover_guest_surface(const char *ddk_so_path,
                                           MaliVulkanGuestSurfaceInfo *out_info) {
    if (!ddk_so_path || !out_info) return -1;
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->backend_mode = MALI_VK_BACKEND_MODE;

    mali_bionic::ELF64LoaderAndCallGraphPass cg;
    if (!cg.loadAndPrepareOnly(ddk_so_path, false)) {
        return -2;
    }
    out_info->total_vk_entrypoints = static_cast<uint32_t>(cg.vk_dispatch_entries.size());
    for (const auto &[name, addr] : cg.vk_dispatch_entries) {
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

    union kbase_ioctl_mem_alloc ma = {};
    ma.in.va_pages = 4;
    ma.in.commit_pages = 4;
    ma.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR |
                  BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA;
    if (ops->ioctl_mali(dev->mali_fd, KBASE_IOCTL_MEM_ALLOC, &ma) != 0 || ma.out.gpu_va == 0) {
        return -2;
    }
    dev->ring_gpu_va = ma.out.gpu_va;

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

    struct kbase_ioctl_cs_queue_kick kick = {};
    kick.buffer_gpu_addr = dev->ring_gpu_va;
    if (ops->ioctl_mali(dev->mali_fd, KBASE_IOCTL_CS_QUEUE_KICK, &kick) != 0) {
        return -5;
    }
    return 0;
}

int32_t vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion) {
    if (!pSupportedVersion) return VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    if (*pSupportedVersion > 5U) *pSupportedVersion = 5U;
    return VK_SUCCESS_LOCAL;
}

void *vk_icdGetInstanceProcAddr(void *instance, const char *pName) {
    (void)instance;
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vkCreateInstance") == 0) return reinterpret_cast<void *>(&mali_vkCreateInstance);
    if (std::strcmp(pName, "vkDestroyInstance") == 0) return reinterpret_cast<void *>(&mali_vkDestroyInstance);
    if (std::strcmp(pName, "vkEnumeratePhysicalDevices") == 0) return reinterpret_cast<void *>(&mali_vkEnumeratePhysicalDevices);
    if (std::strcmp(pName, "vkGetPhysicalDeviceProperties") == 0) return reinterpret_cast<void *>(&mali_vkGetPhysicalDeviceProperties);
    if (std::strcmp(pName, "vkCreateDevice") == 0) return reinterpret_cast<void *>(&mali_vkCreateDevice);
    if (std::strcmp(pName, "vkDestroyDevice") == 0) return reinterpret_cast<void *>(&mali_vkDestroyDevice);
    return nullptr;
}

void *vk_icdGetPhysicalDeviceProcAddr(void *instance, const char *pName) {
    return vk_icdGetInstanceProcAddr(instance, pName);
}

} // extern "C"
