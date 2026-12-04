#include "mali_icd_internal.hpp"
#include "jit_fallback_session.hpp"
#include "runtime_config.hpp"
#include "generated/r54p3_debug_symbols.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>

extern "C" bool mali_dispatch_synth_plt_va(AOTCPUState* cpu, uint64_t target_va);
extern "C" __attribute__((weak)) bool r54p3_try_dispatch_pass_hook(AOTCPUState* cpu, uint64_t target_va);

namespace {

static std::once_flag g_compiler_jit_cfg_once;
static thread_local sig_atomic_t t_saved_ia_guard = 0;

void ensureCompilerJitConfigured() {
    std::call_once(g_compiler_jit_cfg_once, []() {
        const auto& prof = mali_bionic::oracle::get_ddk_profile();
        const auto rcfg = mali_bionic::RuntimeConfig::fromEnvironment();
        const char* cache_root = !rcfg.jit_cache_dir.empty() ? rcfg.jit_cache_dir.c_str() : ".mali_jit_cache";
        ::mkdir(cache_root, 0755);
        std::string isolated_cache = std::string(cache_root) + "/" + prof.ddk_tag + "_" + prof.build_id_short;
        ::mkdir(isolated_cache.c_str(), 0755);

        mali_bionic::JitSessionConfig cfg{};
        cfg.image_base = IMAGE_BASE;
        cfg.image_span = 0x04000000ULL;
        cfg.so_path = !g_aot_rt.mapper.so_path_loaded.empty()
                          ? g_aot_rt.mapper.so_path_loaded
                          : (prof.default_so_path ? prof.default_so_path : "ddk/libGLES_mali.so");
        cfg.default_cache_dir = isolated_cache;
        cfg.embedded_text_stripped = (g_aot_rt.mapper.loaded_from_embedded && g_aot_rt.mapper.embedded_text_stripped);
#ifdef MALI_AOT_NO_JIT
        cfg.disable_jit_compile_time = true;
#endif
        cfg.self_symbol_addr = reinterpret_cast<const void*>(&mali_jit_dispatch);
        cfg.default_batch_max = 128;
        cfg.default_batch_depth = 3;
        cfg.debug_symbol_resolver = [](uint64_t va) -> const char* {
            return mali_bionic::oracle::get_ddk_profile().has_debug_symbols
                       ? r54p3_lookup_debug_symbol_by_va(va)
                       : nullptr;
        };
        cfg.on_before_compile = []() {
            t_saved_ia_guard = g_mali_ia_sigsegv_guard;
            g_mali_ia_sigsegv_guard = 0;
        };
        cfg.on_after_compile = []() {
            g_mali_ia_sigsegv_guard = t_saved_ia_guard;
        };
        mali_bionic::JitFallbackSession::global().configure(cfg);
    });
}

} // namespace

#ifndef MALI_AOT_NO_JIT
extern "C" void mali_jit_on_enter(AOTCPUState* cpu, uint64_t rva) {
    ensureCompilerJitConfigured();
    auto& sess = mali_bionic::JitFallbackSession::global();
    sess.recordEnter(cpu, rva);
    auto st = sess.getStats();
    if (st.unique_funcs_executed > 0 && (st.unique_funcs_executed % 256U) == 0U) {
        const auto& prof = mali_bionic::oracle::get_ddk_profile();
        sess.dumpProfile(
            prof.unhandled_jit_path,
            prof.has_r54p3_icd_bss_init ? "build-x86-64/unhandled_jit.txt" : nullptr,
            prof.aot_seeds_path,
            false);
    }
}

extern "C" void mali_jit_dump_profile() {
    const auto& prof = mali_bionic::oracle::get_ddk_profile();
    auto& sess = mali_bionic::JitFallbackSession::global();
    sess.dumpSeedsIfRequested();
    sess.dumpProfile(
        prof.unhandled_jit_path,
        prof.has_r54p3_icd_bss_init ? "build-x86-64/unhandled_jit.txt" : nullptr,
        prof.aot_seeds_path,
        true);
}

__attribute__((destructor))
static void mali_jit_auto_dump_on_exit() {
    mali_jit_dump_profile();
}

