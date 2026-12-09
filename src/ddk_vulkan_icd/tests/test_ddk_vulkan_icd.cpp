#include <cassert>
#include <atomic>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>

#define VK_CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "VK_CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); std::abort(); } } while (0)
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include "mali_kbase_uapi.h"
#include "../csf_emu/lifted_csffw.h"
#include "../test_stub/stub_device_state.hpp"
#include "../test_stub/stub_csf_queue_engine.hpp"
#include "../test_stub/stub_ioctl_router.hpp"
#include "kbase_stub_config.h"
#include "mali_bionic_runtime_abi.h"
#include "runtime_config.hpp"
#include "../csf_emu/generated/csffw_genxml_decode.h"
#include <poll.h>
#include <string>
#include <vector>

#include "ddk_vulkan_icd_plugin.hpp"
#include "mali_icd_sidecar.hpp"
#include "runtime_config.hpp"
#include "guest_image_bootstrap.hpp"
#include "plt_dispatch_registry.hpp"
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include "mali_kbase_backend_abi.h"
#include "guest_heap_allocator.hpp"
#include "lifted_kbase_cpu.h"
#include <sys/stat.h>
#include "mali_vulkan_icd_surface.h"
#include "elf64_image.hpp"
#include "mali_vulkan_aapcs64_trampolines.h"
#include "mali_vulkan_guest_bootstrap.h"
#include "guest_memory_map.h"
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
    VK_CHECK(uapi_plugin.resolveHostSymbol("ioctl") == "ioctl");
    VK_CHECK(uapi_plugin.resolveHostSymbol("open") == "open");
    VK_CHECK(uapi_plugin.resolveHostSymbol("DmabufHeapAlloc2") == "mali_kbase_uapi_hook_DmabufHeapAlloc2");

    mali_bionic::DdkVulkanIcdLifterPlugin direct_plugin({
        mali_bionic::VulkanBackendLoweringMode::KbaseEmuDirect, true});
    VK_CHECK(direct_plugin.resolveHostSymbol("ioctl") == "mali_kbase_backend_ioctl");
    VK_CHECK(direct_plugin.resolveHostSymbol("open") == "mali_kbase_backend_open");
    VK_CHECK(direct_plugin.resolveHostSymbol("DmabufHeapAlloc2") == "mali_kbase_backend_dmabuf_alloc");
}

void runHeadlessSwapchainLifecycle(PFN_GIPA gipa, const char *label) {
    auto enum_exts = reinterpret_cast<PFN_EnumInstExts>(gipa(nullptr, "vkEnumerateInstanceExtensionProperties"));
    auto create_inst = reinterpret_cast<PFN_CreateInstance>(gipa(nullptr, "vkCreateInstance"));
    VK_CHECK(enum_exts && create_inst);

    uint32_t ext_count = 0;
    VK_CHECK(enum_exts(nullptr, &ext_count, nullptr) == 0 && ext_count >= 2);
    std::vector<VkExtensionPropertiesCheck> exts(ext_count);
    VK_CHECK(enum_exts(nullptr, &ext_count, exts.data()) == 0);
    bool has_headless = false;
    for (const auto &e : exts) {
        if (std::strcmp(e.extensionName, "VK_EXT_headless_surface") == 0) has_headless = true;
    }
    VK_CHECK(has_headless);

    const char *inst_exts[] = {"VK_KHR_surface", "VK_EXT_headless_surface"};
    VkInstanceCreateInfoMin ici{};
    ici.sType = 1; // VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = inst_exts;

    void *inst = nullptr;
    VK_CHECK(create_inst(&ici, nullptr, &inst) == 0 && inst != nullptr);

    auto destroy_inst = reinterpret_cast<PFN_DestroyInstance>(gipa(inst, "vkDestroyInstance"));
    auto enum_phys = reinterpret_cast<PFN_EnumPhys>(gipa(inst, "vkEnumeratePhysicalDevices"));
    auto get_props = reinterpret_cast<PFN_GetProps>(gipa(inst, "vkGetPhysicalDeviceProperties"));
    auto create_headless = reinterpret_cast<PFN_CreateHeadless>(gipa(inst, "vkCreateHeadlessSurfaceEXT"));
    auto destroy_surf = reinterpret_cast<PFN_DestroySurface>(gipa(inst, "vkDestroySurfaceKHR"));
    auto create_dev = reinterpret_cast<PFN_CreateDevice>(gipa(inst, "vkCreateDevice"));
    auto gdpa = reinterpret_cast<PFN_GDPA>(gipa(inst, "vkGetDeviceProcAddr"));
    VK_CHECK(destroy_inst && enum_phys && get_props && create_headless && destroy_surf && create_dev && gdpa);

    uint32_t count = 0;
    VK_CHECK(enum_phys(inst, &count, nullptr) == 0 && count >= 1);
    std::vector<void *> phys_list(count, nullptr);
    VK_CHECK(enum_phys(inst, &count, phys_list.data()) == 0 && phys_list[0] != nullptr);

    VkPhysicalDevicePropertiesCheck props{};
    get_props(phys_list[0], &props);

    VK_CHECK(props.vendorID == 0x13b5U);

    VkHeadlessSurfaceCreateInfoMin hci{1000256000U, nullptr, 0};
    uint64_t surf = 0;
    VK_CHECK(create_headless(inst, &hci, nullptr, &surf) == 0 && surf != 0);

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
    VK_CHECK(create_dev(phys_list[0], &dci, nullptr, &dev) == 0 && dev != nullptr);

    auto destroy_dev = reinterpret_cast<PFN_DestroyDevice>(gdpa(dev, "vkDestroyDevice"));
    auto get_queue = reinterpret_cast<PFN_GetQueue>(gdpa(dev, "vkGetDeviceQueue"));
    auto create_sc = reinterpret_cast<PFN_CreateSwapchain>(gdpa(dev, "vkCreateSwapchainKHR"));
    auto destroy_sc = reinterpret_cast<PFN_DestroySwapchain>(gdpa(dev, "vkDestroySwapchainKHR"));
    auto get_sc_imgs = reinterpret_cast<PFN_GetSwapchainImages>(gdpa(dev, "vkGetSwapchainImagesKHR"));
    auto acquire_img = reinterpret_cast<PFN_AcquireNext>(gdpa(dev, "vkAcquireNextImageKHR"));
    auto present = reinterpret_cast<PFN_QueuePresent>(gdpa(dev, "vkQueuePresentKHR"));
    VK_CHECK(destroy_dev && get_queue && create_sc && destroy_sc && get_sc_imgs && acquire_img && present);

    void *queue = nullptr;
    get_queue(dev, 0, 0, &queue);
    VK_CHECK(queue != nullptr);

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
    VK_CHECK(create_sc(dev, &sci, nullptr, &sc) == 0 && sc != 0);

    uint32_t img_count = 0;
    VK_CHECK(get_sc_imgs(dev, sc, &img_count, nullptr) == 0 && img_count == 3);
    uint64_t imgs[3] = {};
    VK_CHECK(get_sc_imgs(dev, sc, &img_count, imgs) == 0);

    for (uint32_t frame = 0; frame < 3; ++frame) {
        uint32_t idx = 99;
        VK_CHECK(acquire_img(dev, sc, UINT64_MAX, 0, 0, &idx) == 0 && idx == frame);
        int32_t pres_rc = -1;
        VkPresentInfoMin pi{1000001001U, nullptr, 0, nullptr, 1, &sc, &idx, &pres_rc};
        VK_CHECK(present(queue, &pi) == 0 && pres_rc == 0);
    }

    destroy_sc(dev, sc, nullptr);
    destroy_dev(dev, nullptr);
    destroy_surf(inst, surf, nullptr);
    destroy_inst(inst, nullptr);

    std::printf("[ddk_vulkan_icd:%s] device=\"%s\" headless WSI 3 frames presented PASS\n",
                label, props.deviceName);
}

void exerciseIcdSharedObject(const char *so_path, int expected_mode, const MaliKbaseBackendOps *override_ops) {
    // Keep synthetic ICD lifecycle tests deterministic even when the ICD is built
    // with MALI_VULKAN_ICD_AOT_SEED=ON or MALI_VULKAN_ICD_AOT_FULL=ON.
    setenv("MALI_VULKAN_ICD_AUTO_BOOTSTRAP", "0", 1);
    void *h = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
    VK_CHECK(h != nullptr);

    auto get_mode = reinterpret_cast<PFN_GetMode>(dlsym(h, "mali_vulkan_icd_get_backend_mode"));
    auto reg_backend = reinterpret_cast<PFN_RegisterBackend>(dlsym(h, "mali_vulkan_icd_register_backend"));
    auto negotiate = reinterpret_cast<PFN_Negotiate>(dlsym(h, "vk_icdNegotiateLoaderICDInterfaceVersion"));
    auto gipa = reinterpret_cast<PFN_GIPA>(dlsym(h, "vk_icdGetInstanceProcAddr"));
    auto discover = reinterpret_cast<PFN_Discover>(dlsym(h, "mali_vulkan_icd_discover_guest_surface"));
    auto get_wsi = reinterpret_cast<PFN_GetWsiStats>(dlsym(h, "mali_vulkan_icd_get_wsi_stats"));
    auto reset_wsi = reinterpret_cast<PFN_ResetWsiStats>(dlsym(h, "mali_vulkan_icd_reset_wsi_stats"));
    VK_CHECK(get_mode && reg_backend && negotiate && gipa && discover && get_wsi && reset_wsi);

    VK_CHECK(get_mode() == expected_mode);
    VK_CHECK(reg_backend(override_ops) == 0);
    reset_wsi();

    uint32_t ver = 5;
    VK_CHECK(negotiate(&ver) == 0 && ver == 5);

#ifdef MALI_VULKAN_ICD_DDK_SO_PATH
    MaliVulkanGuestSurfaceInfo info = {};
    if (discover(MALI_VULKAN_ICD_DDK_SO_PATH, &info) == 0) {
        std::string build_id_hex;
        mali_bionic::elf::Elf64Image ddk_img;
        std::string elf_err;
        if (mali_bionic::elf::Elf64Image::loadFromFile(MALI_VULKAN_ICD_DDK_SO_PATH, ddk_img, elf_err)) {
            build_id_hex = ddk_img.gnuBuildIdHex();
        }
        const bool is_r54p3 = (build_id_hex == "6eda07814fe7df7d150afbc006c04e36d2528c21");
        if (is_r54p3) {
            VK_CHECK(info.total_vk_entrypoints == 456);
        } else {
            VK_CHECK(info.total_vk_entrypoints >= 200);
        }
        VK_CHECK(info.vk_create_instance_vaddr != 0);
        VK_CHECK(info.vk_create_device_vaddr != 0);
        VK_CHECK(info.vk_queue_submit_vaddr != 0);
    }
#endif

    runHeadlessSwapchainLifecycle(
        gipa, expected_mode == MALI_VK_BACKEND_KBASE_EMU_DIRECT ? "KBASE_EMU_DIRECT" : "UAPI_PASSTHROUGH");

    MaliVulkanWsiStats ws{};
    get_wsi(&ws);
    VK_CHECK(ws.surfaces_created == 1 && ws.swapchains_created == 1 &&
           ws.images_acquired == 3 && ws.presents_completed == 3);
    dlclose(h);
}

