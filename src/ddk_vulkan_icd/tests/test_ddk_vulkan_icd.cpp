#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <vector>

#include "ddk_vulkan_icd_plugin.h"
#include "mali_kbase_backend_abi.h"
#include "mali_vulkan_icd_surface.h"

namespace {

struct VkExtensionPropertiesCheck {
    char extensionName[256];
    uint32_t specVersion;
};

struct VkPhysicalDevicePropertiesCheck {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t rest[548];
};

struct VkInstanceCreateInfoMin {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    const void *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
};

struct VkDeviceQueueCreateInfoMin {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    uint32_t queueFamilyIndex;
    uint32_t queueCount;
    const float *pQueuePriorities;
};

struct VkDeviceCreateInfoMin {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    uint32_t queueCreateInfoCount;
    const VkDeviceQueueCreateInfoMin *pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
    const void *pEnabledFeatures;
};

struct VkHeadlessSurfaceCreateInfoMin {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
};

struct VkSwapchainCreateInfoMin {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    uint64_t surface;
    uint32_t minImageCount;
    uint32_t imageFormat;
    uint32_t imageColorSpace;
    uint32_t width;
    uint32_t height;
    uint32_t imageArrayLayers;
    uint32_t imageUsage;
    uint32_t imageSharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
    uint32_t preTransform;
    uint32_t compositeAlpha;
    uint32_t presentMode;
    uint32_t clipped;
    uint64_t oldSwapchain;
};

struct VkPresentInfoMin {
    uint32_t sType;
    const void *pNext;
    uint32_t waitSemaphoreCount;
    const uint64_t *pWaitSemaphores;
    uint32_t swapchainCount;
    const uint64_t *pSwapchains;
    const uint32_t *pImageIndices;
    int32_t *pResults;
};

using PFN_Negotiate = int32_t (*)(uint32_t *);
using PFN_GIPA = void *(*)(void *, const char *);
using PFN_GDPA = void *(*)(void *, const char *);
using PFN_RegisterBackend = int (*)(const MaliKbaseBackendOps *);
using PFN_GetMode = int (*)();
using PFN_Discover = int (*)(const char *, MaliVulkanGuestSurfaceInfo *);
using PFN_GetWsiStats = void (*)(MaliVulkanWsiStats *);
using PFN_ResetWsiStats = void (*)();

using PFN_EnumInstExts = int32_t (*)(const char *, uint32_t *, VkExtensionPropertiesCheck *);
using PFN_CreateInstance = int32_t (*)(const void *, const void *, void **);
using PFN_DestroyInstance = void (*)(void *, const void *);
using PFN_EnumPhys = int32_t (*)(void *, uint32_t *, void **);
using PFN_GetProps = void (*)(void *, void *);
using PFN_CreateHeadless = int32_t (*)(void *, const void *, const void *, uint64_t *);
using PFN_DestroySurface = void (*)(void *, uint64_t, const void *);
using PFN_CreateDevice = int32_t (*)(void *, const void *, const void *, void **);
using PFN_DestroyDevice = void (*)(void *, const void *);
using PFN_GetQueue = void (*)(void *, uint32_t, uint32_t, void **);
using PFN_CreateSwapchain = int32_t (*)(void *, const void *, const void *, uint64_t *);
using PFN_DestroySwapchain = void (*)(void *, uint64_t, const void *);
using PFN_GetSwapchainImages = int32_t (*)(void *, uint64_t, uint32_t *, uint64_t *);
using PFN_AcquireNext = int32_t (*)(void *, uint64_t, uint64_t, uint64_t, uint64_t, uint32_t *);
using PFN_QueuePresent = int32_t (*)(void *, const void *);

void testPluginDualModeLowering() {
    mali_bionic::DdkVulkanIcdLifterPlugin uapi_plugin({
        mali_bionic::VulkanBackendLoweringMode::UapiPassthrough, true});
    assert(uapi_plugin.resolveHostSymbol("ioctl") == "ioctl");
    assert(uapi_plugin.resolveHostSymbol("open") == "open");
    assert(uapi_plugin.resolveHostSymbol("DmabufHeapAlloc2") == "mali_kbase_uapi_hook_DmabufHeapAlloc2");

    mali_bionic::DdkVulkanIcdLifterPlugin direct_plugin({
        mali_bionic::VulkanBackendLoweringMode::KbaseEmuDirect, true});
    assert(direct_plugin.resolveHostSymbol("ioctl") == "mali_kbase_backend_ioctl");
    assert(direct_plugin.resolveHostSymbol("open") == "mali_kbase_backend_open");
    assert(direct_plugin.resolveHostSymbol("DmabufHeapAlloc2") == "mali_kbase_backend_dmabuf_alloc");
}

void runHeadlessSwapchainLifecycle(PFN_GIPA gipa, const char *label) {
    auto enum_exts = reinterpret_cast<PFN_EnumInstExts>(gipa(nullptr, "vkEnumerateInstanceExtensionProperties"));
    auto create_inst = reinterpret_cast<PFN_CreateInstance>(gipa(nullptr, "vkCreateInstance"));
    assert(enum_exts && create_inst);

    uint32_t ext_count = 0;
    assert(enum_exts(nullptr, &ext_count, nullptr) == 0 && ext_count >= 2);
    std::vector<VkExtensionPropertiesCheck> exts(ext_count);
    assert(enum_exts(nullptr, &ext_count, exts.data()) == 0);
    bool has_headless = false;
    for (const auto &e : exts) {
        if (std::strcmp(e.extensionName, "VK_EXT_headless_surface") == 0) has_headless = true;
    }
    assert(has_headless);

    const char *inst_exts[] = {"VK_KHR_surface", "VK_EXT_headless_surface"};
    VkInstanceCreateInfoMin ici{};
    ici.sType = 1; // VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = inst_exts;

    void *inst = nullptr;
    assert(create_inst(&ici, nullptr, &inst) == 0 && inst != nullptr);

    auto destroy_inst = reinterpret_cast<PFN_DestroyInstance>(gipa(inst, "vkDestroyInstance"));
    auto enum_phys = reinterpret_cast<PFN_EnumPhys>(gipa(inst, "vkEnumeratePhysicalDevices"));
    auto get_props = reinterpret_cast<PFN_GetProps>(gipa(inst, "vkGetPhysicalDeviceProperties"));
    auto create_headless = reinterpret_cast<PFN_CreateHeadless>(gipa(inst, "vkCreateHeadlessSurfaceEXT"));
    auto destroy_surf = reinterpret_cast<PFN_DestroySurface>(gipa(inst, "vkDestroySurfaceKHR"));
    auto create_dev = reinterpret_cast<PFN_CreateDevice>(gipa(inst, "vkCreateDevice"));
    auto gdpa = reinterpret_cast<PFN_GDPA>(gipa(inst, "vkGetDeviceProcAddr"));
    assert(destroy_inst && enum_phys && get_props && create_headless && destroy_surf && create_dev && gdpa);

    uint32_t count = 0;
    assert(enum_phys(inst, &count, nullptr) == 0 && count >= 1);
    std::vector<void *> phys_list(count, nullptr);
    assert(enum_phys(inst, &count, phys_list.data()) == 0 && phys_list[0] != nullptr);

    VkPhysicalDevicePropertiesCheck props{};
    get_props(phys_list[0], &props);
    assert(props.vendorID == 0x13b5U);

    VkHeadlessSurfaceCreateInfoMin hci{1000256000U, nullptr, 0};
    uint64_t surf = 0;
    assert(create_headless(inst, &hci, nullptr, &surf) == 0 && surf != 0);

    float prio = 1.0f;
    VkDeviceQueueCreateInfoMin qci{2, nullptr, 0, 0, 1, &prio};
    const char *dev_exts[] = {"VK_KHR_swapchain"};
    VkDeviceCreateInfoMin dci{};
    dci.sType = 3; // VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dev_exts;

    void *dev = nullptr;
    assert(create_dev(phys_list[0], &dci, nullptr, &dev) == 0 && dev != nullptr);

    auto destroy_dev = reinterpret_cast<PFN_DestroyDevice>(gdpa(dev, "vkDestroyDevice"));
    auto get_queue = reinterpret_cast<PFN_GetQueue>(gdpa(dev, "vkGetDeviceQueue"));
    auto create_sc = reinterpret_cast<PFN_CreateSwapchain>(gdpa(dev, "vkCreateSwapchainKHR"));
    auto destroy_sc = reinterpret_cast<PFN_DestroySwapchain>(gdpa(dev, "vkDestroySwapchainKHR"));
    auto get_sc_imgs = reinterpret_cast<PFN_GetSwapchainImages>(gdpa(dev, "vkGetSwapchainImagesKHR"));
    auto acquire_img = reinterpret_cast<PFN_AcquireNext>(gdpa(dev, "vkAcquireNextImageKHR"));
    auto present = reinterpret_cast<PFN_QueuePresent>(gdpa(dev, "vkQueuePresentKHR"));
    assert(destroy_dev && get_queue && create_sc && destroy_sc && get_sc_imgs && acquire_img && present);

    void *queue = nullptr;
    get_queue(dev, 0, 0, &queue);
    assert(queue != nullptr);

    VkSwapchainCreateInfoMin sci{};
    sci.sType = 1000001000U;
    sci.surface = surf;
    sci.minImageCount = 3;
    sci.imageFormat = 44U;
    sci.width = 256;
    sci.height = 256;
    sci.imageArrayLayers = 1;
    sci.imageUsage = 0x10U;
    sci.preTransform = 1U;
    sci.compositeAlpha = 1U;
    sci.presentMode = 2U;

    uint64_t sc = 0;
    assert(create_sc(dev, &sci, nullptr, &sc) == 0 && sc != 0);

    uint32_t img_count = 0;
    assert(get_sc_imgs(dev, sc, &img_count, nullptr) == 0 && img_count == 3);
    uint64_t imgs[3] = {};
    assert(get_sc_imgs(dev, sc, &img_count, imgs) == 0);

    for (uint32_t frame = 0; frame < 3; ++frame) {
        uint32_t idx = 99;
        assert(acquire_img(dev, sc, UINT64_MAX, 0, 0, &idx) == 0 && idx == frame);
        int32_t pres_rc = -1;
        VkPresentInfoMin pi{1000001001U, nullptr, 0, nullptr, 1, &sc, &idx, &pres_rc};
        assert(present(queue, &pi) == 0 && pres_rc == 0);
    }

    destroy_sc(dev, sc, nullptr);
    destroy_dev(dev, nullptr);
    destroy_surf(inst, surf, nullptr);
    destroy_inst(inst, nullptr);

    std::printf("[ddk_vulkan_icd:%s] device=\"%s\" headless WSI 3 frames presented PASS\n",
                label, props.deviceName);
}

void exerciseIcdSharedObject(const char *so_path, int expected_mode, const MaliKbaseBackendOps *override_ops) {
    void *h = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
    assert(h != nullptr);

    auto get_mode = reinterpret_cast<PFN_GetMode>(dlsym(h, "mali_vulkan_icd_get_backend_mode"));
    auto reg_backend = reinterpret_cast<PFN_RegisterBackend>(dlsym(h, "mali_vulkan_icd_register_backend"));
    auto negotiate = reinterpret_cast<PFN_Negotiate>(dlsym(h, "vk_icdNegotiateLoaderICDInterfaceVersion"));
    auto gipa = reinterpret_cast<PFN_GIPA>(dlsym(h, "vk_icdGetInstanceProcAddr"));
    auto discover = reinterpret_cast<PFN_Discover>(dlsym(h, "mali_vulkan_icd_discover_guest_surface"));
    auto get_wsi = reinterpret_cast<PFN_GetWsiStats>(dlsym(h, "mali_vulkan_icd_get_wsi_stats"));
    auto reset_wsi = reinterpret_cast<PFN_ResetWsiStats>(dlsym(h, "mali_vulkan_icd_reset_wsi_stats"));
    assert(get_mode && reg_backend && negotiate && gipa && discover && get_wsi && reset_wsi);

    assert(get_mode() == expected_mode);
    assert(reg_backend(override_ops) == 0);
    reset_wsi();

    uint32_t ver = 5;
    assert(negotiate(&ver) == 0 && ver == 5);

#ifdef MALI_VULKAN_ICD_DDK_SO_PATH
    MaliVulkanGuestSurfaceInfo info = {};
    if (discover(MALI_VULKAN_ICD_DDK_SO_PATH, &info) == 0) {
        assert(info.total_vk_entrypoints == 456);
        assert(info.vk_create_instance_vaddr != 0);
        assert(info.vk_create_device_vaddr != 0);
        assert(info.vk_queue_submit_vaddr != 0);
    }
#endif

    runHeadlessSwapchainLifecycle(
        gipa, expected_mode == MALI_VK_BACKEND_KBASE_EMU_DIRECT ? "KBASE_EMU_DIRECT" : "UAPI_PASSTHROUGH");

    MaliVulkanWsiStats ws{};
    get_wsi(&ws);
    assert(ws.surfaces_created == 1 && ws.swapchains_created == 1 &&
           ws.images_acquired == 3 && ws.presents_completed == 3);
    dlclose(h);
}

void exerciseRealKhronosLoader() {
#ifdef MALI_VULKAN_ICD_DIRECT_JSON_PATH
    setenv("VK_ICD_FILENAMES", MALI_VULKAN_ICD_DIRECT_JSON_PATH, 1);
    setenv("VK_DRIVER_FILES", MALI_VULKAN_ICD_DIRECT_JSON_PATH, 1);
    setenv("VK_LOADER_LAYERS_DISABLE", "~implicit~", 1);
    void *loader = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!loader) {
        std::printf("[ddk_vulkan_icd:libvulkan.so.1] skipped (system loader not installed)\n");
        return;
    }
    auto gipa = reinterpret_cast<PFN_GIPA>(dlsym(loader, "vkGetInstanceProcAddr"));
    assert(gipa != nullptr);
    runHeadlessSwapchainLifecycle(gipa, "real_libvulkan_so_1");
    dlclose(loader);
#endif
}

} // namespace

int main() {
    testPluginDualModeLowering();

    mali_kbase_backend_reset_stats();
    exerciseIcdSharedObject(MALI_VULKAN_ICD_DIRECT_SO_PATH, MALI_VK_BACKEND_KBASE_EMU_DIRECT, nullptr);
    MaliKbaseBackendStats st{};
    mali_kbase_backend_get_stats(&st);
    assert(st.csf_queues_registered == 1 && st.csf_queue_groups_created == 1 && st.csf_queue_kicks == 3);

    mali_kbase_backend_reset_stats();
    exerciseIcdSharedObject(MALI_VULKAN_ICD_UAPI_SO_PATH, MALI_VK_BACKEND_UAPI_PASSTHROUGH,
                            mali_kbase_backend_default_ops());
    mali_kbase_backend_get_stats(&st);
    assert(st.csf_queue_kicks == 3);

    mali_kbase_backend_reset_stats();
    exerciseRealKhronosLoader();

    std::printf("[PASS] test_ddk_vulkan_icd (dual-mode + headless WSI + real libvulkan.so.1 loader)\n");
    return 0;
}