extern "C" void mali_jit_dispatch(AOTCPUState* cpu, uint64_t target_va) {
    ensureCompilerJitConfigured();
    if (mali_aot_dispatch_indirect(cpu, target_va)) return;
    aot_unhandled_plt(cpu, target_va);
}
#else
extern "C" void mali_jit_on_enter(AOTCPUState*, uint64_t) {}
extern "C" void mali_jit_dump_profile() {}
extern "C" void mali_jit_dispatch(AOTCPUState* cpu, uint64_t target_va) {
    aot_unhandled_plt(cpu, target_va);
}
#endif

extern "C" void aot_unhandled_plt(AOTCPUState* cpu, uint64_t target_va) {
    if (target_va == mali_bionic::oracle::kSynthCtxMallocVA) {
        cpu->x[0] = guest_heap_alloc(static_cast<size_t>(cpu->x[0]), 16);
        return;
    }
    if (target_va == mali_bionic::oracle::kSynthCtxFreeVA) {
        guest_heap_free(cpu->x[0]);
        cpu->x[0] = 0;
        return;
    }
    if (target_va >= 0x7FFE0000ULL && target_va < 0x7FFE2000ULL &&
        r54p3_try_dispatch_pass_hook && r54p3_try_dispatch_pass_hook(cpu, target_va)) {
        return;
    }
    if (target_va >= LIBCPP_IMAGE_BASE && target_va < LIBCPP_IMAGE_BASE + 0x00400000ULL) {
        static thread_local int s_libcpp_depth = 0;
        if (s_libcpp_depth < 64) {
            struct Guard { int& d; Guard(int& x) : d(x) { ++d; } ~Guard() { --d; } } g(s_libcpp_depth);
            libcpp_indirect_dispatch(cpu, target_va);
            return;
        }
    }
    if (target_va >= IMAGE_BASE && target_va < IMAGE_BASE + 0x04000000ULL) {
        ensureCompilerJitConfigured();
        if (mali_aot_dispatch_indirect(cpu, target_va)) {
            return;
        }
    }
    if (mali_dispatch_synth_plt_va(cpu, target_va)) {
        return;
    }
    if (mali_bionic::oracle::get_ddk_profile().has_r54p3_icd_bss_init) {
        if (target_va == IMAGE_BASE + 0x01c650d0ULL) {
            size_t sz = static_cast<size_t>(cpu->x[1] ? cpu->x[1] : cpu->x[0]);
            void* p = std::calloc(1, std::max<size_t>(sz, 64));
            cpu->x[0] = reinterpret_cast<uint64_t>(p);
            return;
        }
        if (target_va == IMAGE_BASE + 0x01c650e0ULL) {
            if (guest_heap_owns(cpu->x[0])) {
                guest_heap_free(cpu->x[0]);
            } else if (cpu->x[0] >= 0x10000ULL && cpu->x[0] < IMAGE_BASE) {
                std::free(reinterpret_cast<void*>(cpu->x[0]));
            }
            cpu->x[0] = 0;
            return;
        }
        if (target_va == IMAGE_BASE + 0x01c9ecb0ULL) {
            aot_cmpbe_v2_compile_multiple_shaders(cpu);
            return;
        }
        if (target_va == IMAGE_BASE + 0x01c9ec50ULL) {
            aot_cmpbe_v2_compile_single_shader(cpu);
            return;
        }
        if (target_va == IMAGE_BASE + 0x01c680b0ULL) {
            auto* hunk = reinterpret_cast<uint64_t*>(cpu->x[1]);
            auto* out_sz = reinterpret_cast<uint64_t*>(cpu->x[2]);
            uint64_t sz = hunk[2];
            uint64_t p = guest_heap_alloc(std::max<size_t>(sz, 16));
            if (p) {
                hunk[1] = p;
                hunk[3] = p;
                if (out_sz) *out_sz = sz;
                cpu->x[0] = 0;
            } else {
                hunk[1] = 0;
                hunk[2] = 0;
                hunk[3] = 0;
                if (out_sz) *out_sz = 0;
                cpu->x[0] = 2;
            }
            return;
        }
        if (target_va == IMAGE_BASE + 0x01c68110ULL || target_va == IMAGE_BASE + 0x01c68130ULL) {
            auto* hunk = reinterpret_cast<uint64_t*>(cpu->x[1]);
            auto* out_sz = reinterpret_cast<uint64_t*>(cpu->x[2]);
            if (out_sz) *out_sz = hunk[2];
            cpu->x[0] = 0;
            return;
        }
        if (target_va == IMAGE_BASE + 0x01c68150ULL) {
            auto* hunk = reinterpret_cast<uint64_t*>(cpu->x[1]);
            if (hunk && guest_heap_owns(hunk[1])) {
                guest_heap_free(hunk[1]);
                hunk[1] = 0;
                hunk[3] = 0;
            }
            cpu->x[0] = 0;
            return;
        }
        if (target_va == IMAGE_BASE + 0x01c68160ULL) {
            auto* hunk = reinterpret_cast<uint64_t*>(cpu->x[1]);
            auto* out_map = reinterpret_cast<uint64_t*>(cpu->x[2]);
            if (out_map) {
                out_map[1] = hunk[1];
                out_map[2] = 0;
            }
            cpu->x[0] = 0;
            return;
        }
        if (target_va == IMAGE_BASE + 0x01c68180ULL ||
            target_va == IMAGE_BASE + 0x01c68190ULL ||
            target_va == IMAGE_BASE + 0x01c681a0ULL) {
            cpu->x[0] = 0;
            return;
        }
        if (target_va == IMAGE_BASE + 0x01c67af0ULL && aot_kbase_mem_alloc) {
            auto* hunk = reinterpret_cast<uint64_t*>(cpu->x[1]);
            auto* out_sz = reinterpret_cast<uint64_t*>(cpu->x[2]);
            uint64_t va_pages = std::max<uint64_t>(1ULL, (hunk[2] + 4095ULL) >> 12);
            uint64_t commit_pages = out_sz ? ((std::max<uint64_t>(1ULL, *out_sz) + 4095ULL) >> 12) : va_pages;
            uint64_t flags = cpu->x[4] & 0xFFFF00003FFFFFFFULL;
            cpu->x[1] = va_pages;
            cpu->x[2] = commit_pages;
            cpu->x[3] = 0;
            cpu->x[4] = flags & ~0x10000ULL;
            cpu->x[5] = 0;
            cpu->x[6] = 0;
            cpu->x[7] = 0;
            aot_kbase_mem_alloc(cpu);
            uint64_t raw_va = cpu->x[0];
            hunk[3] = raw_va;
            if (raw_va == 0 || raw_va == ~0ULL) {
                hunk[1] = 0;
                hunk[2] = 0;
                if (out_sz) *out_sz = 0;
                cpu->x[0] = 3;
            } else {
                hunk[1] = raw_va & ~0xFFFULL;
                hunk[2] = va_pages << 12;
                if (out_sz) *out_sz = commit_pages << 12;
                cpu->x[0] = 0;
            }
            return;
        }
        if (target_va == IMAGE_BASE + 0x01c67c20ULL || target_va == IMAGE_BASE + 0x01c67c90ULL) {
            auto* hunk = reinterpret_cast<uint64_t*>(cpu->x[1]);
            auto* out_sz = reinterpret_cast<uint64_t*>(cpu->x[2]);
            if (out_sz) *out_sz = hunk[2];
            cpu->x[0] = 0;
            return;
        }
        if (target_va == IMAGE_BASE + 0x01ae2980ULL ||
            target_va == IMAGE_BASE + 0x01ae2220ULL ||
            target_va == IMAGE_BASE + 0x01c35540ULL ||
            (target_va >= IMAGE_BASE + 0x01c67ac0ULL && target_va <= IMAGE_BASE + 0x01c67ff0ULL)) {
            cpu->x[0] = 0;
            return;
        }
    }
    if (g_host_vk_allocators.tryDispatch(cpu, target_va)) {
        return;
    }
    std::fprintf(stderr, "[MALI_ICD_ERROR] Unhandled indirect/PLT target VA: 0x%016lx LR=0x%016lx\n",
                 target_va, cpu->x[30]);
    std::abort();
}