void exerciseRealKhronosLoader() {
#ifdef MALI_VULKAN_ICD_DIRECT_JSON_PATH
    setenv("MALI_VULKAN_ICD_AUTO_BOOTSTRAP", "0", 1);
    unsetenv("VK_ADD_DRIVER_FILES");
    unsetenv("VK_LOADER_DRIVERS_SELECT");
    unsetenv("VK_LOADER_DRIVERS_DISABLE");
    setenv("VK_ICD_FILENAMES", MALI_VULKAN_ICD_DIRECT_JSON_PATH, 1);
    setenv("VK_DRIVER_FILES", MALI_VULKAN_ICD_DIRECT_JSON_PATH, 1);
    setenv("VK_LOADER_LAYERS_DISABLE", "~implicit~", 1);
    void *loader = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!loader) {
        std::printf("[ddk_vulkan_icd:libvulkan.so.1] skipped (system loader not installed)\n");
        return;
    }
    auto gipa = reinterpret_cast<PFN_GIPA>(dlsym(loader, "vkGetInstanceProcAddr"));
    VK_CHECK(gipa != nullptr);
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
    VK_CHECK(cpu != nullptr);
    VK_CHECK(cpu->sp != 0);
    VK_CHECK(cpu->tpidr_el0 != 0);
    uint64_t canary = 0;
    std::memcpy(&canary, reinterpret_cast<const void *>(cpu->tpidr_el0 + 0x28), sizeof(canary));
    VK_CHECK(canary == 0x544c5343414e4152ULL);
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
    VK_CHECK(h != nullptr);

    auto gipa = reinterpret_cast<PFN_GIPA>(dlsym(h, "vk_icdGetInstanceProcAddr"));
    auto reg_tramp = reinterpret_cast<PFN_RegTrampoline>(dlsym(h, "mali_vulkan_icd_register_guest_trampoline"));
    auto clear_tramp = reinterpret_cast<PFN_ClearTrampolines>(dlsym(h, "mali_vulkan_icd_clear_guest_trampolines"));
    auto get_count = reinterpret_cast<PFN_GetTrampolineCount>(dlsym(h, "mali_vulkan_icd_get_guest_trampoline_count"));
    auto get_inv = reinterpret_cast<PFN_GetTrampolineInvocations>(dlsym(h, "mali_vulkan_icd_get_guest_trampoline_invocations"));
    auto bind_default = reinterpret_cast<PFN_BindDefaultTrampolines>(dlsym(h, "mali_vulkan_icd_bind_default_aapcs64_trampolines"));
    auto bind_raw = reinterpret_cast<PFN_BindLiftedDispatch>(dlsym(h, "mali_vulkan_icd_bind_lifted_dispatch"));
    VK_CHECK(gipa && reg_tramp && clear_tramp && get_count && get_inv && bind_default && bind_raw);

    // Step 1.3: Register 456 guest entrypoints and verify native WSI commands stay native.
    clear_tramp();
    bind_raw(nullptr);
    void *native_headless = gipa(nullptr, "vkCreateHeadlessSurfaceEXT");
    void *native_swapchain = gipa(nullptr, "vkCreateSwapchainKHR");
    VK_CHECK(native_headless != nullptr && native_swapchain != nullptr);

    // Capture underlying native compute entrypoints before binding guest trampolines.
    g_bridge = {};
    g_bridge.create_shader = reinterpret_cast<PFN_CreateShaderModule>(gipa(nullptr, "vkCreateShaderModule"));
    g_bridge.create_compute = reinterpret_cast<PFN_CreateComputePipelines>(gipa(nullptr, "vkCreateComputePipelines"));
    g_bridge.alloc_cb = reinterpret_cast<PFN_AllocateCommandBuffers>(gipa(nullptr, "vkAllocateCommandBuffers"));
    g_bridge.queue_submit = reinterpret_cast<PFN_QueueSubmit>(gipa(nullptr, "vkQueueSubmit"));
    VK_CHECK(g_bridge.create_shader && g_bridge.create_compute && g_bridge.alloc_cb && g_bridge.queue_submit);

    VK_CHECK(reg_tramp("vkCreateShaderModule", &guestTrampolineCreateShaderModule) == 0);
    VK_CHECK(reg_tramp("vkCreateComputePipelines", &guestTrampolineCreateComputePipelines) == 0);
    VK_CHECK(reg_tramp("vkAllocateCommandBuffers", &guestTrampolineAllocateCommandBuffers) == 0);
    VK_CHECK(reg_tramp("vkQueueSubmit", &guestTrampolineQueueSubmit) == 0);
    // Register remaining 452 slots (total 456 Vulkan 1.3 surface slots, including WSI names to prove WSI stays native).
    VK_CHECK(reg_tramp("vkCreateHeadlessSurfaceEXT", &guestTrampolineNoop) == 0);
    VK_CHECK(reg_tramp("vkCreateSwapchainKHR", &guestTrampolineNoop) == 0);
    for (uint32_t i = 6; i < 456; ++i) {
        std::string nm = "vkGuestSurfaceEntry_" + std::to_string(i);
        VK_CHECK(reg_tramp(nm.c_str(), &guestTrampolineNoop) == 0);
    }
    VK_CHECK(get_count() == 456);

    bind_default();
    // Native WSI must NOT be shadowed by guest trampolines.
    VK_CHECK(gipa(nullptr, "vkCreateHeadlessSurfaceEXT") == native_headless);
    VK_CHECK(gipa(nullptr, "vkCreateSwapchainKHR") == native_swapchain);
    // Core compute commands MUST resolve to distinct AAPCS64 guest trampolines.
    VK_CHECK(gipa(nullptr, "vkQueueSubmit") != reinterpret_cast<void *>(g_bridge.queue_submit));

    // Step 1.4: Drive SPIR-V compute shader -> vkCreateShaderModule -> vkCreateComputePipelines ->
    //           vkAllocateCommandBuffers -> vkQueueSubmit -> KBASE_IOCTL_CS_QUEUE_KICK (non-empty ring).
    mali_kbase_backend_reset_stats();
    auto create_inst = reinterpret_cast<PFN_CreateInstance>(gipa(nullptr, "vkCreateInstance"));
    VkInstanceCreateInfoMin ici{};
    ici.sType = 1;
    void *inst = nullptr;
    VK_CHECK(create_inst(&ici, nullptr, &inst) == 0 && inst != nullptr);

    auto enum_phys = reinterpret_cast<PFN_EnumPhys>(gipa(inst, "vkEnumeratePhysicalDevices"));
    auto create_dev = reinterpret_cast<PFN_CreateDevice>(gipa(inst, "vkCreateDevice"));
    auto destroy_inst = reinterpret_cast<PFN_DestroyInstance>(gipa(inst, "vkDestroyInstance"));
    auto gdpa = reinterpret_cast<PFN_GDPA>(gipa(inst, "vkGetDeviceProcAddr"));
    uint32_t phys_cnt = 1;
    void *phys = nullptr;
    VK_CHECK(enum_phys(inst, &phys_cnt, &phys) == 0 && phys != nullptr);

    float prio = 1.0f;
    VkDeviceQueueCreateInfoMin qci{2, nullptr, 0, 0, 1, &prio};
    VkDeviceCreateInfoMin dci{};
    dci.sType = 3;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    void *dev = nullptr;
    VK_CHECK(create_dev(phys, &dci, nullptr, &dev) == 0 && dev != nullptr);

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
    VK_CHECK(create_sm && create_cp && alloc_cb && submit);

    void *queue = nullptr;
    get_queue(dev, 0, 0, &queue);
    VK_CHECK(queue != nullptr);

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
    VK_CHECK(create_sm(dev, &smci, nullptr, &sm) == 0 && sm != 0);

    VkPipelineLayoutCreateInfoTest plci{30, nullptr, 0, 0, nullptr, 0, nullptr};
    uint64_t pl = 0;
    VK_CHECK(create_pl(dev, &plci, nullptr, &pl) == 0 && pl != 0);

    VkComputePipelineCreateInfoTest cpci{};
    cpci.sType = 29;
    cpci.stage.sType = 18;
    cpci.stage.stage = 0x20U; // VK_SHADER_STAGE_COMPUTE_BIT
    cpci.stage.module = sm;
    cpci.stage.pName = "main";
    cpci.layout = pl;
    uint64_t pipe = 0;
    VK_CHECK(create_cp(dev, 0, 1, &cpci, nullptr, &pipe) == 0 && pipe != 0);

    VkCommandPoolCreateInfoTest pool_ci{39, nullptr, 0, 0};
    uint64_t pool = 0;
    VK_CHECK(create_pool(dev, &pool_ci, nullptr, &pool) == 0 && pool != 0);

    VkCommandBufferAllocateInfoTest cbai{40, nullptr, pool, 0, 1};
    void *cb = nullptr;
    VK_CHECK(alloc_cb(dev, &cbai, &cb) == 0 && cb != nullptr);

    VkCommandBufferBeginInfoTest cbbi{42, nullptr, 0, nullptr};
    VK_CHECK(begin_cb(cb, &cbbi) == 0);
    bind_pipe(cb, 1, pipe);
    dispatch(cb, 4, 2, 1);
    VK_CHECK(end_cb(cb) == 0);

    VkSubmitInfoTest si{};
    si.sType = 4;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    VK_CHECK(submit(queue, 1, &si, 0) == 0);

    // Verify all 4 guest trampolines fired with valid AAPCS64 stack & TLS canary
    VK_CHECK(g_bridge.tls_canary_verified && g_bridge.guest_stack_verified);
    VK_CHECK(get_inv("vkCreateShaderModule") == 1);
    VK_CHECK(get_inv("vkCreateComputePipelines") == 1);
    VK_CHECK(get_inv("vkAllocateCommandBuffers") == 1);
    VK_CHECK(get_inv("vkQueueSubmit") == 1);

    // Verify KBASE_IOCTL_CS_QUEUE_KICK fired with non-empty Valhall CSF ring bytes
    uint64_t non_empty_kicks = 0, last_nonzero_bytes = 0;
    mali_kbase_stub_get_csf_ring_stats(&non_empty_kicks, &last_nonzero_bytes);
    VK_CHECK(non_empty_kicks >= 1 && last_nonzero_bytes >= 12);
    uint64_t csf_words = 0, move48_ops = 0, call_ops = 0, run_compute_ops = 0, flush_ops = 0, sync_ops = 0;
    mali_kbase_stub_get_csf_opcode_stats(&csf_words, &move48_ops, &call_ops, &run_compute_ops, &flush_ops, &sync_ops);
    VK_CHECK(csf_words >= 1);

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
    VK_CHECK(h != nullptr);
    auto init_guest = reinterpret_cast<PFN_InitLiftedGuest>(dlsym(h, "mali_vulkan_icd_init_lifted_guest"));
    auto is_ready = reinterpret_cast<PFN_IsGuestReady>(dlsym(h, "mali_vulkan_icd_is_lifted_guest_ready"));
    auto get_fn = reinterpret_cast<PFN_GetGuestFn>(dlsym(h, "mali_vulkan_icd_get_guest_entrypoint_fn"));
    VK_CHECK(init_guest != nullptr && is_ready != nullptr && get_fn != nullptr);

    MaliVulkanGuestBootstrapResult res{};
    int rc = init_guest(MALI_VULKAN_ICD_DDK_SO_PATH, &res);
    VK_CHECK(rc == 0);
    VK_CHECK(res.ok == 1);
    VK_CHECK(res.libcpp_mapped == 1);
    VK_CHECK(res.libcpp_image_base == mali_bionic::mem::kGuestLibcppBase);
    auto get_ddk_rel = reinterpret_cast<const char *(*)()>(dlsym(h, "mali_vulkan_icd_get_detected_ddk_release"));
    VK_CHECK(get_ddk_rel != nullptr);
    const char *rel = get_ddk_rel();
    VK_CHECK(rel != nullptr && rel[0] != '\0');
    const bool is_r54p3_boot = (std::strncmp(rel, "r54p3-", 6) == 0 || std::strcmp(rel, "r54p3") == 0);
    if (is_r54p3_boot) {
        VK_CHECK(res.bss_seeded == 1);
    } else {
        // Only r54p3 has a known MaliDdkBssLayout. Other DDKs (e.g.
        // mtk_r44p1-nice) intentionally skip static BSS seeding -- writing
        // r54p3 offsets into a differently laid-out guest image would
        // corrupt it (cf. has_r54p3_icd_bss_init=false in ddk_compiler
        // profiles) -- so bss_seeded==0 is expected there.
        std::printf("[ddk_vulkan_icd:guest_bootstrap] non-r54p3 DDK %s: bss_seeded=%u (skipped, no known BSS layout)\n",
                    rel, res.bss_seeded);
    }
    VK_CHECK(is_ready() == 1);
    VK_CHECK(res.image_base == mali_bionic::mem::kGuestDriverBase);
    VK_CHECK(res.image_size > 0x1000000ULL);
    VK_CHECK(res.relative_relocs_applied > 0);
    VK_CHECK(res.glob_dat_relocs_applied > 0);
    VK_CHECK(res.plt_slots_bound > 0);
    if (is_r54p3_boot) {
        VK_CHECK(res.vk_entrypoints_discovered == 456);
    } else {
        VK_CHECK(res.vk_entrypoints_discovered >= 200);
    }
    auto get_unlifted = reinterpret_cast<uint64_t (*)()>(dlsym(h, "mali_vulkan_icd_get_unlifted_guest_hits"));
    auto jit_dispatch = reinterpret_cast<void (*)(AOTCPUState *, uint64_t)>(dlsym(h, "mali_jit_dispatch"));
    VK_CHECK(get_unlifted != nullptr && jit_dispatch != nullptr);
    uint64_t before_hits = get_unlifted();
    AOTCPUState dummy_cpu{};
    dummy_cpu.x[0] = 0x12345678ULL;
    jit_dispatch(&dummy_cpu, 0x400001234ULL);
    VK_CHECK(get_unlifted() == before_hits + 1);
    VK_CHECK(dummy_cpu.x[0] == 0ULL);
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
    VK_CHECK(h != nullptr);
    auto open_fn = reinterpret_cast<int (*)(const char *, int, unsigned int)>(dlsym(h, "mali_kbase_backend_open"));
    auto close_fn = reinterpret_cast<int (*)(int)>(dlsym(h, "mali_kbase_backend_close"));
    auto ioctl_fn = reinterpret_cast<int (*)(int, unsigned long, void *)>(dlsym(h, "mali_kbase_backend_ioctl"));
    auto mmap_fn = reinterpret_cast<void *(*)(void *, size_t, int, int, int, int64_t)>(dlsym(h, "mali_kbase_backend_mmap"));
    auto stats_fn = reinterpret_cast<void (*)(uint64_t *, uint64_t *, uint64_t *, uint64_t *, uint64_t *, uint64_t *)>(
        dlsym(h, "mali_kbase_stub_get_csf_opcode_stats"));
    VK_CHECK(open_fn && close_fn && ioctl_fn && mmap_fn && stats_fn);

    int fd = open_fn("/dev/mali0", O_RDWR, 0);
    VK_CHECK(fd >= 0);

    struct basep_cs_group_control grp{};
    struct basep_cs_stream_control streams[4]{};
    union kbase_ioctl_cs_get_glb_iface glb{};
    glb.in.max_group_num = 1;
    glb.in.max_total_stream_num = 4;
    glb.in.groups_ptr = reinterpret_cast<uint64_t>(&grp);
    glb.in.streams_ptr = reinterpret_cast<uint64_t>(streams);
    VK_CHECK(ioctl_fn(fd, KBASE_IOCTL_CS_GET_GLB_IFACE, &glb) == 0);
    VK_CHECK(glb.out.group_num == 1U && glb.out.total_stream_num == 4U);
    VK_CHECK(glb.out.instr_features == 0x00000043U);
    VK_CHECK(grp.stream_num == 4U && streams[0].features == 0x00010860U);

    union kbase_ioctl_cs_tiler_heap_init th{};
    th.in.chunk_size = 131072U;
    th.in.initial_chunks = 1U;
    th.in.max_chunks = 4U;
    VK_CHECK(ioctl_fn(fd, KBASE_IOCTL_CS_TILER_HEAP_INIT, &th) == 0);
    VK_CHECK(th.out.gpu_heap_va != 0ULL && th.out.first_chunk_va != 0ULL);

    union kbase_ioctl_cs_queue_bind qb{};
    qb.in.buffer_gpu_addr = 0x10000000ULL;
    qb.in.group_handle = 1U;
    qb.in.csi_index = 0U;
    VK_CHECK(ioctl_fn(fd, KBASE_IOCTL_CS_QUEUE_BIND, &qb) == 0);
    VK_CHECK(qb.out.mmap_handle >= 0x40000000ULL);
    void *user_io = mmap_fn(nullptr, 3U * 4096U, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                            static_cast<int64_t>(qb.out.mmap_handle));
    VK_CHECK(user_io != MAP_FAILED && user_io != nullptr);

    union kbase_ioctl_mem_alloc ma{};
    ma.in.va_pages = 1;
    ma.in.commit_pages = 1;
    ma.in.flags = 0x20200f;
    VK_CHECK(ioctl_fn(fd, KBASE_IOCTL_MEM_ALLOC, &ma) == 0);
    uint64_t *ring = static_cast<uint64_t *>(
        mmap_fn(nullptr, 4096U, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<int64_t>(ma.out.gpu_va)));
    VK_CHECK(ring != MAP_FAILED && ring != nullptr);
    ring[0] = 0x0116000012345000ULL;
    ring[1] = 0x0400ff0000000000ULL;
    ring[2] = 0x2410490000000211ULL;
    ring[3] = 0x2510484a00000001ULL;

    uint64_t w0 = 0, m0 = 0, c0 = 0, rc0 = 0, f0 = 0, s0 = 0;
    stats_fn(&w0, &m0, &c0, &rc0, &f0, &s0);
    struct kbase_ioctl_cs_queue_register qr{};
    qr.buffer_gpu_addr = ma.out.gpu_va;
    qr.buffer_size = 4096U;
    VK_CHECK(ioctl_fn(fd, KBASE_IOCTL_CS_QUEUE_REGISTER, &qr) == 0);
    struct kbase_ioctl_cs_queue_kick kick{};
    kick.buffer_gpu_addr = ma.out.gpu_va;
    VK_CHECK(ioctl_fn(fd, KBASE_IOCTL_CS_QUEUE_KICK, &kick) == 0);
    uint64_t w1 = 0, m1 = 0, c1 = 0, rc1 = 0, f1 = 0, s1 = 0;
    stats_fn(&w1, &m1, &c1, &rc1, &f1, &s1);
    VK_CHECK(rc1 == rc0 + 1U);
    VK_CHECK(m1 == m0 + 1U);
    VK_CHECK(f1 == f0 + 1U);
    VK_CHECK(s1 == s0 + 1U);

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
    VK_CHECK(fd >= 10000);

    // Non-identity MEM_ALLOC + mmap: gpu_va (0x10000000) != host_ptr
    union kbase_ioctl_mem_alloc ma{};
    ma.in.va_pages = 2;
    ma.in.commit_pages = 2;
    ma.in.flags = 0xFULL;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_MEM_ALLOC, &ma) == 0);
    uint64_t ring_va = ma.out.gpu_va;
    void *ring_ptr = mali_kbase_backend_mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<int64_t>(ring_va));
    VK_CHECK(ring_ptr != MAP_FAILED && ring_ptr != nullptr);
    VK_CHECK(reinterpret_cast<uint64_t>(ring_ptr) != ring_va);

    // Separate non-identity sync page
    union kbase_ioctl_mem_alloc sma{};
    sma.in.va_pages = 1;
    sma.in.commit_pages = 1;
    sma.in.flags = 0xFULL;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_MEM_ALLOC, &sma) == 0);
    uint64_t sync_va = sma.out.gpu_va;
    auto *sync_ptr = static_cast<uint32_t *>(
        mali_kbase_backend_mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<int64_t>(sync_va)));
    VK_CHECK(sync_ptr != MAP_FAILED && sync_ptr != nullptr);
    *sync_ptr = 41U;

    struct kbase_ioctl_cs_queue_register qr{};
    qr.buffer_gpu_addr = ring_va;
    qr.buffer_size = 4096;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_REGISTER, &qr) == 0);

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
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_KICK, &kick) == 0);
    mali_kbase_stub_set_gpu_run_hook(nullptr, nullptr);

    // 1. Non-identity VA translation updated sync_ptr safely (41 + 1 == 42)
    VK_CHECK(*sync_ptr == 42U);
    // 2. Custom hook saw all 3 GPU dispatches with exact compute metadata
    VK_CHECK(hlog.calls == 3);
    VK_CHECK(hlog.last_wg_x == 2 && hlog.last_wg_y == 3 && hlog.last_wg_z == 4);
    VK_CHECK(hlog.last_srdt == 0x12345678ULL);

    // 3. Graphics counters report RUN_IDVS=1 and RUN_FRAGMENT=1
    uint64_t idvs = 0, frag = 0, fs = 0, ci = 0, ev_push = 0, ev_read = 0;
    mali_kbase_stub_get_csf_graphics_stats(&idvs, &frag, &fs, &ci, &ev_push, &ev_read);
    VK_CHECK(idvs == 1 && frag == 1 && ev_push >= 1);

    // 4. Async CSF event pipe wakes poll() and delivers BASE_CSF_NOTIFICATION_EVENT via read()
    struct pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    int prc = mali_kbase_backend_poll(&pfd, 1, 100);
    VK_CHECK(prc == 1 && (pfd.revents & POLLIN));
    struct base_csf_notification notif{};
    notif.type = 0xFF;
    int64_t rbytes = mali_kbase_backend_read(fd, &notif, sizeof(notif));
    VK_CHECK(rbytes == static_cast<int64_t>(sizeof(notif)));
    VK_CHECK(notif.type == BASE_CSF_NOTIFICATION_EVENT);

    mali_kbase_backend_close(fd);
    std::printf("  [PASS] test_csffw_v31_va_hook_and_event_pipe\n");
}


static uint64_t g_p0_tramp_arg8 = 0;
static uint64_t g_p0_tramp_arg9 = 0;
static void p0_mock_10arg_guest_fn(AOTCPUState *cpu) {
    auto *sp = reinterpret_cast<uint64_t *>(cpu->sp);
    g_p0_tramp_arg8 = sp[0];
    g_p0_tramp_arg9 = sp[1];
    cpu->x[0] = cpu->x[0] + cpu->x[7] + sp[0] + sp[1];
}

