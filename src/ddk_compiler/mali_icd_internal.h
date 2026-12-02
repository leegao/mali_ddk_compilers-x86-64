// ============================================================================
// src/aot/src/mali_icd_internal.h
// Shared internal structures, global resource maps (g_icd_mutex, g_buffers,
// g_images), and AOT runtime state for the modular Mali AOT Vulkan ICD.
// ============================================================================
#pragma once

// ============================================================================
// mali_vulkan_icd.cpp
// Full x86-64 Khronos Vulkan ICD (libr54p3_vulkan_icd.so) that:
//   1. Loads the AOT-translated 64-bit ARM64 Mali driver (e.g. r54p3, r49p1, r26p0)
//   2. Executes AOT-translated Vulkan ICD & CMPBE functions (vk_hal_open,
//      vkGetInstanceProcAddr, vkEnumerateInstance*, vkCreateShaderModule,
//      vkDestroyShaderModule, cmpbe_v2_deserialize_MBS2_to_C)
//   3. Executes AOT-translated /dev/mali0 (kbase CSF & JM) UAPI functions
//      (kbase_version_check_*, kbase_set_flags, kbase_mem_alloc,
//       kbase_cs_queue_group_create, kbase_cs_queue_register,
//       kbase_cs_queue_bind, kbase_cs_queue_kick, kbase_job_submit)
//   4. Emulates the Mali hardware layer (/dev/mali0 + /dev/dma_heap + CSF/JM +
//      Valhall/Bifrost OBJC -> SPIR-V 1.3) via mali0_emu on either Mesa
//      llvmpipe or the host Vulkan driver.
// ============================================================================
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <csetjmp>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>
#include <sys/mman.h>
#include <dlfcn.h>

#include <cstdarg>
#include <unistd.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "mali_csf_uapi_types.h"
#include "valhall_spirv_lifter.h"
#include "../mali_kbase_abi/mali_kbase_emu.h"
#include "mali_aapcs64_auto_thunks.hpp"
#include "aot_so_profiler.hpp"
#include "ddk_profile.h"
#include "driver_image_locator.hpp"
#include "embedded_guest_image.h"
#include "guest_heap_allocator.hpp"
#include "../mali_kbase_abi/lifted_kbase_ko.h"
#include "generated/mali_bionic_stubs_autogen.h"
#include "generated/mali_vk_dispatch_table_autogen.h"

bool mali_icd_log_enabled();
void mali_icd_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void mali_aot_icd_onload();
// ============================================================================
// Section 1: AOT ARM64 Runtime State & Imported Symbols from mali_mbs2_aot.o
// ============================================================================
static constexpr uint64_t IMAGE_BASE = 0x400000000ULL;
static constexpr uint64_t HLE_MALLOC_MAGIC   = 0xF000FFF0ULL;
static constexpr uint64_t HLE_TLSDESC_MAGIC  = 0xF000FFF4ULL;
static constexpr uint64_t HLE_VK_FREE_MAGIC  = 0xF000FFF6ULL;
static constexpr uint64_t HLE_FREE_MAGIC     = 0xF000FFF8ULL;
static constexpr uint64_t HLE_VK_ALLOC_MAGIC = 0xF000FFFCULL;
static constexpr uint64_t BIONIC_STACK_GUARD_CANARY = 0xDEADBEEFCAFEBABEULL;
static constexpr uintptr_t ICD_LOADER_MAGIC = 0x01CDC0DEULL;

#include "../mali_kbase_abi/aot_cpu_state.h"

