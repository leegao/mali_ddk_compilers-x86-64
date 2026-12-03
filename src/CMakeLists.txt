# Decoupled `src/` subproject hierarchy (Checkpoint v21):
#   - `src/bionic_runtime/`         : Shared Bionic libc / TLS / property runtime ABI
#   - `src/ddk_compiler_plugins/`   : Decoupled `cmpbe` shader-compiler lifting plugin
#   - `src/mali_kbase_plugins/`     : Decoupled `.ko` kernel-module lifting plugin (moved out of `bionic2llvm/`)
#   - `src/ddk_vulkan_icd_plugins/` : Full-Vulkan 1.3 ICD lifting plugin (UAPI passthrough + KbaseEmuDirect)
#   - `src/ddk_vulkan_icd/`         : Dual-mode Vulkan ICD surface + canonical backend ABI + minimal CSF test stub
#   - `src/testing/lifting_conformance/` : Generic `bionic2llvm` vs `qemu-aarch64-static` differential harness

add_subdirectory(aarch64_abi)
if(NOT TARGET mali_elf_image)
    add_subdirectory(common)
endif()
add_subdirectory(mali_trace)
add_subdirectory(bionic_runtime)
add_subdirectory(mali_ddk_discovery)
add_subdirectory(ddk_compiler_plugins)
add_subdirectory(ddk_vulkan_icd_plugins)
add_subdirectory(ddk_vulkan_icd)
add_subdirectory(testing/lifting_conformance)
add_subdirectory(mali_kbase_plugins)