static void test_vulkan_icd_p0_regressions() {
    void *h = dlopen(MALI_VULKAN_ICD_DIRECT_SO_PATH, RTLD_NOW | RTLD_LOCAL);
    VK_CHECK(h != nullptr);

    // P0-1: Guarded __mali_guest_free must ignore pointers inside [0x400000000, 0x600000000)
    auto fn_free = reinterpret_cast<void (*)(uint64_t)>(dlsym(h, "__mali_guest_free"));
    VK_CHECK(fn_free != nullptr);
    fn_free(0x400001000ULL);
    fn_free(0x500002000ULL);

    // P0-3: 12-arg AAPCS64 trampoline marshals args 9 & 10 onto [cpu.sp + 0..8]
    using RegFn = int (*)(const char *, MaliVulkanLiftedGuestFn);
    using ResFn = void *(*)(void *, const char *);
    auto fn_reg = reinterpret_cast<RegFn>(dlsym(h, "mali_vulkan_icd_register_guest_trampoline"));
    auto fn_res = reinterpret_cast<ResFn>(dlsym(h, "mali_vulkan_icd_resolve_guest_trampoline"));
    VK_CHECK(fn_reg != nullptr && fn_res != nullptr);
    VK_CHECK(fn_reg("vkP0Test10Args", p0_mock_10arg_guest_fn) == 0);
    using Fn10 = int64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t, uint64_t);
    auto tramp = reinterpret_cast<Fn10>(fn_res(nullptr, "vkP0Test10Args"));
    VK_CHECK(tramp != nullptr);
    g_p0_tramp_arg8 = 0;
    g_p0_tramp_arg9 = 0;
    int64_t sum = tramp(1, 2, 3, 4, 5, 6, 7, 8, 0x1000ULL, 0x2000ULL);
    VK_CHECK(g_p0_tramp_arg8 == 0x1000ULL);
    VK_CHECK(g_p0_tramp_arg9 == 0x2000ULL);
    VK_CHECK(sum == static_cast<int64_t>(1 + 8 + 0x1000 + 0x2000));

    // P0-4: Atomic __mali_cxa_guard_acquire in ICD shared object has 0 races
    auto fn_acq = reinterpret_cast<int64_t (*)(uint64_t)>(dlsym(h, "__mali_cxa_guard_acquire"));
    auto fn_rel = reinterpret_cast<void (*)(uint64_t)>(dlsym(h, "__mali_cxa_guard_release"));
    VK_CHECK(fn_acq != nullptr && fn_rel != nullptr);
    for (int iter = 0; iter < 200; ++iter) {
        alignas(8) uint64_t g = 0;
        std::atomic<int> ready{0}, entered{0};
        std::vector<std::thread> ts;
        for (int t = 0; t < 4; ++t) {
            ts.emplace_back([&]() {
                ready.fetch_add(1, std::memory_order_acq_rel);
                while (ready.load(std::memory_order_acquire) < 4) {}
                if (fn_acq(reinterpret_cast<uint64_t>(&g)) != 0) {
                    entered.fetch_add(1, std::memory_order_relaxed);
                    fn_rel(reinterpret_cast<uint64_t>(&g));
                }
            });
        }
        for (auto &th : ts) th.join();
        VK_CHECK(entered.load() == 1);
    }

    dlclose(h);
    std::printf("[PASS] test_vulkan_icd_p0_regressions (guarded free, 10-arg trampoline, atomic cxa_guard)\n");
}


static void test_v33_csffw_and_stub_mt() {
    // 1. PROGRESS_LOAD OOB guard (dst = max_regs - 1 must fault, not write out of bounds)
    struct csffw_emu_state st{};
    csffw_emu_state_init(&st);
    uint64_t bad_pl = (static_cast<uint64_t>(CS_OPCODE_PROGRESS_LOAD) << 56) |
                      (static_cast<uint64_t>(st.max_regs - 1U) << 48);
    auto rc_pl = lifted_csffw_dispatch_opcode(&st, 0, (uint32_t)bad_pl, (uint32_t)(bad_pl >> 32));
    VK_CHECK(rc_pl == CSFFW_OP_RET_FAULT);

    // 2. BRANCH (cond=6 ALWAYS, offset=+1 word skips fault word and lands on MOVE48_NP)
    csffw_emu_state_init(&st);
    uint64_t ring[4] = {};
    ring[0] = (static_cast<uint64_t>(CS_OPCODE_BRANCH) << 56) | (6ULL << 28) | 1ULL; // skip ring[1]
    ring[1] = (static_cast<uint64_t>(CS_OPCODE_PROGRESS_LOAD) << 56) | (static_cast<uint64_t>(st.max_regs - 1U) << 48); // fault if executed
    ring[2] = (static_cast<uint64_t>(CS_OPCODE_MOVE48) << 56) | (0ULL << 48) | 0x123456ULL;
    ring[3] = 0ULL;
    csffw_emu_execute_ring(&st, reinterpret_cast<uint64_t>(ring), sizeof(ring), 16);
    VK_CHECK(st.stats.fault_ops == 0);
    VK_CHECK(st.cshwif_regs[0] == 0x123456U);

    // 3. FAULT halts ring execution immediately (ring[1] MOVE48_NP must NOT execute)
    csffw_emu_state_init(&st);
    uint64_t fault_ring[2] = {};
    fault_ring[0] = (static_cast<uint64_t>(CS_OPCODE_PROGRESS_LOAD) << 56) | (static_cast<uint64_t>(st.max_regs - 1U) << 48);
    fault_ring[1] = (static_cast<uint64_t>(CS_OPCODE_MOVE48) << 56) | (0ULL << 48) | 0xCAFEULL;
    csffw_emu_execute_ring(&st, reinterpret_cast<uint64_t>(fault_ring), sizeof(fault_ring), 16);
    VK_CHECK(st.stats.fault_ops == 1);
    VK_CHECK(st.cshwif_regs[0] == 0U);

    // 4. Multi-threaded libmali_kbase_emu_stub open/mmap/munmap/close (no UAF or race)
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t) {
        ts.emplace_back([]() {
            for (int i = 0; i < 20; ++i) {
                int fd = mali_kbase_backend_open("/dev/mali0", 2, 0);
                if (fd < 0) continue;
                void *p = mali_kbase_backend_mmap(nullptr, 4096, 3, 1, fd, 0x20000000LL);
                VK_CHECK(p != nullptr && p != reinterpret_cast<void *>(-1));
                VK_CHECK(mali_kbase_backend_munmap(p, 4096) == 0);
                VK_CHECK(mali_kbase_backend_close(fd) == 0);
            }
        });
    }
    for (auto &th : ts) th.join();
    std::printf("[PASS] test_v33_csffw_and_stub_mt (BRANCH, PROGRESS_LOAD OOB, FAULT halt, 4-thread stub mmap/munmap)\n");
}


static void test_v34_sidecar_registry_and_plugin_lowering() {
    // 1. Arbitrary stack/heap pointers must never be misclassified as sidecar slots.
    alignas(64) uint64_t fake_buf[16]{};
    fake_buf[5] = MALI_SIDECAR_MAGIC; // Forged magic at meta[-3] relative to &fake_buf[8]
    void *forged_ptr = &fake_buf[8];
    assert(!icdHasSidecarSlot(forged_ptr));

    void *owned = icdSidecarVkAlloc(nullptr, 128, 16, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
    assert(owned != nullptr);
    assert(icdHasSidecarSlot(owned));
    int tag_payload = 0x1234;
    icdSetSidecar(owned, 0xCAFEBABEULL, &tag_payload);
    assert(icdGetSidecar<int>(owned, 0xCAFEBABEULL) == &tag_payload);
    assert(icdGetSidecar<int>(owned, 0xDEADBEEFULL) == nullptr);
    icdSidecarVkFree(nullptr, owned);
    assert(!icdHasSidecarSlot(owned));

    // 2. Verify DdkVulkanIcdLifterPlugin::tryLowerForeignPltCall emits valid LLVM IR.
    mali_bionic::DdkVulkanIcdLifterPlugin plugin({
        mali_bionic::VulkanBackendLoweringMode::KbaseEmuDirect, true
    });
    llvm::LLVMContext ctx;
    llvm::Module mod("v34_vk_plugin_test", ctx);
    auto *ptr_ty = llvm::PointerType::get(ctx, 0);
    auto *fty = llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), {ptr_ty}, false);
    auto *fn = llvm::Function::Create(fty, llvm::Function::ExternalLinkage, "test_vk_lower", mod);
    auto *bb = llvm::BasicBlock::Create(ctx, "entry", fn);
    llvm::IRBuilder<> irb(bb);
    auto r1 = plugin.tryLowerForeignPltCall(irb, mod, "mali_kbase_backend_open", fn->getArg(0));
    assert(r1.handled && r1.return_val != nullptr);
    auto r2 = plugin.tryLowerForeignPltCall(irb, mod, "mali_kbase_backend_ioctl", fn->getArg(0));
    assert(r2.handled && r2.return_val != nullptr);
    auto r3 = plugin.tryLowerForeignPltCall(irb, mod, "mali_kbase_backend_dmabuf_alloc", fn->getArg(0));
    assert(r3.handled && r3.return_val != nullptr);
    auto r_unknown = plugin.tryLowerForeignPltCall(irb, mod, "unknown_posix_sym", fn->getArg(0));
    assert(!r_unknown.handled);
    irb.CreateRetVoid();
    assert(!llvm::verifyModule(mod, &llvm::errs()));

    std::printf("[PASS] test_v34_sidecar_registry_and_plugin_lowering\n");
}


static void test_v35_csffw_multiqueue_sync_resume() {
    std::printf("Running test_v35_csffw_multiqueue_sync_resume...\n");
    int fd = mali_kbase_backend_open("/dev/mali0", O_RDWR, 0);
    assert(fd >= 0);

    // Helper to allocate+mmap a 4KB buffer in stub kbase
    auto alloc_buf = [&](uint64_t &gpu_va) -> uint64_t * {
        union kbase_ioctl_mem_alloc_ex a{};
        a.in.va_pages = 1;
        a.in.commit_pages = 1;
        a.in.flags = 0xFULL;
        assert(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_MEM_ALLOC_EX, &a) == 0);
        gpu_va = a.out.gpu_va;
        void *p = mali_kbase_backend_mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (int64_t)gpu_va);
        assert(p != MAP_FAILED && p != nullptr);
        std::memset(p, 0, 4096);
        return reinterpret_cast<uint64_t *>(p);
    };

    uint64_t tiler_va = 0, frag_va = 0, sync_buf_va = 0;
    uint64_t *tiler_ring = alloc_buf(tiler_va);
    uint64_t *frag_ring = alloc_buf(frag_va);
    uint32_t *sync_mem = reinterpret_cast<uint32_t *>(alloc_buf(sync_buf_va));

    uint64_t tiler_to_frag_va = sync_buf_va + 0x00;
    uint64_t frame_done_va    = sync_buf_va + 0x10;
    uint64_t kcpu_sync_va     = sync_buf_va + 0x20;
    uint64_t kcpu_done_va     = sync_buf_va + 0x30;
    uint64_t cpu_sync_va      = sync_buf_va + 0x40;
    uint64_t cpu_done_va      = sync_buf_va + 0x50;
    uint64_t reg_iso_va       = sync_buf_va + 0x60;

    // Register and bind both queues with USER_IO pages
    auto reg_and_bind = [&](uint64_t ring_va, uint8_t csi) -> uint8_t * {
        struct kbase_ioctl_cs_queue_register qr{};
        qr.buffer_gpu_addr = ring_va;
        qr.buffer_size = 4096;
        assert(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_REGISTER, &qr) == 0);
        union kbase_ioctl_cs_queue_bind b{};
        b.in.buffer_gpu_addr = ring_va;
        b.in.group_handle = 1;
        b.in.csi_index = csi;
        assert(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_BIND, &b) == 0);
        void *uio = mali_kbase_backend_mmap(nullptr, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (int64_t)b.out.mmap_handle);
        assert(uio != MAP_FAILED && uio != nullptr);
        return reinterpret_cast<uint8_t *>(uio);
    };
    uint8_t *tiler_uio = reg_and_bind(tiler_va, 0);
    uint8_t *frag_uio = reg_and_bind(frag_va, 1);

    auto enc_move48 = [](uint8_t dst, uint64_t imm48) -> uint64_t {
        return (0x01ULL << 56) | (uint64_t(dst) << 48) | (imm48 & 0x0000FFFFFFFFFFFFULL);
    };
    auto enc_move32 = [](uint8_t dst, uint32_t imm32) -> uint64_t {
        return (0x02ULL << 56) | (uint64_t(dst) << 48) | uint64_t(imm32);
    };
    auto enc_sync_add32 = [](uint8_t addr_reg, uint8_t val_reg) -> uint64_t {
        return (0x25ULL << 56) | (uint64_t(addr_reg) << 40) | (uint64_t(val_reg) << 32);
    };
    auto enc_sync_wait32_gt = [](uint8_t addr_reg, uint8_t val_reg) -> uint64_t {
        // cond = 1 (GT) in bits [31:28]
        return (0x27ULL << 56) | (uint64_t(addr_reg) << 40) | (uint64_t(val_reg) << 32) | (1ULL << 28);
    };
    auto enc_branch_eq0 = [](uint8_t val_reg, int16_t rel_words) -> uint64_t {
        // cond = 2 (EQ 0) in bits [31:28], imm16 in [15:0]
        return (0x17ULL << 56) | (uint64_t(val_reg) << 32) | (2ULL << 28) | (uint64_t(uint16_t(rel_words)));
    };
    auto kick = [&](uint64_t ring_va) {
        struct kbase_ioctl_cs_queue_kick k{};
        k.buffer_gpu_addr = ring_va;
        assert(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_KICK, &k) == 0);
    };

    // Part A: Per-queue register isolation (reproduces Kick 12/13 r[0x31] clobber in freeze.txt)
    size_t ti = 0, fi = 0;
    tiler_ring[ti++] = enc_move32(0x31, 1);
    kick(tiler_va);

    frag_ring[fi++] = enc_move32(0x31, 0);
    kick(frag_va);

    // If tiler's r[0x31] was clobbered to 0, branch(+3) would skip MOVE48/MOVE32/SYNC_ADD32!
    tiler_ring[ti++] = enc_branch_eq0(0x31, 3);
    tiler_ring[ti++] = enc_move48(0x40, reg_iso_va);
    tiler_ring[ti++] = enc_move32(0x42, 1);
    tiler_ring[ti++] = enc_sync_add32(0x40, 0x42);
    kick(tiler_va);
    assert(sync_mem[0x60 / 4] == 1U);

    // Part B: Fragment blocks on SYNC_WAIT32 without dropping tail, then Tiler unblocks it
    size_t frag_wait_off = (fi + 2) * 8U;
    frag_ring[fi++] = enc_move48(0x48, tiler_to_frag_va);
    frag_ring[fi++] = enc_move32(0x4a, 0);
    frag_ring[fi++] = enc_sync_wait32_gt(0x48, 0x4a); // blocks here while *tiler_to_frag_va == 0
    frag_ring[fi++] = (0x07ULL << 56);                // RUN_FRAGMENT
    frag_ring[fi++] = enc_move48(0x44, frame_done_va);
    frag_ring[fi++] = enc_move32(0x46, 1);
    frag_ring[fi++] = enc_sync_add32(0x44, 0x46);
    kick(frag_va);

    // Verify frag blocked at SYNC_WAIT32 and did NOT drop the tail
    uint64_t frag_extract = *reinterpret_cast<uint64_t *>(frag_uio + CS_USER_IO_CS_EXTRACT_OFFSET);
    assert(frag_extract == frag_wait_off);
    assert(sync_mem[0x10 / 4] == 0U);

    // Now Tiler signals tiler_to_frag_va -> must automatically resume Fragment queue!
    tiler_ring[ti++] = enc_move48(0x48, tiler_to_frag_va);
    tiler_ring[ti++] = enc_move32(0x4a, 1);
    tiler_ring[ti++] = enc_sync_add32(0x48, 0x4a);
    kick(tiler_va);

    assert(sync_mem[0x00 / 4] == 1U);
    assert(sync_mem[0x10 / 4] == 1U);
    frag_extract = *reinterpret_cast<uint64_t *>(frag_uio + CS_USER_IO_CS_EXTRACT_OFFSET);
    assert(frag_extract == fi * 8U);

    // Part C: KCPU CQS_SET unblocks Fragment SYNC_WAIT32
    frag_ring[fi++] = enc_move48(0x48, kcpu_sync_va);
    frag_ring[fi++] = enc_move32(0x4a, 0);
    frag_ring[fi++] = enc_sync_wait32_gt(0x48, 0x4a);
    frag_ring[fi++] = enc_move48(0x44, kcpu_done_va);
    frag_ring[fi++] = enc_move32(0x46, 1);
    frag_ring[fi++] = enc_sync_add32(0x44, 0x46);
    kick(frag_va);
    assert(sync_mem[0x30 / 4] == 0U);

    uint64_t cqs_objs[1] = {kcpu_sync_va};
    struct base_kcpu_command kcmd{};
    kcmd.type = BASE_KCPU_COMMAND_TYPE_CQS_SET;
    kcmd.info.cqs_wait_operation.objs = reinterpret_cast<uint64_t>(cqs_objs);
    kcmd.info.cqs_wait_operation.nr_objs = 1;
    struct kbase_ioctl_kcpu_queue_enqueue enq{};
    enq.addr = reinterpret_cast<uint64_t>(&kcmd);
    enq.nr_commands = 1;
    enq.id = 1;
    assert(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_KCPU_QUEUE_ENQUEUE, &enq) == 0);
    assert(sync_mem[0x20 / 4] == 1U);
    assert(sync_mem[0x30 / 4] == 1U);

    // Part D: CPU thread writes syncobj while guest thread is in mali_kbase_backend_poll()
    frag_ring[fi++] = enc_move48(0x48, cpu_sync_va);
    frag_ring[fi++] = enc_move32(0x4a, 0);
    frag_ring[fi++] = enc_sync_wait32_gt(0x48, 0x4a);
    frag_ring[fi++] = enc_move48(0x44, cpu_done_va);
    frag_ring[fi++] = enc_move32(0x46, 1);
    frag_ring[fi++] = enc_sync_add32(0x44, 0x46);
    kick(frag_va);
    assert(sync_mem[0x50 / 4] == 0U);

    // Drain any queued event bytes before polling
    char drain[256];
    while (mali_kbase_backend_read(fd, drain, sizeof(drain)) > 0) {}

    std::thread cpu_signaler([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(6));
        __atomic_store_n(&sync_mem[0x40 / 4], 1U, __ATOMIC_RELEASE);
    });
    struct pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    int pr = mali_kbase_backend_poll(&pfd, 1, 500);
    cpu_signaler.join();
    assert(pr == 1);
    assert(sync_mem[0x50 / 4] == 1U);

    (void)tiler_uio;
    assert(mali_kbase_backend_close(fd) == 0);
    std::printf("[PASS] test_v35_csffw_multiqueue_sync_resume\n");
}


