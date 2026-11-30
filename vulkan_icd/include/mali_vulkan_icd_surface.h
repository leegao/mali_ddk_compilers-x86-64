/*
 * SPDX-License-Identifier: MIT
 *
 * Decoupled Full-Vulkan ICD Surface Prototype (`vulkan_icd/`).
 *
 * Cleanly separated from the compiler-only oracle (`oracle_runtime/`) while
 * sharing `bionic2llvm`'s ELF64 loader / AArch64 IR lifter and orchestrating
 * `/dev/mali0` + Android FFI through the standalone `libmali_kbase_emu` subproject.
 */
#ifndef MALI_VULKAN_ICD_SURFACE_H
#define MALI_VULKAN_ICD_SURFACE_H

#include <stddef.h>
#include <stdint.h>
#include <vulkan/vk_icd.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Loads `libGLES_mali.so` (or uses `MALI_DDK_LIB` / default `ddk/libGLES_mali.so`)
/// via `bionic2llvm`'s `ELF64LoaderAndCallGraphPass` to discover the complete
/// `.data.rel.ro` Vulkan 1.3 dispatch table without `--cmpbe-only`.
/// Returns the number of discovered `vk*` entrypoints (0 on failure).
size_t mali_vulkan_icd_discover_guest_surface(const char *so_path);

/// Returns the number of discovered `vk*` entrypoints in the loaded guest DDK.
size_t mali_vulkan_icd_get_discovered_entrypoint_count(void);

/// Looks up the guest RVA in `libGLES_mali.so` for a Vulkan entrypoint name
/// (e.g. `"vkCreateInstance"`, `"vkQueueSubmit"`), or 0 if not present.
uint64_t mali_vulkan_icd_lookup_guest_rva(const char *vk_name);

/// Khronos Vulkan ICD Loader interface v5 exports.
VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *pName);

#ifdef __cplusplus
}
#endif

#endif /* MALI_VULKAN_ICD_SURFACE_H */
