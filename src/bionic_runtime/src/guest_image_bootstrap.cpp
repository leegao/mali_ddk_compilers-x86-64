#include "guest_image_bootstrap.hpp"
#include "aot_so_profiler.hpp"
#include "leb128.hpp"
#include "driver_image_locator.hpp"
#include "mali_ddk_r54p3_bss_seed.hpp"
#include "plt_dispatch_registry.hpp"
#include "runtime_config.hpp"

#include <csetjmp>
#include <fcntl.h>
#include <cstdio>
#include <cstring>

namespace mali_bionic {

namespace {

constexpr uint64_t kHleTlsdescMagic = mali_bionic::mem::kHleTlsdescMagic;

constexpr MaliDdkBssLayout kKnownDdkBssLayouts[] = {
    {
        "r54p3-",
        0x03150000ULL,
        0x003ff0e0ULL,
        0x03fd0000ULL,
        0x3b48ULL,
        0x0314158cULL,
        0x03141590ULL,
        0x03141594ULL,
        0x031462a0ULL,
        0x0314d170ULL,
        0x0314d178ULL,
        0x0314d180ULL,
        0x0314d190ULL,
        0x0314d1c0ULL,
        0x0314d1c8ULL,
        0x0314d1f0ULL,
        0x0314d9d0ULL,
        0x0313b940ULL,
    },
};

sigjmp_buf g_shared_ia_jmp_buf;
volatile sig_atomic_t g_shared_ia_guard = 0;

void sharedInitArraySigsegvHandler(int /*sig*/) {
    if (g_shared_ia_guard) {
        siglongjmp(g_shared_ia_jmp_buf, 1);
    }
    std::signal(SIGSEGV, SIG_DFL);
    std::raise(SIGSEGV);
}

inline int64_t readSLEB128(const uint8_t *buf, size_t len, size_t &pos) {
    return mali_bionic::readSleb128(buf, len, pos);
}

} // namespace

bool GuestImageBootstrap::seedMaliStaticBss(uint8_t *img_base,
                                            size_t img_sz,
                                            uint64_t image_base_va,
                                            uint64_t page_shift_va,
                                            const MaliDdkBssLayout *layout,
                                            const MaliKbaseBackendOps *kbase_ops,
                                            uint32_t default_product_id) {
    uint64_t ps_addr = page_shift_va;
    if (ps_addr == 0 && layout && layout->kbase_page_shift_off != 0) {
        ps_addr = image_base_va + layout->kbase_page_shift_off;
    }
    if (ps_addr >= image_base_va && ps_addr + 4 <= image_base_va + img_sz) {
        *reinterpret_cast<uint32_t *>(ps_addr) = 12U;
    }
    if (!img_base || !layout || img_sz < layout->min_image_size) {
        return false;
    }

    MaliGpuDeviceProfile gpu_prof{};
    gpu_prof.product_id = default_product_id;
    if (kbase_ops && kbase_ops->open_mali && kbase_ops->ioctl_mali && kbase_ops->close_mali) {
        int mfd = kbase_ops->open_mali("/dev/mali0", O_RDWR, 0);
        if (mfd >= 0) {
            uint8_t tlv[2048]{};
            struct { uint64_t buffer; uint32_t size; uint32_t flags; } gp{
                reinterpret_cast<uint64_t>(tlv), sizeof(tlv), 0};
            int sz = kbase_ops->ioctl_mali(mfd, 0xc0108003UL /* KBASE_IOCTL_GET_GPUPROPS */, &gp);
            if (sz > 0 && sz <= static_cast<int>(sizeof(tlv))) {
                parseGpuProductIdFromTlv(tlv, static_cast<size_t>(sz), gpu_prof.product_id);
            }
            kbase_ops->close_mali(mfd);
        }
    }
    gpu_prof.device_name = gpuNameForProductId(gpu_prof.product_id);

    MaliR54p3BssOffsets bss_off{};
    bss_off.min_image_size      = layout->min_image_size;
    bss_off.bss_refcount_off    = layout->ddebug_magic_off;
    bss_off.bss_gpu_count_off   = layout->gpu_count_off;
    bss_off.bss_gpu_tbl_off     = layout->gpu_tbl_ptr_off;
    bss_off.bss_kver_major_off  = layout->gpu_ready_flag_off;
    bss_off.bss_gpu_entry_a_off = layout->gpu_entry_ptr_off;
    bss_off.bss_ddebug_a_off    = layout->ddebug_cfg_ptr1_off;
    bss_off.bss_ddebug_b_off    = layout->ddebug_cfg_ptr2_off;
    bss_off.bss_gpu_entry_b_off = layout->gpu_entry_alias_off;
    return seedR54p3StaticBss(img_base, img_sz, gpu_prof, bss_off);
}

size_t GuestImageBootstrap::populatePltSlotTable(
    const char *const *slot_names,
    size_t slot_count,
    const std::unordered_map<std::string, PltSlotFn> &symbol_map,
    PltSlotFn *out_table,
    const PltSlotFn *unhandled_defaults,
    std::unordered_map<std::string, uint64_t> *out_index_by_name) {
    PltDispatchRegistry::global().bindSlotNames(slot_names, slot_count);
    size_t bound = 0;
    for (size_t i = 0; i < slot_count; ++i) {
        if (out_index_by_name && slot_names[i]) {
            (*out_index_by_name)[slot_names[i]] = static_cast<uint64_t>(i);
        }
        auto it = slot_names[i] ? symbol_map.find(slot_names[i]) : symbol_map.end();
        if (it != symbol_map.end() && it->second != nullptr) {
            if (out_table) out_table[i] = it->second;
            ++bound;
        } else if (out_table && unhandled_defaults) {
            out_table[i] = unhandled_defaults[i];
        }
    }
    return bound;
}

volatile sig_atomic_t *GuestImageBootstrap::initArrayGuardFlag() {
    return &g_shared_ia_guard;
}

std::string GuestImageBootstrap::detectMaliDdkRelease(const std::vector<uint8_t> &elf_bytes) {
    const uint8_t *d = elf_bytes.data();
    const size_t n = elf_bytes.size();
    for (size_t i = 0; i + 12 < n; ++i) {
        if (d[i] == 'r' &&
            d[i + 1] >= '3' && d[i + 1] <= '6' &&
            d[i + 2] >= '0' && d[i + 2] <= '9' &&
            d[i + 3] == 'p' &&
            d[i + 4] >= '0' && d[i + 4] <= '9' &&
            d[i + 5] == '-') {
            // Reject matches embedded in a longer identifier/path (e.g.
            // ".../r44p1-..." or "xr54p3-..."), but accept quoted version
            // strings such as "r44p1-01eac0" (prev='"') found in MTK DDKs,
            // which a {0, ' ', ':'} whitelist missed entirely.
            if (i > 0) {
                const uint8_t prev = d[i - 1];
                const bool prev_is_word = (prev >= 'A' && prev <= 'Z') ||
                                          (prev >= 'a' && prev <= 'z') ||
                                          (prev >= '0' && prev <= '9') ||
                                          prev == '_' || prev == '/' || prev == '.' || prev == '-';
                if (prev_is_word) continue;
            }
            size_t end = i + 6;
            while (end < n && end < i + 24 &&
                   ((d[end] >= '0' && d[end] <= '9') ||
                    (d[end] >= 'a' && d[end] <= 'z') ||
                    (d[end] >= 'A' && d[end] <= 'Z'))) {
                end++;
            }
            if (end >= i + 10) {
                return std::string(reinterpret_cast<const char *>(d + i), end - i);
            }
        }
    }
    return std::string();
}

const MaliDdkBssLayout *GuestImageBootstrap::lookupDdkBssLayout(const std::string &release) {
    for (const auto &layout : kKnownDdkBssLayouts) {
        if (release.rfind(layout.release_prefix, 0) == 0) {
            return &layout;
        }
    }
    return nullptr;
}

bool GuestImageBootstrap::verifyGuestBuildId(const char *so_path,
                                             const char *expected_prefix,
                                             bool allow_mismatch,
                                             std::string *out_actual_bid,
                                             std::string *out_err) {
    std::string actual;
    if (so_path && so_path[0]) {
        mali_bionic::oracle::read_elf_gnu_build_id_from_file(so_path, actual);
    }
    if (out_actual_bid) *out_actual_bid = actual;
    if (!expected_prefix || !expected_prefix[0]) return true;
    const bool env_allow = RuntimeConfig::cached().allow_build_id_mismatch;
    if (allow_mismatch || env_allow) return true;
    if (mali_bionic::oracle::build_id_matches(actual, expected_prefix)) return true;
    if (out_err) {
        *out_err = std::string("[GuestImageBootstrap] ELF Build-ID mismatch for '") +
                   (so_path ? so_path : "<null>") + "': got '" +
                   (actual.empty() ? "<none>" : actual) + "', expected prefix '" +
                   expected_prefix + "' (set MALI_AOT_ALLOW_BUILD_ID_MISMATCH=1 to override).";
    }
    return false;
}

uint32_t GuestImageBootstrap::applyTlsDescRelocations(void *mapped,
                                                      size_t img_sz,
                                                      const std::vector<uint8_t> &raw_elf,
                                                      uint64_t tls_data_base_offset) {
    if (!mapped || raw_elf.size() < 64) return 0;
    const uint8_t *e = raw_elf.data();
    uint64_t shoff = 0;
    uint16_t shentsize = 0, shnum = 0;
    std::memcpy(&shoff, e + 40, 8);
    std::memcpy(&shentsize, e + 58, 2);
    std::memcpy(&shnum, e + 60, 2);
    if (!shoff || !shentsize || !shnum || shoff + static_cast<uint64_t>(shentsize) * shnum > raw_elf.size()) {
        return 0;
    }
    uint32_t applied = 0;
    uint8_t *base = static_cast<uint8_t *>(mapped);
    for (uint16_t i = 0; i < shnum; ++i) {
        const uint8_t *sh = e + shoff + static_cast<size_t>(i) * shentsize;
        uint32_t sh_type = 0;
        uint64_t sh_offset = 0, sh_size = 0;
        std::memcpy(&sh_type, sh + 4, 4);
        std::memcpy(&sh_offset, sh + 24, 8);
        std::memcpy(&sh_size, sh + 32, 8);
        if (sh_offset + sh_size > raw_elf.size()) continue;
        if (sh_type == 4U /* SHT_RELA */) {
            for (size_t p = sh_offset; p + 24 <= sh_offset + sh_size; p += 24) {
                uint64_t r_offset = 0, r_info = 0;
                int64_t r_addend = 0;
                std::memcpy(&r_offset, e + p, 8);
                std::memcpy(&r_info, e + p + 8, 8);
                std::memcpy(&r_addend, e + p + 16, 8);
                uint32_t r_type = static_cast<uint32_t>(r_info & 0xFFFFFFFFU);
                if (r_type == 1031U /* R_AARCH64_TLSDESC */ && r_offset + 16 <= img_sz) {
                    auto *slot = reinterpret_cast<uint64_t *>(base + r_offset);
                    slot[0] = kHleTlsdescMagic;
                    slot[1] = tls_data_base_offset + static_cast<uint64_t>(r_addend);
                    applied++;
                }
            }
        } else if (sh_type == 0x60000002U /* SHT_ANDROID_RELA */ && sh_size > 4 &&
                   std::memcmp(e + sh_offset, "APS2", 4) == 0) {
            const uint8_t *aps2 = e + sh_offset;
            size_t pos = 4;
            int64_t total = readSLEB128(aps2, sh_size, pos);
            int64_t cur_off = readSLEB128(aps2, sh_size, pos);
            int64_t cur_addend = 0;
            int64_t done = 0;
            while (done < total && pos < sh_size) {
                int64_t gsize = readSLEB128(aps2, sh_size, pos);
                int64_t gflags = readSLEB128(aps2, sh_size, pos);
                int64_t goff_delta = (gflags & 2) ? readSLEB128(aps2, sh_size, pos) : 0;
                int64_t ginfo = (gflags & 1) ? readSLEB128(aps2, sh_size, pos) : 0;
                if ((gflags & 8) && (gflags & 4)) cur_addend += readSLEB128(aps2, sh_size, pos);
                if (!(gflags & 8)) cur_addend = 0;
                for (int64_t g = 0; g < gsize && done < total; ++g, ++done) {
                    cur_off += (gflags & 2) ? goff_delta : readSLEB128(aps2, sh_size, pos);
                    uint64_t r_info = (gflags & 1) ? static_cast<uint64_t>(ginfo)
                                                   : static_cast<uint64_t>(readSLEB128(aps2, sh_size, pos));
                    if ((gflags & 8) && !(gflags & 4)) cur_addend += readSLEB128(aps2, sh_size, pos);
                    uint32_t r_type = static_cast<uint32_t>(r_info & 0xFFFFFFFFU);
                    if (r_type == 1031U && cur_off >= 0 && static_cast<uint64_t>(cur_off) + 16 <= img_sz) {
                        auto *slot = reinterpret_cast<uint64_t *>(base + static_cast<uint64_t>(cur_off));
                        slot[0] = kHleTlsdescMagic;
                        slot[1] = tls_data_base_offset + static_cast<uint64_t>(cur_addend);
                        applied++;
                    }
                }
            }
        }
    }
    return applied;
}

uint32_t GuestImageBootstrap::rebaseRelativeDataSlots(void *mapped,
                                                      size_t img_sz,
                                                      uint64_t base_va,
                                                      const std::set<uint64_t> &slots) {
    uint8_t *bytes = static_cast<uint8_t *>(mapped);
    uint32_t rebased = 0;
    for (uint64_t slot : slots) {
        if (slot + 8 > img_sz) continue;
        uint64_t val = 0;
        std::memcpy(&val, bytes + slot, sizeof(val));
        if (val != 0 && val < base_va) {
            val += base_va;
            std::memcpy(bytes + slot, &val, sizeof(val));
            rebased++;
        }
    }
    return rebased;
}

void GuestImageBootstrap::seedR54p3FormatTable(uint8_t *img_base,
                                               size_t img_sz,
                                               size_t map_sz,
                                               const MaliDdkBssLayout *layout) {
    if (!img_base || !layout) return;
    const size_t kFormatTableBytes = static_cast<size_t>(layout->fmt_table_bytes);
    constexpr size_t kFormatStride = 56ULL;
    const size_t kFormatCount = kFormatTableBytes / kFormatStride;
    if (map_sz < layout->fmt_dst_scratch + kFormatTableBytes) return;

    uint8_t *cfg_blob = img_base + layout->fmt_dst_scratch;
    if (img_sz >= layout->fmt_rodata_src + kFormatTableBytes) {
        std::memcpy(cfg_blob, img_base + layout->fmt_rodata_src, kFormatTableBytes);
        uint32_t max_bw = *reinterpret_cast<uint32_t *>(img_base + layout->fmt_max_bw_off);
        if (max_bw == 0U) {
            max_bw = 8192U;
            *reinterpret_cast<uint32_t *>(img_base + layout->fmt_max_bw_off) = max_bw;
        }
        if (*reinterpret_cast<uint32_t *>(img_base + layout->fmt_max_bh_off) == 0U) {
            *reinterpret_cast<uint32_t *>(img_base + layout->fmt_max_bh_off) = 4096U;
        }
        if (*reinterpret_cast<uint32_t *>(img_base + layout->fmt_max_layers_off) == 0U) {
            *reinterpret_cast<uint32_t *>(img_base + layout->fmt_max_layers_off) = 16U;
        }
        for (size_t idx = 0; idx < kFormatCount; ++idx) {
            int8_t *sc_byte = reinterpret_cast<int8_t *>(cfg_blob + idx * kFormatStride + 32);
            if (*sc_byte < 0) {
                uint32_t bpp = static_cast<uint8_t>(*sc_byte) & 0x7FU;
                uint32_t mask = (max_bw >= (bpp << 9)) ? 5U : 1U;
                if (max_bw >= (bpp << 10)) mask |= 0x08U;
                if (max_bw >= (bpp << 11)) mask |= 0x10U;
                *reinterpret_cast<uint8_t *>(sc_byte) = static_cast<uint8_t>(mask);
            }
        }
    }
    cfg_blob[704] = static_cast<uint8_t>(cfg_blob[704] | 0x0FU);
    cfg_blob[7368] = static_cast<uint8_t>(cfg_blob[7368] | 0x0FU);
    *reinterpret_cast<uint64_t *>(img_base + layout->fmt_table_ptr_off) = reinterpret_cast<uint64_t>(cfg_blob);
}

InitArrayRunResult GuestImageBootstrap::runGuardedInitArray(AOTCPUState &cpu, const InitArrayRunConfig &cfg) {
    InitArrayRunResult res{};
    const RuntimeConfig rcfg = RuntimeConfig::cached();
    if (rcfg.skip_init_array) {
        res.total = static_cast<uint32_t>(cfg.driver_entry_count);
        res.skipped_by_env = true;
        return res;
    }

    uint64_t effective_count = cfg.run_driver ? cfg.driver_entry_count : 0ULL;
    if (rcfg.init_array_limit < effective_count) {
        effective_count = rcfg.init_array_limit;
    }
    res.total = static_cast<uint32_t>(effective_count);

    if (!cfg.run_libcpp && effective_count == 0) {
        return res;
    }

    struct sigaction sa_new{}, sa_old{};
    sa_new.sa_handler = &sharedInitArraySigsegvHandler;
    sa_new.sa_flags = SA_NODEFER;
    sigemptyset(&sa_new.sa_mask);
    g_shared_ia_guard = 0;
    sigaction(SIGSEGV, &sa_new, &sa_old);

    if (cfg.run_libcpp && cfg.run_libcpp_fn) {
        if (cfg.reset_stack_fn) cfg.reset_stack_fn(cpu);
        volatile uint32_t saved_depth = aot_so_get_stack_depth();
        g_shared_ia_guard = 1;
        if (sigsetjmp(g_shared_ia_jmp_buf, 1) == 0) {
            cfg.run_libcpp_fn(&cpu);
            g_shared_ia_guard = 0;
        } else {
            g_shared_ia_guard = 0;
            aot_so_unwind_to_depth(saved_depth);
        }
    }

    volatile uint32_t ia_ok = 0;
    volatile uint32_t ia_skip = 0;
    for (volatile uint64_t i = 0; i < effective_count; ) {
        if (cfg.reset_stack_fn) cfg.reset_stack_fn(cpu);
        volatile uint32_t saved_depth = aot_so_get_stack_depth();
        g_shared_ia_guard = 1;
        if (sigsetjmp(g_shared_ia_jmp_buf, 1) == 0) {
            if (cfg.run_driver_entry_fn) cfg.run_driver_entry_fn(&cpu, i);
            g_shared_ia_guard = 0;
            uint32_t ok = ia_ok;
            ia_ok = ok + 1U;
        } else {
            g_shared_ia_guard = 0;
            aot_so_unwind_to_depth(saved_depth);
            uint32_t sk = ia_skip;
            ia_skip = sk + 1U;
            if (rcfg.trace_init_array) {
                std::fprintf(stderr, "[%s] DT_INIT_ARRAY[%llu/%llu] skipped (unresolved Android GOT/TLS)\n",
                             cfg.log_tag ? cfg.log_tag : "MALI_AOT",
                             static_cast<unsigned long long>(i),
                             static_cast<unsigned long long>(effective_count));
            }
        }
        uint64_t nxt = i + 1ULL;
        i = nxt;
    }

    sigaction(SIGSEGV, &sa_old, nullptr);
    res.succeeded = ia_ok;
    res.skipped = ia_skip;
    if (rcfg.trace_init_array || rcfg.icd_log) {
        std::fprintf(stderr, "[%s] DT_INIT_ARRAY complete: %u/%u succeeded, %u skipped\n",
                     cfg.log_tag ? cfg.log_tag : "MALI_AOT",
                     res.succeeded, res.total, res.skipped);
    }
    return res;
}

} // namespace mali_bionic