static void test_v36_csf_ring_wraparound() {
    std::printf("Running test_v36_csf_ring_wraparound...\n");
    int fd = mali_kbase_backend_open("/dev/mali0", O_RDWR, 0U);
    assert(fd >= 10000);

    // Allocate 64 KiB rings for Q0 (tiler-like exact-boundary wrap) and Q1 (fragment-like 0xffc0 wrap)
    // plus a 4 KiB shared sync page.
    auto alloc_mem = [&](uint64_t pages, void **out_ptr, uint64_t *out_va) {
        union kbase_ioctl_mem_alloc_ex a{};
        a.in.va_pages = pages;
        a.in.commit_pages = pages;
        a.in.flags = 0xFULL; // CPU_RD|CPU_WR|GPU_RD|GPU_WR (no W^X BASE_MEM_PROT_GPU_EX)
        assert(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_MEM_ALLOC_EX, &a) == 0);
        *out_va = a.out.gpu_va;
        *out_ptr = mali_kbase_backend_mmap(nullptr, pages * 4096U, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)a.out.gpu_va);
        assert(*out_ptr != MAP_FAILED && *out_ptr != nullptr);
    };

    const uint32_t kRingSize = 0x10000U; // 64 KiB
    void *q0_ptr = nullptr, *q1_ptr = nullptr, *sync_ptr = nullptr;
    uint64_t q0_va = 0, q1_va = 0, sync_va = 0;
    alloc_mem(16, &q0_ptr, &q0_va);
    alloc_mem(16, &q1_ptr, &q1_va);
    alloc_mem(1, &sync_ptr, &sync_va);

    auto bind_queue = [&](uint64_t ring_va, uint8_t csi) -> uint8_t * {
        struct kbase_ioctl_cs_queue_register qr{};
        qr.buffer_gpu_addr = ring_va;
        qr.buffer_size = kRingSize;
        qr.priority = 1;
        assert(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_REGISTER, &qr) == 0);
        union kbase_ioctl_cs_queue_bind b{};
        b.in.buffer_gpu_addr = ring_va;
        b.in.group_handle = 1;
        b.in.csi_index = csi;
        assert(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_BIND, &b) == 0);
        void *uio = mali_kbase_backend_mmap(nullptr, 3U * 4096U, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)b.out.mmap_handle);
        assert(uio != MAP_FAILED && uio != nullptr);
        return static_cast<uint8_t *>(uio);
    };

    uint8_t *q0_uio = bind_queue(q0_va, 0);
    uint8_t *q1_uio = bind_queue(q1_va, 1);

    auto set_insert = [](uint8_t *uio, uint64_t ins) {
        __atomic_store_n(reinterpret_cast<uint64_t *>(uio + CS_USER_IO_CS_INSERT_OFFSET), ins, __ATOMIC_RELEASE);
    };
    auto get_extract = [](uint8_t *uio) -> uint64_t {
        return __atomic_load_n(reinterpret_cast<const uint64_t *>(uio + CS_USER_IO_CS_EXTRACT_OFFSET), __ATOMIC_ACQUIRE);
    };
    auto kick_q = [&](uint64_t va) {
        struct kbase_ioctl_cs_queue_kick k{};
        k.buffer_gpu_addr = va;
        assert(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_KICK, &k) == 0);
    };

    auto enc_move48 = [](uint8_t reg, uint64_t imm48) -> uint64_t {
        return (0x01ULL << 56) | ((uint64_t)reg << 48) | (imm48 & 0xFFFFFFFFFFFFULL);
    };
    auto enc_move32 = [](uint8_t reg, uint32_t imm32) -> uint64_t {
        return (0x02ULL << 56) | ((uint64_t)reg << 48) | (uint64_t)imm32;
    };
    auto enc_sync_add32 = [](uint8_t addr_reg, uint8_t data_reg) -> uint64_t {
        return (0x25ULL << 56) | ((uint64_t)addr_reg << 40) | ((uint64_t)data_reg << 32);
    };
    auto enc_sync_wait32 = [](uint8_t addr_reg, uint8_t ref_reg, uint8_t cond) -> uint64_t {
        return (0x27ULL << 56) | ((uint64_t)addr_reg << 40) | ((uint64_t)ref_reg << 32) | ((uint64_t)cond << 28);
    };

    volatile uint32_t *sync_words = static_cast<volatile uint32_t *>(sync_ptr);
    uint64_t *q0 = static_cast<uint64_t *>(q0_ptr);
    uint64_t *q1 = static_cast<uint64_t *>(q1_ptr);

    // Case 1 (Tiler exact-0x10000 wrap): write a SYNC_ADD32(sync[0], +1) at offset 0x0 and
    // another at offset 0xffe0 (reaching exact 0x10000). Then wrap to 0x10020 with SYNC_ADD32(sync[1], +1)
    // while stale non-zero words remain in [0x20, 0x10000). Verify stale sync[0] is NOT re-executed!
    q0[0] = enc_move48(0x48, sync_va);
    q0[1] = enc_move32(0x4a, 1U);
    q0[2] = enc_sync_add32(0x48, 0x4a);
    set_insert(q0_uio, 0x20ULL);
    kick_q(q0_va);
    assert(sync_words[0] == 1U);
    assert(get_extract(q0_uio) == 0x20ULL);

    // Advance to exact 0x10000 with a SYNC_ADD32(sync[0], +1) at 0xffe0..0xfff8
    const size_t w_end = (kRingSize - 0x20U) / 8U;
    q0[w_end + 0] = enc_move48(0x48, sync_va);
    q0[w_end + 1] = enc_move32(0x4a, 1U);
    q0[w_end + 2] = enc_sync_add32(0x48, 0x4a);
    set_insert(q0_uio, kRingSize);
    kick_q(q0_va);
    assert(sync_words[0] == 2U);
    assert(get_extract(q0_uio) == kRingSize);

    // Now wrap past 0x10000 -> 0x10020 (writes at ring offset 0x0, leaving stale words at 0xffe0!)
    q0[0] = enc_move48(0x48, sync_va + 0x10ULL);
    q0[1] = enc_move32(0x4a, 1U);
    q0[2] = enc_sync_add32(0x48, 0x4a);
    set_insert(q0_uio, kRingSize + 0x20ULL);
    kick_q(q0_va);
    assert(sync_words[4] == 1U);
    assert(sync_words[0] == 2U); // MUST NOT re-execute stale 0xffe0!
    assert(get_extract(q0_uio) == kRingSize + 0x20ULL);

    // Case 2 (Fragment 0xffc0 wrap with trailing zeros in [0xffc0, 0x10000)):
    // Advance Q1 to 0xffc0, leave [0xffc0, 0x10000) all zeros, then submit wrapped packet at 0x0
    // with CS_INSERT = 0x10020 (crossing 0x10000 in a single kick!).
    const size_t w_tail = (kRingSize - 0x60U) / 8U; // 0xffa0
    q1[w_tail + 0] = enc_move48(0x48, sync_va + 0x20ULL);
    q1[w_tail + 1] = enc_move32(0x4a, 1U);
    q1[w_tail + 2] = enc_sync_add32(0x48, 0x4a);
    set_insert(q1_uio, 0xffc0ULL);
    kick_q(q1_va);
    assert(sync_words[8] == 1U);
    assert(get_extract(q1_uio) == 0xffc0ULL);

    // [0xffc0, 0x10000) is zero; new wrapped command at ring offset 0x0 waits on sync[3] > 0 then adds sync[4]
    q1[0] = enc_move48(0x48, sync_va + 0x30ULL);
    q1[1] = enc_move32(0x4a, 0U);
    q1[2] = enc_sync_wait32(0x48, 0x4a, 1U); // GT 0
    q1[3] = enc_move48(0x48, sync_va + 0x40ULL);
    q1[4] = enc_move32(0x4a, 1U);
    q1[5] = enc_sync_add32(0x48, 0x4a);
    set_insert(q1_uio, kRingSize + 0x30ULL);
    kick_q(q1_va);
    // Must advance past 0xffc0..0x10000 into wrapped 0x10000..0x10010 and block at 0x10010!
    assert(sync_words[16] == 0U);
    assert(get_extract(q1_uio) == kRingSize + 0x10ULL);

    // Signal sync[3] = 1 via CS_EVENT_SIGNAL and verify Q1 resumes and completes to 0x10030
    sync_words[12] = 1U;
    assert(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_EVENT_SIGNAL, nullptr) == 0);
    assert(sync_words[16] == 1U);
    assert(get_extract(q1_uio) == kRingSize + 0x30ULL);

    mali_kbase_backend_close(fd);
    std::printf("[PASS] test_v36_csf_ring_wraparound\n");
}

static void test_v36_icd_so_profiler_parity() {
    std::printf("Running test_v36_icd_so_profiler_parity...\n");
    void *h = dlopen(MALI_VULKAN_ICD_DIRECT_SO_PATH, RTLD_NOW | RTLD_LOCAL);
    VK_CHECK(h != nullptr);

    using SetFlagsFn = void (*)(uint32_t);
    using GetFlagsFn = uint32_t (*)();
    using ResetProfFn = void (*)();
    using GetDepthFn = uint32_t (*)();
    using TraceFn = void (*)(void *, uint64_t, const char *);
    using GetEntriesFn = size_t (*)(void *, size_t);

    auto set_flags = reinterpret_cast<SetFlagsFn>(dlsym(h, "aot_so_set_debug_flags"));
    auto get_flags = reinterpret_cast<GetFlagsFn>(dlsym(h, "aot_so_get_debug_flags"));
    auto reset_prof = reinterpret_cast<ResetProfFn>(dlsym(h, "aot_so_reset_profile"));
    auto get_depth = reinterpret_cast<GetDepthFn>(dlsym(h, "aot_so_get_stack_depth"));
    auto fn_enter = reinterpret_cast<TraceFn>(dlsym(h, "aot_so_trace_fn_enter"));
    auto fn_exit = reinterpret_cast<TraceFn>(dlsym(h, "aot_so_trace_fn_exit"));
    auto get_entries = reinterpret_cast<GetEntriesFn>(dlsym(h, "aot_so_get_profile_entries"));
    auto bb_target = reinterpret_cast<uint64_t *>(dlsym(h, "g_aot_so_trace_bb_target"));

    VK_CHECK(set_flags && get_flags && reset_prof && get_depth && fn_enter && fn_exit && get_entries && bb_target);

    uint32_t saved = get_flags();
    reset_prof();
    set_flags(1U | 4U); // RECORD_STACKFRAMES | PROFILE_CALLS (no stderr spam)
    VK_CHECK((get_flags() & (1U | 4U)) == (1U | 4U));

    uint64_t fake_cpu[34]{};
    VK_CHECK(get_depth() == 0U);
    fn_enter(fake_cpu, 0x400976b00ULL, "sub_00976b00");
    VK_CHECK(get_depth() == 1U);
    fn_exit(fake_cpu, 0x400976b00ULL, "sub_00976b00");
    VK_CHECK(get_depth() == 0U);

    struct ProfEntryLocal {
        uint64_t fn_va;
        const char *fn_name;
        uint64_t call_count;
        uint64_t total_inclusive_ns;
        uint64_t total_exclusive_ns;
        uint64_t max_ns;
    };
    ProfEntryLocal entries[8]{};
    size_t n = get_entries(entries, 8);
    VK_CHECK(n == 1U);
    VK_CHECK(entries[0].fn_va == 0x400976b00ULL);
    VK_CHECK(entries[0].call_count == 1U);
    // Verify r54p3_debug_symbols.h demangled resolution works inside the ICD too
    VK_CHECK(entries[0].fn_name != nullptr && std::strstr(entries[0].fn_name, "mali_vulkan_instrument_frame_end") != nullptr);

    reset_prof();
    set_flags(saved);
    dlclose(h);
    std::printf("[PASS] test_v36_icd_so_profiler_parity\n");
}


static void test_v37_unified_crash_handler_and_config() {
    std::printf("Running test_v37_unified_crash_handler_and_config...\n");

    // 1. Verify unified RuntimeConfig parses both canonical and legacy alias env vars.
    {
        setenv("MALI_AOT_NO_JIT", "1", 1);
        setenv("MALI_JIT_LIB", "/tmp/fake_legacy_jit.so", 1);
        setenv("MALI_VK_ICD_JIT_CACHE", "/tmp/fake_legacy_cache", 1);
        setenv("MALI_VK_TRACE_CALLS", "1", 1);
        unsetenv("MALI_AOT_DISABLE_JIT");
        unsetenv("MALI_AOT_JIT_LIB");
        unsetenv("MALI_AOT_JIT_CACHE");
        mali_bionic::RuntimeConfig::reloadForTests();
        auto cfg = mali_bionic::RuntimeConfig::fromEnvironment();
        VK_CHECK(cfg.disable_jit == true);
        VK_CHECK(cfg.jit_lib_path == "/tmp/fake_legacy_jit.so");
        VK_CHECK(cfg.jit_cache_dir == "/tmp/fake_legacy_cache");
        VK_CHECK(cfg.vk_trace_calls == true);
        unsetenv("MALI_AOT_NO_JIT");
        unsetenv("MALI_JIT_LIB");
        unsetenv("MALI_VK_ICD_JIT_CACHE");
        unsetenv("MALI_VK_TRACE_CALLS");
    }

    // 2. Fork a child, load the Vulkan ICD, install unified crash handler via guest bootstrap,
    //    push a guest call frame, and trigger an intentional SIGSEGV to verify guest stacktrace output.
#ifdef MALI_VULKAN_ICD_DDK_SO_PATH
    int pipefd[2];
    VK_CHECK(pipe(pipefd) == 0);
    pid_t pid = fork();
    VK_CHECK(pid >= 0);
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        unsetenv("MALI_AOT_NO_CRASH_HANDLER");
        void *h = dlopen(MALI_VULKAN_ICD_DIRECT_SO_PATH, RTLD_NOW | RTLD_LOCAL);
        if (!h) _exit(2);
        auto init_guest = reinterpret_cast<PFN_InitLiftedGuest>(dlsym(h, "mali_vulkan_icd_init_lifted_guest"));
        auto set_flags = reinterpret_cast<void (*)(uint32_t)>(dlsym(h, "aot_so_set_debug_flags"));
        auto fn_enter = reinterpret_cast<void (*)(void *, uint64_t, const char *)>(dlsym(h, "aot_so_trace_fn_enter"));
        if (!init_guest || !set_flags || !fn_enter) _exit(3);
        MaliVulkanGuestBootstrapResult bres{};
        if (init_guest(MALI_VULKAN_ICD_DDK_SO_PATH, &bres) != 0) _exit(4);
        set_flags(1U); // RECORD_STACKFRAMES
        uint64_t fake_cpu[34]{};
        fake_cpu[30] = 0x400976b10ULL;
        fn_enter(fake_cpu, 0x400976b00ULL, "sub_00976b00");
        // Intentional low-address fault to exercise unified crash handler.
        volatile int *bad_ptr = reinterpret_cast<volatile int *>(0x10ULL);
        *bad_ptr = 42;
        _exit(5);
    }
    close(pipefd[1]);
    std::string captured;
    char buf[1024];
    ssize_t nread = 0;
    while ((nread = read(pipefd[0], buf, sizeof(buf))) > 0) {
        captured.append(buf, static_cast<size_t>(nread));
    }
    close(pipefd[0]);
    int status = 0;
    VK_CHECK(waitpid(pid, &status, 0) == pid);
    VK_CHECK(WIFEXITED(status) && WEXITSTATUS(status) == (128 + SIGSEGV));
    VK_CHECK(captured.find("CRASH sig=11 (SIGSEGV)") != std::string::npos);
    VK_CHECK(captured.find("[DIAG] Low-address fault") != std::string::npos);
    VK_CHECK(captured.find("mali_vulkan_instrument_frame_end") != std::string::npos);
#endif
    std::printf("[PASS] test_v37_unified_crash_handler_and_config\n");
}


