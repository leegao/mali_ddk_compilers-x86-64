#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>

#include "elf64_image.hpp"

namespace mali_bionic {

/**
 * Structured GPU hardware profile used to populate the Mali DDK static BSS
 * device discovery and ddebug tables (`gpu_entry`, `ddebug_cfg`, `dev_list`).
 * Keeping this in a plain struct allows future sessions to hydrate it directly
 * from an extracted hardware register file or `KBASE_IOCTL_GET_GPUPROPS` TLV.
 */
struct MaliGpuDeviceProfile {
    uint32_t product_id = 0x10040000U;      // Default: Arm Mali-G615 (Valhall CSF)
    const char *device_name = "Arm Mali-G615";
    const char *device_node = "/dev/mali0";
    uint16_t version_status = 0U;
    uint16_t minor_revision = 0U;
    uint16_t major_revision = 1U;
    uint16_t arch_rev = 0U;
    uint32_t reg_20 = 0x0b080a02U;
    uint32_t reg_24 = 0x0b000002U;
    uint32_t reg_28 = 0x000b080aU;
    uint32_t l2_cache_line_x_slices = 64U;
    uint64_t total_memory_bytes = (8ULL << 30);
    uint16_t core_count = 4U;
    uint32_t valhall_arch_version = 2U;
    uint64_t timestamp_calibration = 10000ULL;
    uint32_t max_workgroup_size = 1024U;
};

/**
 * DDK-release-specific BSS offsets for the static device discovery pointers
 * read by `vkCreateInstance`, `vulkan::physical_device::initialize` (0x97c9e0),
 * `0x1e0a980`, and `0x1e0aa40`. Defaults match Google r54p3 (`libGLES_mali.so`).
 */
struct MaliR54p3BssOffsets {
    uint64_t min_image_size = 0x03150000ULL;
    uint64_t bss_refcount_off = 0x0314d1c0ULL;
    uint64_t bss_gpu_count_off = 0x0314d170ULL;
    uint64_t bss_gpu_tbl_off = 0x0314d178ULL;
    uint64_t bss_kver_major_off = 0x0314d180ULL;
    uint64_t bss_gpu_entry_a_off = 0x0314d190ULL;
    uint64_t bss_ddebug_a_off = 0x0314d1c8ULL;
    uint64_t bss_ddebug_b_off = 0x0314d1f0ULL;
    uint64_t bss_gpu_entry_b_off = 0x0314d9d0ULL;
    // Canonical Google r54p3 libGLES_mali.so GNU Build-ID. When non-empty and
    // img_base holds a mapped ELF image, seedR54p3StaticBss refuses to write
    // hardcoded r54p3 offsets into a different DDK binary.
    const char *expected_gnu_build_id = "6eda07814fe7df7d150afbc006c04e36d2528c21";
    bool require_elf_build_id = false;
};

/** Parses `PRODUCT_ID` (prop_id == 1, 4 bytes) from a kbase GET_GPUPROPS TLV buffer. */
inline bool parseGpuProductIdFromTlv(const uint8_t *tlv, size_t sz, uint32_t &out_product_id) {
    if (!tlv || sz < 4U) return false;
    size_t off = 0;
    while (off + 4U <= sz) {
        uint32_t hdr = 0;
        std::memcpy(&hdr, tlv + off, 4U);
        off += 4U;
        uint32_t prop_id = hdr >> 2;
        uint32_t vlen = 1U << (hdr & 3U);
        if (off + vlen > sz) break;
        if (prop_id == 1U && vlen == 4U) {
            std::memcpy(&out_product_id, tlv + off, 4U);
            return true;
        }
        off += vlen;
    }
    return false;
}

/** Resolves a human-readable Mali GPU name from a known product ID. */
inline const char *gpuNameForProductId(uint32_t product_id) {
    if (product_id == 0x72110000U) return "Arm Mali-G76";
    if (product_id == 0x92020000U) return "Arm Mali-G78";
    if (product_id == 0x10800000U || product_id == 0x10c00000U) return "Arm Immortalis-G925";
    return "Arm Mali-G615";
}

/**
 * Seeds the r54p3 static BSS device discovery and ddebug scratch area inside
 * `img_base` (`img_base + img_sz - 0x10000`). Shared by both `ddk_compiler`
 * and `ddk_vulkan_icd` so neither duplicates the 90-line BSS layout.
 */
inline bool seedR54p3StaticBss(uint8_t *img_base,
                               size_t img_sz,
                               const MaliGpuDeviceProfile &prof,
                               const MaliR54p3BssOffsets &off = MaliR54p3BssOffsets{}) {
    if (!img_base || img_sz < off.min_image_size || img_sz < 0x10000ULL) {
        return false;
    }

    const bool has_elf_magic = (img_sz >= 4U && std::memcmp(img_base, "\x7f""ELF", 4U) == 0);
    if (off.expected_gnu_build_id && off.expected_gnu_build_id[0] != '\0' &&
        (has_elf_magic || off.require_elf_build_id)) {
        std::string actual_build_id;
        const bool ok_id = has_elf_magic &&
                           mali_bionic::elf::readGnuBuildIdFromMemory(
                               std::span<const uint8_t>(img_base, img_sz), actual_build_id);
        if (!ok_id || actual_build_id != off.expected_gnu_build_id) {
            std::fprintf(stderr,
                         "[mali_bss_seed] Refusing to seed r54p3 BSS offsets: guest ELF Build-ID '%s' != expected '%s'\n",
                         ok_id ? actual_build_id.c_str() : "<missing>",
                         off.expected_gnu_build_id);
            return false;
        }
    }

    uint8_t *bss_scratch = img_base + img_sz - 0x10000ULL;
    std::memset(bss_scratch, 0, 0x8000ULL);

    const uint64_t ddebug_cfg_va = reinterpret_cast<uint64_t>(bss_scratch);
    const uint64_t gpu_tbl_va    = reinterpret_cast<uint64_t>(bss_scratch + 0x2000ULL);
    const uint64_t gpu_entry_va  = reinterpret_cast<uint64_t>(bss_scratch + 0x2100ULL);
    const uint64_t dev_list_va   = reinterpret_cast<uint64_t>(bss_scratch + 0x2800ULL);
    char *gpu_name_va            = reinterpret_cast<char *>(bss_scratch + 0x2900ULL);
    char *dev_node_va            = reinterpret_cast<char *>(bss_scratch + 0x2940ULL);
    auto *dev_node_ptr_cell      = reinterpret_cast<uint64_t *>(bss_scratch + 0x2960ULL);
    auto *gpu_name_ptr_cell      = reinterpret_cast<uint64_t *>(bss_scratch + 0x2980ULL);

    const char *name = prof.device_name ? prof.device_name : gpuNameForProductId(prof.product_id);
    std::snprintf(gpu_name_va, 64, "%s", name);
    std::snprintf(dev_node_va, 32, "%s", prof.device_node ? prof.device_node : "/dev/mali0");
    *dev_node_ptr_cell = reinterpret_cast<uint64_t>(dev_node_va);
    *gpu_name_ptr_cell = reinterpret_cast<uint64_t>(gpu_name_va);

    // Populate gpu_entry fields read by vulkan::physical_device::initialize (0x97c9e0), 0x1e0a980, 0x1e0aa40
    *reinterpret_cast<uint64_t *>(gpu_entry_va + 0x00) = reinterpret_cast<uint64_t>(dev_node_ptr_cell);
    *reinterpret_cast<uint64_t *>(gpu_entry_va + 0x08) = reinterpret_cast<uint64_t>(gpu_name_va);
    *reinterpret_cast<uint16_t *>(gpu_entry_va + 0x10) = prof.version_status;
    *reinterpret_cast<uint16_t *>(gpu_entry_va + 0x12) = prof.minor_revision;
    *reinterpret_cast<uint16_t *>(gpu_entry_va + 0x14) = prof.major_revision;
    *reinterpret_cast<uint16_t *>(gpu_entry_va + 0x16) = prof.arch_rev;
    *reinterpret_cast<uint16_t *>(gpu_entry_va + 0x1a) = static_cast<uint16_t>(prof.product_id & 0xFFFFU);
    *reinterpret_cast<uint16_t *>(gpu_entry_va + 0x1c) = static_cast<uint16_t>((prof.product_id >> 16) & 0xFFFFU);
    *reinterpret_cast<uint32_t *>(gpu_entry_va + 0x20) = prof.reg_20;
    *reinterpret_cast<uint32_t *>(gpu_entry_va + 0x24) = prof.reg_24;
    *reinterpret_cast<uint32_t *>(gpu_entry_va + 0x28) = prof.reg_28;
    *reinterpret_cast<uint32_t *>(gpu_entry_va + 0x6c) = prof.l2_cache_line_x_slices;
    *reinterpret_cast<uint32_t *>(gpu_entry_va + 0x70) = prof.max_workgroup_size;
    *reinterpret_cast<uint32_t *>(gpu_entry_va + 0x74) = prof.max_workgroup_size;
    *reinterpret_cast<uint64_t *>(gpu_entry_va + 0x98) = prof.total_memory_bytes;
    *reinterpret_cast<uint16_t *>(gpu_entry_va + 0xa0) = prof.core_count;
    *reinterpret_cast<uint32_t *>(gpu_entry_va + 0x90) = prof.valhall_arch_version;
    for (uint64_t i = 0; i < 8; ++i) {
        reinterpret_cast<uint64_t *>(gpu_tbl_va)[i] = gpu_entry_va;
    }

    // DDK compatibility ranges checked by uku_ddk_compatible (0x1c6b660)
    *reinterpret_cast<uint32_t *>(ddebug_cfg_va + 0xac8) = 1U;
    *reinterpret_cast<uint32_t *>(ddebug_cfg_va + 0xae0) = 0U;
    *reinterpret_cast<uint32_t *>(ddebug_cfg_va + 0xaf8) = 0U;
    *reinterpret_cast<uint32_t *>(ddebug_cfg_va + 0xb10) = 15U;

    // Device discovery list read by vkCreateInstance @ 0x976594 (x27 = *(x8 + 0xc00))
    *reinterpret_cast<uint64_t *>(dev_list_va + 0)  = 1ULL;
    *reinterpret_cast<uint64_t *>(dev_list_va + 8)  = dev_list_va + 16ULL;
    *reinterpret_cast<uint32_t *>(dev_list_va + 16) = 0U;
    *reinterpret_cast<uint64_t *>(ddebug_cfg_va + 0xc00) = dev_list_va;
    *reinterpret_cast<uint64_t *>(ddebug_cfg_va + 0x1020ULL) = prof.timestamp_calibration;

    // String pointer cells read by 0x1e0c090 (+0x1320) and 0x1e0c0c0 (+0x1338)
    *reinterpret_cast<uint64_t *>(ddebug_cfg_va + 0x1320ULL) = reinterpret_cast<uint64_t>(gpu_name_ptr_cell);
    *reinterpret_cast<uint8_t *>(ddebug_cfg_va + 0x1331ULL)  = 1U;
    *reinterpret_cast<uint64_t *>(ddebug_cfg_va + 0x1338ULL) = reinterpret_cast<uint64_t>(gpu_name_ptr_cell);
    *reinterpret_cast<uint8_t *>(ddebug_cfg_va + 0x1349ULL)  = 1U;

    *reinterpret_cast<uint32_t *>(img_base + off.bss_refcount_off)    = 0x10000U;
    *reinterpret_cast<uint64_t *>(img_base + off.bss_gpu_count_off)   = 8ULL;
    *reinterpret_cast<uint64_t *>(img_base + off.bss_gpu_tbl_off)     = gpu_tbl_va;
    *reinterpret_cast<uint32_t *>(img_base + off.bss_kver_major_off)  = 1U;
    *reinterpret_cast<uint64_t *>(img_base + off.bss_gpu_entry_a_off) = gpu_entry_va;
    *reinterpret_cast<uint64_t *>(img_base + off.bss_ddebug_a_off)    = ddebug_cfg_va;
    *reinterpret_cast<uint64_t *>(img_base + off.bss_ddebug_b_off)    = ddebug_cfg_va;
    *reinterpret_cast<uint64_t *>(img_base + off.bss_gpu_entry_b_off) = gpu_entry_va;
    return true;
}

} // namespace mali_bionic
