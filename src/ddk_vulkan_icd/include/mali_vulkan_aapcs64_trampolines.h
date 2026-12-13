#pragma once

#include <stddef.h>
#include <stdint.h>

#include "mali_bionic_runtime_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Maximum number of distinct Vulkan guest entrypoints supported by the static trampoline table. */
#define MALI_VULKAN_MAX_GUEST_TRAMPOLINES 512U

/** Signature of an AOT-lifted AArch64 Vulkan guest entrypoint. */
typedef void (*MaliVulkanLiftedGuestFn)(AOTCPUState *cpu);

/**
 * Returns non-zero if `pName` belongs to the native host WSI surface
 * (`VK_EXT_headless_surface` / `VK_KHR_swapchain`), which must stay native
 * even when guest AAPCS64 trampolines are bound for core Vulkan commands.
 */
int mali_vulkan_icd_is_native_wsi_command(const char *pName);

/**
 * Registers a lifted AArch64 guest entrypoint under `vk_name` in the static
 * AAPCS64 trampoline table. Updating an existing name reuses its trampoline slot.
 * Returns 0 on success, -1 on invalid arguments or table overflow.
 */
int mali_vulkan_icd_register_guest_trampoline(const char *vk_name,
                                              MaliVulkanLiftedGuestFn fn);

/** Clears all registered guest trampolines and resets per-slot invocation counters. */
void mali_vulkan_icd_clear_guest_trampolines(void);

/** Returns the number of currently registered guest Vulkan entrypoints. */
uint32_t mali_vulkan_icd_get_guest_trampoline_count(void);

/** Returns how many times the trampoline registered for `vk_name` has been invoked. */
uint64_t mali_vulkan_icd_get_guest_trampoline_invocations(const char *vk_name);

/**
 * Resolver matching `MaliVulkanLiftedDispatchFn`: returns a C-ABI x86-64-SysV
 * trampoline function pointer that marshals up to 12 integer arguments (a0..a7 in x[0..7], a8..a11 on [sp+0..24]) into a per-thread
 * `AOTCPUState` (with 1 MiB guest stack and `TPIDR_EL0` TLS canary) and invokes
 * the registered lifted guest function.
 */
void *mali_vulkan_icd_resolve_guest_trampoline(void *handle, const char *pName);

/**
 * Binds `mali_vulkan_icd_resolve_guest_trampoline` as the ICD's active lifted
 * dispatch resolver via `mali_vulkan_icd_bind_lifted_dispatch()`.
 */
void mali_vulkan_icd_bind_default_aapcs64_trampolines(void);

/**
 * Registers host x86-64 callback pointers from a `VkAllocationCallbacks` struct
 * so lifted ARM64 guest code can invoke `pfnAllocation`/`pfnReallocation`/`pfnFree`
 * via `mali_vk_dispatch_indirect_target`.
 */
void mali_vulkan_icd_register_host_alloc_callbacks(const void *pAllocator);

/**
 * Attempts to dispatch `target_va` as a registered host x86-64 callback
 * (e.g. `VkAllocationCallbacks::pfnAllocation`) using AAPCS64 arguments in `cpu`.
 * Returns 1 if handled, 0 otherwise.
 */
int mali_vulkan_icd_try_dispatch_host_callback(AOTCPUState *cpu, uint64_t target_va);

#ifdef __cplusplus
}
#endif
