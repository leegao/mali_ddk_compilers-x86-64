#pragma once

#include <stddef.h>
#include <stdint.h>

#include "mali_vulkan_aapcs64_trampolines.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Summary returned by `mali_vulkan_icd_init_lifted_guest()` describing the
 * mapped guest ELF images (`libGLES_mali.so` and `libc++_shared.so`), applied
 * relocations, PLT bindings, static BSS seeding, `.init_array` execution, and
 * bound Vulkan guest entrypoints.
 */
typedef struct MaliVulkanGuestBootstrapResult {
    int32_t ok;
    uint64_t image_base;
    uint64_t image_size;
    uint32_t relative_relocs_applied;
    uint32_t glob_dat_relocs_applied;
    uint32_t plt_slots_bound;
    uint32_t plt_slots_total;
    uint32_t init_array_total;
    uint32_t init_array_succeeded;
    uint32_t init_array_skipped;
    uint32_t vk_entrypoints_discovered;
    uint32_t vk_trampolines_bound;
    uint32_t has_lifted_aot;
    uint32_t libcpp_mapped;
    uint64_t libcpp_image_base;
    uint32_t libcpp_exports_bound;
    uint32_t bss_seeded;
} MaliVulkanGuestBootstrapResult;

/**
 * Bootstraps the AOT-lifted AArch64 `libGLES_mali.so` (and sibling
 * `libc++_shared.so`) guest images inside the Vulkan ICD:
 *   - maps `libc++_shared.so` PT_LOAD segments at `0x500000000` (if present)
 *     and registers lifted `St6__ndk1` / `St3__1` exports;
 *   - maps `libGLES_mali.so` PT_LOAD segments at `0x400000000` with
 *     `R_AARCH64_RELATIVE` (RELR/APS2/RELA) and `R_AARCH64_GLOB_DAT`
 *     relocations applied (resolving host globals, internal symbols, and
 *     `libc++_shared.so` data/function exports);
 *   - seeds the Mali static BSS device/ddebug discovery pointers
 *     (`ddebug_cfg`, `gpu_tbl_va`, `gpu_entry_va`, `dev_list_va`);
 *   - binds `g_aot_plt_table[]` (and `g_libcpp_plt_table[]`) to
 *     `BionicStubRegistry`, lifted `libc++_shared.so`, core POSIX/libc shims,
 *     and active `MaliKbaseBackendOps` (`/dev/mali*`);
 *   - runs lifted `.init_array` constructors under a SIGSEGV-guarded Bionic
 *     guest stack and `TPIDR_EL0` TLS block;
 *   - resolves lifted `aot_sub_<rva>` symbols for discovered `vk*` entrypoints
 *     and registers them via `mali_vulkan_icd_register_guest_trampoline()`.
 *
 * Returns 0 on success, -1 on failure. Safe to call repeatedly (idempotent).
 */
int mali_vulkan_icd_init_lifted_guest(const char *ddk_so_path,
                                      MaliVulkanGuestBootstrapResult *out_res);

/** Returns 1 if `mali_vulkan_icd_init_lifted_guest()` has completed successfully. */
int mali_vulkan_icd_is_lifted_guest_ready(void);

/**
 * Returns the lifted `MaliVulkanLiftedGuestFn` (`aot_sub_<rva>`) bound for
 * `vk_name` during guest bootstrap, or NULL if not present in the linked AOT object.
 */
MaliVulkanLiftedGuestFn mali_vulkan_icd_get_guest_entrypoint_fn(const char *vk_name);

/** Returns cumulative count of unhandled PLT calls observed during guest execution. */
uint64_t mali_vulkan_icd_get_unhandled_plt_hits(void);

/** Returns cumulative count of unlifted guest VA calls observed via mali_jit_dispatch. */
uint64_t mali_vulkan_icd_get_unlifted_guest_hits(void);

/** Returns the Mali DDK release string detected from the loaded libGLES_mali.so (e.g. "r54p3-00eac0"), or "" if unknown. */
const char *mali_vulkan_icd_get_detected_ddk_release(void);

/**
 * Invokes a lifted guest function directly using the per-thread Bionic guest
 * stack and `TPIDR_EL0` TLS block, returning `cpu.x[0]`.
 */
int64_t mali_vulkan_icd_invoke_guest_fn(MaliVulkanLiftedGuestFn fn,
                                        uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                        uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7);

#ifdef __cplusplus
}
#endif
