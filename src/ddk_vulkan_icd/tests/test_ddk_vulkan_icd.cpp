#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include "mali_kbase_uapi.h"
#include "../csf_emu/lifted_csffw.h"
#include <poll.h>
#include <string>
#include <vector>

#include "ddk_vulkan_icd_plugin.h"
#include "mali_kbase_backend_abi.h"
#include "mali_vulkan_icd_surface.h"
#include "mali_vulkan_aapcs64_trampolines.h"
#include "mali_vulkan_guest_bootstrap.h"
#include <fstream>

extern "C" void mali_kbase_stub_get_csf_ring_stats(uint64_t *out_non_empty_kicks,
                                                   uint64_t *out_last_nonzero_bytes);
extern "C" void mali_kbase_stub_get_csf_opcode_stats(uint64_t *out_nonzero_words,
                                                     uint64_t *out_move48_ops,
                                                     uint64_t *out_call_ops,
                                                     uint64_t *out_run_compute_ops,
                                                     uint64_t *out_flush_cache_ops,
                                                     uint64_t *out_sync_ops);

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


struct VkShaderModuleCreateInfoTest {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    size_t codeSize;
    const uint32_t *pCode;
};

struct VkPipelineLayoutCreateInfoTest {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    uint32_t setLayoutCount;
    const uint64_t *pSetLayouts;
    uint32_t pushConstantRangeCount;
    const void *pPushConstantRanges;
};

struct VkPipelineShaderStageCreateInfoTest {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    uint32_t stage;
    uint64_t module;
    const char *pName;
    const void *pSpecializationInfo;
};

struct VkComputePipelineCreateInfoTest {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    VkPipelineShaderStageCreateInfoTest stage;
    uint64_t layout;
    uint64_t basePipelineHandle;
    int32_t basePipelineIndex;
};

struct VkCommandPoolCreateInfoTest {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    uint32_t queueFamilyIndex;
};

struct VkCommandBufferAllocateInfoTest {
    uint32_t sType;
    const void *pNext;
    uint64_t commandPool;
    uint32_t level;
    uint32_t commandBufferCount;
};

struct VkCommandBufferBeginInfoTest {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    const void *pInheritanceInfo;
};

struct VkSubmitInfoTest {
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

using PFN_CreateShaderModule = int32_t (*)(void *, const VkShaderModuleCreateInfoTest *, const void *, uint64_t *);
using PFN_DestroyShaderModule = void (*)(void *, uint64_t, const void *);
using PFN_CreatePipelineLayout = int32_t (*)(void *, const VkPipelineLayoutCreateInfoTest *, const void *, uint64_t *);
using PFN_DestroyPipelineLayout = void (*)(void *, uint64_t, const void *);
using PFN_CreateComputePipelines = int32_t (*)(void *, uint64_t, uint32_t, const VkComputePipelineCreateInfoTest *, const void *, uint64_t *);
using PFN_DestroyPipeline = void (*)(void *, uint64_t, const void *);
using PFN_CreateCommandPool = int32_t (*)(void *, const VkCommandPoolCreateInfoTest *, const void *, uint64_t *);
using PFN_DestroyCommandPool = void (*)(void *, uint64_t, const void *);
using PFN_AllocateCommandBuffers = int32_t (*)(void *, const VkCommandBufferAllocateInfoTest *, void **);
using PFN_FreeCommandBuffers = void (*)(void *, uint64_t, uint32_t, void *const *);
using PFN_BeginCommandBuffer = int32_t (*)(void *, const VkCommandBufferBeginInfoTest *);
using PFN_CmdBindPipeline = void (*)(void *, uint32_t, uint64_t);
using PFN_CmdDispatch = void (*)(void *, uint32_t, uint32_t, uint32_t);
using PFN_EndCommandBuffer = int32_t (*)(void *);
using PFN_QueueSubmit = int32_t (*)(void *, uint32_t, const VkSubmitInfoTest *, uint64_t);

using PFN_RegTrampoline = int (*)(const char *, MaliVulkanLiftedGuestFn);
using PFN_ClearTrampolines = void (*)();
using PFN_GetTrampolineCount = uint32_t (*)();
using PFN_GetTrampolineInvocations = uint64_t (*)(const char *);
using PFN_BindDefaultTrampolines = void (*)();
using PFN_BindLiftedDispatch = void (*)(MaliVulkanLiftedDispatchFn);

// Stored underlying native pointers so our lifted-ABI guest wrappers can verify
// AAPCS64 register marshalling + per-thread stack/TPIDR_EL0 canary and then
// forward to the ICD's kbase_direct implementation.
struct GuestBridgeTargets {
    PFN_CreateShaderModule create_shader = nullptr;
    PFN_CreateComputePipelines create_compute = nullptr;
    PFN_AllocateCommandBuffers alloc_cb = nullptr;
    PFN_QueueSubmit queue_submit = nullptr;
    bool tls_canary_verified = false;
    bool guest_stack_verified = false;
};
GuestBridgeTargets g_bridge;

void verifyAapcs64GuestContext(AOTCPUState *cpu) {
    assert(cpu != nullptr);
    assert(cpu->sp != 0);
    assert(cpu->tpidr_el0 != 0);
    uint64_t canary = 0;
    std::memcpy(&canary, reinterpret_cast<const void *>(cpu->tpidr_el0 + 0x28), sizeof(canary));
    assert(canary == 0x544c5343414e4152ULL);
    g_bridge.tls_canary_verified = true;
    g_bridge.guest_stack_verified = true;
}

void guestTrampolineNoop(AOTCPUState *cpu) {
    verifyAapcs64GuestContext(cpu);
    cpu->x[0] = 0;
}

void guestTrampolineCreateShaderModule(AOTCPUState *cpu) {
    verifyAapcs64GuestContext(cpu);
    int32_t rc = g_bridge.create_shader(
        reinterpret_cast<void *>(cpu->x[0]),
        reinterpret_cast<const VkShaderModuleCreateInfoTest *>(cpu->x[1]),
        reinterpret_cast<const void *>(cpu->x[2]),
        reinterpret_cast<uint64_t *>(cpu->x[3]));
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(rc));
}