extern "C" {
    __attribute__((weak)) uint64_t aot_get_ctx_malloc_offset() { return 0x78; }
    __attribute__((weak)) uint64_t aot_get_vk_hmi_addr() { return IMAGE_BASE + 0x03070018ULL; }
    __attribute__((weak)) uint64_t aot_get_kbase_page_shift_addr() { return IMAGE_BASE + 0x0313b940ULL; }
    __attribute__((weak)) uint64_t aot_get_vk_dispatch_table_rva() { return 0x02f9bfb0ULL; }
    __attribute__((weak)) uint64_t aot_get_vk_dispatch_table_count() { return 456ULL; }
    __attribute__((weak)) uint64_t aot_get_vk_dispatch_table_stride() { return 56ULL; }
    __attribute__((weak)) uint64_t aot_get_lifted_vk_entrypoint_count() { return 456ULL; }
    __attribute__((weak)) uint64_t aot_get_init_array_count() { return 0ULL; }
    __attribute__((weak)) void aot_run_dt_init_array_entry(AOTCPUState* /*cpu*/, uint64_t /*idx*/) {}
    __attribute__((weak)) void aot_run_dt_init_array(AOTCPUState* /*cpu*/) {}
    __attribute__((weak)) void aot_cmpbe_v2_deserialize_MBS2_to_C(AOTCPUState* /*cpu*/) {}
    __attribute__((weak)) void aot_cmpbe_v2_init_options(AOTCPUState* /*cpu*/) {}
    __attribute__((weak)) void aot_cmpbe_v2_set_option_value(AOTCPUState* /*cpu*/) {}
    __attribute__((weak)) void aot_cmpbe_v2_free_compilation_result(AOTCPUState* /*cpu*/) {}
    __attribute__((weak)) void aot_cmpbe_v2_compile_multiple_shaders(AOTCPUState* /*cpu*/) {}
    __attribute__((weak)) void aot_cmpbe_v2_compile_single_shader(AOTCPUState* /*cpu*/) {}
    __attribute__((weak)) void aot_cmpbe_blend_shadergen_generate_shader(AOTCPUState* /*cpu*/) {}
    void aot_vk_hal_open(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetInstanceProcAddr(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetDeviceProcAddr(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkEnumerateInstanceVersion(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkEnumerateInstanceLayerProperties(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkEnumerateInstanceExtensionProperties(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkCreateInstance(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkDestroyInstance(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkEnumeratePhysicalDevices(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkEnumeratePhysicalDeviceGroups(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetPhysicalDeviceProperties(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetPhysicalDeviceProperties2(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetPhysicalDeviceFeatures(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetPhysicalDeviceFeatures2(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetPhysicalDeviceMemoryProperties(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetPhysicalDeviceMemoryProperties2(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetPhysicalDeviceQueueFamilyProperties(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetPhysicalDeviceQueueFamilyProperties2(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkEnumerateDeviceExtensionProperties(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkEnumerateDeviceLayerProperties(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetDeviceQueue(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetDeviceQueue2(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkCreateBuffer(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkDestroyBuffer(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkCreateEvent(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkDestroyEvent(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetEventStatus(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkSetEvent(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkResetEvent(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkCreateFence(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetFenceStatus(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkWaitForFences(AOTCPUState* cpu) __attribute__((weak));
    int mali_kbase_emu_wait_csf_idle(uint64_t timeout_ns) __attribute__((weak));
    void aot_vkCreateDescriptorSetLayout(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkCreatePipelineLayout(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkDeviceWaitIdle(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkQueueWaitIdle(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_cs_event_signal(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetBufferMemoryRequirements(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetBufferMemoryRequirements2(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetBufferDeviceAddress(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetImageMemoryRequirements(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkGetImageMemoryRequirements2(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkMapMemory(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkUnmapMemory(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkResetFences(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkDestroyFence(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkDestroyDescriptorSetLayout(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkDestroyPipelineLayout(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkCreateShaderModule(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkDestroyShaderModule(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkCmdSetBlendConstants(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkCmdSetDepthBias(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkCmdSetDepthBounds(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkCmdSetLineWidth(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkCmdSetStencilCompareMask(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkCmdSetStencilReference(AOTCPUState* cpu) __attribute__((weak));
    void aot_vkCmdSetStencilWriteMask(AOTCPUState* cpu) __attribute__((weak));
    void aot_mali_gpu_props_get(AOTCPUState* cpu) __attribute__((weak));
    void aot_sub_01c64f90(AOTCPUState* cpu) __attribute__((weak));

    void aot_kbase_version_check_csf(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_version_check_jm(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_version_check_reserved(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_job_submit(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_post_term(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_soft_event_update(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_mem_free(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_mem_query(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_set_flags(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_mem_jit_init(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_mem_exec_init(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_mem_alloc(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_mem_commit(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_mem_alias(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_mem_import(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_mem_flags_change(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_mem_sync(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_cs_get_glb_iface(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_cs_queue_register(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_cs_queue_register_ex(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_cs_queue_terminate(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_cs_queue_bind(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_cs_queue_kick(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_cs_queue_group_create(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_cs_queue_group_terminate(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_cs_tiler_heap_init(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_cs_tiler_heap_term(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_kcpu_queue_create(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_kcpu_queue_delete(AOTCPUState* cpu) __attribute__((weak));
    void aot_kbase_kcpu_queue_enqueue(AOTCPUState* cpu) __attribute__((weak));

    __attribute__((weak)) void aot_indirect_dispatch(AOTCPUState* /*cpu*/, uint64_t /*target_va*/) {}
}

// ============================================================================
// Section 2: Bionic AAPCS64 Bridges & /dev/mali0 (mali0_emu) Hooks
// ============================================================================
struct AAPCS64VaList {
    uint64_t stack;
    uint64_t gr_top;
    uint64_t vr_top;
    int32_t  gr_offs;
    int32_t  vr_offs;

    uint64_t nextGPR() {
        if (gr_offs < 0) {
            uint64_t addr = gr_top + static_cast<int64_t>(gr_offs);
            gr_offs += 8;
            if (gr_offs > 0) gr_offs = 0;
            return *reinterpret_cast<const uint64_t*>(addr);
        }
        uint64_t addr = stack;
        stack += 8;
        return *reinterpret_cast<const uint64_t*>(addr);
    }
    double nextFP() {
        if (vr_offs < 0) {
            uint64_t addr = vr_top + static_cast<int64_t>(vr_offs);
            vr_offs += 16;
            if (vr_offs > 0) vr_offs = 0;
            return *reinterpret_cast<const double*>(addr);
        }
        uint64_t addr = stack;
        stack += 8;
        return *reinterpret_cast<const double*>(addr);
    }
};

extern "C" uint64_t bionic_aapcs64_vsnprintf_bridge(uint64_t dst_addr, uint64_t maxlen,
                                                    uint64_t fmt_addr, uint64_t va_addr);

extern uint32_t                 g_icd_csf_jobs_executed;
extern int                      g_icd_kbase_ioctl_calls;


extern "C" {
uint64_t bionic_mali_open_stub(uint64_t path_addr, uint64_t flags);
uint64_t bionic_mali_close_stub(uint64_t fd);
uint64_t bionic_mali_kbase_ioctl_stub(uint64_t fd, uint64_t cmd, uint64_t arg_addr);
uint64_t bionic_mali_mmap_stub(uint64_t addr, uint64_t length, uint64_t prot,
                               uint64_t flags, uint64_t fd, uint64_t offset);
uint64_t bionic_mali_munmap_stub(uint64_t addr, uint64_t length);
uint64_t bionic_mali_read_stub(uint64_t fd, uint64_t buf_addr, uint64_t count);
uint64_t bionic_mali_poll_stub(uint64_t fds_addr, uint64_t nfds, uint64_t timeout);
uint64_t bionic_mali_fstat_stub(uint64_t fd, uint64_t buf_addr);
uint64_t bionic_mali_stat_stub(uint64_t path_addr, uint64_t buf_addr);
uint64_t bionic_mali_access_stub(uint64_t path_addr, uint64_t mode);
uint64_t bionic_mali_create_dmabuf_heap_allocator_stub(void);
uint64_t bionic_mali_dmabuf_heap_alloc2_stub(uint64_t alloc, uint64_t heap_name, uint64_t len,
                                             uint64_t heap_flags, uint64_t fd_flags);
void __mali_stack_chk_fail_diag(AOTCPUState* cpu);
}
struct HostVkAllocatorTable {
    std::mutex mtx;
    std::unordered_map<uint64_t, void* (*)(void*, size_t, size_t, uint32_t)> alloc_fns;
    std::unordered_map<uint64_t, void* (*)(void*, void*, size_t, size_t, uint32_t)> realloc_fns;
    std::unordered_map<uint64_t, void (*)(void*, void*)> free_fns;

    void registerCallbacks(const void* pAllocator) {
        if (!pAllocator) return;
        const uint64_t* words = static_cast<const uint64_t*>(pAllocator);
        std::lock_guard<std::mutex> lk(mtx);
        if (words[1]) alloc_fns[words[1]] = reinterpret_cast<void* (*)(void*, size_t, size_t, uint32_t)>(words[1]);
        if (words[2]) realloc_fns[words[2]] = reinterpret_cast<void* (*)(void*, void*, size_t, size_t, uint32_t)>(words[2]);
        if (words[3]) free_fns[words[3]] = reinterpret_cast<void (*)(void*, void*)>(words[3]);
    }

    bool tryDispatch(AOTCPUState* cpu, uint64_t target_va) {
        void* (*afn)(void*, size_t, size_t, uint32_t) = nullptr;
        void* (*rfn)(void*, void*, size_t, size_t, uint32_t) = nullptr;
        void (*ffn)(void*, void*) = nullptr;
        {
            std::lock_guard<std::mutex> lk(mtx);
            auto it_a = alloc_fns.find(target_va);
            if (it_a != alloc_fns.end()) afn = it_a->second;
            auto it_r = realloc_fns.find(target_va);
            if (it_r != realloc_fns.end()) rfn = it_r->second;
            auto it_f = free_fns.find(target_va);
            if (it_f != free_fns.end()) ffn = it_f->second;
        }
        if (afn) {
            void* res = afn(reinterpret_cast<void*>(cpu->x[0]),
                            static_cast<size_t>(cpu->x[1]),
                            static_cast<size_t>(cpu->x[2]),
                            static_cast<uint32_t>(cpu->x[3]));
            cpu->x[0] = reinterpret_cast<uint64_t>(res);
            return true;
        }
        if (rfn) {
            void* res = rfn(reinterpret_cast<void*>(cpu->x[0]),
                            reinterpret_cast<void*>(cpu->x[1]),
                            static_cast<size_t>(cpu->x[2]),
                            static_cast<size_t>(cpu->x[3]),
                            static_cast<uint32_t>(cpu->x[4]));
            cpu->x[0] = reinterpret_cast<uint64_t>(res);
            return true;
        }
        if (ffn) {
            ffn(reinterpret_cast<void*>(cpu->x[0]),
                reinterpret_cast<void*>(cpu->x[1]));
            cpu->x[0] = 0;
            return true;
        }
        return false;
    }
};

static constexpr uint64_t LIBCPP_IMAGE_BASE = 0x500000000ULL;
static constexpr uint64_t SYNTH_PLT_VA_BASE = 0x600000000ULL;

extern HostVkAllocatorTable g_host_vk_allocators;
extern volatile sig_atomic_t g_mali_ia_sigsegv_guard;
extern "C" void aot_unhandled_plt(AOTCPUState* cpu, uint64_t target_va);
extern "C" void mali_jit_dispatch(AOTCPUState* cpu, uint64_t target_va);
extern "C" void mali_jit_on_enter(AOTCPUState* cpu, uint64_t rva);
extern "C" void mali_jit_dump_profile();
extern "C" void aot_host_hle_dispatch(AOTCPUState* cpu, uint64_t target_va);
extern "C" void libcpp_indirect_dispatch(AOTCPUState* cpu, uint64_t target_va);
extern "C" void libcpp_run_dt_init_array(AOTCPUState* cpu);
extern "C" void mali_init_plt_tables();
extern "C" uint64_t mali_resolve_glob_dat_symbol(const char* sym_name, int64_t addend);
// ============================================================================
// Section 3: ELF64 Image Mapper & AOT Driver Context Manager
// ============================================================================

#include "mali_guest_image_mapper.hpp"
#include "mali_aot_runtime.hpp"
#include "mali_legacy_icd_handles.hpp"