extern "C" void aot_host_hle_dispatch(AOTCPUState* cpu, uint64_t target_va) {
    if (target_va == HLE_MALLOC_MAGIC) {
        size_t sz = static_cast<size_t>(cpu->x[1]);
        void* p = std::calloc(1, std::max<size_t>(sz, 16));
        cpu->x[0] = reinterpret_cast<uint64_t>(p);
        return;
    }
    if (target_va == HLE_FREE_MAGIC) {
        void* p = reinterpret_cast<void*>(cpu->x[1]);
        std::free(p);
        cpu->x[0] = 0;
        return;
    }
    if (target_va == HLE_VK_ALLOC_MAGIC) {
        size_t sz = static_cast<size_t>(cpu->x[1]);
        size_t align = std::max<size_t>(static_cast<size_t>(cpu->x[2]), sizeof(void*));
        void* p = nullptr;
        if (posix_memalign(&p, align, std::max<size_t>(sz, 16)) == 0 && p) {
            std::memset(p, 0, std::max<size_t>(sz, 16));
        }
        cpu->x[0] = reinterpret_cast<uint64_t>(p);
        return;
    }
    if (target_va == HLE_VK_FREE_MAGIC) {
        void* p = reinterpret_cast<void*>(cpu->x[1]);
        std::free(p);
        cpu->x[0] = 0;
        return;
    }
    if (target_va == HLE_TLSDESC_MAGIC) {
        uint64_t tls_ptr = cpu->x[0];
        cpu->x[0] = *reinterpret_cast<const uint64_t*>(tls_ptr + 8);
        return;
    }
    aot_indirect_dispatch(cpu, target_va);
}