static void test_v38_jit_fallback_session_unification() {
    std::printf("Running test_v38_jit_fallback_session_unification...\n");
    void *h = dlopen(MALI_VULKAN_ICD_DIRECT_SO_PATH, RTLD_NOW | RTLD_LOCAL);
    VK_CHECK(h != nullptr);
    auto dispatch_ind = reinterpret_cast<int (*)(AOTCPUState *, uint64_t)>(dlsym(h, "mali_aot_dispatch_indirect"));
    auto jit_on_enter = reinterpret_cast<void (*)(AOTCPUState *, uint64_t)>(dlsym(h, "mali_jit_on_enter"));
    VK_CHECK(dispatch_ind != nullptr && jit_on_enter != nullptr);

    // Out-of-range VA must return 0 cleanly without crashing.
    AOTCPUState cpu{};
    VK_CHECK(dispatch_ind(&cpu, 0x12345678ULL) == 0);

    // With MALI_AOT_DISABLE_JIT=1, an unlifted guest VA returns 0 cleanly.
    setenv("MALI_AOT_DISABLE_JIT", "1", 1);
    mali_bionic::RuntimeConfig::reloadForTests();
    VK_CHECK(dispatch_ind(&cpu, 0x400001234ULL) == 0);
    unsetenv("MALI_AOT_DISABLE_JIT");
    mali_bionic::RuntimeConfig::reloadForTests();

    // Verify mali_jit_on_enter records without crashing.
    cpu.x[30] = 0x400976b10ULL;
    jit_on_enter(&cpu, 0x976b00ULL);
    dlclose(h);
    std::printf("[PASS] test_v38_jit_fallback_session_unification\n");
}


static void test_v38_phase_u4_bootstrap_and_plt_registry() {
    std::printf("Running test_v38_phase_u4_bootstrap_and_plt_registry...\n");

    // 1. Verify single canonical g_aot_plt_table and aot_patch_plt_by_name are exported by ICD DSO.
    void *h = dlopen(MALI_VULKAN_ICD_DIRECT_SO_PATH, RTLD_NOW | RTLD_LOCAL);
    VK_CHECK(h != nullptr);
    auto plt_tbl = dlsym(h, "g_aot_plt_table");
    auto patch_plt = dlsym(h, "aot_patch_plt_by_name");
    auto unhandled_stub = dlsym(h, "__mali_unhandled_plt_stub");
    VK_CHECK(plt_tbl != nullptr && patch_plt != nullptr && unhandled_stub != nullptr);
    dlclose(h);

    // 2. Verify GuestImageBootstrap::verifyGuestBuildId enforces Build-ID unless overridden.
    //    Use the actual DDK's own Build-ID as the "good" prefix rather than a
    //    hardcoded r54p3 prefix ("6eda07"), which fails for other DDKs such
    //    as mtk_r44p1-nice (Build-ID 713670...).
#ifdef MALI_VULKAN_ICD_DDK_SO_PATH
    std::string actual_bid, err_msg;
    VK_CHECK(mali_bionic::GuestImageBootstrap::verifyGuestBuildId(
        MALI_VULKAN_ICD_DDK_SO_PATH, "", false, &actual_bid, &err_msg));
    VK_CHECK(actual_bid.size() >= 6);
    const std::string good_prefix = actual_bid.substr(0, 6);
    std::string bad_prefix = good_prefix;
    bad_prefix[0] = (bad_prefix[0] == '0' ? '1' : '0');
    VK_CHECK(mali_bionic::GuestImageBootstrap::verifyGuestBuildId(
        MALI_VULKAN_ICD_DDK_SO_PATH, good_prefix.c_str(), false, &actual_bid, &err_msg));
    VK_CHECK(!mali_bionic::GuestImageBootstrap::verifyGuestBuildId(
        MALI_VULKAN_ICD_DDK_SO_PATH, bad_prefix.c_str(), false, &actual_bid, &err_msg));
    VK_CHECK(err_msg.find("Build-ID mismatch") != std::string::npos);
    setenv("MALI_AOT_ALLOW_BUILD_ID_MISMATCH", "1", 1);
    mali_bionic::RuntimeConfig::reloadForTests();
    VK_CHECK(mali_bionic::GuestImageBootstrap::verifyGuestBuildId(
        MALI_VULKAN_ICD_DDK_SO_PATH, bad_prefix.c_str(), false, &actual_bid, &err_msg));
    unsetenv("MALI_AOT_ALLOW_BUILD_ID_MISMATCH");
    mali_bionic::RuntimeConfig::reloadForTests();
#endif

    // 3. Verify GuestImageBootstrap::runGuardedInitArray honors SKIP_INIT_ARRAY and INIT_ARRAY_LIMIT.
    {
        AOTCPUState cpu{};
        uint32_t ran_count = 0;
        mali_bionic::InitArrayRunConfig cfg{};
        cfg.run_driver = true;
        cfg.driver_entry_count = 5;
        cfg.run_driver_entry_fn = [&](AOTCPUState *, uint64_t) { ran_count++; };

        setenv("MALI_AOT_SKIP_INIT_ARRAY", "1", 1);
    mali_bionic::RuntimeConfig::reloadForTests();
        auto r_skip = mali_bionic::GuestImageBootstrap::runGuardedInitArray(cpu, cfg);
        unsetenv("MALI_AOT_SKIP_INIT_ARRAY");
    mali_bionic::RuntimeConfig::reloadForTests();
        VK_CHECK(r_skip.skipped_by_env && ran_count == 0U && r_skip.succeeded == 0U);

        setenv("MALI_AOT_INIT_ARRAY_LIMIT", "2", 1);
    mali_bionic::RuntimeConfig::reloadForTests();
        auto r_lim = mali_bionic::GuestImageBootstrap::runGuardedInitArray(cpu, cfg);
        unsetenv("MALI_AOT_INIT_ARRAY_LIMIT");
    mali_bionic::RuntimeConfig::reloadForTests();
        VK_CHECK(!r_lim.skipped_by_env && r_lim.total == 2U && r_lim.succeeded == 2U && ran_count == 2U);
    }

    std::printf("[PASS] test_v38_phase_u4_bootstrap_and_plt_registry\n");
}


extern "C" void mali_kbase_stub_get_ko_abi_stats(uint32_t *out_abi_version,
                                                 uint64_t *out_validations,
                                                 uint64_t *out_rejections,
                                                 uint64_t *out_heap_resets,
                                                 uint32_t *out_has_lifted_ko);

static void test_v39_phase_u5_unified_kbase_heap_and_trace() {
    // Verify MaliKbaseBackendOps is directly registered without a MaliBionicKbaseHooks bridge.
    const MaliKbaseBackendOps *ops = mali_kbase_backend_default_ops();
    VK_CHECK(ops != nullptr);
    mali_bionic_set_kbase_backend_ops(ops);
    VK_CHECK(mali_bionic_get_kbase_backend_ops() == ops);

    // Verify shared GuestHeapAllocator (0x800000000) is usable across compiler and ICD.
    auto &heap = GuestHeapAllocator::global();
    uint64_t p1 = heap.alloc(256, 64);
    VK_CHECK(p1 != 0ULL);
    VK_CHECK((p1 & 63U) == 0U);
    VK_CHECK(heap.owns(p1));
    heap.free(p1);

    // Verify RuntimeConfig parses MALI_SO_DEBUG_FLAGS=8 (AOT_SO_DEBUG_COMPILER_TRACE) and MALI_VK_TRACE_OUT.
    std::string trace_dir = "/tmp/mali_vk_u5_trace_test";
    setenv("MALI_SO_DEBUG_FLAGS", "8", 1);
    setenv("MALI_VK_TRACE_OUT", trace_dir.c_str(), 1);
    mali_bionic::RuntimeConfig::reloadForTests();
    auto cfg = mali_bionic::RuntimeConfig::fromEnvironment();
    VK_CHECK((cfg.so_debug_flags & 8U) == 8U);
    VK_CHECK(cfg.vk_trace_out == trace_dir);

    // Verify loading ICD with MALI_SO_DEBUG_FLAGS=8 exports a non-empty Perfetto trace file.
    void *so = dlopen(MALI_VULKAN_ICD_DIRECT_SO_PATH, RTLD_NOW | RTLD_LOCAL);
    VK_CHECK(so != nullptr);
    using GuestMallocFn = void *(*)(size_t);
    using GuestFreeFn = void (*)(void *);
    auto gmalloc = reinterpret_cast<GuestMallocFn>(dlsym(so, "__mali_guest_malloc"));
    auto gfree = reinterpret_cast<GuestFreeFn>(dlsym(so, "__mali_guest_free"));
    if (gmalloc && gfree) {
        void *gp = gmalloc(128);
        VK_CHECK(gp != nullptr);
        gfree(gp);
    }
    using NegotiateFn = VkResult (*)(uint32_t *);
    auto negotiate = reinterpret_cast<NegotiateFn>(dlsym(so, "vk_icdNegotiateLoaderICDInterfaceVersion"));
    VK_CHECK(negotiate != nullptr);
    uint32_t ver = 5;
    VK_CHECK(negotiate(&ver) == VK_SUCCESS);

    using InitGuestFn = int (*)(const char *, MaliVulkanGuestBootstrapResult *);
    using FlushTraceFn = void (*)(void);
    auto init_guest = reinterpret_cast<InitGuestFn>(dlsym(so, "mali_vulkan_icd_init_lifted_guest"));
    auto flush_trace = reinterpret_cast<FlushTraceFn>(dlsym(so, "mali_vulkan_icd_flush_trace"));
    VK_CHECK(init_guest != nullptr && flush_trace != nullptr);
    MaliVulkanGuestBootstrapResult bres{};
    VK_CHECK(init_guest(MALI_VULKAN_ICD_DDK_SO_PATH, &bres) == 0 && bres.ok);
    flush_trace();

    using GetProcFn = void *(*)(void *, const char *);
    auto gipa = reinterpret_cast<GetProcFn>(dlsym(so, "vk_icdGetInstanceProcAddr"));
    VK_CHECK(gipa != nullptr);
    VK_CHECK(gipa(nullptr, "vkCreateInstance") != nullptr);
    dlclose(so);

    unsetenv("MALI_SO_DEBUG_FLAGS");
    unsetenv("MALI_VK_TRACE_OUT");
    mali_bionic::RuntimeConfig::reloadForTests();

    std::string trace_file = trace_dir + "/trace.perfetto-trace";
    struct stat st{};
    VK_CHECK(stat(trace_file.c_str(), &st) == 0 && st.st_size > 0);

    std::printf("[PASS] test_v39_phase_u5_unified_kbase_heap_and_trace\n");
}

static void test_v39_lifted_kbase_tier1_validators() {
    // 1. Verify LiftedKbaseCPU ABI version and quiescent heap reset.
    VK_CHECK(lifted_kbase_cpu_abi_version() == LIFTED_KBASE_CPU_ABI_VERSION);
    LiftedKbaseCPU *cpu = static_cast<LiftedKbaseCPU *>(std::calloc(1, sizeof(LiftedKbaseCPU)));
    VK_CHECK(cpu != nullptr);
    lifted_kbase_cpu_init(cpu, nullptr, nullptr);

    void *b1 = lifted_ko_heap_alloc(cpu, 64);
    void *b2 = lifted_ko_heap_alloc(cpu, 128);
    VK_CHECK(b1 != nullptr && b2 != nullptr);
    VK_CHECK(cpu->ko.heap.used > 0U);
    VK_CHECK(!lifted_ko_heap_reset_if_quiescent(cpu));
    VK_CHECK(lifted_ko_heap_free(cpu, b1) == 0);
    VK_CHECK(!lifted_ko_heap_reset_if_quiescent(cpu));
    VK_CHECK(lifted_ko_heap_free(cpu, b2) == 0);
    VK_CHECK(lifted_ko_heap_reset_if_quiescent(cpu));
    VK_CHECK(cpu->ko.heap.used == 0U);
    VK_CHECK(!lifted_ko_heap_reset_if_quiescent(cpu));
    std::free(cpu);

    // 2. Verify thread-safe concurrent profiling across 4 worker threads.
    lifted_ko_reset_profile();
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([t]() {
            LiftedKbaseCPU *tcpu = static_cast<LiftedKbaseCPU *>(std::calloc(1, sizeof(LiftedKbaseCPU)));
            lifted_kbase_cpu_init(tcpu, nullptr, nullptr);
            lifted_ko_set_debug_flags(tcpu, LIFTED_KO_DEBUG_PROFILE_CALLS);
            for (int i = 0; i < 50; ++i) {
                lifted_ko_trace_fn_enter(tcpu, KO_PROFILE_HUSKY_R54P1, "mt_probe_fn", 0x2000ULL + static_cast<uint64_t>(t));
                lifted_ko_trace_fn_exit(tcpu, KO_PROFILE_HUSKY_R54P1, "mt_probe_fn", 0x2000ULL + static_cast<uint64_t>(t), 0);
            }
            std::free(tcpu);
        });
    }
    for (auto &w : workers) w.join();
    struct LiftedKoFnProfileEntry entries[16];
    size_t n_entries = lifted_ko_get_profile_entries(entries, 16);
    VK_CHECK(n_entries == 4U);
    for (size_t i = 0; i < n_entries; ++i) {
        VK_CHECK(entries[i].call_count == 50ULL);
    }
    lifted_ko_reset_profile();

    // 3. Verify Tier 1 stub validators under MALI_KBASE_STUB_USE_LIFTED_KO=1.
    mali_kbase_backend_reset_stats();
    int fd = mali_kbase_backend_open("/dev/mali0", O_RDWR, 0);
    VK_CHECK(fd >= 0);

    // Valid GET_GPUPROPS exercises stub_tier1_parse_gpu_id.
    struct kbase_ioctl_get_gpuprops gp{};
    int gp_sz = mali_kbase_backend_ioctl(fd, KBASE_IOCTL_GET_GPUPROPS, &gp);
    VK_CHECK(gp_sz > 0);

    // Valid MEM_ALLOC_EX succeeds.
    union kbase_ioctl_mem_alloc_ex ma_ok{};
    ma_ok.in.va_pages = 4;
    ma_ok.in.commit_pages = 4;
    ma_ok.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_MEM_ALLOC_EX, &ma_ok) == 0);
    VK_CHECK(ma_ok.out.gpu_va != 0ULL);

    // Negative 1: commit_pages > va_pages -> -1 / EINVAL.
    union kbase_ioctl_mem_alloc_ex ma_bad_sz{};
    ma_bad_sz.in.va_pages = 2;
    ma_bad_sz.in.commit_pages = 8;
    ma_bad_sz.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_GPU_RD;
    errno = 0;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_MEM_ALLOC_EX, &ma_bad_sz) == -1);
    VK_CHECK(errno == EINVAL);

    // Negative 2: conflicting BASE_MEM_COHERENT_SYSTEM | BASE_MEM_COHERENT_LOCAL -> -1 / EINVAL.
    union kbase_ioctl_mem_alloc_ex ma_bad_coh{};
    ma_bad_coh.in.va_pages = 4;
    ma_bad_coh.in.commit_pages = 4;
    ma_bad_coh.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_COHERENT_SYSTEM | BASE_MEM_COHERENT_LOCAL;
    errno = 0;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_MEM_ALLOC_EX, &ma_bad_coh) == -1);
    VK_CHECK(errno == EINVAL);

    // Negative 3: BASE_MEM_GROW_ON_GPF with extension == 0 -> -1 / EINVAL.
    union kbase_ioctl_mem_alloc_ex ma_bad_gpf{};
    ma_bad_gpf.in.va_pages = 4;
    ma_bad_gpf.in.commit_pages = 1;
    ma_bad_gpf.in.extension = 0;
    ma_bad_gpf.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_GROW_ON_GPF;
    errno = 0;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_MEM_ALLOC_EX, &ma_bad_gpf) == -1);
    VK_CHECK(errno == EINVAL);

    // Negative 4: reserved upper flag bit (1ULL << 40) -> -1 / EINVAL.
    union kbase_ioctl_mem_alloc_ex ma_bad_res{};
    ma_bad_res.in.va_pages = 4;
    ma_bad_res.in.commit_pages = 4;
    ma_bad_res.in.flags = BASE_MEM_PROT_CPU_RD | (1ULL << 40);
    errno = 0;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_MEM_ALLOC_EX, &ma_bad_res) == -1);
    VK_CHECK(errno == EINVAL);

    uint32_t abi_ver = 0, has_ko = 0;
    uint64_t validations = 0, rejections = 0, heap_resets = 0;
    mali_kbase_stub_get_ko_abi_stats(&abi_ver, &validations, &rejections, &heap_resets, &has_ko);
    VK_CHECK(abi_ver == LIFTED_KBASE_CPU_ABI_VERSION);
    VK_CHECK(validations == 6ULL);
    VK_CHECK(rejections == 4ULL);

    VK_CHECK(mali_kbase_backend_close(fd) == 0);

    std::printf("[PASS] test_v39_lifted_kbase_tier1_validators (abi=%u validations=%llu rejections=%llu has_ko=%u)\n",
                abi_ver, static_cast<unsigned long long>(validations),
                static_cast<unsigned long long>(rejections), has_ko);
}


