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

#ifdef __cplusplus
}
#endif
