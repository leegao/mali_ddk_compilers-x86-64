# Decoupled Full-Vulkan 1.3 ICD Subproject (`src/ddk_vulkan_icd/`).
#
# Builds TWO backend dispatch variants sharing the same lifting/surface code:
#   1. `mali_r54p3_vulkan_icd_uapi`         (UAPI_PASSTHROUGH: POSIX/LD_PRELOAD)
#   2. `mali_r54p3_vulkan_icd_kbase_direct` (KBASE_EMU_DIRECT: standardized ABI)
# plus a minimal, test-only CSF stub (`mali_kbase_emu_stub`) so external
# `libmali_kbase_emu` stays completely decoupled from this repository.

set(_uapi_default ON)
if(MALI_VULKAN_ICD_AOT_FULL)
    set(_uapi_default OFF)
endif()
option(MALI_VULKAN_ICD_BUILD_UAPI "Build UAPI_PASSTHROUGH Vulkan ICD variant (mali_r54p3_vulkan_icd_uapi)" ${_uapi_default})
option(MALI_VULKAN_ICD_AOT_FULL
    "Lift the full 456-entrypoint Vulkan 1.3 closure via bionic2llvm --plugin=ddk_vulkan_icd into r54p3_vk_uapi.o and r54p3_vk_direct.o (no JIT)"
    OFF)

option(MALI_VULKAN_ICD_ENABLE_TRACE
    "Link mali_trace into Vulkan ICD so MALI_SO_DEBUG_FLAGS=8 exports Perfetto traces"
    ON)

option(MALI_VULKAN_ICD_AOT_SEED
    "Lift the compact panthor2kbase Vulkan ICD seed profile (aot_seeds_vulkan_icd.txt) into r54p3_vk_uapi.o and r54p3_vk_direct.o (fast CI/local with JIT fallback)"
    OFF)

# Prefer the top-level-resolved MALI_DDK_SO (set from $MALI_DDK_LIB / known
# paths in the parent CMakeLists); fall back to MALI_DDK_LIB for back-compat.
# A stale empty cache entry (from older configures) is healed from MALI_DDK_SO,
# while an explicit non-empty -DMALI_VULKAN_ICD_DDK_SO=... override is respected.
set(MALI_VULKAN_ICD_DDK_SO "${MALI_DDK_SO}" CACHE FILEPATH
    "Path to the target libGLES_mali.so used when lifting Vulkan ICD AOT objects")
if(NOT MALI_VULKAN_ICD_DDK_SO)
    if(MALI_DDK_SO)
        set(MALI_VULKAN_ICD_DDK_SO "${MALI_DDK_SO}" CACHE FILEPATH
            "Path to the target libGLES_mali.so used when lifting Vulkan ICD AOT objects" FORCE)
    elseif(MALI_DDK_LIB)
        set(MALI_VULKAN_ICD_DDK_SO "${MALI_DDK_LIB}" CACHE FILEPATH
            "Path to the target libGLES_mali.so used when lifting Vulkan ICD AOT objects" FORCE)
    endif()
endif()
set(MALI_VULKAN_ICD_SEED_FILE "${CMAKE_CURRENT_SOURCE_DIR}/aot_seeds_vulkan_icd.txt" CACHE FILEPATH
    "Seed file used when MALI_VULKAN_ICD_AOT_SEED=ON")
set(MALI_VULKAN_ICD_LIFT_JOBS 2 CACHE STRING "Parallel workers for bionic2llvm --lift-so on Vulkan ICD")
set(MALI_VULKAN_ICD_COMPILE_JOBS 4 CACHE STRING "Parallel workers for bionic2llvm --compile-ll-dir on Vulkan ICD")