void guestTrampolineCreateComputePipelines(AOTCPUState *cpu) {
    verifyAapcs64GuestContext(cpu);
    int32_t rc = g_bridge.create_compute(
        reinterpret_cast<void *>(cpu->x[0]),
        cpu->x[1],
        static_cast<uint32_t>(cpu->x[2]),
        reinterpret_cast<const VkComputePipelineCreateInfoTest *>(cpu->x[3]),
        reinterpret_cast<const void *>(cpu->x[4]),
        reinterpret_cast<uint64_t *>(cpu->x[5]));
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(rc));
}

void guestTrampolineAllocateCommandBuffers(AOTCPUState *cpu) {
    verifyAapcs64GuestContext(cpu);
    int32_t rc = g_bridge.alloc_cb(
        reinterpret_cast<void *>(cpu->x[0]),
        reinterpret_cast<const VkCommandBufferAllocateInfoTest *>(cpu->x[1]),
        reinterpret_cast<void **>(cpu->x[2]));
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(rc));
}

void guestTrampolineQueueSubmit(AOTCPUState *cpu) {
    verifyAapcs64GuestContext(cpu);
    int32_t rc = g_bridge.queue_submit(
        reinterpret_cast<void *>(cpu->x[0]),
        static_cast<uint32_t>(cpu->x[1]),
        reinterpret_cast<const VkSubmitInfoTest *>(cpu->x[2]),
        cpu->x[3]);
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(rc));
}

