// Declarative per-.ko kernel struct offset descriptor for lifted mali_kbase.ko
// emulation (Knot 6 decomposition of mali_kbase_emu_stub_runtime.cpp).
// Replaces hardcoded husky_r54p1 magic offsets so additional .ko profiles
// (e.g. mt6878_r44p1, gs201_r47p0) can be added as data tables.
#pragma once

#include <cstddef>
#include <cstdint>

namespace mali_kbase_stub {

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

    // struct kbase_device field byte offsets
    size_t kbdev_gpu_va_bits_off;
    size_t kbdev_gpu_va_bits_alt_off;
    size_t kbdev_gpu_id_arch_major_off;
    size_t kbdev_neural_support_off;

    // struct kbase_context field byte offsets
    size_t kctx_kbdev_off;
};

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
    /*kbdev_gpu_va_bits_off=*/0xBEF8U,
    /*kbdev_gpu_va_bits_alt_off=*/0xBF00U,
    /*kbdev_gpu_id_arch_major_off=*/0x0802U,
    /*kbdev_neural_support_off=*/0x0804U,
    /*kctx_kbdev_off=*/8U,
};

} // namespace mali_kbase_stub