MaliAotGlobalRuntime g_aot_rt;

MaliThreadGuestContext& maliGetThreadGuestContext() {
    thread_local MaliThreadGuestContext tctx;
    tctx.ensureAllocated(reinterpret_cast<uint64_t>(g_aot_rt.tls_mem));
    return tctx;
}

struct MaliBionicPthreadLaunchArg {
    uint64_t guest_fn_va;
    uint64_t guest_arg;
};

static void* mali_bionic_pthread_trampoline(void* raw) {
    auto* launch = static_cast<MaliBionicPthreadLaunchArg*>(raw);
    uint64_t fn_va = launch->guest_fn_va;
    uint64_t arg   = launch->guest_arg;
    delete launch;

    if (!fn_va) return nullptr;

    constexpr size_t kThreadStackSize = 1ULL << 20;
    uint8_t* stack = static_cast<uint8_t*>(mmap(nullptr, kThreadStackSize,
                                                PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (!stack || stack == MAP_FAILED) return nullptr;
    uint8_t* tls   = static_cast<uint8_t*>(mmap(nullptr, 4096,
                                                PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    AOTCPUState tcpu{};
    tcpu.sp        = reinterpret_cast<uint64_t>(stack + kThreadStackSize - 0x1000);
    tcpu.x[29]     = tcpu.sp;
    tcpu.tpidr_el0 = (tls && tls != MAP_FAILED) ? reinterpret_cast<uint64_t>(tls) : 0ULL;
    tcpu.x[0]      = arg;
    tcpu.x[30]     = 0xDEAD0000ULL;
    if (tls && tls != MAP_FAILED) {
        *reinterpret_cast<uint64_t*>(tls + 0x28) = BIONIC_STACK_GUARD_CANARY;
    }

    aot_indirect_dispatch(&tcpu, fn_va);
    uint64_t ret = tcpu.x[0];
    munmap(stack, kThreadStackSize);
    if (tls && tls != MAP_FAILED) munmap(tls, 4096);
    return reinterpret_cast<void*>(ret);
}

extern "C" {
__attribute__((visibility("default"), weak, used))
int __mali_bionic_pthread_create(uint64_t thread_out_va, uint64_t /*attr_va*/, uint64_t start_routine_va, uint64_t arg) {
    pthread_t host_tid = 0;
    auto* launch = new MaliBionicPthreadLaunchArg{start_routine_va, arg};
    int rc = pthread_create(&host_tid, nullptr, &mali_bionic_pthread_trampoline, launch);
    if (rc != 0) {
        delete launch;
        return rc;
    }
    if (thread_out_va) {
        *reinterpret_cast<uint64_t*>(thread_out_va) = static_cast<uint64_t>(host_tid);
    }
    return 0;
}

__attribute__((visibility("default"), weak, used))
int __mali_bionic_pthread_join(uint64_t thread_val, uint64_t retval_out_va) {
    void* ret = nullptr;
    int rc = pthread_join(static_cast<pthread_t>(thread_val), retval_out_va ? &ret : nullptr);
    if (rc == 0 && retval_out_va) {
        *reinterpret_cast<uint64_t*>(retval_out_va) = reinterpret_cast<uint64_t>(ret);
    }
    return rc;
}

__attribute__((visibility("default"), weak, used))
int __mali_bionic_pthread_detach(uint64_t thread_val) {
    return pthread_detach(static_cast<pthread_t>(thread_val));
}

// Canonical `__mali_unhandled_plt_stub` is provided by `mali_bionic_runtime`.

} // extern "C"

std::mutex g_icd_mutex;
