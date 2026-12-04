#pragma once
#include "runtime_config.hpp"
#include "guest_memory_map.h"
#include "mali_ddk_r54p3_bss_seed.hpp"
#include "crash_diagnostics.hpp"
#include "guest_image_bootstrap.hpp"

// Guest thread context, stack guard, and global AOT runtime declarations.

struct MaliThreadGuestContext {
    AOTCPUState cpu{};
    uint8_t*    stack_mem = nullptr;
    size_t      stack_size = 8 * 1024 * 1024;
    uint8_t*    tls_mem = nullptr;
    uint64_t    sp_cursor = 0;

    ~MaliThreadGuestContext();
    void ensureAllocated(uint64_t tpidr_fallback);
};

MaliThreadGuestContext& maliGetThreadGuestContext();

struct GuestStackFrameGuard {
    MaliThreadGuestContext& ctx;
    uint64_t saved_sp;
    uint64_t saved_x29;
    uint64_t saved_cursor;
    explicit GuestStackFrameGuard(MaliThreadGuestContext& c, size_t reserve = 0x4000)
        : ctx(c), saved_sp(c.cpu.sp), saved_x29(c.cpu.x[29]), saved_cursor(c.sp_cursor) {
        if (c.sp_cursor == 0 && c.stack_mem) {
            c.sp_cursor = reinterpret_cast<uint64_t>(c.stack_mem + c.stack_size - 0x10000);
        }
        uint64_t frame_top = (c.sp_cursor > reserve) ? (c.sp_cursor - reserve) : c.sp_cursor;
        frame_top &= ~0xFULL;
        c.sp_cursor = frame_top;
        c.cpu.sp    = frame_top;
        c.cpu.x[29] = frame_top;
    }
    ~GuestStackFrameGuard() {
        ctx.sp_cursor = saved_cursor;
        ctx.cpu.sp    = saved_sp;
        ctx.cpu.x[29] = saved_x29;
    }
};

struct MaliAotGlobalRuntime {
    std::mutex           mtx;
    bool                 initialized = false;
    MaliIcdImageMapper   mapper;
    MaliIcdImageMapper   libcpp_mapper;
    AOTCPUState          cpu{};
    uint8_t*             stack_mem = nullptr;
    size_t               stack_size = 8 * 1024 * 1024;
    uint8_t*             tls_mem = nullptr;
    GuestHeapAllocator   guest_heap;
    uint64_t             hwvulkan_device_va = 0;
    uint32_t             aot_queried_api_version = (1U << 22) | (3U << 12) | 250U;
    uint8_t              template_mbs2[256]{};
    uint32_t             template_mbs2_len = 0;
    uint32_t             shader_modules_created = 0;
    uint32_t             mbs2_deserializations_run = 0;
    uint32_t             lifted_vk_calls_executed = 0;

    uint64_t lookupDispatchEntryRva(const char* name) const;
    void resetGuestStackLocked();

    uint64_t invokeLiftedVkByRva(uint64_t rva,
                                 uint64_t x0 = 0, uint64_t x1 = 0,
                                 uint64_t x2 = 0, uint64_t x3 = 0,
                                 uint64_t x4 = 0, uint64_t x5 = 0,
                                 uint64_t x6 = 0, uint64_t x7 = 0);

    uint64_t invokeLiftedVkDirect(const char* name,
                                  uint64_t x0 = 0, uint64_t x1 = 0,
                                  uint64_t x2 = 0, uint64_t x3 = 0,
                                  uint64_t x4 = 0, uint64_t x5 = 0,
                                  uint64_t x6 = 0, uint64_t x7 = 0);

    uint64_t invokeLiftedVkByName(const char* name,
                                  uint64_t x0 = 0, uint64_t x1 = 0,
                                  uint64_t x2 = 0, uint64_t x3 = 0,
                                  uint64_t x4 = 0, uint64_t x5 = 0,
                                  uint64_t x6 = 0, uint64_t x7 = 0);

    bool ensureInitialized();
};

extern MaliAotGlobalRuntime g_aot_rt;

static inline uint64_t guest_heap_alloc(size_t size, size_t align = 16) {
    return g_aot_rt.guest_heap.alloc(size, align);
}
static inline uint64_t guest_heap_calloc(size_t nmemb, size_t size) {
    return g_aot_rt.guest_heap.calloc(nmemb, size);
}
static inline void guest_heap_free(uint64_t ptr) {
    g_aot_rt.guest_heap.free(ptr);
}
static inline uint64_t guest_heap_realloc(uint64_t ptr, size_t size) {
    return g_aot_rt.guest_heap.realloc(ptr, size);
}
static inline bool guest_heap_owns(uint64_t ptr) {
    return g_aot_rt.guest_heap.owns(ptr);
}

extern "C" {
int __mali_bionic_pthread_create(uint64_t thread_out_va, uint64_t attr_va, uint64_t start_routine_va, uint64_t arg);
int __mali_bionic_pthread_join(uint64_t thread_val, uint64_t retval_out_va);
int __mali_bionic_pthread_detach(uint64_t thread_val);
}

static_assert(offsetof(VkPhysicalDeviceProperties, limits) == 296,
              "VkPhysicalDeviceProperties::limits must be at byte offset 296 (matching Vulkan C ABI)");
static_assert(sizeof(VkPhysicalDeviceProperties) == 824,
              "VkPhysicalDeviceProperties must be 824 bytes (matching Vulkan C ABI)");

constexpr uint64_t MALI_SIDECAR_MAGIC        = 0x4D414C4953444352ULL;
constexpr uint64_t MALI_SIDECAR_TAG_INSTANCE = 0x494E5354414E4345ULL;
constexpr uint64_t MALI_SIDECAR_TAG_PHYSDEV  = 0x5048595344455621ULL;
constexpr uint64_t MALI_SIDECAR_TAG_DEVICE   = 0x4445564943452121ULL;
constexpr uint64_t MALI_SIDECAR_TAG_QUEUE    = 0x5155455545212121ULL;
constexpr uint64_t MALI_SIDECAR_TAG_CMDBUF   = 0x434D444255462121ULL;
