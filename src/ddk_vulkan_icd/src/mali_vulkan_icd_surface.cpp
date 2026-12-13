#include "icd_guest_lifecycle.hpp"
#include "icd_synthetic_objects.hpp"
#include "icd_wsi_bridge.hpp"
#include "aot_so_profiler.hpp"
#include "crash_diagnostics.hpp"
#include "jit_fallback_session.hpp"
#include "mali_bionic_runtime_abi.h"
#include "mali_vulkan_aapcs64_trampolines.h"
#include "plt_dispatch_registry.hpp"

#include <cstring>

namespace {

using namespace mali_vk_icd;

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
    if (icdContext().lifted_dispatch && !mali_vulkan_icd_is_native_wsi_command(pName)) {
        if (void *lifted = icdContext().lifted_dispatch(device, pName)) return lifted;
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

int32_t vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion) {
    mali_vk_icd::ensureLiftedGuestAutoBootstrapped();
    if (!pSupportedVersion) return mali_vk_icd::VK_ERROR_INITIALIZATION_FAILED_LOCAL;
    if (*pSupportedVersion > 5U) *pSupportedVersion = 5U;
    return mali_vk_icd::VK_SUCCESS_LOCAL;
}

void *vk_icdGetInstanceProcAddr(void *instance, const char *pName) {
    using namespace mali_vk_icd;
    ensureLiftedGuestAutoBootstrapped();
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) return reinterpret_cast<void *>(&vk_icdGetInstanceProcAddr);
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<void *>(&mali_vkGetDeviceProcAddr);
    if (std::strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) {
        return reinterpret_cast<void *>(&mali_vkEnumerateInstanceExtensionProperties);
    }
    if (std::strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0) {
        if (icdContext().lifted_dispatch) {
            return reinterpret_cast<void *>(&mali_vkEnumerateDeviceExtensionProperties_lifted_wrapper);
        }
        return reinterpret_cast<void *>(&mali_vkEnumerateDeviceExtensionProperties);
    }
    if (icdContext().lifted_dispatch && std::strcmp(pName, "vkCreateInstance") == 0) {
        return reinterpret_cast<void *>(&mali_vkCreateInstance_lifted_wrapper);
    }
    if (icdContext().lifted_dispatch && std::strcmp(pName, "vkCreateDevice") == 0) {
        return reinterpret_cast<void *>(&mali_vkCreateDevice_lifted_wrapper);
    }
    // Delegate core instance/device commands to lifted guest trampolines first when bound,
    // while keeping VK_EXT_headless_surface, VK_KHR_display, and VK_KHR_swapchain native below.
    if (icdContext().lifted_dispatch && !mali_vulkan_icd_is_native_wsi_command(pName)) {
        if (void *lifted = icdContext().lifted_dispatch(instance, pName)) return lifted;
    }
    if (std::strcmp(pName, "vkEnumerateInstanceVersion") == 0) return reinterpret_cast<void *>(&mali_vkEnumerateInstanceVersion);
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

// UAPI passthrough hooks for Android DMA-BUF / sync_file calls lowered by
// `bionic2llvm --plugin=ddk_vulkan_icd --backend-mode=uapi`. Marked weak so
// external LD_PRELOAD interposers or host runtimes can override them cleanly.
__attribute__((visibility("default"), weak))
uint64_t mali_kbase_uapi_hook_CreateDmabufHeapAllocator(void) {
    const MaliKbaseBackendOps *ops = mali_vk_icd::activeBackend();
    if (ops && ops->dmabuf_create_allocator) return ops->dmabuf_create_allocator();
    return 1ULL;
}

__attribute__((visibility("default"), weak))
int mali_kbase_uapi_hook_DmabufHeapAlloc2(uint64_t allocator,
                                          const char *heap,
                                          size_t len,
                                          unsigned int fd_flags,
                                          uint64_t heap_flags) {
    const MaliKbaseBackendOps *ops = mali_vk_icd::activeBackend();
    if (ops && ops->dmabuf_alloc) {
        return ops->dmabuf_alloc(allocator, heap, len, fd_flags, heap_flags);
    }
    return -1;
}

__attribute__((visibility("default"), weak))
int mali_kbase_uapi_hook_sync_wait(int fd, int timeout_ms) {
    const MaliKbaseBackendOps *ops = mali_vk_icd::activeBackend();
    if (ops && ops->sync_wait) return ops->sync_wait(fd, timeout_ms);
    return 0;
}

__attribute__((visibility("default"), weak))
int mali_kbase_uapi_hook_sync_merge(const char *name, int fd1, int fd2) {
    const MaliKbaseBackendOps *ops = mali_vk_icd::activeBackend();
    if (ops && ops->sync_merge) return ops->sync_merge(name, fd1, fd2);
    return fd1;
}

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
