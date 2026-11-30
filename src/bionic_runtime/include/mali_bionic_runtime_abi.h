#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Shared Bionic libc / TLS / Android property runtime interface consumed by
 * both `ddk_compiler` (compiler-only slice) and `ddk_vulkan_icd` (full Vulkan
 * driver slice). Keeps libc/Bionic shims out of `bionic2llvm` core and out of
 * external `libmali_kbase_emu`.
 */
typedef struct MaliBionicRuntimeStats {
    uint64_t property_queries;
    uint64_t tls_slots_allocated;
    uint64_t dl_lookups;
} MaliBionicRuntimeStats;

/**
 * Registers or overrides an Android system property (e.g. `debug.mali.*` or
 * `ro.hardware.vulkan`) returned to guest code calling `__system_property_get`.
 */
int mali_bionic_runtime_set_property(const char *key, const char *value);

/**
 * Queries an Android system property into `out_buf` (null-terminated).
 * Returns the string length written, or 0 if not set.
 */
int mali_bionic_runtime_get_property(const char *key, char *out_buf, size_t out_cap);

/** Returns cumulative runtime telemetry for diagnostics and tests. */
void mali_bionic_runtime_get_stats(MaliBionicRuntimeStats *out_stats);

/** Resets runtime telemetry counters. */
void mali_bionic_runtime_reset_stats(void);

#ifdef __cplusplus
}
#endif
