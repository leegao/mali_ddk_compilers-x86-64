/* Single source of truth for lifted AArch64 guest virtual address space layout
 * and HLE sentinel magic addresses. */
#ifndef MALI_AARCH64_ABI_GUEST_MEMORY_MAP_H
#define MALI_AARCH64_ABI_GUEST_MEMORY_MAP_H

#include <stdint.h>

/* Base VA where guest libGLES_mali.so is mapped linearly. */
#define MALI_GUEST_DRIVER_BASE    0x400000000ULL
/* Base VA where guest libc++_shared.so is mapped linearly. */
#define MALI_GUEST_LIBCPP_BASE    0x500000000ULL
/* Base VA for synthetic PLT dispatch stubs (upper bound of mapped guest images). */
#define MALI_GUEST_PLT_BASE       0x600000000ULL
/* Base VA for guest thread stack reservation. */
#define MALI_GUEST_STACK_BASE     0x700000000ULL
/* Base VA for dedicated guest heap allocator arena. */
#define MALI_GUEST_HEAP_BASE      0x800000000ULL
/* 39-bit ARM64 user VA limit (TASK_SIZE_64) for lifted kernel access_ok() bounce buffers. */
#define MALI_ARM64_TASK_SIZE_39   0x7f00000000ULL

/* Synthetic HLE trampoline sentinel addresses shared across lifter, compiler, and runtime. */
#define MALI_HLE_MALLOC_MAGIC     0xF000FFF0ULL
#define MALI_HLE_TLSDESC_MAGIC    0xF000FFF4ULL
#define MALI_HLE_VK_FREE_MAGIC    0xF000FFF6ULL
#define MALI_HLE_FREE_MAGIC       0xF000FFF8ULL
#define MALI_HLE_VK_ALLOC_MAGIC   0xF000FFFCULL

#ifdef __cplusplus
namespace mali_bionic::mem {

inline constexpr uint64_t kGuestDriverBase = MALI_GUEST_DRIVER_BASE;
inline constexpr uint64_t kGuestLibcppBase = MALI_GUEST_LIBCPP_BASE;
inline constexpr uint64_t kGuestPltBase    = MALI_GUEST_PLT_BASE;
inline constexpr uint64_t kGuestStackBase  = MALI_GUEST_STACK_BASE;
inline constexpr uint64_t kGuestHeapBase   = MALI_GUEST_HEAP_BASE;
inline constexpr uint64_t kArm64TaskSize39 = MALI_ARM64_TASK_SIZE_39;

inline constexpr uint64_t kHleMallocMagic  = MALI_HLE_MALLOC_MAGIC;
inline constexpr uint64_t kHleTlsdescMagic = MALI_HLE_TLSDESC_MAGIC;
inline constexpr uint64_t kHleVkFreeMagic  = MALI_HLE_VK_FREE_MAGIC;
inline constexpr uint64_t kHleFreeMagic    = MALI_HLE_FREE_MAGIC;
inline constexpr uint64_t kHleVkAllocMagic = MALI_HLE_VK_ALLOC_MAGIC;

/* Returns true if addr falls within the read-only/relocated guest DSO range
 * [kGuestDriverBase, kGuestPltBase). */
inline constexpr bool isGuestImageAddr(uint64_t addr) noexcept {
    return addr >= kGuestDriverBase && addr < kGuestPltBase;
}

} // namespace mali_bionic::mem
#endif

#endif /* MALI_AARCH64_ABI_GUEST_MEMORY_MAP_H */
