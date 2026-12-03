#pragma once
#include "runtime_config.hpp"
#include "guest_memory_map.h"
#include "mali_ddk_r54p3_bss_seed.hpp"
#include "crash_diagnostics.hpp"
#include "guest_image_bootstrap.hpp"

// Extracted from mali_icd_internal.h: Guest thread context, stack guard, and global AOT runtime.

struct MaliThreadGuestContext {
    AOTCPUState cpu{};
    uint8_t*    stack_mem = nullptr;
    size_t      stack_size = 8 * 1024 * 1024;
    uint8_t*    tls_mem = nullptr;
    uint64_t    sp_cursor = 0;

    ~MaliThreadGuestContext() {
        if (stack_mem && stack_mem != reinterpret_cast<uint8_t*>(MAP_FAILED)) {
            munmap(stack_mem, stack_size);
            stack_mem = nullptr;
        }
        if (tls_mem && tls_mem != reinterpret_cast<uint8_t*>(MAP_FAILED)) {
            munmap(tls_mem, 4096);
            tls_mem = nullptr;
        }
    }

    void ensureAllocated(uint64_t tpidr_fallback) {
        if (!stack_mem) {
            void* st = mmap(nullptr, stack_size, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
            if (st != MAP_FAILED) {
                stack_mem = static_cast<uint8_t*>(st);
                sp_cursor = reinterpret_cast<uint64_t>(stack_mem + stack_size - 0x10000);
            }
        }
        if (!tls_mem) {
            void* tl = mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (tl != MAP_FAILED) {
                tls_mem = static_cast<uint8_t*>(tl);
                *reinterpret_cast<uint64_t*>(tls_mem + 0x28) = BIONIC_STACK_GUARD_CANARY;
            }
        }
        cpu.tpidr_el0 = tls_mem ? reinterpret_cast<uint64_t>(tls_mem) : tpidr_fallback;
    }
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
    // Guest heap: bump allocator in a MAP_FIXED region at 0x800000000.
    // Guest malloc/calloc/realloc return pointers into this region so that
    // streams produced by cmpbe_v2_compile_multiple_shaders contain guest
    // pointers that cmpbe_v2_deserialize_MBS2_to_C can dereference.
    GuestHeapAllocator   guest_heap;
    uint64_t             hwvulkan_device_va = 0;
    uint32_t             aot_queried_api_version = (1U << 22) | (3U << 12) | 250U;
    uint8_t              template_mbs2[256]{};
    uint32_t             template_mbs2_len = 0;
    uint32_t             shader_modules_created = 0;
    uint32_t             mbs2_deserializations_run = 0;
    uint32_t             lifted_vk_calls_executed = 0;

    uint64_t lookupDispatchEntryRva(const char* name) const {
        if (!name || !mapper.base) return 0;
        uint64_t tbl_rva = aot_get_vk_dispatch_table_rva();
        uint64_t cnt     = aot_get_vk_dispatch_table_count();
        uint64_t stride  = aot_get_vk_dispatch_table_stride();
        if (!tbl_rva || !cnt || !stride || tbl_rva + cnt * stride > mapper.image_size) return 0;
        size_t lo = 0, hi = static_cast<size_t>(cnt);
        while (lo < hi) {
            size_t mid = lo + ((hi - lo) >> 1);
            uint64_t epos = tbl_rva + mid * stride;
            uint64_t s_va = *reinterpret_cast<const uint64_t*>(mapper.base + epos);
            if (s_va < IMAGE_BASE || s_va >= IMAGE_BASE + mapper.image_size) break;
            const char* ename = reinterpret_cast<const char*>(s_va);
            int cmp = std::strcmp(name, ename);
            if (cmp == 0) {
                uint64_t fn_off = (stride >= 48) ? 40ULL : 32ULL;
                uint64_t fn_va = *reinterpret_cast<const uint64_t*>(mapper.base + epos + fn_off);
                return (fn_va >= IMAGE_BASE) ? (fn_va - IMAGE_BASE) : fn_va;
            }
            if (cmp < 0) hi = mid;
            else lo = mid + 1;
        }
        return 0;
    }

    void resetGuestStackLocked() {
        if (stack_mem) {
            cpu.sp    = reinterpret_cast<uint64_t>(stack_mem + stack_size - 0x10000);
            cpu.x[29] = cpu.sp;
        }
    }

    uint64_t invokeLiftedVkByRva(uint64_t rva,
                                 uint64_t x0 = 0, uint64_t x1 = 0,
                                 uint64_t x2 = 0, uint64_t x3 = 0,
                                 uint64_t x4 = 0, uint64_t x5 = 0,
                                 uint64_t x6 = 0, uint64_t x7 = 0) {
        if (!rva) return static_cast<uint64_t>(-3LL);
        ensureInitialized();
        auto& tctx = maliGetThreadGuestContext();
        GuestStackFrameGuard frame(tctx);
        auto& tcpu = tctx.cpu;
        tcpu.x[0] = x0; tcpu.x[1] = x1; tcpu.x[2] = x2; tcpu.x[3] = x3;
        tcpu.x[4] = x4; tcpu.x[5] = x5; tcpu.x[6] = x6; tcpu.x[7] = x7;
        lifted_vk_calls_executed++;
        aot_indirect_dispatch(&tcpu, IMAGE_BASE + rva);
        return tcpu.x[0];
    }

    uint64_t invokeLiftedVkDirect(const char* name,
                                  uint64_t x0 = 0, uint64_t x1 = 0,
                                  uint64_t x2 = 0, uint64_t x3 = 0,
                                  uint64_t x4 = 0, uint64_t x5 = 0,
                                  uint64_t x6 = 0, uint64_t x7 = 0) {
        const auto* e = lookupMaliLiftedVkDispatch(name);
        if (e && e->aot_fn) {
            ensureInitialized();
            auto& tctx = maliGetThreadGuestContext();
            GuestStackFrameGuard frame(tctx);
            auto& tcpu = tctx.cpu;
            tcpu.x[0] = x0; tcpu.x[1] = x1; tcpu.x[2] = x2; tcpu.x[3] = x3;
            tcpu.x[4] = x4; tcpu.x[5] = x5; tcpu.x[6] = x6; tcpu.x[7] = x7;
            lifted_vk_calls_executed++;
            e->aot_fn(&tcpu);
            return tcpu.x[0];
        }
        return invokeLiftedVkByName(name, x0, x1, x2, x3, x4, x5, x6, x7);
    }

    uint64_t invokeLiftedVkByName(const char* name,
                                  uint64_t x0 = 0, uint64_t x1 = 0,
                                  uint64_t x2 = 0, uint64_t x3 = 0,
                                  uint64_t x4 = 0, uint64_t x5 = 0,
                                  uint64_t x6 = 0, uint64_t x7 = 0) {
        uint64_t rva = lookupDispatchEntryRva(name);
        if (!rva) return static_cast<uint64_t>(-3LL);
        return invokeLiftedVkByRva(rva, x0, x1, x2, x3, x4, x5, x6, x7);
    }

    bool ensureInitialized() {
        std::lock_guard<std::mutex> lock(mtx);
        if (initialized) return true;

        mali_init_plt_tables();

        const auto self_dirs = mali_oracle::resolve_self_dirs(
            reinterpret_cast<const void*>(&mali_aot_icd_onload));

        const auto rcfg_libcpp = mali_bionic::RuntimeConfig::fromEnvironment();
        const char* env_libcpp = rcfg_libcpp.libcpp_so_path.empty() ? nullptr : rcfg_libcpp.libcpp_so_path.c_str();
        const bool has_env_libcpp = (env_libcpp && env_libcpp[0]);
        bool libcpp_mapped = false;
        if (!has_env_libcpp && mali_oracle::has_embedded_libcpp_image()) {
            std::string emb_err;
            const auto emb_view = mali_oracle::get_embedded_libcpp_image();
            if (libcpp_mapper.loadAndRelocateFromEmbedded(
                    emb_view, "libc++_shared.so", nullptr, true, false,
                    LIBCPP_IMAGE_BASE, 0x00400000, &emb_err)) {
                libcpp_mapped = true;
            } else {
                std::fprintf(stderr, "[MALI_ICD] ERROR: %s\n", emb_err.c_str());
                return false;
            }
        }
        if (!libcpp_mapped) {
            const auto libcpp_cands = mali_oracle::build_libcpp_candidates(env_libcpp, self_dirs);
            for (const auto& lc : libcpp_cands) {
                if (libcpp_mapper.loadAndRelocate(lc.c_str(), LIBCPP_IMAGE_BASE, 0x00400000)) {
                    libcpp_mapped = true;
                    break;
                }
            }
        }
        if (!libcpp_mapped) {
            std::fprintf(stderr,
                "[MALI_ICD] ERROR: Failed to locate/map libc++_shared.so at 0x%llx. "
                "Place libc++_shared.so next to the binary, in ddk/libc++_shared.so, or set MALI_AOT_LIBCPP_SO.\n",
                static_cast<unsigned long long>(LIBCPP_IMAGE_BASE));
            return false;
        }

        const auto& ddk_prof = mali_oracle::get_ddk_profile();
        const auto rcfg_drv = mali_bionic::RuntimeConfig::fromEnvironment();
        const bool allow_mismatch = rcfg_drv.allow_build_id_mismatch;
        const char* env_ddk_lib = rcfg_drv.driver_so_path.empty() ? nullptr : rcfg_drv.driver_so_path.c_str();
        const char* env_driver_so = nullptr;
        const bool has_env_driver = (env_ddk_lib && env_ddk_lib[0]) || (env_driver_so && env_driver_so[0]);

        volatile bool mapped_ok = false;
        if (!has_env_driver && mali_oracle::has_embedded_driver_image()) {
            const auto emb_view = mali_oracle::get_embedded_driver_image();
#ifdef MALI_AOT_NO_JIT
            const bool need_jit_memfd = false;
#else
            const bool need_jit_memfd = true;
#endif
            std::string emb_err;
            if (mapper.loadAndRelocateFromEmbedded(
                    emb_view, ddk_prof.ddk_tag, ddk_prof.build_id_short,
                    allow_mismatch, need_jit_memfd, IMAGE_BASE, 0x04000000, &emb_err)) {
                mapped_ok = true;
            } else {
                std::fprintf(stderr, "[MALI_ICD] ERROR: %s\n", emb_err.c_str());
                return false;
            }
        }

        mali_oracle::DriverResolveResult resolve_res;
        if (!mapped_ok) {
            resolve_res = mali_oracle::resolve_driver_image(
                ddk_prof.ddk_tag,
                ddk_prof.build_id_short,
                ddk_prof.default_so_path,
                env_ddk_lib,
                env_driver_so,
                self_dirs,
                allow_mismatch);
            if (resolve_res.ok) {
                if (mapper.loadAndRelocate(resolve_res.selected_path.c_str())) {
                    mapped_ok = true;
                } else {
                    std::fprintf(stderr,
                        "[MALI_ICD] ERROR: Failed to map/relocate guest driver '%s' at 0x%llx.\n",
                        resolve_res.selected_path.c_str(),
                        static_cast<unsigned long long>(IMAGE_BASE));
                    return false;
                }
            }
        }
        if (!mapped_ok) {
            const char* allow_synth_env = mali_bionic::RuntimeConfig::fromEnvironment().allow_synth_fallback ? "1" : nullptr;
            const bool allow_synth = (allow_synth_env && allow_synth_env[0] && allow_synth_env[0] != '0');
            if (!allow_synth || resolve_res.explicit_env_used || !resolve_res.mismatched_candidates.empty()) {
                std::fprintf(stderr, "%s", resolve_res.error_message.c_str());
                return false;
            }
            // Opt-in standalone fallback when no guest libGLES_mali*.so is present on disk:
            // map IMAGE_BASE and synthesize a valid MBS2/VEHW header.
            void* mapped = mmap(reinterpret_cast<void*>(IMAGE_BASE), mapper.image_size,
                                PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            if (mapped == MAP_FAILED) {
                std::fprintf(stderr, "[MALI_ICD] Failed to map standalone IMAGE_BASE.\n");
                return false;
            }
            mapper.base = static_cast<uint8_t*>(mapped);
            std::memset(mapper.base, 0, mapper.image_size);
            static const uint8_t kSynthMbs2[64] = {
                'M','B','S','2', 56,0,0,0, 2,0,0,0, 'V','E','H','W',
                16,0,0,0, 11,0,8,3, 'C','F','I','N', 8,0,0,0,
                0,0,0,0, 0,0,0,0, 'O','B','J','C', 16,0,0,0,
                0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x01,
                0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00
            };
            template_mbs2_len = sizeof(kSynthMbs2);
            std::memcpy(template_mbs2, kSynthMbs2, template_mbs2_len);
        }


        stack_mem = static_cast<uint8_t*>(mmap(reinterpret_cast<void*>(mali_bionic::mem::kGuestStackBase), stack_size,
                                               PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        tls_mem   = static_cast<uint8_t*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        *reinterpret_cast<uint64_t*>(tls_mem + 0x28) = BIONIC_STACK_GUARD_CANARY;
        cpu.sp        = reinterpret_cast<uint64_t>(stack_mem + stack_size - 0x10000);
        cpu.x[29]     = cpu.sp;
        cpu.tpidr_el0 = reinterpret_cast<uint64_t>(tls_mem);

        // Guest heap: segregated free-list + multi-slab allocator starting at 0x800000000.
        if (!guest_heap.init(GuestHeapAllocator::kDefaultBaseAddr, GuestHeapAllocator::kDefaultSlabSize)) {
            std::fprintf(stderr, "[MALI_ICD] Failed to initialize guest heap at 0x800000000.\n");
            return false;
        }

        {
            uint64_t ps_addr = aot_get_kbase_page_shift_addr();
            if (ps_addr >= IMAGE_BASE) {
                *reinterpret_cast<uint32_t*>(ps_addr) = 12U;
            }
            if (ddk_prof.has_r54p3_icd_bss_init && mapper.base && mapper.image_size >= 0x03150000ULL) {
                mali_bionic::MaliGpuDeviceProfile gpu_prof{};
                gpu_prof.product_id = 0xB883U;
                int mfd = mali_kbase_emu_open_direct("/dev/mali0", 2 /* O_RDWR */);
                if (mfd >= 0) {
                    uint8_t tlv[2048]{};
                    struct { uint64_t buffer; uint32_t size; uint32_t flags; } gp{
                        reinterpret_cast<uint64_t>(tlv), sizeof(tlv), 0};
                    int sz = mali_kbase_emu_ioctl_direct(
                        mfd, 0xc0108003UL /* KBASE_IOCTL_GET_GPUPROPS */, &gp);
                    if (sz > 0 && sz <= static_cast<int>(sizeof(tlv))) {
                        mali_bionic::parseGpuProductIdFromTlv(tlv, static_cast<size_t>(sz), gpu_prof.product_id);
                    }
                    mali_kbase_emu_close_direct(mfd);
                }
                gpu_prof.device_name = mali_bionic::gpuNameForProductId(gpu_prof.product_id);
                mali_bionic::seedR54p3StaticBss(mapper.base, mapper.image_size, gpu_prof);
            }
        }

        // Extract an embedded MBS2 template from the driver's .rodata for CMPBE OBJC packaging
        auto blobs = mapper.findEmbeddedMBS2Blobs();
        if (!blobs.empty()) {
            template_mbs2_len = std::min<uint32_t>(sizeof(template_mbs2), blobs[0].second);
            std::memcpy(template_mbs2, blobs[0].first, template_mbs2_len);
        }

        // 0. Execute lifted Bionic DT_INIT_ARRAY (.init_array) constructors via shared GuestImageBootstrap
        {
            mali_bionic::InitArrayRunConfig ia_cfg{};
            ia_cfg.run_libcpp = libcpp_mapped;
            ia_cfg.run_driver = mapped_ok;
            ia_cfg.driver_entry_count = aot_get_init_array_count();
            ia_cfg.run_libcpp_fn = [](AOTCPUState* c) { libcpp_run_dt_init_array(c); };
            ia_cfg.run_driver_entry_fn = [](AOTCPUState* c, uint64_t idx) { aot_run_dt_init_array_entry(c, idx); };
            ia_cfg.reset_stack_fn = [this](AOTCPUState&) { resetGuestStackLocked(); };
            ia_cfg.log_tag = "MALI_AOT_ICD";
            (void)mali_bionic::GuestImageBootstrap::runGuardedInitArray(cpu, ia_cfg);
        }

        // 1. Open Android Vulkan HAL ("vk0") via AOT-translated vk_hal_open (when ELF image is mapped)
        if (mapped_ok && aot_vk_hal_open) {
            uint64_t hmi_va = aot_get_vk_hmi_addr();
            const char* vk0_str = "vk0";
            uint64_t out_dev_va = 0;
            cpu.x[0] = hmi_va;
            cpu.x[1] = reinterpret_cast<uint64_t>(vk0_str);
            cpu.x[2] = reinterpret_cast<uint64_t>(&out_dev_va);
            aot_vk_hal_open(&cpu);
            hwvulkan_device_va = out_dev_va;
        }

        // 2. Query instance version via AOT-translated vkEnumerateInstanceVersion
        if (mapped_ok && aot_vkEnumerateInstanceVersion) {
            uint32_t ver = 0;
            cpu.x[0] = reinterpret_cast<uint64_t>(&ver);
            aot_vkEnumerateInstanceVersion(&cpu);
            if (cpu.x[0] == 0 && ver != 0) {
                aot_queried_api_version = ver;
            }
        }

        // 3. Query /dev/mali0 GPU properties via AOT-translated mali_gpu_props_get
        if (mapped_ok && aot_mali_gpu_props_get) {
            uint64_t kctx_va = IMAGE_BASE + 0x03fff000ULL;
            *reinterpret_cast<uint32_t*>(kctx_va) = 100U;
            uint8_t out_props[512]{};
            cpu.x[0] = kctx_va;
            cpu.x[1] = reinterpret_cast<uint64_t>(out_props);
            aot_mali_gpu_props_get(&cpu);
        }

        // 3b. Initialize libGLES_mali.so .bss global format table via shared GuestImageBootstrap
        if (mapper.base && mali_oracle::get_ddk_profile().has_r54p3_icd_bss_init) {
            const auto* layout = mali_bionic::GuestImageBootstrap::lookupDdkBssLayout("r54p3-");
            mali_bionic::GuestImageBootstrap::seedR54p3FormatTable(
                mapper.base,
                mapper.so_path_loaded.empty() ? 0U : mapper.image_size,
                mapper.image_size,
                layout);
        }

        {
            MaliBionicCrashContext cctx{};
            std::snprintf(cctx.ddk_tag, sizeof(cctx.ddk_tag), "%s", ddk_prof.ddk_tag ? ddk_prof.ddk_tag : "<none>");
            std::snprintf(cctx.so_path, sizeof(cctx.so_path), "%s",
                          mapper.so_path_loaded.empty() ? "<unmapped>" : mapper.so_path_loaded.c_str());
            std::snprintf(cctx.build_id, sizeof(cctx.build_id), "%s",
                          mapper.build_id_hex.empty() ? "<none>" : mapper.build_id_hex.c_str());
            std::snprintf(cctx.expected_build_id, sizeof(cctx.expected_build_id), "%s",
                          ddk_prof.build_id_short ? ddk_prof.build_id_short : "<any>");
            cctx.image_base = IMAGE_BASE;
            cctx.libcpp_base = LIBCPP_IMAGE_BASE;
            cctx.image_mapped = (mapper.base != nullptr) ? 1 : 0;
            cctx.libcpp_mapped = (libcpp_mapper.base != nullptr) ? 1 : 0;
            mali_bionic_set_crash_context(&cctx);
        }

        // Mark initialized = true BEFORE probing Host Vulkan so any re-entrant loader probe
        // into libr54p3_vulkan_icd.so returns immediately instead of deadlocking g_aot_rt.mtx!
        initialized = true;

        return true;
    }
};

extern MaliAotGlobalRuntime g_aot_rt;

// ---- Flexible guest heap allocator (freeing + multi-slab growth) ----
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
// Section 4: Vulkan C ABI Types & ICD Dispatchable Objects
// Standard Vulkan C ABI structs are provided by <vulkan/vulkan.h>.
static_assert(offsetof(VkPhysicalDeviceProperties, limits) == 296,
              "VkPhysicalDeviceProperties::limits must be at byte offset 296 (matching Vulkan C ABI)");
static_assert(sizeof(VkPhysicalDeviceProperties) == 824,
              "VkPhysicalDeviceProperties must be 824 bytes (matching Vulkan C ABI)");

// -8 Byte Offset Handle Sidecar Mechanism for Native r54p3_lifted.o Handles
// Every dispatchable handle allocated by r54p3_lifted.o through our
// VkAllocationCallbacks prefix allocator has 64 bytes reserved immediately
// before `handle` with ((uintptr_t)handle & 0xFFFULL) >= 64 (for align <= 2048):
//   meta[-5] = requested user byte size
//   meta[-4] = raw base allocation pointer passed back to upstream pfnFree
//   meta[-3] = MALI_SIDECAR_MAGIC ("MALISDCR")
//   meta[-2] = sidecar object tag (MALI_SIDECAR_TAG_*)
//   meta[-1] = sidecar pointer (reinterpret_cast<void**>(handle)[-1], offset -8)
constexpr uint64_t MALI_SIDECAR_MAGIC        = 0x4D414C4953444352ULL;
constexpr uint64_t MALI_SIDECAR_TAG_INSTANCE = 0x494E5354414E4345ULL;
constexpr uint64_t MALI_SIDECAR_TAG_PHYSDEV  = 0x5048595344455621ULL;
constexpr uint64_t MALI_SIDECAR_TAG_DEVICE   = 0x4445564943452121ULL;
constexpr uint64_t MALI_SIDECAR_TAG_QUEUE    = 0x5155455545212121ULL;
constexpr uint64_t MALI_SIDECAR_TAG_CMDBUF   = 0x434D444255462121ULL;