void exerciseGuestTrampolinesAndComputeCsf() {
    void *h = dlopen(MALI_VULKAN_ICD_DIRECT_SO_PATH, RTLD_NOW | RTLD_LOCAL);
    assert(h != nullptr);

    auto gipa = reinterpret_cast<PFN_GIPA>(dlsym(h, "vk_icdGetInstanceProcAddr"));
    auto reg_tramp = reinterpret_cast<PFN_RegTrampoline>(dlsym(h, "mali_vulkan_icd_register_guest_trampoline"));
    auto clear_tramp = reinterpret_cast<PFN_ClearTrampolines>(dlsym(h, "mali_vulkan_icd_clear_guest_trampolines"));
    auto get_count = reinterpret_cast<PFN_GetTrampolineCount>(dlsym(h, "mali_vulkan_icd_get_guest_trampoline_count"));
    auto get_inv = reinterpret_cast<PFN_GetTrampolineInvocations>(dlsym(h, "mali_vulkan_icd_get_guest_trampoline_invocations"));
    auto bind_default = reinterpret_cast<PFN_BindDefaultTrampolines>(dlsym(h, "mali_vulkan_icd_bind_default_aapcs64_trampolines"));
    auto bind_raw = reinterpret_cast<PFN_BindLiftedDispatch>(dlsym(h, "mali_vulkan_icd_bind_lifted_dispatch"));
    assert(gipa && reg_tramp && clear_tramp && get_count && get_inv && bind_default && bind_raw);

    // Step 1.3: Register 456 guest entrypoints and verify native WSI commands stay native.
    clear_tramp();
    bind_raw(nullptr);
    void *native_headless = gipa(nullptr, "vkCreateHeadlessSurfaceEXT");
    void *native_swapchain = gipa(nullptr, "vkCreateSwapchainKHR");
    assert(native_headless != nullptr && native_swapchain != nullptr);

    // Capture underlying native compute entrypoints before binding guest trampolines.
    g_bridge = {};
    g_bridge.create_shader = reinterpret_cast<PFN_CreateShaderModule>(gipa(nullptr, "vkCreateShaderModule"));
    g_bridge.create_compute = reinterpret_cast<PFN_CreateComputePipelines>(gipa(nullptr, "vkCreateComputePipelines"));
    g_bridge.alloc_cb = reinterpret_cast<PFN_AllocateCommandBuffers>(gipa(nullptr, "vkAllocateCommandBuffers"));
    g_bridge.queue_submit = reinterpret_cast<PFN_QueueSubmit>(gipa(nullptr, "vkQueueSubmit"));
    assert(g_bridge.create_shader && g_bridge.create_compute && g_bridge.alloc_cb && g_bridge.queue_submit);

    assert(reg_tramp("vkCreateShaderModule", &guestTrampolineCreateShaderModule) == 0);
    assert(reg_tramp("vkCreateComputePipelines", &guestTrampolineCreateComputePipelines) == 0);
    assert(reg_tramp("vkAllocateCommandBuffers", &guestTrampolineAllocateCommandBuffers) == 0);
    assert(reg_tramp("vkQueueSubmit", &guestTrampolineQueueSubmit) == 0);
    // Register remaining 452 slots (total 456 Vulkan 1.3 surface slots, including WSI names to prove WSI stays native).
    assert(reg_tramp("vkCreateHeadlessSurfaceEXT", &guestTrampolineNoop) == 0);
    assert(reg_tramp("vkCreateSwapchainKHR", &guestTrampolineNoop) == 0);
    for (uint32_t i = 6; i < 456; ++i) {
        std::string nm = "vkGuestSurfaceEntry_" + std::to_string(i);
        assert(reg_tramp(nm.c_str(), &guestTrampolineNoop) == 0);
    }
    assert(get_count() == 456);

    bind_default();
    // Native WSI must NOT be shadowed by guest trampolines.
    assert(gipa(nullptr, "vkCreateHeadlessSurfaceEXT") == native_headless);
    assert(gipa(nullptr, "vkCreateSwapchainKHR") == native_swapchain);
    // Core compute commands MUST resolve to distinct AAPCS64 guest trampolines.
    assert(gipa(nullptr, "vkQueueSubmit") != reinterpret_cast<void *>(g_bridge.queue_submit));

    // Step 1.4: Drive SPIR-V compute shader -> vkCreateShaderModule -> vkCreateComputePipelines ->
    //           vkAllocateCommandBuffers -> vkQueueSubmit -> KBASE_IOCTL_CS_QUEUE_KICK (non-empty ring).
    mali_kbase_backend_reset_stats();
    auto create_inst = reinterpret_cast<PFN_CreateInstance>(gipa(nullptr, "vkCreateInstance"));
    VkInstanceCreateInfoMin ici{};
    ici.sType = 1;
    void *inst = nullptr;
    assert(create_inst(&ici, nullptr, &inst) == 0 && inst != nullptr);

    auto enum_phys = reinterpret_cast<PFN_EnumPhys>(gipa(inst, "vkEnumeratePhysicalDevices"));
    auto create_dev = reinterpret_cast<PFN_CreateDevice>(gipa(inst, "vkCreateDevice"));
    auto destroy_inst = reinterpret_cast<PFN_DestroyInstance>(gipa(inst, "vkDestroyInstance"));
    auto gdpa = reinterpret_cast<PFN_GDPA>(gipa(inst, "vkGetDeviceProcAddr"));
    uint32_t phys_cnt = 1;
    void *phys = nullptr;
    assert(enum_phys(inst, &phys_cnt, &phys) == 0 && phys != nullptr);

    float prio = 1.0f;
    VkDeviceQueueCreateInfoMin qci{2, nullptr, 0, 0, 1, &prio};
    VkDeviceCreateInfoMin dci{};
    dci.sType = 3;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    void *dev = nullptr;
    assert(create_dev(phys, &dci, nullptr, &dev) == 0 && dev != nullptr);

    auto get_queue = reinterpret_cast<PFN_GetQueue>(gdpa(dev, "vkGetDeviceQueue"));
    auto destroy_dev = reinterpret_cast<PFN_DestroyDevice>(gdpa(dev, "vkDestroyDevice"));
    auto create_sm = reinterpret_cast<PFN_CreateShaderModule>(gdpa(dev, "vkCreateShaderModule"));
    auto destroy_sm = reinterpret_cast<PFN_DestroyShaderModule>(gdpa(dev, "vkDestroyShaderModule"));
    auto create_pl = reinterpret_cast<PFN_CreatePipelineLayout>(gdpa(dev, "vkCreatePipelineLayout"));
    auto destroy_pl = reinterpret_cast<PFN_DestroyPipelineLayout>(gdpa(dev, "vkDestroyPipelineLayout"));
    auto create_cp = reinterpret_cast<PFN_CreateComputePipelines>(gdpa(dev, "vkCreateComputePipelines"));
    auto destroy_pipe = reinterpret_cast<PFN_DestroyPipeline>(gdpa(dev, "vkDestroyPipeline"));
    auto create_pool = reinterpret_cast<PFN_CreateCommandPool>(gdpa(dev, "vkCreateCommandPool"));
    auto destroy_pool = reinterpret_cast<PFN_DestroyCommandPool>(gdpa(dev, "vkDestroyCommandPool"));
    auto alloc_cb = reinterpret_cast<PFN_AllocateCommandBuffers>(gdpa(dev, "vkAllocateCommandBuffers"));
    auto free_cb = reinterpret_cast<PFN_FreeCommandBuffers>(gdpa(dev, "vkFreeCommandBuffers"));
    auto begin_cb = reinterpret_cast<PFN_BeginCommandBuffer>(gdpa(dev, "vkBeginCommandBuffer"));
    auto bind_pipe = reinterpret_cast<PFN_CmdBindPipeline>(gdpa(dev, "vkCmdBindPipeline"));
    auto dispatch = reinterpret_cast<PFN_CmdDispatch>(gdpa(dev, "vkCmdDispatch"));
    auto end_cb = reinterpret_cast<PFN_EndCommandBuffer>(gdpa(dev, "vkEndCommandBuffer"));
    auto submit = reinterpret_cast<PFN_QueueSubmit>(gdpa(dev, "vkQueueSubmit"));
    assert(create_sm && create_cp && alloc_cb && submit);

    void *queue = nullptr;
    get_queue(dev, 0, 0, &queue);
    assert(queue != nullptr);

    // Load a minimal SPIR-V compute shader (fallback to valid SPIR-V header words if file not in cwd).
    std::vector<uint32_t> spv_words = {0x07230203U, 0x00010000U, 0x00080001U, 12U, 0U};
    if (std::ifstream ifs("corpus_synth_probes/cs_iadd.spv", std::ios::binary); ifs.good()) {
        ifs.seekg(0, std::ios::end);
        auto sz = static_cast<size_t>(ifs.tellg());
        if (sz >= 20 && (sz % 4) == 0) {
            spv_words.resize(sz / 4);
            ifs.seekg(0);
            ifs.read(reinterpret_cast<char *>(spv_words.data()), static_cast<std::streamsize>(sz));
        }
    }

    VkShaderModuleCreateInfoTest smci{16, nullptr, 0, spv_words.size() * 4, spv_words.data()};
    uint64_t sm = 0;
    assert(create_sm(dev, &smci, nullptr, &sm) == 0 && sm != 0);

    VkPipelineLayoutCreateInfoTest plci{30, nullptr, 0, 0, nullptr, 0, nullptr};
    uint64_t pl = 0;
    assert(create_pl(dev, &plci, nullptr, &pl) == 0 && pl != 0);

    VkComputePipelineCreateInfoTest cpci{};
    cpci.sType = 29;
    cpci.stage.sType = 18;
    cpci.stage.stage = 0x20U; // VK_SHADER_STAGE_COMPUTE_BIT
    cpci.stage.module = sm;
    cpci.stage.pName = "main";
    cpci.layout = pl;
    uint64_t pipe = 0;
    assert(create_cp(dev, 0, 1, &cpci, nullptr, &pipe) == 0 && pipe != 0);

    VkCommandPoolCreateInfoTest pool_ci{39, nullptr, 0, 0};
    uint64_t pool = 0;
    assert(create_pool(dev, &pool_ci, nullptr, &pool) == 0 && pool != 0);

    VkCommandBufferAllocateInfoTest cbai{40, nullptr, pool, 0, 1};
    void *cb = nullptr;
    assert(alloc_cb(dev, &cbai, &cb) == 0 && cb != nullptr);

    VkCommandBufferBeginInfoTest cbbi{42, nullptr, 0, nullptr};
    assert(begin_cb(cb, &cbbi) == 0);
    bind_pipe(cb, 1, pipe);
    dispatch(cb, 4, 2, 1);
    assert(end_cb(cb) == 0);

    VkSubmitInfoTest si{};
    si.sType = 4;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    assert(submit(queue, 1, &si, 0) == 0);

    // Verify all 4 guest trampolines fired with valid AAPCS64 stack & TLS canary
    assert(g_bridge.tls_canary_verified && g_bridge.guest_stack_verified);
    assert(get_inv("vkCreateShaderModule") == 1);
    assert(get_inv("vkCreateComputePipelines") == 1);
    assert(get_inv("vkAllocateCommandBuffers") == 1);
    assert(get_inv("vkQueueSubmit") == 1);

    // Verify KBASE_IOCTL_CS_QUEUE_KICK fired with non-empty Valhall CSF ring bytes
    uint64_t non_empty_kicks = 0, last_nonzero_bytes = 0;
    mali_kbase_stub_get_csf_ring_stats(&non_empty_kicks, &last_nonzero_bytes);
    assert(non_empty_kicks >= 1 && last_nonzero_bytes >= 12);
    uint64_t csf_words = 0, move48_ops = 0, call_ops = 0, run_compute_ops = 0, flush_ops = 0, sync_ops = 0;
    mali_kbase_stub_get_csf_opcode_stats(&csf_words, &move48_ops, &call_ops, &run_compute_ops, &flush_ops, &sync_ops);
    assert(csf_words >= 1);

    free_cb(dev, pool, 1, &cb);
    destroy_pool(dev, pool, nullptr);
    destroy_pipe(dev, pipe, nullptr);
    destroy_pl(dev, pl, nullptr);
    destroy_sm(dev, sm, nullptr);
    destroy_dev(dev, nullptr);
    destroy_inst(inst, nullptr);

    bind_raw(nullptr);
    clear_tramp();
    dlclose(h);

    std::printf("[ddk_vulkan_icd:aapcs64_trampolines] 456 slots bound, WSI native preserved, compute pipeline + CS_QUEUE_KICK (non_empty_kicks=%llu, ring_nonzero_bytes=%llu) PASS\n",
                static_cast<unsigned long long>(non_empty_kicks),
                static_cast<unsigned long long>(last_nonzero_bytes));
}

} // namespace