add_library(mali_kbase_emu_stub SHARED
    test_stub/libmali_kbase_emu_stub.c
    test_stub/mali_kbase_emu_stub_runtime.cpp
    test_stub/stub_dmabuf_sync.cpp
    test_stub/stub_csf_queue_engine.cpp
    test_stub/stub_ioctl_router.cpp
    csf_emu/lifted_csffw.c
)
set_target_properties(mali_kbase_emu_stub PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(mali_kbase_emu_stub PRIVATE -O2 -fPIC)
target_compile_definitions(mali_kbase_emu_stub PRIVATE MALI_CSFFW_BIN_DEFAULT="${CMAKE_SOURCE_DIR}/kernel/mali_csffw.bin")
target_include_directories(mali_kbase_emu_stub PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/csf_emu"
    "${CMAKE_SOURCE_DIR}/src/aarch64_abi"
    "${CMAKE_SOURCE_DIR}/src/mali_kbase_abi"
    "${CMAKE_SOURCE_DIR}/src/bionic_runtime/include"
)
if(TARGET lifted_kbase_abi)
    target_link_libraries(mali_kbase_emu_stub PRIVATE lifted_kbase_abi)
endif()
if(TARGET lifted_mali_kbase_husky_r54p1_ko_archive)
    add_dependencies(mali_kbase_emu_stub lifted_mali_kbase_husky_r54p1_ko_archive)
    target_link_libraries(mali_kbase_emu_stub PRIVATE "${CMAKE_BINARY_DIR}/lifted_ko/liblifted_mali_kbase_husky_r54p1_ko.a")
    target_compile_definitions(mali_kbase_emu_stub PRIVATE MALI_KBASE_STUB_HAS_LIFTED_KO=1)
    if(TARGET lifted_mali_kbase_mt6878_r44p1_ko_archive)
        add_dependencies(mali_kbase_emu_stub lifted_mali_kbase_mt6878_r44p1_ko_archive)
        target_link_libraries(mali_kbase_emu_stub PRIVATE "${CMAKE_BINARY_DIR}/lifted_ko/liblifted_mali_kbase_mt6878_r44p1_ko.a")
        target_compile_definitions(mali_kbase_emu_stub PRIVATE MALI_KBASE_STUB_HAS_MT6878_R44P1_KO=1)
    endif()
    if(TARGET lifted_mali_kbase_gs201_r47p0_csf_5_10_198_ko_archive)
        add_dependencies(mali_kbase_emu_stub lifted_mali_kbase_gs201_r47p0_csf_5_10_198_ko_archive)
        target_link_libraries(mali_kbase_emu_stub PRIVATE "${CMAKE_BINARY_DIR}/lifted_ko/liblifted_mali_kbase_gs201_r47p0_csf_5_10_198_ko.a")
        target_compile_definitions(mali_kbase_emu_stub PRIVATE MALI_KBASE_STUB_HAS_GS201_R47P0_CSF_KO=1)
    endif()
elseif(DEFINED MALI_LIFTED_KO_TARGETS AND MALI_LIFTED_KO_TARGETS)
    add_dependencies(mali_kbase_emu_stub lifted_ko_kernels)
endif()

set(VK_AOT_UAPI_OBJ "")
set(VK_AOT_DIRECT_OBJ "")

if((MALI_VULKAN_ICD_AOT_FULL OR MALI_VULKAN_ICD_AOT_SEED) AND EXISTS "${MALI_VULKAN_ICD_DDK_SO}")
    set(VK_AOT_UAPI_DIR "${CMAKE_CURRENT_BINARY_DIR}/vk_aot_uapi")
    set(VK_AOT_DIRECT_DIR "${CMAKE_CURRENT_BINARY_DIR}/vk_aot_direct")
    # set(VK_AOT_UAPI_OBJ "${VK_AOT_UAPI_DIR}/r54p3_vk_uapi.o")
    set(VK_AOT_DIRECT_OBJ "${VK_AOT_DIRECT_DIR}/r54p3_vk_direct.o")
    file(MAKE_DIRECTORY "${VK_AOT_UAPI_DIR}" "${VK_AOT_DIRECT_DIR}")

    option(MALI_VULKAN_ICD_AOT_FULL_INSTRUMENT
        "Keep aot_so_trace_* call/BB instrumentation enabled in MALI_VULKAN_ICD_AOT_FULL builds" OFF)
    if(MALI_VULKAN_ICD_AOT_FULL)
        if(MALI_VULKAN_ICD_AOT_FULL_INSTRUMENT)
            set(_vk_closure_args --closure-mode full --instrument-calls)
            set(_vk_mode_label "full closure (no-JIT, instrumented)")
        else()
            set(_vk_closure_args --closure-mode full --no-instrument-calls --no-debug-info)
            set(_vk_mode_label "full closure (no-JIT)")
        endif()
    else()
        set(_vk_closure_args --closure-mode minimal --closure-depth 2 --seed-file "${MALI_VULKAN_ICD_SEED_FILE}")
        set(_vk_mode_label "seeded closure (aot_seeds_vulkan_icd.txt)")
    endif()

    set(_vk_aot_deps "${VK_AOT_DIRECT_OBJ}")
    if(MALI_VULKAN_ICD_BUILD_UAPI)
        add_custom_command(
            OUTPUT "${VK_AOT_UAPI_OBJ}"
            COMMAND ${CMAKE_COMMAND} -E env MALI_AOT_JOBS=${MALI_VULKAN_ICD_LIFT_JOBS} --
                    $<TARGET_FILE:bionic2llvm> --lift-so "${MALI_VULKAN_ICD_DDK_SO}" "${VK_AOT_UAPI_DIR}"
                    --plugin=ddk_vulkan_icd --backend-mode=uapi --relocatable-guest-base
                    ${_vk_closure_args} --emit-ll-only
            COMMAND $<TARGET_FILE:bionic2llvm> --compile-ll-dir
                    "${VK_AOT_UAPI_DIR}/aot_ll_manifest.txt" "${VK_AOT_UAPI_OBJ}"
                    --plugin=ddk_vulkan_icd --backend-mode=uapi -j ${MALI_VULKAN_ICD_COMPILE_JOBS}
            DEPENDS bionic2llvm "${MALI_VULKAN_ICD_DDK_SO}"
            COMMENT "Lifting Vulkan ICD [${_vk_mode_label}, UAPI_PASSTHROUGH] -> ${VK_AOT_UAPI_OBJ}"
        )
        list(APPEND _vk_aot_deps "${VK_AOT_UAPI_OBJ}")
    endif()

    add_custom_command(
        OUTPUT "${VK_AOT_DIRECT_OBJ}"
        COMMAND ${CMAKE_COMMAND} -E env MALI_AOT_JOBS=${MALI_VULKAN_ICD_LIFT_JOBS} --
                $<TARGET_FILE:bionic2llvm> --lift-so "${MALI_VULKAN_ICD_DDK_SO}" "${VK_AOT_DIRECT_DIR}"
                --plugin=ddk_vulkan_icd --backend-mode=kbase_direct --relocatable-guest-base
                ${_vk_closure_args} --emit-ll-only
        COMMAND $<TARGET_FILE:bionic2llvm> --compile-ll-dir
                "${VK_AOT_DIRECT_DIR}/aot_ll_manifest.txt" "${VK_AOT_DIRECT_OBJ}"
                --plugin=ddk_vulkan_icd --backend-mode=kbase_direct -j ${MALI_VULKAN_ICD_COMPILE_JOBS}
        DEPENDS bionic2llvm "${MALI_VULKAN_ICD_DDK_SO}"
        COMMENT "Lifting Vulkan ICD [${_vk_mode_label}, KBASE_EMU_DIRECT] -> ${VK_AOT_DIRECT_OBJ}"
    )

    add_custom_target(mali_vulkan_icd_full_aot DEPENDS ${_vk_aot_deps})

    # Serialize the two RAM-heavy bionic2llvm lifts so they don't run
    # concurrently. The Vulkan ICD lift waits for the main cmpbe lift.
    if(TARGET r54p3_lift_cmpbe)
        add_dependencies(mali_vulkan_icd_full_aot r54p3_lift_cmpbe)
    endif()
endif()

set(DDK_VULKAN_ICD_COMMON_SRCS
    src/mali_vulkan_icd_surface.cpp
    src/icd_synthetic_objects.cpp
    src/icd_wsi_bridge.cpp
    src/icd_guest_lifecycle.cpp
    src/mali_vulkan_aapcs64_trampolines.cpp
    src/mali_vulkan_guest_bootstrap.cpp
)

function(add_mali_vulkan_icd_variant target_name backend_mode_macro extra_link_libs lifted_obj)
    set(_srcs ${DDK_VULKAN_ICD_COMMON_SRCS})
    if(lifted_obj)
        list(APPEND _srcs "${lifted_obj}")
        if(BIONIC_RUNTIME_HELPERS_OBJ)
            list(APPEND _srcs "${BIONIC_RUNTIME_HELPERS_OBJ}")
            # The helpers object is produced by an add_custom_command in the
            # top-level CMakeLists.txt. A custom command's OUTPUT is only
            # visible to targets in the same directory, so from this
            # subdirectory CMake would otherwise do a generate-time existence
            # check and fail ("Cannot find source file"). Mark it GENERATED so
            # the check is skipped; add_dependencies() below ensures ordering.
            set_source_files_properties("${BIONIC_RUNTIME_HELPERS_OBJ}" PROPERTIES GENERATED TRUE)
        endif()
        if(PANTHOR_LIBCPP_OBJ)
            list(APPEND _srcs "${PANTHOR_LIBCPP_OBJ}")
            set_source_files_properties("${PANTHOR_LIBCPP_OBJ}" PROPERTIES GENERATED TRUE)
        endif()
    endif()
    add_library(${target_name} SHARED ${_srcs})
    set_target_properties(${target_name} PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        POSITION_INDEPENDENT_CODE ON
    )
    target_compile_options(${target_name} PRIVATE -O2 -fPIC)
    target_compile_definitions(${target_name} PRIVATE
        MALI_VK_BACKEND_MODE=${backend_mode_macro}
        MALI_VULKAN_ICD_DDK_SO_DEFAULT="${MALI_VULKAN_ICD_DDK_SO}"
    )
    if(MALI_VULKAN_ICD_AOT_FULL)
        target_compile_definitions(${target_name} PRIVATE MALI_AOT_NO_JIT=1)
    elseif(TARGET mali_jit)
        target_compile_definitions(${target_name} PRIVATE
            MALI_VULKAN_ICD_JIT_LIB_PATH="$<TARGET_FILE:mali_jit>"
        )
        add_dependencies(${target_name} mali_jit)
    endif()
    if(lifted_obj)
        get_filename_component(_lifted_obj_dir "${lifted_obj}" DIRECTORY)
        target_compile_definitions(${target_name} PRIVATE MALI_VULKAN_ICD_HAS_LIFTED_AOT=1)
        target_include_directories(${target_name} PRIVATE "${_lifted_obj_dir}")
        if(TARGET bionic_runtime_helpers)
            add_dependencies(${target_name} bionic_runtime_helpers)
        endif()
        if(PANTHOR_LIBCPP_OBJ AND DEFINED AOT_GEN_DIR)
            target_compile_definitions(${target_name} PRIVATE MALI_VULKAN_ICD_HAS_LIFTED_LIBCPP=1)
            target_include_directories(${target_name} PRIVATE "${AOT_GEN_DIR}")
            if(DEFINED PANTHOR_LIBCPP_DEP AND TARGET ${PANTHOR_LIBCPP_DEP})
                add_dependencies(${target_name} ${PANTHOR_LIBCPP_DEP})
            endif()
        endif()
    endif()
    target_include_directories(${target_name} PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    target_include_directories(${target_name} PRIVATE
        "${CMAKE_SOURCE_DIR}/src/aarch64_abi"
        "${CMAKE_SOURCE_DIR}/src/mali_kbase_abi"
    )
    if(MALI_VULKAN_ICD_ENABLE_TRACE AND TARGET mali_trace)
        target_compile_definitions(${target_name} PRIVATE MALI_VULKAN_ICD_HAS_TRACE=1)
        target_link_libraries(${target_name} PRIVATE mali_trace)
    endif()
    target_link_libraries(${target_name} PRIVATE
        mali_elf_image
        mali_ddk_metadata
        mali_bionic_runtime
        ${extra_link_libs}
        ${CMAKE_DL_LIBS}
        pthread
    )
    set_target_properties(${target_name} PROPERTIES
        BUILD_RPATH "${CMAKE_CURRENT_BINARY_DIR}"
    )
endfunction()

if(MALI_VULKAN_ICD_BUILD_UAPI)
    add_mali_vulkan_icd_variant(
        mali_r54p3_vulkan_icd_uapi
        MALI_VK_BACKEND_UAPI_PASSTHROUGH
        ""
        "${VK_AOT_UAPI_OBJ}"
    )
    add_test(
        NAME test_hygiene_no_llvm_in_icd_uapi
        COMMAND /bin/sh -c "! readelf -d $<TARGET_FILE:mali_r54p3_vulkan_icd_uapi> | grep -qi llvm"
    )
endif()
add_mali_vulkan_icd_variant(
    mali_r54p3_vulkan_icd_kbase_direct
    MALI_VK_BACKEND_KBASE_EMU_DIRECT
    "mali_kbase_emu_stub"
    "${VK_AOT_DIRECT_OBJ}"
)

# Serialize the Vulkan ICD library build behind the main cmpbe lift as well,
# so building this target directly (not just via mali_vulkan_icd_full_aot)
# also waits for the RAM-heavy lift to finish.
if((MALI_VULKAN_ICD_AOT_FULL OR MALI_VULKAN_ICD_AOT_SEED) AND TARGET r54p3_lift_cmpbe)
    add_dependencies(mali_r54p3_vulkan_icd_kbase_direct r54p3_lift_cmpbe)
endif()

# file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/mali_r54p3_icd_uapi.x86_64.json" CONTENT
# "{\n  \"file_format_version\": \"1.0.0\",\n  \"ICD\": {\n    \"library_path\": \"$<TARGET_FILE:mali_r54p3_vulkan_icd_uapi>\",\n    \"api_version\": \"1.3.250\"\n  }\n}\n"
# )
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/mali_r54p3_icd_kbase_direct.x86_64.json" CONTENT
"{\n  \"file_format_version\": \"1.0.0\",\n  \"ICD\": {\n    \"library_path\": \"$<TARGET_FILE:mali_r54p3_vulkan_icd_kbase_direct>\",\n    \"api_version\": \"1.3.250\"\n  }\n}\n"
)

add_executable(test_ddk_vulkan_icd tests/test_ddk_vulkan_icd.cpp)
set_target_properties(test_ddk_vulkan_icd PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
target_compile_options(test_ddk_vulkan_icd PRIVATE -O2)
target_compile_definitions(test_ddk_vulkan_icd PRIVATE
    # MALI_VULKAN_ICD_UAPI_SO_PATH="$<TARGET_FILE:mali_r54p3_vulkan_icd_uapi>"
    MALI_VULKAN_ICD_DIRECT_SO_PATH="$<TARGET_FILE:mali_r54p3_vulkan_icd_kbase_direct>"
    MALI_VULKAN_ICD_DIRECT_JSON_PATH="${CMAKE_CURRENT_BINARY_DIR}/mali_r54p3_icd_kbase_direct.x86_64.json"
    MALI_VULKAN_ICD_DDK_SO_PATH="${MALI_VULKAN_ICD_DDK_SO}"
)
target_link_libraries(test_ddk_vulkan_icd PRIVATE
    mali_bionic_runtime
    mali_kbase_emu_stub
    ddk_vulkan_icd_plugins
    ${LLVM21_LINK_LIBS}
    ${CMAKE_DL_LIBS}
    pthread
)
if(TARGET lifted_kbase_abi)
    target_link_libraries(test_ddk_vulkan_icd PRIVATE lifted_kbase_abi)
endif()
if(LLVM21_RPATH_DIR)
    set_target_properties(test_ddk_vulkan_icd PROPERTIES
        BUILD_RPATH "${LLVM21_RPATH_DIR};${CMAKE_CURRENT_BINARY_DIR}"
    )
endif()
# mali_r54p3_vulkan_icd_uapi
add_dependencies(test_ddk_vulkan_icd mali_r54p3_vulkan_icd_kbase_direct)
add_test(NAME test_ddk_vulkan_icd COMMAND test_ddk_vulkan_icd)

# Hygiene gate (Wave 2 Knot 2 / Wave 3): assert the runtime Vulkan ICD .so links ZERO libLLVM.
add_test(NAME test_hygiene_no_llvm_in_icd
    COMMAND bash -c "readelf -d $<TARGET_FILE:mali_r54p3_vulkan_icd_kbase_direct> | grep -i llvm && exit 1 || exit 0"
)
