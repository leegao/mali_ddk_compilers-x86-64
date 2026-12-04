// Declarative per-.ko kernel struct offset descriptor for lifted mali_kbase.ko
// emulation (Knot 6 decomposition of mali_kbase_emu_stub_runtime.cpp).
// Replaces hardcoded husky_r54p1 magic offsets so additional .ko profiles
// (mt6878_r44p1, gs201_r47p0_csf) are registered purely as data tables.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace mali_bionic::kbase_stub {

struct KbaseProfileLayout {
    const char* profile_name;
    uint32_t api_major;
    uint32_t api_minor;
    uint32_t gpu_va_bits;
    uint16_t gpu_id_arch_major;
    uint8_t  neural_support;

    // struct kbase_file field indices (uint64_t slots)
    size_t kfile_kbdev_slot;
    size_t kfile_filp_slot;
    size_t kfile_kctx_slot;
    size_t kfile_api_ver_slot;
    size_t kfile_setup_state_slot;
    uint64_t kfile_setup_complete_val;

    // struct kbase_device field byte offsets (verified from lifted .ko IR)
    size_t kbdev_gpu_va_bits_off;
    size_t kbdev_gpu_va_bits_alt_off;
    size_t kbdev_gpu_id_arch_major_off;
    size_t kbdev_neural_support_off;
    size_t kbdev_csf_global_iface_off;

    // struct kbase_csf_global_iface and group_info layout
    size_t csf_glb_version_off;
    size_t csf_glb_group_num_off;
    size_t csf_glb_groups_ptr_off;
    size_t csf_group_info_stride;
    size_t csf_group_info_stream_num_off;
    uint32_t csf_max_groups;

    // struct kbase_context field byte offsets
    size_t kctx_kbdev_off;

    // ABI flag: r54p1 kbase_check_alloc_flags takes (kctx, flags); r44p1/r47p0 takes (flags).
    bool alloc_flags_takes_kctx;
};

// Pixel 8 Pro (Husky) Mali-G715 / Valhall r54p1 kernel module layout.
inline constexpr KbaseProfileLayout kHuskyR54p1Layout{
    /*profile_name=*/"husky_r54p1",
    /*api_major=*/1U,
    /*api_minor=*/21U,
    /*gpu_va_bits=*/48U,
    /*gpu_id_arch_major=*/11U,
    /*neural_support=*/1U,
    /*kfile_kbdev_slot=*/0,
    /*kfile_filp_slot=*/1,
    /*kfile_kctx_slot=*/2,
    /*kfile_api_ver_slot=*/3,
    /*kfile_setup_state_slot=*/4,
    /*kfile_setup_complete_val=*/4ULL,
    /*kbdev_gpu_va_bits_off=*/10836U,       // 0x2A54
    /*kbdev_gpu_va_bits_alt_off=*/10348U,   // 0x286C (husky_r54p1 kbase_check_alloc_sizes)
    /*kbdev_gpu_id_arch_major_off=*/10472U, // 0x28E8
    /*kbdev_neural_support_off=*/10494U,    // 0x28FE
    /*kbdev_csf_global_iface_off=*/48888U,  // 0xBEF8
    /*csf_glb_version_off=*/0U,
    /*csf_glb_group_num_off=*/8U,
    /*csf_glb_groups_ptr_off=*/32U,
    /*csf_group_info_stride=*/40U,
    /*csf_group_info_stream_num_off=*/24U,
    /*csf_max_groups=*/8U,
    /*kctx_kbdev_off=*/8U,
    /*alloc_flags_takes_kctx=*/true,
};