using PFN_InitLiftedGuest = int (*)(const char *, MaliVulkanGuestBootstrapResult *);
using PFN_IsGuestReady = int (*)();
using PFN_GetGuestFn = MaliVulkanLiftedGuestFn (*)(const char *);

void exerciseGuestBootstrap() {
#ifdef MALI_VULKAN_ICD_DDK_SO_PATH
    void *h = dlopen(MALI_VULKAN_ICD_DIRECT_SO_PATH, RTLD_NOW | RTLD_LOCAL);
    assert(h != nullptr);
    auto init_guest = reinterpret_cast<PFN_InitLiftedGuest>(dlsym(h, "mali_vulkan_icd_init_lifted_guest"));
    auto is_ready = reinterpret_cast<PFN_IsGuestReady>(dlsym(h, "mali_vulkan_icd_is_lifted_guest_ready"));
    auto get_fn = reinterpret_cast<PFN_GetGuestFn>(dlsym(h, "mali_vulkan_icd_get_guest_entrypoint_fn"));
    assert(init_guest != nullptr && is_ready != nullptr && get_fn != nullptr);

    MaliVulkanGuestBootstrapResult res{};
    int rc = init_guest(MALI_VULKAN_ICD_DDK_SO_PATH, &res);
    assert(rc == 0);
    assert(res.ok == 1);
    assert(res.libcpp_mapped == 1);
    assert(res.libcpp_image_base == 0x500000000ULL);
    assert(res.bss_seeded == 1);
    assert(is_ready() == 1);
    assert(res.image_base == 0x400000000ULL);
    assert(res.image_size > 0x1000000ULL);
    assert(res.relative_relocs_applied > 0);
    assert(res.glob_dat_relocs_applied > 0);
    assert(res.plt_slots_bound > 0);
    assert(res.vk_entrypoints_discovered == 456);
    auto get_ddk_rel = reinterpret_cast<const char *(*)()>(dlsym(h, "mali_vulkan_icd_get_detected_ddk_release"));
    assert(get_ddk_rel != nullptr);
    const char *rel = get_ddk_rel();
    assert(rel != nullptr && std::strncmp(rel, "r54p3-", 6) == 0);
    auto get_unlifted = reinterpret_cast<uint64_t (*)()>(dlsym(h, "mali_vulkan_icd_get_unlifted_guest_hits"));
    auto jit_dispatch = reinterpret_cast<void (*)(AOTCPUState *, uint64_t)>(dlsym(h, "mali_jit_dispatch"));
    assert(get_unlifted != nullptr && jit_dispatch != nullptr);
    uint64_t before_hits = get_unlifted();
    AOTCPUState dummy_cpu{};
    dummy_cpu.x[0] = 0x12345678ULL;
    jit_dispatch(&dummy_cpu, 0x400001234ULL);
    assert(get_unlifted() == before_hits + 1);
    assert(dummy_cpu.x[0] == 0ULL);
    std::printf("[ddk_vulkan_icd:guest_bootstrap] img=0x%llx (%llu B) rel=%u glob=%u plt=%u/%u ia=%u/%u vk_bound=%u/%u aot=%u PASS\n",
                static_cast<unsigned long long>(res.image_base),
                static_cast<unsigned long long>(res.image_size),
                res.relative_relocs_applied, res.glob_dat_relocs_applied,
                res.plt_slots_bound, res.plt_slots_total,
                res.init_array_succeeded, res.init_array_total,
                res.vk_trampolines_bound, res.vk_entrypoints_discovered,
                res.has_lifted_aot);
    dlclose(h);
#endif
}


