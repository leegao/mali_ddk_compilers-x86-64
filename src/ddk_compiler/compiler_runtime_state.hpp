// Runtime state, host Vulkan allocator table, and thread-local guard declarations for ddk_compiler.
#pragma once
#include "compiler_aot_symbols.hpp"
#include <csignal>
#include <mutex>
#include <unordered_map>
#include "mali_kbase_backend_abi.h"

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

static constexpr uint64_t LIBCPP_IMAGE_BASE = mali_bionic::mem::kGuestLibcppBase;
static constexpr uint64_t SYNTH_PLT_VA_BASE = mali_bionic::mem::kGuestPltBase;

extern HostVkAllocatorTable g_host_vk_allocators;
extern thread_local volatile sig_atomic_t g_mali_ia_sigsegv_guard;
extern "C" void aot_unhandled_plt(AOTCPUState* cpu, uint64_t target_va);
extern "C" void mali_jit_dispatch(AOTCPUState* cpu, uint64_t target_va);
extern "C" void mali_jit_on_enter(AOTCPUState* cpu, uint64_t rva);
extern "C" void mali_jit_dump_profile();
extern "C" void aot_host_hle_dispatch(AOTCPUState* cpu, uint64_t target_va);
extern "C" void libcpp_indirect_dispatch(AOTCPUState* cpu, uint64_t target_va);
extern "C" void libcpp_run_dt_init_array(AOTCPUState* cpu);
extern "C" void mali_init_plt_tables();
extern "C" const MaliKbaseBackendOps* mali_compiler_active_kbase_ops(void);
extern "C" uint64_t mali_resolve_glob_dat_symbol(const char* sym_name, int64_t addend);
// Section 3: ELF64 Image Mapper & AOT Driver Context Manager

