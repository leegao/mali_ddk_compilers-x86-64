#pragma once

#include <stddef.h>
#include <stdint.h>

#include "mali_kbase_backend_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MaliVulkanGuestSurfaceInfo {
    uint32_t total_vk_entrypoints;
    uint64_t vk_create_instance_vaddr;
    uint64_t vk_create_device_vaddr;
    uint64_t vk_queue_submit_vaddr;
    int32_t backend_mode;
} MaliVulkanGuestSurfaceInfo;

typedef struct MaliVulkanWsiStats {
    uint64_t surfaces_created;
    uint64_t swapchains_created;
    uint64_t images_acquired;
    uint64_t presents_completed;
} MaliVulkanWsiStats;

/** Optional lifted-guest proc-addr hook bound when full 456-entrypoint AOT is linked. */
typedef void *(*MaliVulkanLiftedDispatchFn)(void *instance, const char *pName);

/**
 * Registers a custom `MaliKbaseBackendOps` implementation with the ICD.
 * Passing NULL restores the build's default backend.
 */
int mali_vulkan_icd_register_backend(const MaliKbaseBackendOps *ops);

/** Binds an optional lifted AArch64 trampoline resolver for guest `vk*` entrypoints. */
void mali_vulkan_icd_bind_lifted_dispatch(MaliVulkanLiftedDispatchFn fn);

/** Returns the compile-time backend mode (`MALI_VK_BACKEND_UAPI_PASSTHROUGH` or `MALI_VK_BACKEND_KBASE_EMU_DIRECT`). */
int mali_vulkan_icd_get_backend_mode(void);

/**
 * Inspects an AArch64 `libGLES_mali.so` using `bionic2llvm`'s shared
 * `ELF64LoaderAndCallGraphPass` to discover all `vk*` dispatch entrypoints.
 */
int mali_vulkan_icd_discover_guest_surface(const char *ddk_so_path,
                                           MaliVulkanGuestSurfaceInfo *out_info);

/** Exercises a CSF queue lifecycle (`CS_QUEUE_REGISTER`, `CS_QUEUE_GROUP_CREATE`, `CS_QUEUE_KICK`). */
int mali_vulkan_icd_exercise_csf_queue(void *vk_device);

/** Returns headless WSI telemetry counters. */
void mali_vulkan_icd_get_wsi_stats(MaliVulkanWsiStats *out_stats);
void mali_vulkan_icd_reset_wsi_stats(void);

/** Khronos Vulkan ICD Loader interface v5 entrypoints. */
int32_t vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion);
void *vk_icdGetInstanceProcAddr(void *instance, const char *pName);
void *vk_icdGetPhysicalDeviceProcAddr(void *instance, const char *pName);

#ifdef __cplusplus
}
#endif
