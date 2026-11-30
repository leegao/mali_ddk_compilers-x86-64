# Decoupled Full-Vulkan ICD Subproject (`vulkan_icd/`).
#
# Cleanly separated from the stable compiler-only oracle (`oracle_runtime/`).
# Shares `bionic2llvm`'s ELF64 loader / AArch64 IR lifting core and links
# against the standalone `kbase_emu` (`libmali_kbase_emu`) subproject for
# `/dev/mali0` + lifted `.ko` + Android FFI orchestration.

cmake_minimum_required(VERSION 3.16)
project(mali_vulkan_icd LANGUAGES CXX)

option(MALI_VULKAN_ICD_AOT_FULL
    "Lift the full 456-entrypoint Vulkan 1.3 surface of libGLES_mali.so via bionic2llvm (omits --cmpbe-only)"
    OFF)

set(VULKAN_ICD_SRCS
    src/mali_vulkan_icd_surface.cpp
    "${CMAKE_SOURCE_DIR}/bionic2llvm/lifting/elf_callgraph.cpp"
    "${CMAKE_SOURCE_DIR}/bionic2llvm/lifting/aarch64_mc_decoder.cpp"
)

add_library(mali_r54p3_vulkan_icd SHARED ${VULKAN_ICD_SRCS})
set_target_properties(mali_r54p3_vulkan_icd PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(mali_r54p3_vulkan_icd PRIVATE -O2 -fPIC)
target_include_directories(mali_r54p3_vulkan_icd PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_include_directories(mali_r54p3_vulkan_icd PRIVATE
    "${CMAKE_SOURCE_DIR}/bionic2llvm"
    "${CMAKE_SOURCE_DIR}/emulator"
    "${LLVM21_INC_DIR}"
)
target_link_libraries(mali_r54p3_vulkan_icd PRIVATE
    mali_kbase_emu
    ${LLVM21_LINK_LIBS}
    ${CMAKE_DL_LIBS}
    pthread
)
if(LLVM21_RPATH_DIR)
    set_target_properties(mali_r54p3_vulkan_icd PROPERTIES
        BUILD_RPATH "${LLVM21_RPATH_DIR};${CMAKE_BINARY_DIR}/kbase_emu"
    )
endif()

# Generate Khronos Vulkan Loader ICD manifest JSON
set(MALI_VULKAN_ICD_JSON "${CMAKE_CURRENT_BINARY_DIR}/mali_r54p3_icd.x86_64.json")
file(GENERATE OUTPUT "${MALI_VULKAN_ICD_JSON}" CONTENT
"{\n  \"file_format_version\": \"1.0.0\",\n  \"ICD\": {\n    \"library_path\": \"$<TARGET_FILE:mali_r54p3_vulkan_icd>\",\n    \"api_version\": \"1.3.250\"\n  }\n}\n"
)

# Optional full-Vulkan AOT lifting target (omits --cmpbe-only to lift all 456 vk* entrypoints)
if(MALI_VULKAN_ICD_AOT_FULL AND EXISTS "${MALI_DDK_LIB}")
    set(VK_AOT_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/vk_aot_gen")
    set(VK_AOT_OBJ "${VK_AOT_GEN_DIR}/r54p3_vulkan_full_lifted.o")
    file(MAKE_DIRECTORY "${VK_AOT_GEN_DIR}")
    add_custom_command(
        OUTPUT "${VK_AOT_OBJ}"
        COMMAND ${CMAKE_COMMAND} -E env MALI_AOT_JOBS=4
                $<TARGET_FILE:bionic2llvm> --lift-so "${MALI_DDK_LIB}" "${VK_AOT_GEN_DIR}"
                --closure-mode full --hook-Vulkan-calls --emit-ll-only
        COMMAND $<TARGET_FILE:bionic2llvm> --compile-ll-dir
                "${VK_AOT_GEN_DIR}/aot_ll_manifest.txt" "${VK_AOT_OBJ}" -j 8
        DEPENDS bionic2llvm "${MALI_DDK_LIB}"
        COMMENT "Lifting full 456-entrypoint Vulkan 1.3 surface of libGLES_mali.so -> ${VK_AOT_OBJ}"
    )
    add_custom_target(mali_vulkan_icd_full_aot DEPENDS "${VK_AOT_OBJ}")
endif()

add_executable(test_vulkan_icd_e2e tests/test_vulkan_icd_e2e.cpp)
set_target_properties(test_vulkan_icd_e2e PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
target_compile_options(test_vulkan_icd_e2e PRIVATE -O2)
target_compile_definitions(test_vulkan_icd_e2e PRIVATE
    MALI_VULKAN_ICD_SO_PATH="$<TARGET_FILE:mali_r54p3_vulkan_icd>"
    MALI_VULKAN_ICD_DDK_SO_PATH="${CMAKE_SOURCE_DIR}/ddk/libGLES_mali.so"
)
target_link_libraries(test_vulkan_icd_e2e PRIVATE mali_kbase_emu ${CMAKE_DL_LIBS} pthread)
add_test(NAME test_vulkan_icd_e2e COMMAND test_vulkan_icd_e2e)