// MediaTek MT6878 (Mali-G615 / Valhall Gen 4) r44p1 kernel module layout.
// Verified against lifted_mali_kbase_mt6878_r44p1.ll: gpu_props fields are
// shifted by +488 bytes (+0x1E8) relative to husky_r54p1 (va_bits at 0x2A54).
inline constexpr KbaseProfileLayout kMt6878R44p1Layout{
    /*profile_name=*/"mt6878_r44p1",
    /*api_major=*/1U,
    /*api_minor=*/18U,
    /*gpu_va_bits=*/48U,
    /*gpu_id_arch_major=*/10U,
    /*neural_support=*/0U,
    /*kfile_kbdev_slot=*/0,
    /*kfile_filp_slot=*/1,
    /*kfile_kctx_slot=*/2,
    /*kfile_api_ver_slot=*/3,
    /*kfile_setup_state_slot=*/4,
    /*kfile_setup_complete_val=*/4ULL,
    /*kbdev_gpu_va_bits_off=*/10836U,       // 0x2A54 (mt6878_r44p1 kbase_check_alloc_sizes)
    /*kbdev_gpu_va_bits_alt_off=*/10348U,   // 0x286C
    /*kbdev_gpu_id_arch_major_off=*/10960U, // 0x2AD0 (0x28E8 + 0x1E8)
    /*kbdev_neural_support_off=*/10982U,    // 0x2AE6 (0x28FE + 0x1E8)
    /*kbdev_csf_global_iface_off=*/49384U,  // 0xC0E8 (verified in lifted kbase_csf_queue_group_create)
    /*csf_glb_version_off=*/0U,
    /*csf_glb_group_num_off=*/24U,          // +24 -> 49408 (0xC100)
    /*csf_glb_groups_ptr_off=*/40U,         // +40 -> 49424 (0xC110)
    /*csf_group_info_stride=*/56U,          // 0x38 bytes per kbase_csf_cmd_stream_group_info
    /*csf_group_info_stream_num_off=*/40U,  // +0x28 stream_num within group_info
    /*csf_max_groups=*/8U,
    /*kctx_kbdev_off=*/8U,
    /*alloc_flags_takes_kctx=*/false,
};

// Tensor GS201 (Mali-G710 / Valhall Gen 3) r47p0 CSF kernel module layout.
// Verified against lifted_mali_kbase_gs201_r47p0_csf_5_10_198.ll.
inline constexpr KbaseProfileLayout kGs201R47p0CsfLayout{
    /*profile_name=*/"gs201_r47p0_csf",
    /*api_major=*/1U,
    /*api_minor=*/19U,
    /*gpu_va_bits=*/48U,
    /*gpu_id_arch_major=*/10U,
    /*neural_support=*/0U,
    /*kfile_kbdev_slot=*/0,
    /*kfile_filp_slot=*/1,
    /*kfile_kctx_slot=*/2,
    /*kfile_api_ver_slot=*/3,
    /*kfile_setup_state_slot=*/4,
    /*kfile_setup_complete_val=*/4ULL,
    /*kbdev_gpu_va_bits_off=*/10836U,       // 0x2A54
    /*kbdev_gpu_va_bits_alt_off=*/10348U,   // 0x286C
    /*kbdev_gpu_id_arch_major_off=*/10960U, // 0x2AD0
    /*kbdev_neural_support_off=*/10982U,    // 0x2AE6
    /*kbdev_csf_global_iface_off=*/49384U,  // 0xC0E8 (verified in lifted kbase_csf_queue_group_create)
    /*csf_glb_version_off=*/0U,
    /*csf_glb_group_num_off=*/24U,          // +24 -> 49408 (0xC100)
    /*csf_glb_groups_ptr_off=*/40U,         // +40 -> 49424 (0xC110)
    /*csf_group_info_stride=*/56U,          // 0x38 bytes per kbase_csf_cmd_stream_group_info
    /*csf_group_info_stream_num_off=*/40U,  // +0x28 stream_num within group_info
    /*csf_max_groups=*/8U,
    /*kctx_kbdev_off=*/8U,
    /*alloc_flags_takes_kctx=*/false,
};

inline constexpr const KbaseProfileLayout* kRegisteredProfiles[] = {
    &kHuskyR54p1Layout,
    &kMt6878R44p1Layout,
    &kGs201R47p0CsfLayout,
};

inline const KbaseProfileLayout* findKbaseProfileLayout(std::string_view name) {
    for (const KbaseProfileLayout* p : kRegisteredProfiles) {
        if (name == p->profile_name) {
            return p;
        }
    }
    return nullptr;
}

} // namespace mali_bionic::kbase_stub