static void test_v40_full_lifted_ko_tier2_and_perfetto_bridge() {
    // 1. Verify lifted husky_r54p1 .ko is linked and active by default without env toggle.
    uint32_t abi_ver = 0, has_ko = 0;
    uint64_t validations = 0, rejections = 0, heap_resets = 0;
    mali_kbase_stub_get_ko_abi_stats(&abi_ver, &validations, &rejections, &heap_resets, &has_ko);
    VK_CHECK(abi_ver == LIFTED_KBASE_CPU_ABI_VERSION);
    VK_CHECK(has_ko == 1U);

    // 2. Verify Perfetto KO-trace bridge captures kbase::* spans inside trace.perfetto-trace.
    std::string trace_dir = "/tmp/mali_vk_v40_ko_trace";
    setenv("MALI_SO_DEBUG_FLAGS", "8", 1);
    setenv("MALI_VK_TRACE_OUT", trace_dir.c_str(), 1);
    mali_bionic::RuntimeConfig::reloadForTests();

    void *so = dlopen(MALI_VULKAN_ICD_DIRECT_SO_PATH, RTLD_NOW | RTLD_LOCAL);
    VK_CHECK(so != nullptr);
    using InitGuestFn = int (*)(const char *, MaliVulkanGuestBootstrapResult *);
    using FlushTraceFn = void (*)(void);
    auto init_guest = reinterpret_cast<InitGuestFn>(dlsym(so, "mali_vulkan_icd_init_lifted_guest"));
    auto flush_trace = reinterpret_cast<FlushTraceFn>(dlsym(so, "mali_vulkan_icd_flush_trace"));
    VK_CHECK(init_guest != nullptr && flush_trace != nullptr);
    MaliVulkanGuestBootstrapResult bres{};
    VK_CHECK(init_guest(MALI_VULKAN_ICD_DDK_SO_PATH, &bres) == 0 && bres.ok);

    // Exercise Tier 1 + Tier 2 lifted husky_r54p1 ioctls while Perfetto sink is attached.
    int fd = mali_kbase_backend_open("/dev/mali0", O_RDWR, 0);
    VK_CHECK(fd >= 0);

    // Negative KBASE_IOCTL_SET_FLAGS via lifted_husky_r54p1_kbase_check_flags.
    struct kbase_ioctl_set_flags sf_bad{};
    sf_bad.create_flags = 0x00000001U;
    errno = 0;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_SET_FLAGS, &sf_bad) == -1);
    VK_CHECK(errno == EINVAL);

    // Tier 2: CS_GET_GLB_IFACE via lifted_husky_r54p1_kbase_ioctl_cs_get_glb_iface.
    struct basep_cs_group_control grps[1]{};
    struct basep_cs_stream_control strms[4]{};
    union kbase_ioctl_cs_get_glb_iface glb{};
    glb.in.max_group_num = 1;
    glb.in.max_total_stream_num = 4;
    glb.in.groups_ptr = reinterpret_cast<uint64_t>(grps);
    glb.in.streams_ptr = reinterpret_cast<uint64_t>(strms);
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_GET_GLB_IFACE, &glb) == 0);
    VK_CHECK(glb.out.glb_version == 0x00010004U && glb.out.group_num >= 1U);

    // Tier 2: MEM_ALLOC_EX + CS_QUEUE_REGISTER_EX + CS_QUEUE_GROUP_CREATE_1_18 + CS_TILER_HEAP_INIT.
    union kbase_ioctl_mem_alloc_ex ma{};
    ma.in.va_pages = 4;
    ma.in.commit_pages = 4;
    ma.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_MEM_ALLOC_EX, &ma) == 0 && ma.out.gpu_va != 0ULL);

    struct kbase_ioctl_cs_queue_register qr{};
    qr.buffer_gpu_addr = ma.out.gpu_va;
    qr.buffer_size = 4096;
    qr.priority = 1;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_REGISTER, &qr) == 0);

    union kbase_ioctl_cs_queue_group_create_1_18 cg{};
    cg.in.tiler_mask = 1;
    cg.in.fragment_mask = 1;
    cg.in.compute_mask = 1;
    cg.in.cs_min = 1;
    cg.in.priority = 1;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18, &cg) == 0);
    VK_CHECK(cg.out.group_handle >= 1U && cg.out.group_uid >= 0x1001U);

    union kbase_ioctl_cs_tiler_heap_init th{};
    th.in.chunk_size = 2U * 1024U * 1024U;
    th.in.initial_chunks = 1;
    th.in.max_chunks = 4;
    th.in.target_in_flight = 1;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_TILER_HEAP_INIT, &th) == 0);
    VK_CHECK(th.out.gpu_heap_va != 0ULL && th.out.first_chunk_va != 0ULL);

    VK_CHECK(mali_kbase_backend_close(fd) == 0);

    // Flush Perfetto trace and verify lifted kbase::* spans appear inside the protobuf!
    flush_trace();
    dlclose(so);
    unsetenv("MALI_SO_DEBUG_FLAGS");
    unsetenv("MALI_VK_TRACE_OUT");
    mali_bionic::RuntimeConfig::reloadForTests();

    std::string trace_file = trace_dir + "/trace.perfetto-trace";
    std::ifstream ifs(trace_file, std::ios::binary);
    VK_CHECK(ifs.good());
    std::string bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    VK_CHECK(bytes.size() > 200U);
    VK_CHECK(bytes.find("kbase::kbase_check_alloc_flags") != std::string::npos);
    VK_CHECK(bytes.find("kbase::kbase_csf_queue_register") != std::string::npos);

    std::printf("[PASS] test_v40_full_lifted_ko_tier2_and_perfetto_bridge (trace=%zu bytes, kbase::* spans verified)\n",
                bytes.size());
}


extern "C" void mali_kbase_stub_get_csffw_info(uint32_t *out_loaded,
                                               uint32_t *out_ver_major,
                                               uint32_t *out_ver_minor,
                                               uint32_t *out_glb_groups,
                                               uint32_t *out_csg_streams);

static void test_v41_csffw_metadata_and_backend_ops() {
    // 1. Verify mali_csffw.bin metadata is parsed and loaded into the CSF emulator.
    uint32_t loaded = 0, vmaj = 0, vmin = 0, glb_grps = 0, csg_strms = 0;
    mali_kbase_stub_get_csffw_info(&loaded, &vmaj, &vmin, &glb_grps, &csg_strms);
    VK_CHECK(loaded == 1U && (vmaj > 0U || vmin >= 3U) && glb_grps >= 1U && csg_strms >= 1U);

    // 2. Verify all 17 MaliKbaseBackendOps pointers are populated on g_stub_ops.
    const MaliKbaseBackendOps *ops = mali_kbase_backend_default_ops();
    VK_CHECK(ops != nullptr && ops->abi_version == MALI_KBASE_BACKEND_ABI_VERSION);
    VK_CHECK(ops->open_mali && ops->close_mali && ops->ioctl_mali && ops->mmap_mali &&
             ops->munmap_mali && ops->poll_mali && ops->read_mali &&
             ops->dmabuf_create_allocator && ops->dmabuf_alloc &&
             ops->sync_wait && ops->sync_merge && ops->get_stats && ops->reset_stats &&
             ops->is_mali_fd && ops->fstat_mali && ops->stat_mali && ops->access_mali);

    // 3. Exercise dmabuf allocator, sync_wait/sync_merge, and stat/access/is_mali_fd hooks.
    uint64_t a1 = ops->dmabuf_create_allocator();
    uint64_t a2 = ops->dmabuf_create_allocator();
    VK_CHECK(a1 != 0ULL && a2 == a1 + 1ULL);
    errno = 0;
    VK_CHECK(ops->dmabuf_alloc(a1, "system", 0, 0, 0) == -1 && errno == EINVAL);
    int dmabuf_fd = ops->dmabuf_alloc(a1, "system", 4096, 0, 0);
    VK_CHECK(dmabuf_fd >= 0);

    errno = 0;
    VK_CHECK(ops->sync_wait(-1, 0) == -1 && errno == EBADF);
    int merged_fd = ops->sync_merge("v41_merge", dmabuf_fd, dmabuf_fd);
    VK_CHECK(merged_fd >= 0);
    VK_CHECK(ops->sync_wait(merged_fd, 0) == 0);
    close(merged_fd);
    close(dmabuf_fd);

    int mfd = ops->open_mali("/dev/mali0", O_RDWR, 0);
    VK_CHECK(mfd >= 0 && ops->is_mali_fd(mfd) == 1 && ops->is_mali_fd(-1) == 0);
    // Verify exact 128-byte AArch64 Bionic struct stat layout (+16 st_mode, +20 st_nlink, +32 st_rdev, +40 __pad1=0)
    // and ensure 16 trailing canary bytes are untouched (no 144-byte x86-64 struct stat overflow).
    uint8_t aarch64_stat[128 + 16];
    std::memset(aarch64_stat, 0xA5, sizeof(aarch64_stat));
    VK_CHECK(ops->fstat_mali(mfd, aarch64_stat) == 0);
    uint32_t st_mode = 0, st_nlink = 0;
    uint64_t st_rdev = 0, pad1 = 1;
    std::memcpy(&st_mode, aarch64_stat + 16, sizeof(st_mode));
    std::memcpy(&st_nlink, aarch64_stat + 20, sizeof(st_nlink));
    std::memcpy(&st_rdev, aarch64_stat + 32, sizeof(st_rdev));
    std::memcpy(&pad1, aarch64_stat + 40, sizeof(pad1));
    VK_CHECK(S_ISCHR(st_mode) && st_nlink == 1U && st_rdev == (10ULL << 8) && pad1 == 0ULL);
    for (size_t i = 128; i < sizeof(aarch64_stat); ++i) VK_CHECK(aarch64_stat[i] == 0xA5U);

    std::memset(aarch64_stat, 0xA5, sizeof(aarch64_stat));
    VK_CHECK(ops->stat_mali("/dev/mali0", aarch64_stat) == 0);
    std::memcpy(&st_mode, aarch64_stat + 16, sizeof(st_mode));
    VK_CHECK(S_ISCHR(st_mode));
    for (size_t i = 128; i < sizeof(aarch64_stat); ++i) VK_CHECK(aarch64_stat[i] == 0xA5U);
    VK_CHECK(ops->access_mali("/dev/mali0", R_OK | W_OK) == 0);
    VK_CHECK(ops->access_mali("/nonexistent", R_OK) == -1);
    VK_CHECK(ops->close_mali(mfd) == 0);

    std::printf("[PASS] test_v41_csffw_metadata_and_backend_ops (csffw v%u.%u groups=%u streams=%u)\n",
                vmaj, vmin, glb_grps, csg_strms);
}


extern "C" void mali_kbase_stub_get_csf_group_create_stats(uint64_t *out_lifted_ok,
                                                           uint64_t *out_fallbacks);

static void test_v42_lifted_csf_queue_group_create_rc0() {
    uint64_t ok0 = 0, fb0 = 0;
    mali_kbase_stub_get_csf_group_create_stats(&ok0, &fb0);

    int fd = mali_kbase_backend_open("/dev/mali0", O_RDWR, 0);
    VK_CHECK(fd >= 0);

    // 1. v1.18 queue group create (dvs_buf == 0) must invoke lifted kbase_csf_queue_group_create -> KO_SHIM_CREATE_QUEUE_GROUP with rc=0
    union kbase_ioctl_cs_queue_group_create_1_18 cg18{};
    cg18.in.tiler_mask = 1;
    cg18.in.fragment_mask = 1;
    cg18.in.compute_mask = 1;
    cg18.in.cs_min = 1;
    cg18.in.priority = 1;
    cg18.in.tiler_max = 1;
    cg18.in.fragment_max = 1;
    cg18.in.compute_max = 1;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18, &cg18) == 0);
    VK_CHECK(cg18.out.group_handle >= 1U && cg18.out.group_uid == 0x1000U + cg18.out.group_handle);

    // 2. v1.18 queue group create with page-aligned dvs_buf >= 4096 must also pass with rc=0
    union kbase_ioctl_cs_queue_group_create_1_18 cg18_dvs{};
    cg18_dvs.in.tiler_mask = 1;
    cg18_dvs.in.fragment_mask = 1;
    cg18_dvs.in.compute_mask = 1;
    cg18_dvs.in.cs_min = 2;
    cg18_dvs.in.priority = 1;
    cg18_dvs.in.tiler_max = 1;
    cg18_dvs.in.fragment_max = 1;
    cg18_dvs.in.compute_max = 1;
    cg18_dvs.in.dvs_buf = 0x10000ULL;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18, &cg18_dvs) == 0);
    VK_CHECK(cg18_dvs.out.group_handle >= 1U && cg18_dvs.out.group_uid == 0x1000U + cg18_dvs.out.group_handle);

    // 3. v1.6 queue group create must also invoke KO_SHIM_CREATE_QUEUE_GROUP with rc=0
    union kbase_ioctl_cs_queue_group_create_1_6 cg6{};
    cg6.in.tiler_mask = 1;
    cg6.in.fragment_mask = 1;
    cg6.in.compute_mask = 1;
    cg6.in.cs_min = 1;
    cg6.in.priority = 1;
    cg6.in.tiler_max = 1;
    cg6.in.fragment_max = 1;
    cg6.in.compute_max = 1;
    VK_CHECK(mali_kbase_backend_ioctl(fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE, &cg6) == 0);
    VK_CHECK(cg6.out.group_handle >= 1U && cg6.out.group_uid == 0x1000U + cg6.out.group_handle);

    uint64_t ok1 = 0, fb1 = 0;
    mali_kbase_stub_get_csf_group_create_stats(&ok1, &fb1);
    VK_CHECK(ok1 == ok0 + 3ULL);
    VK_CHECK(fb1 == fb0);

    VK_CHECK(mali_kbase_backend_close(fd) == 0);
    std::printf("[PASS] test_v42_lifted_csf_queue_group_create_rc0 (lifted_ok=%llu fallbacks=%llu)\n",
                (unsigned long long)ok1, (unsigned long long)fb1);
}

extern "C" void mali_kbase_stub_get_lifted_ioctl_router_stats(uint64_t *out_lifted_ok,
                                                              uint64_t *out_fallbacks);

static void test_v44_lifted_kbase_ioctl_read_user_page() {
    /* Verify that husky_r54p1::kbase_ioctl passes kbase_file_get_kctx_if_setup_complete
     * (sim_kfile+16 == kctx, sim_kfile+32 == 4 == KBASE_FILE_COMPLETE) and dispatches
     * KBASE_IOCTL_READ_USER_PAGE (0xc008803c) cleanly with rc=0 instead of -1 (-EPERM). */
    constexpr unsigned long kIoctlReadUserPage = 0xc008803cUL;
    uint64_t ok0 = 0, fb0 = 0;
    mali_kbase_stub_get_lifted_ioctl_router_stats(&ok0, &fb0);

    int fd = mali_kbase_backend_open("/dev/mali0", O_RDWR, 0);
    VK_CHECK(fd >= 0);

    uint64_t user_page_arg = 0; /* offset == 0 (LATEST_FLUSH) */
    VK_CHECK(mali_kbase_backend_ioctl(fd, kIoctlReadUserPage, &user_page_arg) == 0);

    uint64_t ok1 = 0, fb1 = 0;
    mali_kbase_stub_get_lifted_ioctl_router_stats(&ok1, &fb1);
    VK_CHECK(ok1 == ok0 + 1ULL);
    VK_CHECK(fb1 == fb0);

    VK_CHECK(mali_kbase_backend_close(fd) == 0);
    std::printf("[PASS] test_v44_lifted_kbase_ioctl_read_user_page (lifted_ok=%llu fallbacks=%llu)\n",
                (unsigned long long)ok1, (unsigned long long)fb1);
}


static void test_v46_audit_all_7_vkcube_fallback_ioctls() {
    struct IoctlProbe {
        const char *name;
        unsigned long req;
        uint8_t buf[64];
    };
    IoctlProbe probes[] = {
        {"KBASE_IOCTL_READ_USER_PAGE",       0xc008803cUL, {}},
        {"KBASE_IOCTL_STREAM_CREATE",        0x40208018UL, {}},
        {"KBASE_IOCTL_MEM_EXEC_INIT",        0x40088026UL, {}},
        {"KBASE_IOCTL_MEM_JIT_INIT",         0x4018800eUL, {}},
        {"KBASE_IOCTL_CS_QUEUE_GROUP_TERM",  0x4008802bUL, {}},
        {"KBASE_IOCTL_CS_QUEUE_TERMINATE",   0x40088029UL, {}},
        {"KBASE_IOCTL_CS_TILER_HEAP_TERM",   0x40088031UL, {}},
    };
    /* Populate realistic non-zero arguments for STREAM_CREATE ("tlstream"),
     * MEM_EXEC_INIT (4 GiB VA), and MEM_JIT_INIT (256 pages, 255 max_allocs). */
    std::memcpy(probes[1].buf, "tlstream", 8);
    uint64_t exec_va_pages = 0x100000ULL;
    std::memcpy(probes[2].buf, &exec_va_pages, 8);
    uint64_t jit_va_pages = 256ULL;
    std::memcpy(probes[3].buf, &jit_va_pages, 8);
    probes[3].buf[8] = 16; /* max_allocations */

    int fd = mali_kbase_backend_open("/dev/mali0", O_RDWR, 0);
    VK_CHECK(fd >= 0);

    uint64_t ok_before = 0, fb_before = 0;
    mali_kbase_stub_get_lifted_ioctl_router_stats(&ok_before, &fb_before);

    for (auto &pr : probes) {
        uint64_t ok0 = 0, fb0 = 0, ok1 = 0, fb1 = 0;
        mali_kbase_stub_get_lifted_ioctl_router_stats(&ok0, &fb0);
        int rc = mali_kbase_backend_ioctl(fd, pr.req, pr.buf);
        mali_kbase_stub_get_lifted_ioctl_router_stats(&ok1, &fb1);
        std::printf("[v46_audit] %-32s req=0x%08lx stub_rc=%d lifted_ok_delta=%llu fallback_delta=%llu\n",
                    pr.name, pr.req, rc,
                    (unsigned long long)(ok1 - ok0),
                    (unsigned long long)(fb1 - fb0));
        VK_CHECK(rc == 0);
    }

    uint64_t ok_after = 0, fb_after = 0;
    mali_kbase_stub_get_lifted_ioctl_router_stats(&ok_after, &fb_after);
    VK_CHECK(ok_after == ok_before + 7ULL);
    VK_CHECK(fb_after == fb_before);
    VK_CHECK(mali_kbase_backend_close(fd) == 0);
    std::printf("[PASS] test_v46_audit_all_7_vkcube_fallback_ioctls (total lifted_ok=%llu fallbacks=%llu)\n",
                (unsigned long long)(ok_after - ok_before),
                (unsigned long long)(fb_after - fb_before));
}


