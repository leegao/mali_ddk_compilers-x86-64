# Decoupled Full-Vulkan 1.3 ICD Subproject (`src/ddk_vulkan_icd/`).
#
# Builds TWO backend dispatch variants sharing the same lifting/surface code:
#   1. `mali_r54p3_vulkan_icd_uapi`         (UAPI_PASSTHROUGH: POSIX/LD_PRELOAD)
#   2. `mali_r54p3_vulkan_icd_kbase_direct` (KBASE_EMU_DIRECT: standardized ABI)
# plus a minimal, test-only CSF stub (`mali_kbase_emu_stub`) so external
# `libmali_kbase_emu` stays completely decoupled from this repository.

option(MALI_VULKAN_ICD_AOT_FULL
    "Lift the full 456-entrypoint Vulkan 1.3 surface of libGLES_mali.so via bionic2llvm (omits --cmpbe-only)"
    OFF)

add_library(mali_kbase_emu_stub SHARED
    test_stub/libmali_kbase_emu_stub.c
)
set_target_properties(mali_kbase_emu_stub PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(mali_kbase_emu_stub PRIVATE -O2 -fPIC)
target_include_directories(mali_kbase_emu_stub PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/src/mali_kbase_abi"
)

set(DDK_VULKAN_ICD_COMMON_SRCS
    src/mali_vulkan_icd_surface.cpp
    "${CMAKE_SOURCE_DIR}/src/bionic2llvm/lifting/elf_callgraph.cpp"
    "${CMAKE_SOURCE_DIR}/src/bionic2llvm/lifting/aarch64_mc_decoder.cpp"
)

function(add_mali_vulkan_icd_variant target_name backend_mode_macro extra_link_libs)
    add_library(${target_name} SHARED ${DDK_VULKAN_ICD_COMMON_SRCS})
    set_target_properties(${target_name} PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        POSITION_INDEPENDENT_CODE ON
    )
    target_compile_options(${target_name} PRIVATE -O2 -fPIC)
    target_compile_definitions(${target_name} PRIVATE
        MALI_VK_BACKEND_MODE=${backend_mode_macro}
    )
    target_include_directories(${target_name} PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    target_include_directories(${target_name} PRIVATE
        "${CMAKE_SOURCE_DIR}/src/bionic2llvm"
        "${CMAKE_SOURCE_DIR}/src/mali_kbase_abi"
        "${LLVM21_INC_DIR}"
    )
    target_link_libraries(${target_name} PRIVATE
        mali_bionic_runtime
        ${extra_link_libs}
        ${LLVM21_LINK_LIBS}
        ${CMAKE_DL_LIBS}
        pthread
    )
    if(LLVM21_RPATH_DIR)
        set_target_properties(${target_name} PROPERTIES
            BUILD_RPATH "${LLVM21_RPATH_DIR};${CMAKE_CURRENT_BINARY_DIR}"
        )
    endif()
endfunction()

add_mali_vulkan_icd_variant(mali_r54p3_vulkan_icd_uapi MALI_VK_BACKEND_UAPI_PASSTHROUGH "")
add_mali_vulkan_icd_variant(mali_r54p3_vulkan_icd_kbase_direct MALI_VK_BACKEND_KBASE_EMU_DIRECT "mali_kbase_emu_stub")

file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/mali_r54p3_icd_uapi.x86_64.json" CONTENT
"{\n  \"file_format_version\": \"1.0.0\",\n  \"ICD\": {\n    \"library_path\": \"$<TARGET_FILE:mali_r54p3_vulkan_icd_uapi>\",\n    \"api_version\": \"1.3.250\"\n  }\n}\n"
)
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/mali_r54p3_icd_kbase_direct.x86_64.json" CONTENT
"{\n  \"file_format_version\": \"1.0.0\",\n  \"ICD\": {\n    \"library_path\": \"$<TARGET_FILE:mali_r54p3_vulkan_icd_kbase_direct>\",\n    \"api_version\": \"1.3.250\"\n  }\n}\n"
)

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
        COMMENT "Lifting full 456-entrypoint Vulkan 1.3 surface -> ${VK_AOT_OBJ}"
    )
    add_custom_target(mali_vulkan_icd_full_aot DEPENDS "${VK_AOT_OBJ}")
endif()

add_executable(test_ddk_vulkan_icd tests/test_ddk_vulkan_icd.cpp)
set_target_properties(test_ddk_vulkan_icd PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
target_compile_options(test_ddk_vulkan_icd PRIVATE -O2)
target_compile_definitions(test_ddk_vulkan_icd PRIVATE
    MALI_VULKAN_ICD_UAPI_SO_PATH="$<TARGET_FILE:mali_r54p3_vulkan_icd_uapi>"
    MALI_VULKAN_ICD_DIRECT_SO_PATH="$<TARGET_FILE:mali_r54p3_vulkan_icd_kbase_direct>"
    MALI_VULKAN_ICD_DIRECT_JSON_PATH="${CMAKE_CURRENT_BINARY_DIR}/mali_r54p3_icd_kbase_direct.x86_64.json"
    MALI_VULKAN_ICD_DDK_SO_PATH="${CMAKE_SOURCE_DIR}/ddk/libGLES_mali.so"
)
target_link_libraries(test_ddk_vulkan_icd PRIVATE
    mali_kbase_emu_stub
    ddk_vulkan_icd_plugins
    ${LLVM21_LINK_LIBS}
    ${CMAKE_DL_LIBS}
    pthread
)
if(LLVM21_RPATH_DIR)
    set_target_properties(test_ddk_vulkan_icd PROPERTIES
        BUILD_RPATH "${LLVM21_RPATH_DIR};${CMAKE_CURRENT_BINARY_DIR}"
    )
endif()
add_dependencies(test_ddk_vulkan_icd mali_r54p3_vulkan_icd_uapi mali_r54p3_vulkan_icd_kbase_direct)
add_test(NAME test_ddk_vulkan_icd COMMAND test_ddk_vulkan_icd)