static void test_kbase_stub_csf_v30_ioctls() {
    std::string direct_path(MALI_VULKAN_ICD_DIRECT_SO_PATH);
    std::string stub_path = direct_path.substr(0, direct_path.find_last_of('/')) + "/libmali_kbase_emu_stub.so";
    void *h = dlopen(stub_path.c_str(), RTLD_NOW);
    assert(h != nullptr);
    auto open_fn = reinterpret_cast<int (*)(const char *, int, unsigned int)>(dlsym(h, "mali_kbase_backend_open"));
    auto close_fn = reinterpret_cast<int (*)(int)>(dlsym(h, "mali_kbase_backend_close"));
    auto ioctl_fn = reinterpret_cast<int (*)(int, unsigned long, void *)>(dlsym(h, "mali_kbase_backend_ioctl"));
    auto mmap_fn = reinterpret_cast<void *(*)(void *, size_t, int, int, int, int64_t)>(dlsym(h, "mali_kbase_backend_mmap"));
    auto stats_fn = reinterpret_cast<void (*)(uint64_t *, uint64_t *, uint64_t *, uint64_t *, uint64_t *, uint64_t *)>(
        dlsym(h, "mali_kbase_stub_get_csf_opcode_stats"));
    assert(open_fn && close_fn && ioctl_fn && mmap_fn && stats_fn);

    int fd = open_fn("/dev/mali0", O_RDWR, 0);
    assert(fd >= 0);

    struct basep_cs_group_control grp{};
    struct basep_cs_stream_control streams[4]{};
    union kbase_ioctl_cs_get_glb_iface glb{};
    glb.in.max_group_num = 1;
    glb.in.max_total_stream_num = 4;
    glb.in.groups_ptr = reinterpret_cast<uint64_t>(&grp);
    glb.in.streams_ptr = reinterpret_cast<uint64_t>(streams);
    assert(ioctl_fn(fd, KBASE_IOCTL_CS_GET_GLB_IFACE, &glb) == 0);
    assert(glb.out.group_num == 1U && glb.out.total_stream_num == 4U);
    assert(glb.out.instr_features == 0x00000043U);
    assert(grp.stream_num == 4U && streams[0].features == 0x00010860U);

    union kbase_ioctl_cs_tiler_heap_init th{};
    th.in.chunk_size = 131072U;
    th.in.initial_chunks = 1U;
    th.in.max_chunks = 4U;
    assert(ioctl_fn(fd, KBASE_IOCTL_CS_TILER_HEAP_INIT, &th) == 0);
    assert(th.out.gpu_heap_va != 0ULL && th.out.first_chunk_va != 0ULL);

    union kbase_ioctl_cs_queue_bind qb{};
    qb.in.buffer_gpu_addr = 0x10000000ULL;
    qb.in.group_handle = 1U;
    qb.in.csi_index = 0U;
    assert(ioctl_fn(fd, KBASE_IOCTL_CS_QUEUE_BIND, &qb) == 0);
    assert(qb.out.mmap_handle >= 0x40000000ULL);
    void *user_io = mmap_fn(nullptr, 3U * 4096U, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                            static_cast<int64_t>(qb.out.mmap_handle));
    assert(user_io != MAP_FAILED && user_io != nullptr);

    union kbase_ioctl_mem_alloc ma{};
    ma.in.va_pages = 1;
    ma.in.commit_pages = 1;
    ma.in.flags = 0x20200f;
    assert(ioctl_fn(fd, KBASE_IOCTL_MEM_ALLOC, &ma) == 0);
    uint64_t *ring = static_cast<uint64_t *>(
        mmap_fn(nullptr, 4096U, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<int64_t>(ma.out.gpu_va)));
    assert(ring != MAP_FAILED && ring != nullptr);
    ring[0] = 0x0116000012345000ULL;
    ring[1] = 0x0400ff0000000000ULL;
    ring[2] = 0x2410490000000211ULL;
    ring[3] = 0x2510484a00000001ULL;

    uint64_t w0 = 0, m0 = 0, c0 = 0, rc0 = 0, f0 = 0, s0 = 0;
    stats_fn(&w0, &m0, &c0, &rc0, &f0, &s0);
    struct kbase_ioctl_cs_queue_register qr{};
    qr.buffer_gpu_addr = ma.out.gpu_va;
    qr.buffer_size = 4096U;
    assert(ioctl_fn(fd, KBASE_IOCTL_CS_QUEUE_REGISTER, &qr) == 0);
    struct kbase_ioctl_cs_queue_kick kick{};
    kick.buffer_gpu_addr = ma.out.gpu_va;
    assert(ioctl_fn(fd, KBASE_IOCTL_CS_QUEUE_KICK, &kick) == 0);
    uint64_t w1 = 0, m1 = 0, c1 = 0, rc1 = 0, f1 = 0, s1 = 0;
    stats_fn(&w1, &m1, &c1, &rc1, &f1, &s1);
    assert(rc1 == rc0 + 1U);
    assert(m1 == m0 + 1U);
    assert(f1 == f0 + 1U);
    assert(s1 == s0 + 1U);

    close_fn(fd);
    dlclose(h);
    std::printf("  [PASS] test_kbase_stub_csf_v30_ioctls\n");
}