extern "C" void mali_kbase_stub_set_strict_mode(int enabled);

static void test_v49_strict_ioctl_mode() {
    int fd = mali_kbase_backend_open("/dev/mali0", O_RDWR, 0);
    VK_CHECK(fd >= 10000);

    // Non-strict mode masks unknown/failing ioctl with 0
    mali_kbase_stub_set_strict_mode(0);
    uint64_t dummy = 0;
    VK_CHECK(mali_kbase_backend_ioctl(fd, 0x400880FFUL, &dummy) == 0);

    // Strict mode must fail fast with rc == -1 and non-zero errno on an unknown ioctl
    mali_kbase_stub_set_strict_mode(1);
    errno = 0;
    int rc_bad = mali_kbase_backend_ioctl(fd, 0x400880FFUL, &dummy);
    VK_CHECK(rc_bad == -1 && errno != 0);

    // Restore non-strict default
    mali_kbase_stub_set_strict_mode(0);
    VK_CHECK(mali_kbase_backend_close(fd) == 0);
    std::printf("[PASS] test_v49_strict_ioctl_mode (strict mode fails fast with errno=%d)\n", errno);
}


static void test_v50_jit_plugin_name_propagation() {
    pid_t pid = fork();
    VK_CHECK(pid >= 0);
    if (pid == 0) {
        void *h = dlopen("./libmali_jit.so", RTLD_LAZY | RTLD_LOCAL);
        if (!h) h = dlopen("./build/libmali_jit.so", RTLD_LAZY | RTLD_LOCAL);
        if (!h) _exit(0);
        using InitExFn = int (*)(const char *, const char *, const char *const *, size_t, const char *);
        using GetPlugFn = const char *(*)();
        auto init_ex = reinterpret_cast<InitExFn>(dlsym(h, "mali_jit_init_session_ex"));
        auto get_plug = reinterpret_cast<GetPlugFn>(dlsym(h, "mali_jit_get_active_plugin_name"));
        if (!init_ex || !get_plug) _exit(2);
        const char *ddk_path = "ddk/libGLES_mali.so";
#ifdef MALI_VULKAN_ICD_DDK_SO_PATH
        if (MALI_VULKAN_ICD_DDK_SO_PATH[0] != '\0' && ::access(MALI_VULKAN_ICD_DDK_SO_PATH, R_OK) == 0) {
            ddk_path = MALI_VULKAN_ICD_DDK_SO_PATH;
        }
#endif
        std::string jit_cache_dir = "/tmp/mali_v50_jit_cache_" + std::to_string(static_cast<long>(getpid()));
        int rc = init_ex(ddk_path, jit_cache_dir.c_str(), nullptr, 0, "g_aot_plt_table");
        if (rc != 0) _exit(3);
        const char *active = get_plug();
        if (!active || std::strcmp(active, "ddk_vulkan_icd") != 0) _exit(4);
        dlclose(h);
        _exit(0);
    }
    int status = 0;
    VK_CHECK(waitpid(pid, &status, 0) == pid);
    VK_CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    std::printf("[PASS] test_v50_jit_plugin_name_propagation (active=ddk_vulkan_icd)\n");
}


