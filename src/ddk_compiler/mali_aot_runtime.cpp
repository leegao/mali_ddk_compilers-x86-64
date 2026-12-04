#include "compiler_runtime_state.hpp"
#include "mali_aot_runtime.hpp"
#include "mali_guest_image_mapper.hpp"
#include "driver_image_locator.hpp"
#include "embedded_guest_image.hpp"
#include "guest_heap_allocator.hpp"
#include "ddk_profile.hpp"
#include "generated/mali_vk_dispatch_table_autogen.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>

MaliThreadGuestContext::~MaliThreadGuestContext() {
    if (stack_mem && stack_mem != reinterpret_cast<uint8_t*>(MAP_FAILED)) {
        munmap(stack_mem, stack_size);
        stack_mem = nullptr;
    }
    if (tls_mem && tls_mem != reinterpret_cast<uint8_t*>(MAP_FAILED)) {
        munmap(tls_mem, 4096);
        tls_mem = nullptr;
    }
}

void MaliThreadGuestContext::ensureAllocated(uint64_t tpidr_fallback) {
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

uint64_t MaliAotGlobalRuntime::lookupDispatchEntryRva(const char* name) const {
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

void MaliAotGlobalRuntime::resetGuestStackLocked() {
    if (stack_mem) {
        cpu.sp    = reinterpret_cast<uint64_t>(stack_mem + stack_size - 0x10000);
        cpu.x[29] = cpu.sp;
    }
}

uint64_t MaliAotGlobalRuntime::invokeLiftedVkByRva(uint64_t rva,
                                                   uint64_t x0, uint64_t x1,
                                                   uint64_t x2, uint64_t x3,
                                                   uint64_t x4, uint64_t x5,
                                                   uint64_t x6, uint64_t x7) {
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

uint64_t MaliAotGlobalRuntime::invokeLiftedVkDirect(const char* name,
                                                    uint64_t x0, uint64_t x1,
                                                    uint64_t x2, uint64_t x3,
                                                    uint64_t x4, uint64_t x5,
                                                    uint64_t x6, uint64_t x7) {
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

uint64_t MaliAotGlobalRuntime::invokeLiftedVkByName(const char* name,
                                                    uint64_t x0, uint64_t x1,
                                                    uint64_t x2, uint64_t x3,
                                                    uint64_t x4, uint64_t x5,
                                                    uint64_t x6, uint64_t x7) {
    uint64_t rva = lookupDispatchEntryRva(name);
    if (!rva) return static_cast<uint64_t>(-3LL);
    return invokeLiftedVkByRva(rva, x0, x1, x2, x3, x4, x5, x6, x7);
}

bool MaliAotGlobalRuntime::ensureInitialized() {
    std::lock_guard<std::mutex> lock(mtx);
    if (initialized) return true;

    mali_init_plt_tables();

    const auto self_dirs = mali_bionic::oracle::resolve_self_dirs(
        reinterpret_cast<const void*>(&mali_aot_icd_onload));

    const auto rcfg_libcpp = mali_bionic::RuntimeConfig::cached();
    const char* env_libcpp = rcfg_libcpp.libcpp_so_path.empty() ? nullptr : rcfg_libcpp.libcpp_so_path.c_str();
    const bool has_env_libcpp = (env_libcpp && env_libcpp[0]);
    bool libcpp_mapped = false;
    if (!has_env_libcpp && mali_bionic::oracle::has_embedded_libcpp_image()) {
        std::string emb_err;
        const auto emb_view = mali_bionic::oracle::get_embedded_libcpp_image();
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
        const auto libcpp_cands = mali_bionic::oracle::build_libcpp_candidates(env_libcpp, self_dirs);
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

    const auto& ddk_prof = mali_bionic::oracle::get_ddk_profile();
    const auto rcfg_drv = mali_bionic::RuntimeConfig::cached();
    const bool allow_mismatch = rcfg_drv.allow_build_id_mismatch;
    const char* env_ddk_lib = rcfg_drv.driver_so_path.empty() ? nullptr : rcfg_drv.driver_so_path.c_str();
    const char* env_driver_so = nullptr;
    const bool has_env_driver = (env_ddk_lib && env_ddk_lib[0]) || (env_driver_so && env_driver_so[0]);

    volatile bool mapped_ok = false;
    if (!has_env_driver && mali_bionic::oracle::has_embedded_driver_image()) {
        const auto emb_view = mali_bionic::oracle::get_embedded_driver_image();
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

    mali_bionic::oracle::DriverResolveResult resolve_res;
    if (!mapped_ok) {
        resolve_res = mali_bionic::oracle::resolve_driver_image(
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
        const char* allow_synth_env = mali_bionic::RuntimeConfig::cached().allow_synth_fallback ? "1" : nullptr;
        const bool allow_synth = (allow_synth_env && allow_synth_env[0] && allow_synth_env[0] != '0');
        if (!allow_synth || resolve_res.explicit_env_used || !resolve_res.mismatched_candidates.empty()) {
            std::fprintf(stderr, "%s", resolve_res.error_message.c_str());
            return false;
        }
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

    if (!guest_heap.init(GuestHeapAllocator::kDefaultBaseAddr, GuestHeapAllocator::kDefaultSlabSize)) {
        std::fprintf(stderr, "[MALI_ICD] Failed to initialize guest heap at 0x800000000.\n");
        return false;
    }

    {
        const auto* bss_layout = ddk_prof.has_r54p3_icd_bss_init
            ? mali_bionic::GuestImageBootstrap::lookupDdkBssLayout("r54p3-")
            : nullptr;
        static const MaliKbaseBackendOps kCompilerKbaseOps = []() {
            MaliKbaseBackendOps ops{};
            ops.open_mali = [](const char* p, int flags, mode_t) {
                const auto* b = mali_compiler_active_kbase_ops(); return (b && b->open_mali) ? b->open_mali(p, flags, 0) : -1;
            };
            ops.close_mali = [](int fd) { const auto* b = mali_compiler_active_kbase_ops(); return (b && b->close_mali) ? b->close_mali(fd) : -1; };
            ops.ioctl_mali = [](int fd, unsigned long req, void* arg) {
                const auto* b = mali_compiler_active_kbase_ops(); return (b && b->ioctl_mali) ? b->ioctl_mali(fd, req, arg) : -1;
            };
            return ops;
        }();
        mali_bionic::GuestImageBootstrap::seedMaliStaticBss(
            mapper.base, mapper.image_size, IMAGE_BASE,
            aot_get_kbase_page_shift_addr(), bss_layout, &kCompilerKbaseOps, 0xB883U);
    }

    auto blobs = mapper.findEmbeddedMBS2Blobs();
    if (!blobs.empty()) {
        template_mbs2_len = std::min<uint32_t>(sizeof(template_mbs2), blobs[0].second);
        std::memcpy(template_mbs2, blobs[0].first, template_mbs2_len);
    }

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

    if (mapped_ok && aot_vkEnumerateInstanceVersion) {
        uint32_t ver = 0;
        cpu.x[0] = reinterpret_cast<uint64_t>(&ver);
        aot_vkEnumerateInstanceVersion(&cpu);
        if (cpu.x[0] == 0 && ver != 0) {
            aot_queried_api_version = ver;
        }
    }

    if (mapped_ok && aot_mali_gpu_props_get) {
        uint64_t kctx_va = IMAGE_BASE + 0x03fff000ULL;
        *reinterpret_cast<uint32_t*>(kctx_va) = 100U;
        uint8_t out_props[512]{};
        cpu.x[0] = kctx_va;
        cpu.x[1] = reinterpret_cast<uint64_t>(out_props);
        aot_mali_gpu_props_get(&cpu);
    }

    if (mapper.base && mali_bionic::oracle::get_ddk_profile().has_r54p3_icd_bss_init) {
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

    initialized = true;
    return true;
}