extern "C" void mali_kbase_stub_set_gpu_run_hook(MaliCsfGpuRunHookFn fn, void *user_data);
extern "C" void mali_kbase_stub_get_csf_graphics_stats(uint64_t *out_run_idvs_ops,
                                                       uint64_t *out_run_fragment_ops,
                                                       uint64_t *out_run_fullscreen_ops,
                                                       uint64_t *out_run_compute_indirect_ops,
                                                       uint64_t *out_events_pushed,
                                                       uint64_t *out_events_read);

static void test_csffw_v31_va_hook_and_event_pipe() {
    mali_kbase_backend_reset_stats();
    int fd = mali_kbase_backend_open("/dev/mali0", 0, 0);
    assert(fd >= 10000);

    // Non-identity MEM_ALLOC + mmap: gpu_va (0x10000000) != host_ptr
    union kbase_ioctl_mem_alloc ma{};
    ma.in.va_pages = 2;
    ma.in.commit_pages = 2;
    ma.in.flags = 0xFULL;
    assert(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_MEM_ALLOC, &ma) == 0);
    uint64_t ring_va = ma.out.gpu_va;
    void *ring_ptr = mali_kbase_backend_mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<int64_t>(ring_va));
    assert(ring_ptr != MAP_FAILED && ring_ptr != nullptr);
    assert(reinterpret_cast<uint64_t>(ring_ptr) != ring_va);

    // Separate non-identity sync page
    union kbase_ioctl_mem_alloc sma{};
    sma.in.va_pages = 1;
    sma.in.commit_pages = 1;
    assert(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_MEM_ALLOC, &sma) == 0);
    uint64_t sync_va = sma.out.gpu_va;
    auto *sync_ptr = static_cast<uint32_t *>(
        mali_kbase_backend_mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<int64_t>(sync_va)));
    assert(sync_ptr != MAP_FAILED && sync_ptr != nullptr);
    *sync_ptr = 41U;

    struct kbase_ioctl_cs_queue_register qr{};
    qr.buffer_gpu_addr = ring_va;
    qr.buffer_size = 4096;
    assert(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_REGISTER, &qr) == 0);

    // Emit MOVE48 r6 (SRDT), MOVE32 r33, MOVE32 r37..39=(2,3,4), RUN_COMPUTE, RUN_IDVS, RUN_FRAGMENT, MOVE48 r48=sync_va, MOVE32 r50=1, SYNC_ADD32
    auto *w = static_cast<uint64_t *>(ring_ptr);
    w[0] = (0x01ULL << 56) | (6ULL << 48) | (0x12345678ULL);          // MOVE48 r6
    w[1] = (0x02ULL << 56) | (33ULL << 48) | 0x8000001fULL;           // MOVE32 r33
    w[2] = (0x02ULL << 56) | (37ULL << 48) | 2ULL;                    // MOVE32 r37 (wg_x=2)
    w[3] = (0x02ULL << 56) | (38ULL << 48) | 3ULL;                    // MOVE32 r38 (wg_y=3)
    w[4] = (0x02ULL << 56) | (39ULL << 48) | 4ULL;                    // MOVE32 r39 (wg_z=4)
    w[5] = (0x04ULL << 56);                                           // RUN_COMPUTE
    w[6] = (0x06ULL << 56);                                           // RUN_IDVS
    w[7] = (0x07ULL << 56);                                           // RUN_FRAGMENT
    w[8] = (0x01ULL << 56) | (48ULL << 48) | (sync_va & 0xFFFFFFFFFFFFULL); // MOVE48 r48 = sync_va
    w[9] = (0x02ULL << 56) | (50ULL << 48) | 1ULL;                    // MOVE32 r50 = 1
    w[10] = (0x25ULL << 56) | (48ULL << 40) | (50ULL << 32) | 1ULL;   // SYNC_ADD32 [r48] += r50

    // Verify custom GPU run hook receives decoded wg/r33/srdt and chains to default stub
    struct HookLog {
        int calls = 0;
        uint32_t last_wg_x = 0, last_wg_y = 0, last_wg_z = 0;
        uint64_t last_srdt = 0;
    } hlog;
    auto custom_hook = [](struct csffw_emu_state *st, const MaliCsfGpuRunInfo *info, void *ud) {
        auto *hl = static_cast<HookLog *>(ud);
        hl->calls++;
        if (info->opcode == 0x04) {
            hl->last_wg_x = info->wg_x;
            hl->last_wg_y = info->wg_y;
            hl->last_wg_z = info->wg_z;
            hl->last_srdt = info->srdt_va;
        }
        default_valhall_gpu_run_stub(st, info, nullptr);
    };
    mali_kbase_stub_set_gpu_run_hook(custom_hook, &hlog);

    struct kbase_ioctl_cs_queue_kick kick{};
    kick.buffer_gpu_addr = ring_va;
    assert(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_KICK, &kick) == 0);
    mali_kbase_stub_set_gpu_run_hook(nullptr, nullptr);

    // 1. Non-identity VA translation updated sync_ptr safely (41 + 1 == 42)
    assert(*sync_ptr == 42U);
    // 2. Custom hook saw all 3 GPU dispatches with exact compute metadata
    assert(hlog.calls == 3);
    assert(hlog.last_wg_x == 2 && hlog.last_wg_y == 3 && hlog.last_wg_z == 4);
    assert(hlog.last_srdt == 0x12345678ULL);

    // 3. Graphics counters report RUN_IDVS=1 and RUN_FRAGMENT=1
    uint64_t idvs = 0, frag = 0, fs = 0, ci = 0, ev_push = 0, ev_read = 0;
    mali_kbase_stub_get_csf_graphics_stats(&idvs, &frag, &fs, &ci, &ev_push, &ev_read);
    assert(idvs == 1 && frag == 1 && ev_push >= 1);

    // 4. Async CSF event pipe wakes poll() and delivers BASE_CSF_NOTIFICATION_EVENT via read()
    struct pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    int prc = mali_kbase_backend_poll(&pfd, 1, 100);
    assert(prc == 1 && (pfd.revents & POLLIN));
    struct base_csf_notification notif{};
    notif.type = 0xFF;
    int64_t rbytes = mali_kbase_backend_read(fd, &notif, sizeof(notif));
    assert(rbytes == static_cast<int64_t>(sizeof(notif)));
    assert(notif.type == BASE_CSF_NOTIFICATION_EVENT);

    mali_kbase_backend_close(fd);
    std::printf("  [PASS] test_csffw_v31_va_hook_and_event_pipe\n");
}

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
    exerciseGuestBootstrap();
    exerciseGuestTrampolinesAndComputeCsf();

    std::printf("[PASS] test_ddk_vulkan_icd (dual-mode + headless WSI + real libvulkan.so.1 loader)\n");
        test_kbase_stub_csf_v30_ioctls();
        test_csffw_v31_va_hook_and_event_pipe();
    return 0;
}
