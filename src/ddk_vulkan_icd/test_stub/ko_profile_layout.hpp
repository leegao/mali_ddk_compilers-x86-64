// Declarative per-.ko kernel struct offset descriptor for lifted mali_kbase.ko
// emulation (Knot 6 decomposition of mali_kbase_emu_stub_runtime.cpp).
// Replaces hardcoded husky_r54p1 magic offsets so additional .ko profiles
// (mt6878_r44p1, gs201_r47p0_csf) are registered purely as data tables.
// Every offset below is cross-checked against build/lifted_ko/lifted_mali_kbase_*.ll
// by scripts/verify_ko_profile_layouts.py (registered in CTest).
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
    size_t kbdev_tlstream_enabled_off;
    size_t kbdev_hwaccess_lock_off;
    size_t kbdev_csf_global_iface_off;
    size_t kbdev_csf_pending_kick_queues_off;
    size_t kbdev_csf_pending_kick_lock_off;

    // struct kbase_csf_global_iface and group_info layout
    size_t csf_glb_version_off;
    size_t csf_glb_group_num_off;
    size_t csf_glb_groups_ptr_off;
    size_t csf_group_info_stride;
    size_t csf_group_info_stream_num_off;
    uint32_t csf_max_groups;

    // struct kbase_context field byte offsets
    size_t kctx_kbdev_off;
    size_t kctx_reg_lock_off;
    size_t kctx_mem_partials_off;
    size_t kctx_csf_lock_off;
    size_t kctx_csf_queue_groups_off;
    size_t kctx_csf_queue_list_off;

    // struct kbase_queue_group field byte offsets
    size_t group_kctx_off;
    size_t group_handle_off;
    size_t group_run_state_off;
    size_t group_bound_queues_off;
    size_t group_error_fatal_off;
    size_t group_timer_work_off;

    // struct kbase_queue & struct kbase_va_region field byte offsets
    size_t queue_group_off;
    size_t queue_link_off;
    size_t queue_pending_kick_link_off;
    size_t queue_base_addr_off;
    size_t queue_handle_off;
    size_t queue_csi_index_off;
    size_t queue_bind_state_off;
    size_t queue_kick_state_off;
    size_t vma_region_queue_off;
    size_t vma_region_flags_off;

    // ABI flag: r54p1 kbase_check_alloc_flags takes (kctx, flags); r47p0 takes (flags).
    bool alloc_flags_takes_kctx;
};

