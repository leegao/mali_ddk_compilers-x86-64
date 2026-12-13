#include "icd_guest_lifecycle.hpp"
#include "icd_synthetic_objects.hpp"
#include "elf64_image.hpp"
#include "mali_vulkan_aapcs64_trampolines.h"
#include "mali_vulkan_guest_bootstrap.h"
#include "runtime_config.hpp"

#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace mali_vk_icd {

VulkanIcdContext &icdContext() {
    static VulkanIcdContext ctx;
    return ctx;
}

namespace {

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

bool isHostOnlyWsiInstanceExt(const char *ext) {
    if (!ext) return false;
    return std::strcmp(ext, "VK_KHR_display") == 0 ||
           std::strcmp(ext, "VK_EXT_headless_surface") == 0 ||
           std::strcmp(ext, "VK_KHR_xcb_surface") == 0 ||
           std::strcmp(ext, "VK_KHR_xlib_surface") == 0 ||
           std::strcmp(ext, "VK_KHR_wayland_surface") == 0;
}

std::once_flag g_auto_bootstrap_once;

} // namespace

const MaliKbaseBackendOps *activeBackend() {
    if (icdContext().backend_ops) {
        return icdContext().backend_ops;
    }
#if MALI_VK_BACKEND_MODE == MALI_VK_BACKEND_KBASE_EMU_DIRECT
    return mali_kbase_backend_default_ops();
#else
    return &g_posix_uapi_ops;
#endif
}

int32_t mali_vkCreateDevice_lifted_wrapper(void *physicalDevice,
                                           const VkDeviceCreateInfoLocal *pCreateInfo,
                                           const void *pAllocator, void **pDevice) {
    using CreateDevFn = int32_t (*)(void *, const VkDeviceCreateInfoLocal *, const void *, void **);
    void *raw = icdContext().lifted_dispatch ? icdContext().lifted_dispatch(physicalDevice, "vkCreateDevice") : nullptr;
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

int32_t mali_vkCreateInstance_lifted_wrapper(const VkInstanceCreateInfoLocal *pCreateInfo,
                                             const void *pAllocator, void **pInstance) {
    using CreateInstFn = int32_t (*)(const VkInstanceCreateInfoLocal *, const void *, void **);
    void *raw = icdContext().lifted_dispatch ? icdContext().lifted_dispatch(nullptr, "vkCreateInstance") : nullptr;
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

int32_t mali_vkEnumerateDeviceExtensionProperties_lifted_wrapper(void *physicalDevice,
                                                               const char *pLayerName,
                                                               uint32_t *pPropertyCount,
                                                               VkExtensionPropertiesLocal *pProperties) {
    using EnumDevExtFn = int32_t (*)(void *, const char *, uint32_t *, VkExtensionPropertiesLocal *);
    void *raw = icdContext().lifted_dispatch
                    ? icdContext().lifted_dispatch(physicalDevice, "vkEnumerateDeviceExtensionProperties")
                    : nullptr;
    if (!raw) {
        return mali_vkEnumerateDeviceExtensionProperties(physicalDevice, pLayerName, pPropertyCount, pProperties);
    }
    auto fn = reinterpret_cast<EnumDevExtFn>(raw);
    if (!pPropertyCount) {
        return fn(physicalDevice, pLayerName, pPropertyCount, pProperties);
    }
    uint32_t guest_count = 0;
    int32_t rc = fn(physicalDevice, pLayerName, &guest_count, nullptr);
    if (rc != VK_SUCCESS_LOCAL) {
        return rc;
    }
    std::vector<VkExtensionPropertiesLocal> exts(guest_count);
    if (guest_count > 0) {
        uint32_t n = guest_count;
        rc = fn(physicalDevice, pLayerName, &n, exts.data());
        if (rc != VK_SUCCESS_LOCAL && rc != VK_INCOMPLETE_LOCAL) {
            return rc;
        }
        exts.resize(n);
    }
    bool has_swapchain = false;
    for (const auto &e : exts) {
        if (std::strcmp(e.extensionName, "VK_KHR_swapchain") == 0) {
            has_swapchain = true;
            break;
        }
    }
    if (!has_swapchain) {
        VkExtensionPropertiesLocal swap{};
        std::snprintf(swap.extensionName, sizeof(swap.extensionName), "%s", "VK_KHR_swapchain");
        swap.specVersion = 70U;
        exts.push_back(swap);
    }
    const uint32_t total = static_cast<uint32_t>(exts.size());
    if (!pProperties) {
        *pPropertyCount = total;
        return VK_SUCCESS_LOCAL;
    }
    const uint32_t copy_n = (*pPropertyCount < total) ? *pPropertyCount : total;
    for (uint32_t i = 0; i < copy_n; ++i) {
        pProperties[i] = exts[i];
    }
    *pPropertyCount = copy_n;
    return (copy_n < total) ? VK_INCOMPLETE_LOCAL : VK_SUCCESS_LOCAL;
}

void ensureLiftedGuestAutoBootstrapped() {
    const auto &rcfg_auto = mali_bionic::RuntimeConfig::cached();
    if (rcfg_auto.vulkan_icd_auto_bootstrap_override == 0) {
        return;
    }
#if !(defined(MALI_VULKAN_ICD_HAS_LIFTED_AOT) && MALI_VULKAN_ICD_HAS_LIFTED_AOT)
    if (!rcfg_auto.vulkan_icd_auto_bootstrap) {
        return;
    }
#endif
    std::call_once(g_auto_bootstrap_once, [&rcfg_auto]() {
        if (icdContext().lifted_dispatch != nullptr) return;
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

} // namespace mali_vk_icd

extern "C" {

int mali_vulkan_icd_register_backend(const MaliKbaseBackendOps *ops) {
    if (ops && ops->abi_version != MALI_KBASE_BACKEND_ABI_VERSION) {
        return -1;
    }
    mali_vk_icd::icdContext().backend_ops = ops;
    return 0;
}

void mali_vulkan_icd_bind_lifted_dispatch(MaliVulkanLiftedDispatchFn fn) {
    mali_vk_icd::icdContext().lifted_dispatch = fn;
}

const MaliKbaseBackendOps *mali_vulkan_icd_active_backend_ops(void) {
    return mali_vk_icd::activeBackend();
}

int mali_vulkan_icd_get_backend_mode(void) {
    return MALI_VK_BACKEND_MODE;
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

} // extern "C"
