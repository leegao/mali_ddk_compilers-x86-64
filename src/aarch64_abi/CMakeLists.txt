# Bottom-level header-only AArch64 ABI and guest virtual memory layout definitions.
# Shared downward by bionic2llvm, bionic_runtime, mali_kbase_abi, ddk_compiler, and ddk_vulkan_icd.
add_library(aarch64_abi INTERFACE)
target_include_directories(aarch64_abi INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}"
)