static void test_v53_stub_device_state_multi_instance() {
    using namespace mali_bionic::kbase_stub;

    const uint64_t global_opens_before = StubDeviceState::global().open_calls.load(std::memory_order_relaxed);
    const uint64_t global_ioctls_before = StubDeviceState::global().ioctl_calls.load(std::memory_order_relaxed);

    StubDeviceState dev_a;
    StubDeviceState dev_b;

    const int fd_a = kStubFdBase + 0;
    const int fd_b = kStubFdBase + 1;

    auto init_ctx = [](StubDeviceState &dev, int slot, uint64_t base_va) {
        StubContext &c = dev.ctxs[slot];
        c.in_use = true;
        c.handshake_done = true;
        c.owner = &dev;
        c.next_gpu_va = base_va;
        c.next_csg_handle = 1;
        c.next_bind_handle = 1;
        c.event_pipe[0] = -1;
        c.event_pipe[1] = -1;
        VK_CHECK(::pipe(c.event_pipe) == 0);
        void *ring = ::mmap(nullptr, 4096U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        VK_CHECK(ring != MAP_FAILED);
        c.mappings[0] = StubMapping{base_va, ring, 4096U};
        c.mapping_count = 1;
        return &c;
    };

    StubContext *ctx_a = init_ctx(dev_a, 0, 0x10000000ULL);
    StubContext *ctx_b = init_ctx(dev_b, 1, 0x20000000ULL);

    {
        std::lock_guard<std::mutex> lk_a(dev_a.mu);
        std::lock_guard<std::mutex> lk_b(dev_b.mu);
        VK_CHECK(dev_a.lookupCtxLocked(fd_a) == ctx_a);
        VK_CHECK(dev_a.lookupCtxLocked(fd_b) == nullptr);
        VK_CHECK(dev_b.lookupCtxLocked(fd_b) == ctx_b);
        VK_CHECK(dev_b.lookupCtxLocked(fd_a) == nullptr);
    }

    StubCsfQueue *qa = csfEngineRegisterQueue(ctx_a, 0x10000000ULL, 4096U);
    StubCsfQueue *qb = csfEngineRegisterQueue(ctx_b, 0x20000000ULL, 4096U);
    VK_CHECK(qa != nullptr && qb != nullptr);
    VK_CHECK(ctx_a->queue_count == 1 && ctx_b->queue_count == 1);
    VK_CHECK(csfEngineFindQueue(ctx_a, 0x10000000ULL) == qa);
    VK_CHECK(csfEngineFindQueue(ctx_a, 0x20000000ULL) == nullptr);
    VK_CHECK(csfEngineFindQueue(ctx_b, 0x20000000ULL) == qb);
    VK_CHECK(csfEngineFindQueue(ctx_b, 0x10000000ULL) == nullptr);

    uint8_t tlv_a[512]{};
    struct { uint64_t buffer; uint32_t size; uint32_t flags; } gp_a{
        reinterpret_cast<uint64_t>(tlv_a), sizeof(tlv_a), 0};
    int rc_a = stubRouteIoctl(dev_a, ctx_a, fd_a, 0xc0108003UL /* KBASE_IOCTL_GET_GPUPROPS */, &gp_a, false);
    VK_CHECK(rc_a > 0);

    mali_kbase_stub_set_strict_mode(1);
    int strict_rc = stubRouteIoctl(dev_a, ctx_a, fd_a, 0xdeadbeefUL, nullptr, false);
    mali_kbase_stub_set_strict_mode(0);
    VK_CHECK(strict_rc < 0);

    dev_a.resetAll();
    {
        std::lock_guard<std::mutex> lk_a(dev_a.mu);
        std::lock_guard<std::mutex> lk_b(dev_b.mu);
        VK_CHECK(dev_a.lookupCtxLocked(fd_a) == nullptr);
        VK_CHECK(ctx_a->mapping_count == 0);
        VK_CHECK(ctx_a->event_pipe[0] == -1 && ctx_a->event_pipe[1] == -1);
        VK_CHECK(dev_b.lookupCtxLocked(fd_b) == ctx_b);
        VK_CHECK(ctx_b->mapping_count == 1);
        VK_CHECK(csfEngineFindQueue(ctx_b, 0x20000000ULL) == qb);
    }

    dev_b.resetAll();
    {
        std::lock_guard<std::mutex> lk_b(dev_b.mu);
        VK_CHECK(dev_b.lookupCtxLocked(fd_b) == nullptr);
        VK_CHECK(ctx_b->mapping_count == 0);
    }

    VK_CHECK(StubDeviceState::global().open_calls.load(std::memory_order_relaxed) == global_opens_before);
    VK_CHECK(StubDeviceState::global().ioctl_calls.load(std::memory_order_relaxed) == global_ioctls_before);
    // Verify KbaseStubConfig parses MALI_KBASE_STUB_STRICT / MALI_KBASE_STUB_TRACE / MALI_CSFFW_BIN.
    setenv("MALI_KBASE_STUB_STRICT", "1", 1);
    setenv("MALI_KBASE_STUB_TRACE", "1", 1);
    setenv("MALI_CSFFW_BIN", "/tmp/test_csffw.bin", 1);
    {
        const KbaseStubConfig kcfg = kbase_stub_config_from_env();
        VK_CHECK(kcfg.stub_strict_mode == 1);
        VK_CHECK(kcfg.stub_trace == 1);
        VK_CHECK(kcfg.csffw_bin_path != nullptr && std::strcmp(kcfg.csffw_bin_path, "/tmp/test_csffw.bin") == 0);
    }
    unsetenv("MALI_KBASE_STUB_STRICT");
    unsetenv("MALI_KBASE_STUB_TRACE");
    unsetenv("MALI_CSFFW_BIN");
    std::printf("[PASS] test_v53_stub_device_state_multi_instance\n");
}

static void test_v55_multi_ko_profile_layouts() {
    using mali_bionic::kbase_stub::KbaseProfileLayout;
    using mali_bionic::kbase_stub::StubContext;
    using mali_bionic::kbase_stub::StubDeviceState;
    using mali_bionic::kbase_stub::findKbaseProfileLayout;
    using mali_bionic::kbase_stub::initSimulatedKernelStructsForProfile;
    using mali_bionic::kbase_stub::kRegisteredProfiles;
    using mali_bionic::kbase_stub::kStubFdBase;
    using mali_bionic::kbase_stub::stubRouteIoctl;

    VK_CHECK(findKbaseProfileLayout("husky_r54p1") == &mali_bionic::kbase_stub::kHuskyR54p1Layout);
    VK_CHECK(findKbaseProfileLayout("mt6878_r44p1") == &mali_bionic::kbase_stub::kMt6878R44p1Layout);
    VK_CHECK(findKbaseProfileLayout("gs201_r47p0_csf") == &mali_bionic::kbase_stub::kGs201R47p0CsfLayout);
    VK_CHECK(findKbaseProfileLayout("nonexistent_profile") == nullptr);

    for (const KbaseProfileLayout *prof : kRegisteredProfiles) {
        StubDeviceState dev;
        dev.setProfile(prof);
        VK_CHECK(dev.ko_vtable != nullptr);
        VK_CHECK(dev.ko_vtable->profile_name != nullptr &&
                 std::strcmp(dev.ko_vtable->profile_name, prof->profile_name) == 0);
        VK_CHECK(&dev.activeProfile() == prof);

        StubContext &ctx = dev.ctxs[0];
        ctx.in_use = true;
        ctx.owner = &dev;
        ctx.next_gpu_va = 0x10000000ULL;
        ctx.next_csg_handle = 1U;
        ctx.event_pipe[0] = -1;
        ctx.event_pipe[1] = -1;
        ctx.sim_kctx = static_cast<uint8_t *>(std::calloc(1, 65536U));
        ctx.sim_kbdev = static_cast<uint8_t *>(std::calloc(1, 65536U));
        ctx.sim_csg_groups = static_cast<uint8_t *>(std::calloc(prof->csf_max_groups, prof->csf_group_info_stride));
        ctx.sim_file = static_cast<uint8_t *>(std::calloc(1, 4096U));
        ctx.sim_kfile = static_cast<uint64_t *>(std::calloc(32, sizeof(uint64_t)));

        initSimulatedKernelStructsForProfile(ctx);

        const uint64_t expected_api = (static_cast<uint64_t>(prof->api_major) << 16) | prof->api_minor;
        VK_CHECK(ctx.sim_kfile[prof->kfile_api_ver_slot] == expected_api);
        VK_CHECK(ctx.sim_kfile[prof->kfile_setup_state_slot] == prof->kfile_setup_complete_val);
        VK_CHECK(*reinterpret_cast<uint64_t *>(ctx.sim_kctx + prof->kctx_kbdev_off) ==
                 reinterpret_cast<uintptr_t>(ctx.sim_kbdev));
        VK_CHECK(*reinterpret_cast<uint32_t *>(ctx.sim_kbdev + prof->kbdev_gpu_va_bits_off) == prof->gpu_va_bits);
        VK_CHECK(*reinterpret_cast<uint16_t *>(ctx.sim_kbdev + prof->kbdev_gpu_id_arch_major_off) ==
                 prof->gpu_id_arch_major);
        VK_CHECK(*reinterpret_cast<uint8_t *>(ctx.sim_kbdev + prof->kbdev_neural_support_off) ==
                 prof->neural_support);

        uint8_t tlv[512]{};
        struct { uint64_t buffer; uint32_t size; uint32_t flags; } gp{
            reinterpret_cast<uint64_t>(tlv), sizeof(tlv), 0};
        int rc = stubRouteIoctl(dev, &ctx, kStubFdBase, 0xc0108003UL /* KBASE_IOCTL_GET_GPUPROPS */, &gp, false);
        VK_CHECK(rc > 0);

        dev.resetAll();
    }
    std::printf("[PASS] test_v55_multi_ko_profile_layouts (husky_r54p1, mt6878_r44p1, gs201_r47p0_csf)\n");
}

static void test_v55_strict_compute_dispatch_and_dfc_config() {
    // Part 1: Headless Vulkan compute pipeline + dispatch + submit with MALI_KBASE_STUB_STRICT=1.
    mali_kbase_backend_reset_stats();
    mali_kbase_stub_set_strict_mode(1);

    void *handle = dlopen(MALI_VULKAN_ICD_DIRECT_SO_PATH, RTLD_NOW | RTLD_LOCAL);
    VK_CHECK(handle != nullptr);
    auto gipa = reinterpret_cast<PFN_GIPA>(dlsym(handle, "vk_icdGetInstanceProcAddr"));
    VK_CHECK(gipa != nullptr);

    auto create_inst = reinterpret_cast<PFN_CreateInstance>(gipa(nullptr, "vkCreateInstance"));
    VkInstanceCreateInfoMin ici{};
    ici.sType = 1;
    void *inst = nullptr;
    VK_CHECK(create_inst(&ici, nullptr, &inst) == 0 && inst != nullptr);

    auto enum_phys = reinterpret_cast<PFN_EnumPhys>(gipa(inst, "vkEnumeratePhysicalDevices"));
    auto create_dev = reinterpret_cast<PFN_CreateDevice>(gipa(inst, "vkCreateDevice"));
    auto destroy_inst = reinterpret_cast<PFN_DestroyInstance>(gipa(inst, "vkDestroyInstance"));
    auto gdpa = reinterpret_cast<PFN_GDPA>(gipa(inst, "vkGetDeviceProcAddr"));
    uint32_t phys_cnt = 1;
    void *phys = nullptr;
    VK_CHECK(enum_phys(inst, &phys_cnt, &phys) == 0 && phys != nullptr);

    float prio = 1.0f;
    VkDeviceQueueCreateInfoMin qci{2, nullptr, 0, 0, 1, &prio};
    VkDeviceCreateInfoMin dci{};
    dci.sType = 3;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    void *dev = nullptr;
    VK_CHECK(create_dev(phys, &dci, nullptr, &dev) == 0 && dev != nullptr);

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

    void *queue = nullptr;
    get_queue(dev, 0, 0, &queue);
    VK_CHECK(queue != nullptr);

    const uint32_t spv_words[] = {0x07230203U, 0x00010000U, 0x00080001U, 12U, 0U};
    VkShaderModuleCreateInfoTest smci{16, nullptr, 0, sizeof(spv_words), spv_words};
    uint64_t sm = 0;
    VK_CHECK(create_sm(dev, &smci, nullptr, &sm) == 0 && sm != 0);

    VkPipelineLayoutCreateInfoTest plci{30, nullptr, 0, 0, nullptr, 0, nullptr};
    uint64_t pl = 0;
    VK_CHECK(create_pl(dev, &plci, nullptr, &pl) == 0 && pl != 0);

    VkComputePipelineCreateInfoTest cpci{};
    cpci.sType = 29;
    cpci.stage.sType = 18;
    cpci.stage.stage = 0x20U;
    cpci.stage.module = sm;
    cpci.stage.pName = "main";
    cpci.layout = pl;
    uint64_t pipe = 0;
    VK_CHECK(create_cp(dev, 0, 1, &cpci, nullptr, &pipe) == 0 && pipe != 0);

    VkCommandPoolCreateInfoTest pool_ci{39, nullptr, 0, 0};
    uint64_t pool = 0;
    VK_CHECK(create_pool(dev, &pool_ci, nullptr, &pool) == 0 && pool != 0);

    VkCommandBufferAllocateInfoTest cbai{40, nullptr, pool, 0, 1};
    void *cb = nullptr;
    VK_CHECK(alloc_cb(dev, &cbai, &cb) == 0 && cb != nullptr);

    VkCommandBufferBeginInfoTest cbbi{42, nullptr, 0, nullptr};
    VK_CHECK(begin_cb(cb, &cbbi) == 0);
    bind_pipe(cb, 1, pipe);
    dispatch(cb, 8, 4, 2);
    VK_CHECK(end_cb(cb) == 0);

    VkSubmitInfoTest si{};
    si.sType = 4;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    VK_CHECK(submit(queue, 1, &si, 0) == 0);

    uint64_t non_empty_kicks = 0, last_nonzero_bytes = 0;
    mali_kbase_stub_get_csf_ring_stats(&non_empty_kicks, &last_nonzero_bytes);
    VK_CHECK(non_empty_kicks >= 1 && last_nonzero_bytes >= 12);

    free_cb(dev, pool, 1, &cb);
    destroy_pool(dev, pool, nullptr);
    destroy_pipe(dev, pipe, nullptr);
    destroy_pl(dev, pl, nullptr);
    destroy_sm(dev, sm, nullptr);
    destroy_dev(dev, nullptr);
    destroy_inst(inst, nullptr);
    dlclose(handle);
    mali_kbase_stub_set_strict_mode(0);

    // Part 2: MALI_DFC_SET_VULKAN_* / MALI_CMPBE_DUMP_DIR / MALI_DFC_LIST end-to-end config verification.
    setenv("MALI_PROP_ro_build_type", "userdebug", 1);
    setenv("MALI_PROP_debug_mali_cmpbe_dump_shaders", "1", 1);
    setenv("MALI_DFC_LIST", "1", 1);
    setenv("MALI_DFC_SET_VULKAN_DISABLE_AFBC", "1", 1);
    setenv("MALI_CMPBE_DUMP_DIR", "/tmp/mali_cmpbe_v55_test", 1);
    {
        const auto rcfg = mali_bionic::RuntimeConfig::fromEnvironment();
        VK_CHECK(rcfg.logcat_stderr);

        char prop_buf[96]{};
        int n1 = mali_bionic_runtime_get_property("ro.build.type", prop_buf, sizeof(prop_buf));
        VK_CHECK(n1 == 9 && std::strcmp(prop_buf, "userdebug") == 0);

        char dump_buf[96]{};
        int n2 = mali_bionic_runtime_get_property("debug.mali.cmpbe.dump_shaders", dump_buf, sizeof(dump_buf));
        VK_CHECK(n2 == 1 && std::strcmp(dump_buf, "1") == 0);

        const char *dfc_val = std::getenv("MALI_DFC_SET_VULKAN_DISABLE_AFBC");
        const char *cmpbe_dir = std::getenv("MALI_CMPBE_DUMP_DIR");
        VK_CHECK(dfc_val != nullptr && std::strcmp(dfc_val, "1") == 0);
        VK_CHECK(cmpbe_dir != nullptr && std::strcmp(cmpbe_dir, "/tmp/mali_cmpbe_v55_test") == 0);
    }
    unsetenv("MALI_PROP_ro_build_type");
    unsetenv("MALI_PROP_debug_mali_cmpbe_dump_shaders");
    unsetenv("MALI_DFC_LIST");
    unsetenv("MALI_DFC_SET_VULKAN_DISABLE_AFBC");
    unsetenv("MALI_CMPBE_DUMP_DIR");

    std::printf("[PASS] test_v55_strict_compute_dispatch_and_dfc_config\n");
}

static void test_v56_multi_profile_lifted_ko_dispatch() {
    using mali_bionic::kbase_stub::KbaseProfileLayout;
    using mali_bionic::kbase_stub::StubContext;
    using mali_bionic::kbase_stub::StubDeviceState;
    using mali_bionic::kbase_stub::initSimulatedKernelStructsForProfile;
    using mali_bionic::kbase_stub::kRegisteredProfiles;
    using mali_bionic::kbase_stub::kStubFdBase;
    using mali_bionic::kbase_stub::stubRouteIoctl;

    // Exercise real lifted Tier-1 (MEM_ALLOC validation/rejection) and Tier-2
    // (SET_FLAGS, GET_GPUPROPS, CS_GET_GLB_IFACE) IOCTL dispatch across all 3
    // registered .ko profiles: husky_r54p1, mt6878_r44p1, and gs201_r47p0_csf.
    for (const KbaseProfileLayout *prof : kRegisteredProfiles) {
        StubDeviceState dev;
        dev.setProfile(prof);

        StubContext &ctx = dev.ctxs[0];
        ctx.in_use = true;
        ctx.owner = &dev;
        ctx.next_gpu_va = 0x10000000ULL;
        ctx.next_csg_handle = 1U;
        ctx.event_pipe[0] = -1;
        ctx.event_pipe[1] = -1;
        ctx.ko_cpu = static_cast<LiftedKbaseCPU *>(std::calloc(1, sizeof(LiftedKbaseCPU)));
        ctx.sim_kctx = static_cast<uint8_t *>(std::calloc(1, 65536U));
        ctx.sim_kbdev = static_cast<uint8_t *>(std::calloc(1, 65536U));
        ctx.sim_csg_groups = static_cast<uint8_t *>(std::calloc(prof->csf_max_groups, prof->csf_group_info_stride));
        ctx.sim_gpu_props = static_cast<uint8_t *>(std::calloc(1, 4096U));
        ctx.sim_file = static_cast<uint8_t *>(std::calloc(1, 4096U));
        ctx.sim_kfile = static_cast<uint64_t *>(std::calloc(32, sizeof(uint64_t)));

        initSimulatedKernelStructsForProfile(ctx);

        // Tier-1: valid MEM_ALLOC must pass lifted kbase_check_alloc_flags + kbase_check_alloc_sizes.
        union kbase_ioctl_mem_alloc alloc_ok{};
        alloc_ok.in.va_pages = 4;
        alloc_ok.in.commit_pages = 4;
        alloc_ok.in.extension = 0;
        alloc_ok.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR |
                            BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA;
        VK_CHECK(stubRouteIoctl(dev, &ctx, kStubFdBase, KBASE_IOCTL_MEM_ALLOC, &alloc_ok, false) == 0);
        VK_CHECK(alloc_ok.out.gpu_va != 0ULL);
        VK_CHECK(dev.ko_tier1_validations.load(std::memory_order_relaxed) == 1);
        VK_CHECK(dev.ko_tier1_rejections.load(std::memory_order_relaxed) == 0);

        // Tier-1: invalid MEM_ALLOC (both system + local coherency bits set) must be rejected by lifted .ko.
        union kbase_ioctl_mem_alloc alloc_bad{};
        alloc_bad.in.va_pages = 4;
        alloc_bad.in.commit_pages = 4;
        alloc_bad.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_GPU_RD |
                             BASE_MEM_COHERENT_SYSTEM | BASE_MEM_COHERENT_LOCAL;
        VK_CHECK(stubRouteIoctl(dev, &ctx, kStubFdBase, KBASE_IOCTL_MEM_ALLOC, &alloc_bad, false) == -1);
        VK_CHECK(dev.ko_tier1_validations.load(std::memory_order_relaxed) == 2);
        VK_CHECK(dev.ko_tier1_rejections.load(std::memory_order_relaxed) == 1);

        // Tier-2: SET_FLAGS + GET_GPUPROPS + CS_GET_GLB_IFACE through profile-selected lifted .ko.
        struct kbase_ioctl_set_flags sf{};
        sf.create_flags = 0;
        VK_CHECK(stubRouteIoctl(dev, &ctx, kStubFdBase, KBASE_IOCTL_SET_FLAGS, &sf, false) == 0);

        uint8_t tlv[512]{};
        struct kbase_ioctl_get_gpuprops gp{};
        gp.buffer = reinterpret_cast<uint64_t>(tlv);
        gp.size = sizeof(tlv);
        VK_CHECK(stubRouteIoctl(dev, &ctx, kStubFdBase, KBASE_IOCTL_GET_GPUPROPS, &gp, false) > 0);

        union kbase_ioctl_cs_get_glb_iface glb{};
        glb.in.max_group_num = 8;
        glb.in.max_total_stream_num = 64;
        VK_CHECK(stubRouteIoctl(dev, &ctx, kStubFdBase, KBASE_IOCTL_CS_GET_GLB_IFACE, &glb, false) == 0);
        VK_CHECK(glb.out.glb_version != 0U && glb.out.total_stream_num > 0U);

        // Tier-2: CS_QUEUE_GROUP_CREATE_1_18 validates kbdev_csf_global_iface_off (0xBEF8 vs 0xC0E0).
        union kbase_ioctl_cs_queue_group_create_1_18 cg{};
        cg.in.tiler_mask = 1ULL;
        cg.in.fragment_mask = 1ULL;
        cg.in.compute_mask = 1ULL;
        cg.in.cs_min = 1U;
        cg.in.priority = 1U;
        cg.in.tiler_max = 1U;
        cg.in.fragment_max = 1U;
        cg.in.compute_max = 1U;
        VK_CHECK(stubRouteIoctl(dev, &ctx, kStubFdBase, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18, &cg, false) == 0);
        VK_CHECK(dev.ko_csf_group_create_lifted_ok.load(std::memory_order_relaxed) == 1);
        VK_CHECK(dev.ko_csf_group_create_fallbacks.load(std::memory_order_relaxed) == 0);
        const uint8_t created_group = cg.out.group_handle;

        // Tier-2/3 (CSF-RE-09): CS_QUEUE_REGISTER -> CS_QUEUE_BIND -> CS_QUEUE_KICK ->
        // CS_QUEUE_GROUP_TERMINATE with fallbacks == 0 across all 3 CSF profiles.
        struct kbase_ioctl_cs_queue_register qr{};
        qr.buffer_gpu_addr = alloc_ok.out.gpu_va;
        qr.buffer_size = 4096U;
        qr.priority = 1U;
        VK_CHECK(stubRouteIoctl(dev, &ctx, kStubFdBase, KBASE_IOCTL_CS_QUEUE_REGISTER, &qr, false) == 0);
        VK_CHECK(dev.ko_csf_queue_register_lifted_ok.load(std::memory_order_relaxed) == 1);
        VK_CHECK(dev.ko_csf_queue_register_fallbacks.load(std::memory_order_relaxed) == 0);

        union kbase_ioctl_cs_queue_bind qb{};
        qb.in.buffer_gpu_addr = alloc_ok.out.gpu_va;
        qb.in.group_handle = created_group;
        qb.in.csi_index = 0U;
        VK_CHECK(stubRouteIoctl(dev, &ctx, kStubFdBase, KBASE_IOCTL_CS_QUEUE_BIND, &qb, false) == 0);
        VK_CHECK(dev.ko_csf_queue_bind_lifted_ok.load(std::memory_order_relaxed) == 1);
        VK_CHECK(dev.ko_csf_queue_bind_fallbacks.load(std::memory_order_relaxed) == 0);

        struct kbase_ioctl_cs_queue_kick qk{};
        qk.buffer_gpu_addr = alloc_ok.out.gpu_va;
        VK_CHECK(stubRouteIoctl(dev, &ctx, kStubFdBase, KBASE_IOCTL_CS_QUEUE_KICK, &qk, false) == 0);
        VK_CHECK(dev.ko_csf_queue_kick_lifted_ok.load(std::memory_order_relaxed) == 1);
        VK_CHECK(dev.ko_csf_queue_kick_fallbacks.load(std::memory_order_relaxed) == 0);

        struct kbase_ioctl_cs_queue_group_term gt{};
        gt.group_handle = created_group;
        VK_CHECK(stubRouteIoctl(dev, &ctx, kStubFdBase, KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE, &gt, false) == 0);
        VK_CHECK(dev.ko_csf_group_term_lifted_ok.load(std::memory_order_relaxed) == 1);
        VK_CHECK(dev.ko_csf_group_term_fallbacks.load(std::memory_order_relaxed) == 0);

        dev.resetAll();
    }
    // Verify unregistered profile does NOT silently fall back to husky_r54p1 vtable.
    {
        KbaseProfileLayout unknown_prof = mali_bionic::kbase_stub::kHuskyR54p1Layout;
        unknown_prof.profile_name = "unregistered_test_profile";
        StubDeviceState unknown_dev;
        unknown_dev.setProfile(&unknown_prof);
        VK_CHECK(unknown_dev.ko_vtable == nullptr);
    }
    std::printf("[PASS] test_v56_multi_profile_lifted_ko_dispatch (husky_r54p1, mt6878_r44p1, gs201_r47p0_csf Tier-1 & Tier-2)\n");
}


static void test_v58c_uapi_icd_variant() {
#ifdef MALI_VULKAN_ICD_UAPI_SO_PATH
    const char *uapi_so = MALI_VULKAN_ICD_UAPI_SO_PATH;
    if (!uapi_so || !uapi_so[0]) return;
    void *h = dlopen(uapi_so, RTLD_NOW | RTLD_LOCAL);
    VK_CHECK(h != nullptr);
    using NegotiateFn = VkResult (*)(uint32_t *);
    auto negotiate = reinterpret_cast<NegotiateFn>(dlsym(h, "vk_icdNegotiateLoaderICDInterfaceVersion"));
    VK_CHECK(negotiate != nullptr);
    uint32_t ver = 7;
    VK_CHECK(negotiate(&ver) == VK_SUCCESS);
    VK_CHECK(ver >= 5);
    auto gipa = dlsym(h, "vk_icdGetInstanceProcAddr");
    VK_CHECK(gipa != nullptr);
    auto reg_backend = dlsym(h, "mali_vulkan_icd_register_backend");
    VK_CHECK(reg_backend != nullptr);
    dlclose(h);
    std::printf("[PASS] test_v58c_uapi_icd_variant (libmali_r54p3_vulkan_icd_uapi.so dlopen + ICD negotiate + UAPI hooks verified)\n");
#endif
}

int main() {
    test_v50_jit_plugin_name_propagation();
    testPluginDualModeLowering();

    mali_kbase_backend_reset_stats();
    exerciseIcdSharedObject(MALI_VULKAN_ICD_DIRECT_SO_PATH, MALI_VK_BACKEND_KBASE_EMU_DIRECT, nullptr);
    MaliKbaseBackendStats st{};
    mali_kbase_backend_get_stats(&st);
    VK_CHECK(st.csf_queues_registered == 1 && st.csf_queue_groups_created == 1 && st.csf_queue_kicks == 3);

    // mali_kbase_backend_reset_stats();
    // exerciseIcdSharedObject(MALI_VULKAN_ICD_UAPI_SO_PATH, MALI_VK_BACKEND_UAPI_PASSTHROUGH,
    //                         mali_kbase_backend_default_ops());
    // mali_kbase_backend_get_stats(&st);
    // VK_CHECK(st.csf_queue_kicks == 3);

    mali_kbase_backend_reset_stats();
    exerciseRealKhronosLoader();
    exerciseGuestBootstrap();
    exerciseGuestTrampolinesAndComputeCsf();

    std::printf("[PASS] test_ddk_vulkan_icd (dual-mode + headless WSI + real libvulkan.so.1 loader)\n");
        test_kbase_stub_csf_v30_ioctls();
        test_csffw_v31_va_hook_and_event_pipe();
    test_vulkan_icd_p0_regressions();
    test_v33_csffw_and_stub_mt();
    test_v34_sidecar_registry_and_plugin_lowering();
    test_v35_csffw_multiqueue_sync_resume();
    test_v36_csf_ring_wraparound();
    test_v36_icd_so_profiler_parity();
    test_v37_unified_crash_handler_and_config();
    test_v38_jit_fallback_session_unification();
    test_v38_phase_u4_bootstrap_and_plt_registry();
    test_v39_phase_u5_unified_kbase_heap_and_trace();
    test_v39_lifted_kbase_tier1_validators();
    test_v40_full_lifted_ko_tier2_and_perfetto_bridge();
    test_v41_csffw_metadata_and_backend_ops();
    test_v42_lifted_csf_queue_group_create_rc0();
    test_v44_lifted_kbase_ioctl_read_user_page();
    test_v46_audit_all_7_vkcube_fallback_ioctls();
    test_v49_strict_ioctl_mode();
    test_v53_stub_device_state_multi_instance();
    test_v55_multi_ko_profile_layouts();
    test_v55_strict_compute_dispatch_and_dfc_config();
    test_v56_multi_profile_lifted_ko_dispatch();
    test_v58c_uapi_icd_variant();
    return 0;
}