// Pixel 8 Pro (Husky) Mali-G715 / Valhall r54p1 (UK 1.38, Android 14 / 6.1.145) layout.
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
    /*kbdev_gpu_va_bits_off=*/10836U,              // 0x2A54
    /*kbdev_gpu_va_bits_alt_off=*/10348U,          // 0x286C (husky_r54p1 kbase_check_alloc_sizes)
    /*kbdev_gpu_id_arch_major_off=*/10472U,        // 0x28E8
    /*kbdev_neural_support_off=*/10494U,           // 0x28FE
    /*kbdev_tlstream_enabled_off=*/10928U,         // 0x2AB0 (kbase_csf_queue_kick)
    /*kbdev_hwaccess_lock_off=*/11512U,            // 0x2CF8 (kbase_ioctl_read_user_page)
    /*kbdev_csf_global_iface_off=*/48888U,         // 0xBEF8
    /*kbdev_csf_pending_kick_queues_off=*/54256U,  // 0xD3F0 (kbase_csf_queue_kick list_head)
    /*kbdev_csf_pending_kick_lock_off=*/54320U,    // 0xD430 (kbase_csf_queue_kick)
    /*csf_glb_version_off=*/0U,
    /*csf_glb_group_num_off=*/8U,
    /*csf_glb_groups_ptr_off=*/32U,                // 0xBEF8 + 0x20 = 0xBF18 (48920)
    /*csf_group_info_stride=*/40U,
    /*csf_group_info_stream_num_off=*/24U,
    /*csf_max_groups=*/8U,
    /*kctx_kbdev_off=*/8U,
    /*kctx_reg_lock_off=*/1440U,                   // 0x5A0 (kbase_mem_flags_change / mem_alloc_ex)
    /*kctx_mem_partials_off=*/36960U,              // 0x9060
    /*kctx_csf_lock_off=*/37528U,                  // 0x9298 (kbase_csf_queue_bind / group_terminate)
    /*kctx_csf_queue_groups_off=*/37560U,          // 0x92B8 (256 pointers -> 0x9AB8)
    /*kctx_csf_queue_list_off=*/39608U,            // 0x9AB8 (kbase_csf_queue_bind)
    /*group_kctx_off=*/0U,                         // 0x00 (kbase_csf_queue_group_terminate)
    /*group_handle_off=*/48U,                      // 0x30 (kbase_csf_queue_bind: group->handle == bind->group_handle)
    /*group_run_state_off=*/136U,                  // 0x88 (kbase_csf_queue_bind / group_terminate)
    /*group_bound_queues_off=*/152U,               // 0x98 (kbase_csf_queue_bind)
    /*group_error_fatal_off=*/464U,                // 0x1D0 (kbase_csf_queue_group_terminate)
    /*group_timer_work_off=*/560U,                 // 0x230 (kbase_csf_queue_group_terminate)
    /*queue_group_off=*/112U,                      // 0x70 (link+48 in kbase_csf_queue_bind)
    /*queue_link_off=*/64U,                        // 0x40 (kbase_csf_queue_bind)
    /*queue_pending_kick_link_off=*/88U,           // 0x58 (kbase_csf_queue_kick)
    /*queue_base_addr_off=*/176U,                  // 0xB0 (link+112 in kbase_csf_queue_bind)
    /*queue_handle_off=*/189U,                     // 0xBD (link+125 in kbase_csf_queue_bind)
    /*queue_csi_index_off=*/190U,                  // 0xBE (link+126 in kbase_csf_queue_bind)
    /*queue_bind_state_off=*/192U,                 // 0xC0 (link+128 in kbase_csf_queue_bind)
    /*queue_kick_state_off=*/192U,                 // 0xC0 (kbase_csf_queue_kick)
    /*vma_region_queue_off=*/56U,                  // 0x38 (kbase_csf_queue_kick)
    /*vma_region_flags_off=*/80U,                  // 0x50 (kbase_csf_queue_kick)
    /*alloc_flags_takes_kctx=*/true,
};

// Profile "mt6878_r44p1" (Note: kernel/mali_kbase_mt6878_r44p1.ko .modinfo is
// Pixel GS201 r47p0-01eac0 UK 1.24, 5.10.189-android13-4-gec816c1a7ace-ab11347974;
// see docs/CSF-Kernel-ABI-Matrix.md).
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
    /*kbdev_gpu_va_bits_off=*/10836U,              // 0x2A54 (kbase_check_alloc_sizes)
    /*kbdev_gpu_va_bits_alt_off=*/10348U,          // 0x286C
    /*kbdev_gpu_id_arch_major_off=*/10960U,        // 0x2AD0 (0x28E8 + 0x1E8)
    /*kbdev_neural_support_off=*/10982U,           // 0x2AE6 (0x28FE + 0x1E8)
    /*kbdev_tlstream_enabled_off=*/11376U,         // 0x2C70 (kbase_csf_queue_kick)
    /*kbdev_hwaccess_lock_off=*/11632U,            // 0x2D70 (kbase_ioctl_read_user_page)
    /*kbdev_csf_global_iface_off=*/49384U,         // 0xC0E8 (kbase_csf_queue_group_create)
    /*kbdev_csf_pending_kick_queues_off=*/53264U,  // 0xD010 (kbase_csf_queue_kick list_head)
    /*kbdev_csf_pending_kick_lock_off=*/53320U,    // 0xD048 (kbase_csf_queue_kick)
    /*csf_glb_version_off=*/0U,
    /*csf_glb_group_num_off=*/24U,                 // +24 -> 49408 (0xC100)
    /*csf_glb_groups_ptr_off=*/40U,                // +40 -> 49424 (0xC110)
    /*csf_group_info_stride=*/56U,                 // 0x38 bytes per kbase_csf_cmd_stream_group_info
    /*csf_group_info_stream_num_off=*/40U,         // +0x28 stream_num within group_info
    /*csf_max_groups=*/8U,
    /*kctx_kbdev_off=*/8U,
    /*kctx_reg_lock_off=*/1304U,                   // 0x518 (kbase_mem_flags_change / mem_alloc_ex)
    /*kctx_mem_partials_off=*/36960U,              // 0x9060
    /*kctx_csf_lock_off=*/37528U,                  // 0x9298
    /*kctx_csf_queue_groups_off=*/37560U,          // 0x92B8
    /*kctx_csf_queue_list_off=*/39608U,            // 0x9AB8
    /*group_kctx_off=*/0U,                         // 0x00
    /*group_handle_off=*/48U,                      // 0x30
    /*group_run_state_off=*/120U,                  // 0x78 (-16 B vs husky_r54p1)
    /*group_bound_queues_off=*/136U,               // 0x88 (-16 B vs husky_r54p1)
    /*group_error_fatal_off=*/400U,                // 0x190 (-64 B vs husky_r54p1)
    /*group_timer_work_off=*/512U,                 // 0x200 (-48 B vs husky_r54p1)
    /*queue_group_off=*/112U,                      // 0x70
    /*queue_link_off=*/64U,                        // 0x40
    /*queue_pending_kick_link_off=*/88U,           // 0x58
    /*queue_base_addr_off=*/176U,                  // 0xB0
    /*queue_handle_off=*/189U,                     // 0xBD
    /*queue_csi_index_off=*/190U,                  // 0xBE
    /*queue_bind_state_off=*/192U,                 // 0xC0
    /*queue_kick_state_off=*/192U,                 // 0xC0
    /*vma_region_queue_off=*/56U,                  // 0x38
    /*vma_region_flags_off=*/80U,                  // 0x50
    /*alloc_flags_takes_kctx=*/false,
};

// Tensor GS201 (Mali-G710 / Valhall Gen 3) r47p0 CSF (UK 1.24, 5.10.198-android13) layout.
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
    /*kbdev_gpu_va_bits_off=*/10836U,              // 0x2A54
    /*kbdev_gpu_va_bits_alt_off=*/10348U,          // 0x286C
    /*kbdev_gpu_id_arch_major_off=*/10960U,        // 0x2AD0
    /*kbdev_neural_support_off=*/10982U,           // 0x2AE6
    /*kbdev_tlstream_enabled_off=*/11376U,         // 0x2C70
    /*kbdev_hwaccess_lock_off=*/11632U,            // 0x2D70
    /*kbdev_csf_global_iface_off=*/49384U,         // 0xC0E8
    /*kbdev_csf_pending_kick_queues_off=*/53264U,  // 0xD010
    /*kbdev_csf_pending_kick_lock_off=*/53320U,    // 0xD048
    /*csf_glb_version_off=*/0U,
    /*csf_glb_group_num_off=*/24U,                 // +24 -> 49408 (0xC100)
    /*csf_glb_groups_ptr_off=*/40U,                // +40 -> 49424 (0xC110)
    /*csf_group_info_stride=*/56U,                 // 0x38 bytes per kbase_csf_cmd_stream_group_info
    /*csf_group_info_stream_num_off=*/40U,         // +0x28 stream_num within group_info
    /*csf_max_groups=*/8U,
    /*kctx_kbdev_off=*/8U,
    /*kctx_reg_lock_off=*/1304U,                   // 0x518
    /*kctx_mem_partials_off=*/36960U,              // 0x9060
    /*kctx_csf_lock_off=*/37528U,                  // 0x9298
    /*kctx_csf_queue_groups_off=*/37560U,          // 0x92B8
    /*kctx_csf_queue_list_off=*/39608U,            // 0x9AB8
    /*group_kctx_off=*/0U,                         // 0x00
    /*group_handle_off=*/48U,                      // 0x30
    /*group_run_state_off=*/120U,                  // 0x78
    /*group_bound_queues_off=*/136U,               // 0x88
    /*group_error_fatal_off=*/400U,                // 0x190
    /*group_timer_work_off=*/512U,                 // 0x200
    /*queue_group_off=*/112U,                      // 0x70
    /*queue_link_off=*/64U,                        // 0x40
    /*queue_pending_kick_link_off=*/88U,           // 0x58
    /*queue_base_addr_off=*/176U,                  // 0xB0
    /*queue_handle_off=*/189U,                     // 0xBD
    /*queue_csi_index_off=*/190U,                  // 0xBE
    /*queue_bind_state_off=*/192U,                 // 0xC0
    /*queue_kick_state_off=*/192U,                 // 0xC0
    /*vma_region_queue_off=*/56U,                  // 0x38
    /*vma_region_flags_off=*/80U,                  // 0x50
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
