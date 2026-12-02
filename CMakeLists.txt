cmake_minimum_required(VERSION 3.16)
project(mali_oracles LANGUAGES C CXX ASM)

option(MALI_ENABLE_TSAN "Build runtime and stub test targets with ThreadSanitizer (-fsanitize=thread)" OFF)
if(MALI_ENABLE_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=thread)
endif()


set(CMAKE_C_STANDARD 99)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(MALI_ORACLE_OPTIMIZED
    "Build ddk_google_r54p3_compiler without bionic2llvm call/BB tracing or DWARF debug info (release/CI mode)"
    OFF)
option(MALI_ORACLE_FULL_CLOSURE
    "Lift full call-graph closure instead of minimal seed closure and strip runtime JIT"
    OFF)
option(MALI_ORACLE_EMBED_GUEST_SO
    "Embed guest libGLES_mali*.so and libc++_shared.so into compiler binaries (strips .text when MALI_ORACLE_FULL_CLOSURE=ON)"
    ON)

# Parallelism for the bionic2llvm lift/compile steps. The lift step (MALI_AOT_JOBS
# env) is RAM-heavy, so it defaults lower than the compile step (-j on
# --compile-ll-dir). Both are conservative for local builds; CI overrides them
# with a much higher value (e.g. -DMALI_AOT_LIFT_JOBS=16 -DMALI_AOT_COMPILE_JOBS=16).
set(MALI_AOT_LIFT_JOBS 4 CACHE STRING
    "Parallel jobs for the bionic2llvm lift step (MALI_AOT_JOBS env; RAM-heavy)")
set(MALI_AOT_COMPILE_JOBS 8 CACHE STRING
    "Parallel jobs (-j) for the bionic2llvm --compile-ll-dir step")

# Common Valhall disassembler
add_library(valhall_disasm STATIC
    disassemble.c
)
target_include_directories(valhall_disasm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(valhall_disasm PRIVATE -Wall -O2 -fPIC)

foreach(_CMPBE_VER 32 38 44 49 54)
    add_library(valhall_disasm_v${_CMPBE_VER} STATIC
        disassemble.c
    )
    target_include_directories(valhall_disasm_v${_CMPBE_VER} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(valhall_disasm_v${_CMPBE_VER} PRIVATE CMPBE_CHUNKS_VERSION=${_CMPBE_VER})
    target_compile_options(valhall_disasm_v${_CMPBE_VER} PRIVATE -Wall -O2 -fPIC)
endforeach()
add_library(valhall_disasm_r54p3 ALIAS valhall_disasm_v54)

# r55p0 x86-64 Oracle Pass Runner
add_executable(mali_r55p0_pass_runner
    mali_r55p0_pass_runner.cpp
)
target_compile_options(mali_r55p0_pass_runner PRIVATE -Wall -Wextra -O2)
target_link_libraries(mali_r55p0_pass_runner PRIVATE valhall_disasm ${CMAKE_DL_LIBS} pthread)

set(LLVM21_RPATH_DIR "")
if(NOT LLVM21_LINK_LIBS)
    # 1. Prefer bundled third_party/prebuilts/llvm-21 (from static/shared LLVM-21 bundle).
    foreach(_cand
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/prebuilts/llvm-21"
        "${CMAKE_SOURCE_DIR}/third_party/prebuilts/llvm-21"
    )
        if(NOT LLVM21_LINK_LIBS AND EXISTS "${_cand}/include/llvm/IR/IRBuilder.h")
            if(EXISTS "${_cand}/lib/libLLVM.so.21.1")
                set(LLVM21_INC_DIR "${_cand}/include")
                set(LLVM21_LINK_LIBS "${_cand}/lib/libLLVM.so.21.1")
                set(LLVM21_RPATH_DIR "${_cand}/lib")
                message(STATUS "Found bundled LLVM 21 shared library (${LLVM21_LINK_LIBS})")
            elseif(EXISTS "${_cand}/lib/libLLVM.so")
                set(LLVM21_INC_DIR "${_cand}/include")
                set(LLVM21_LINK_LIBS "${_cand}/lib/libLLVM.so")
                set(LLVM21_RPATH_DIR "${_cand}/lib")
                message(STATUS "Found bundled LLVM 21 shared library (${LLVM21_LINK_LIBS})")
            else()
                file(GLOB _prebuilt_static_libs "${_cand}/lib/*.a")
                list(SORT _prebuilt_static_libs)
                if(_prebuilt_static_libs AND EXISTS "${_cand}/lib/libLLVMX86CodeGen.a")
                    set(LLVM21_INC_DIR "${_cand}/include")
                    set(LLVM21_LINK_LIBS -Wl,--start-group ${_prebuilt_static_libs} -Wl,--end-group)
                    message(STATUS "Found bundled static LLVM 21 libraries (${_cand}/lib)")
                endif()
            endif()
        endif()
    endforeach()

    # 2. Fall back to system LLVM 21 via CMake package finder or llvm-config-21.
    if(NOT LLVM21_LINK_LIBS)
        if(NOT DEFINED LLVM_DIR)
            find_program(LLVM21_CONFIG NAMES llvm-config-21 llvm-config)
            if(LLVM21_CONFIG)
                execute_process(COMMAND "${LLVM21_CONFIG}" --cmakedir
                    OUTPUT_VARIABLE LLVM21_CMAKE_DIR OUTPUT_STRIP_TRAILING_WHITESPACE
                    ERROR_QUIET)
                if(LLVM21_CMAKE_DIR AND EXISTS "${LLVM21_CMAKE_DIR}/LLVMConfig.cmake")
                    set(LLVM_DIR "${LLVM21_CMAKE_DIR}")
                endif()
            endif()
        endif()
        find_package(LLVM CONFIG QUIET)
        if(LLVM_FOUND AND NOT LLVM_VERSION_MAJOR EQUAL 21)
            set(LLVM_FOUND FALSE)
        endif()
        if(LLVM_FOUND)
            set(LLVM21_INC_DIR "${LLVM_INCLUDE_DIRS}")
            if(TARGET LLVM)
                set(LLVM21_LINK_LIBS LLVM)
            else()
                set(LLVM21_LINK_LIBS ${LLVM_AVAILABLE_LIBS})
            endif()
            message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION} via CMake package (${LLVM_INSTALL_PREFIX})")
        endif()
    endif()

    if(NOT LLVM21_LINK_LIBS)
        if(NOT LLVM21_CONFIG)
            find_program(LLVM21_CONFIG NAMES llvm-config-21 llvm-config)
        endif()
        if(LLVM21_CONFIG)
            execute_process(COMMAND "${LLVM21_CONFIG}" --version
                OUTPUT_VARIABLE LLVM21_SYS_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
            if(LLVM21_SYS_VERSION MATCHES "^21\.")
                execute_process(COMMAND "${LLVM21_CONFIG}" --includedir
                    OUTPUT_VARIABLE LLVM21_INC_DIR OUTPUT_STRIP_TRAILING_WHITESPACE)
                execute_process(COMMAND "${LLVM21_CONFIG}" --libs
                    OUTPUT_VARIABLE LLVM21_LINK_LIBS OUTPUT_STRIP_TRAILING_WHITESPACE)
                separate_arguments(LLVM21_LINK_LIBS NATIVE_COMMAND "${LLVM21_LINK_LIBS}")
                message(STATUS "Found LLVM ${LLVM21_SYS_VERSION} via ${LLVM21_CONFIG} (${LLVM21_LINK_LIBS})")
            endif()
        endif()
    endif()

    if(NOT LLVM21_LINK_LIBS)
        message(STATUS "LLVM 21 not found (no third_party/prebuilts/llvm-21, no CMake package, no llvm-config-21); "
            "panthor2kbase r54p3 oracle targets will be skipped")
    endif()
endif()

if(LLVM21_LINK_LIBS)
    set(BIONIC2LLVM_PASS_SRCS
        src/bionic2llvm/lifting/aarch64_mc_decoder.cpp
        src/bionic2llvm/lifting/elf_callgraph.cpp
        src/bionic2llvm/lifting/pic_jump_table.cpp
        src/bionic2llvm/lifting/wrapper_emitter.cpp
        src/bionic2llvm/lifting/aarch64_ir_lifter.cpp
        src/bionic2llvm/lifting/aarch64_ir_lifter_simd.cpp
        src/bionic2llvm/lowering/bionic_llvm_passes.cpp
        src/bionic2llvm/lowering/aarch64_opt_passes.cpp
        src/bionic2llvm/lowering/passes.cpp
        src/bionic2llvm/lowering/pass_guest_stack_alignment.cpp
        src/bionic2llvm/mali_jit_api.cpp
        src/bionic2llvm/mali_llvm_passes.cpp
        src/bionic2llvm/llvm_backend.cpp
    )

    find_library(ZLIB_LIB NAMES z libz.so.1)
    find_library(ZSTD_LIB NAMES zstd libzstd.so.1)
    set(_ext_libs ${CMAKE_DL_LIBS} pthread m)
    if(ZLIB_LIB)
        list(APPEND _ext_libs "${ZLIB_LIB}")
    endif()
    if(ZSTD_LIB)
        list(APPEND _ext_libs "${ZSTD_LIB}")
    endif()

    # 1. bionic2llvm (trimmed .so AArch64->x86-64 AOT lifter)
    add_executable(bionic2llvm
        src/bionic2llvm/main.cpp
        ${BIONIC2LLVM_PASS_SRCS}
    )
    set_target_properties(bionic2llvm PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    target_compile_options(bionic2llvm PRIVATE -O2 -fPIC)
    target_include_directories(bionic2llvm PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/bionic2llvm"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_compiler_plugins/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_vulkan_icd_plugins/include"
        "${LLVM21_INC_DIR}"
    )
    target_link_libraries(bionic2llvm PRIVATE ddk_compiler_plugins ddk_vulkan_icd_plugins ${LLVM21_LINK_LIBS} ${_ext_libs})

    # 2. libmali_jit.so (runtime fallback JIT)
    add_library(mali_jit SHARED ${BIONIC2LLVM_PASS_SRCS})
    set_target_properties(mali_jit PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    target_compile_options(mali_jit PRIVATE -O2 -fPIC)
    target_include_directories(mali_jit PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/bionic2llvm"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_compiler_plugins/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_vulkan_icd_plugins/include"
        "${LLVM21_INC_DIR}"
    )
    target_link_options(mali_jit PRIVATE -Wl,-Bsymbolic -Wl,-Bsymbolic-functions)
    target_link_libraries(mali_jit PRIVATE ddk_compiler_plugins ddk_vulkan_icd_plugins ${LLVM21_LINK_LIBS} ${_ext_libs})

    if(LLVM21_RPATH_DIR)
        set_target_properties(bionic2llvm PROPERTIES BUILD_RPATH "${LLVM21_RPATH_DIR}")
        set_target_properties(mali_jit PROPERTIES BUILD_RPATH "${LLVM21_RPATH_DIR}")
    endif()

    # Shared Bionic runtime helper module compiled once from lifting/bionic_runtime_helpers.ll
    set(BIONIC_RUNTIME_HELPERS_LL "${CMAKE_CURRENT_SOURCE_DIR}/src/bionic2llvm/lifting/bionic_runtime_helpers.ll")
    set(BIONIC_RUNTIME_HELPERS_OBJ "${CMAKE_CURRENT_BINARY_DIR}/bionic_runtime_helpers.o")
    add_custom_command(
        OUTPUT "${BIONIC_RUNTIME_HELPERS_OBJ}"
        COMMAND $<TARGET_FILE:bionic2llvm> --compile-ir "${BIONIC_RUNTIME_HELPERS_LL}" "${BIONIC_RUNTIME_HELPERS_OBJ}" -O2
        DEPENDS bionic2llvm "${BIONIC_RUNTIME_HELPERS_LL}"
        COMMENT "Compiling shared bionic_runtime_helpers.ll -> bionic_runtime_helpers.o"
    )
    add_custom_target(bionic_runtime_helpers DEPENDS "${BIONIC_RUNTIME_HELPERS_OBJ}")

    # 1a-abi. Canonical LiftedKbaseCPU ABI static library (imported by panthor2kbase and bionic2llvm_ko tests)
    add_library(lifted_kbase_abi STATIC
        src/mali_kbase_abi/lifted_kbase_runtime.c
    )
    set_target_properties(lifted_kbase_abi PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        POSITION_INDEPENDENT_CODE ON
    )
    target_compile_options(lifted_kbase_abi PRIVATE -O2 -fPIC)
    target_include_directories(lifted_kbase_abi PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/src/mali_kbase_abi"
    )

    # 1b. bionic2llvm_ko (unified AArch64 IR lifter + ET_REL .ko loader/plugin preserving panthor2kbase ABI)
    set(BIONIC2LLVM_KO_SRCS
        src/bionic2llvm/lifting/aarch64_mc_decoder.cpp
        src/bionic2llvm/lifting/elf_callgraph.cpp
        src/bionic2llvm/lifting/pic_jump_table.cpp
        src/bionic2llvm/lifting/wrapper_emitter.cpp
        src/bionic2llvm/lifting/aarch64_ir_lifter.cpp
        src/bionic2llvm/lifting/aarch64_ir_lifter_simd.cpp
        src/mali_kbase_plugins/elf_ko_loader.cpp
        src/mali_kbase_plugins/ko_lifter_plugin.cpp
        src/mali_kbase_plugins/ko_lifter.cpp
        src/bionic2llvm/lowering/passes.cpp
        src/bionic2llvm/lowering/pass_guest_stack_alignment.cpp
        src/bionic2llvm/llvm_backend.cpp
    )
    add_executable(bionic2llvm_ko
        src/mali_kbase_plugins/ko_main.cpp
        ${BIONIC2LLVM_KO_SRCS}
    )
    set_target_properties(bionic2llvm_ko PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    target_compile_options(bionic2llvm_ko PRIVATE -O2 -fPIC)
    target_include_directories(bionic2llvm_ko PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/bionic2llvm"
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/mali_kbase_abi"
        "${LLVM21_INC_DIR}"
    )
    target_link_libraries(bionic2llvm_ko PRIVATE ${LLVM21_LINK_LIBS} ${_ext_libs})
    if(LLVM21_RPATH_DIR)
        set_target_properties(bionic2llvm_ko PROPERTIES BUILD_RPATH "${LLVM21_RPATH_DIR}")
    endif()

    add_executable(test_lowering_passes
        tests/test_lowering_passes.cpp
        src/bionic2llvm/lowering/aarch64_opt_passes.cpp
    )
    set_target_properties(test_lowering_passes PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    target_compile_options(test_lowering_passes PRIVATE -O2 -fPIC)
    target_include_directories(test_lowering_passes PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/bionic2llvm"
        "${LLVM21_INC_DIR}"
    )
    target_link_libraries(test_lowering_passes PRIVATE ${LLVM21_LINK_LIBS} ${_ext_libs})
    if(LLVM21_RPATH_DIR)
        set_target_properties(test_lowering_passes PROPERTIES BUILD_RPATH "${LLVM21_RPATH_DIR}")
    endif()
    add_test(NAME test_lowering_passes COMMAND test_lowering_passes)

    add_executable(test_ko_lifter
        tests/test_ko_lifter.cpp
        ${BIONIC2LLVM_KO_SRCS}
    )
    set_target_properties(test_ko_lifter PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    target_compile_options(test_ko_lifter PRIVATE -O2 -fPIC)
    target_include_directories(test_ko_lifter PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/bionic2llvm"
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/mali_kbase_abi"
        "${LLVM21_INC_DIR}"
    )
    target_link_libraries(test_ko_lifter PRIVATE lifted_kbase_abi ${LLVM21_LINK_LIBS} ${_ext_libs})
    if(LLVM21_RPATH_DIR)
        set_target_properties(test_ko_lifter PROPERTIES BUILD_RPATH "${LLVM21_RPATH_DIR}")
    endif()
    add_test(NAME test_ko_lifter COMMAND test_ko_lifter)

    # 1c. Auto-lift every kernel/*.ko module into a native x86-64 object and
    # archive it. For each kernel/mali_kbase_<NAME>.ko this produces:
    #   lifted_mali_kbase_<NAME>_ko.o   (native object)
    #   liblifted_mali_kbase_<NAME>_ko.a (static archive)
    # The umbrella target `lifted_ko_kernels` builds all discovered modules and
    # is what CI workflows depend on to package the lifted kernels.
    set(KO_LIFT_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/lifted_ko")
    file(MAKE_DIRECTORY "${KO_LIFT_OUT_DIR}")
    file(GLOB MALI_KO_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/kernel/*.ko")
    set(MALI_LIFTED_KO_OBJECTS "")
    set(MALI_LIFTED_KO_TARGETS "")
    foreach(_ko_src IN LISTS MALI_KO_SOURCES)
        get_filename_component(_ko_name "${_ko_src}" NAME_WE)
        # _ko_name is e.g. "mali_kbase_husky_r54p1"; strip the prefix for the label.
        string(REGEX REPLACE "^mali_kbase_" "" _ko_label "${_ko_name}")
        set(_ko_ll  "${KO_LIFT_OUT_DIR}/lifted_${_ko_name}.ll")
        set(_ko_obj "${KO_LIFT_OUT_DIR}/lifted_${_ko_name}_ko.o")
        set(_ko_a   "${KO_LIFT_OUT_DIR}/liblifted_${_ko_name}_ko.a")
        add_custom_command(
            OUTPUT "${_ko_ll}" "${_ko_obj}"
            COMMAND $<TARGET_FILE:bionic2llvm_ko> --lift-ko-single
                    "${_ko_src}" "${_ko_label}" "${_ko_ll}" --out-obj "${_ko_obj}"
            DEPENDS bionic2llvm_ko "${_ko_src}"
            COMMENT "Lifting kernel module ${_ko_name}.ko -> ${_ko_obj}"
        )
        add_custom_target(lifted_${_ko_name}_ko DEPENDS "${_ko_obj}")
        add_custom_command(
            OUTPUT "${_ko_a}"
            COMMAND ${CMAKE_AR} rcs "${_ko_a}" "${_ko_obj}"
            DEPENDS "${_ko_obj}"
            COMMENT "Archiving ${_ko_obj} -> ${_ko_a}"
        )
        add_custom_target(lifted_${_ko_name}_ko_archive DEPENDS "${_ko_a}")
        list(APPEND MALI_LIFTED_KO_OBJECTS "${_ko_obj}")
        list(APPEND MALI_LIFTED_KO_TARGETS lifted_${_ko_name}_ko lifted_${_ko_name}_ko_archive)
    endforeach()
    if(MALI_LIFTED_KO_TARGETS)
        add_custom_target(lifted_ko_kernels DEPENDS ${MALI_LIFTED_KO_TARGETS})
        message(STATUS "Lifted kernel modules: ${MALI_KO_SOURCES}")
    else()
        add_custom_target(lifted_ko_kernels)
        message(STATUS "No kernel/*.ko modules found; lifted_ko_kernels will be empty")
    endif()

    add_executable(test_aarch64_mc_decoder
        tests/test_aarch64_mc_decoder.cpp
        src/bionic2llvm/lifting/aarch64_mc_decoder.cpp
    )
    set_target_properties(test_aarch64_mc_decoder PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    target_compile_options(test_aarch64_mc_decoder PRIVATE -O2 -fPIC)
    target_include_directories(test_aarch64_mc_decoder PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/bionic2llvm"
        "${LLVM21_INC_DIR}"
    )
    target_link_libraries(test_aarch64_mc_decoder PRIVATE ${LLVM21_LINK_LIBS} ${_ext_libs})
    if(LLVM21_RPATH_DIR)
        set_target_properties(test_aarch64_mc_decoder PROPERTIES BUILD_RPATH "${LLVM21_RPATH_DIR}")
    endif()
    add_test(NAME test_aarch64_mc_decoder COMMAND test_aarch64_mc_decoder)

    # 3. Lift r54p3 cmpbe closure from libGLES_mali.so -> r54p3_lifted.o
    set(AOT_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/aot_gen")
    file(MAKE_DIRECTORY "${AOT_GEN_DIR}")

    if(DEFINED MALI_PRELIFTED_DIR AND EXISTS "${MALI_PRELIFTED_DIR}/r54p3_lifted.o")
        set(LIFTED_OBJ "${MALI_PRELIFTED_DIR}/r54p3_lifted.o")
        set(AOT_INC_DIR "${MALI_PRELIFTED_DIR}")
        add_custom_target(r54p3_lift_cmpbe)
    else()
        if(NOT DEFINED MALI_DDK_SO)
            if(DEFINED ENV{MALI_DDK_LIB} AND EXISTS "$ENV{MALI_DDK_LIB}")
                set(MALI_DDK_SO "$ENV{MALI_DDK_LIB}")
            elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/libGLES_mali.so")
                set(MALI_DDK_SO "${CMAKE_CURRENT_SOURCE_DIR}/libGLES_mali.so")
            elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/ddk/libGLES_mali.so")
                set(MALI_DDK_SO "${CMAKE_CURRENT_SOURCE_DIR}/ddk/libGLES_mali.so")
            elseif(EXISTS "${CMAKE_SOURCE_DIR}/libGLES_mali.so")
                set(MALI_DDK_SO "${CMAKE_SOURCE_DIR}/libGLES_mali.so")
            elseif(EXISTS "${CMAKE_SOURCE_DIR}/ddk/libGLES_mali.so")
                set(MALI_DDK_SO "${CMAKE_SOURCE_DIR}/ddk/libGLES_mali.so")
            endif()
        endif()

        # Hard guarantee: if we still don't have the .so, fail configure with a
        # clear message instead of letting the custom command fail opaquely.
        if(NOT DEFINED MALI_DDK_SO OR NOT EXISTS "${MALI_DDK_SO}")
            message(FATAL_ERROR
                "libGLES_mali.so not found. Place it at one of:\n"
                "  ${CMAKE_CURRENT_SOURCE_DIR}/libGLES_mali.so        (oracles/ submodule-local)\n"
                "  ${CMAKE_CURRENT_SOURCE_DIR}/ddk/libGLES_mali.so\n"
                "  ${CMAKE_SOURCE_DIR}/libGLES_mali.so                (top-level project)\n"
                "  ${CMAKE_SOURCE_DIR}/ddk/libGLES_mali.so\n"
                "or set -DMALI_DDK_SO=/abs/path/to/libGLES_mali.so, or export MALI_DDK_LIB=...")
        endif()
        message(STATUS "Using libGLES_mali.so: ${MALI_DDK_SO}")

        set(LIFTED_OBJ "${AOT_GEN_DIR}/r54p3_lifted.o")
        set(AOT_INC_DIR "${AOT_GEN_DIR}")
        set(_LIFT_CLOSURE_ARGS --closure-mode minimal --closure-depth 2 --cmpbe-only --bootstrap-seeds "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_compiler/profiles/bootstrap_seeds_google_r54p3.txt" --seed-file "${CMAKE_CURRENT_SOURCE_DIR}/aot_seeds.txt")
        set(_LIFT_DEPS bionic2llvm "${CMAKE_CURRENT_SOURCE_DIR}/aot_seeds.txt")
        if(MALI_ORACLE_FULL_CLOSURE)
            set(_LIFT_CLOSURE_ARGS --closure-mode full)
            set(_LIFT_DEPS bionic2llvm)
        endif()
        set(_LIFT_OPT_ARGS)
        if(MALI_ORACLE_OPTIMIZED)
            list(APPEND _LIFT_OPT_ARGS --optimized)
        endif()
        add_custom_command(
            OUTPUT "${LIFTED_OBJ}"
                   "${AOT_GEN_DIR}/aot_fde_table.inc"
                   "${AOT_GEN_DIR}/aot_globals.inc"
                   "${AOT_GEN_DIR}/r54p3_plt_imports.inc"
            COMMAND ${CMAKE_COMMAND} -E env MALI_AOT_JOBS=${MALI_AOT_LIFT_JOBS} --
                $<TARGET_FILE:bionic2llvm> --lift-so "${MALI_DDK_SO}" "${AOT_GEN_DIR}"
                ${_LIFT_CLOSURE_ARGS}
                ${_LIFT_OPT_ARGS}
                --hook-Vulkan-calls --emit-ll-only
            COMMAND $<TARGET_FILE:bionic2llvm> --compile-ll-dir "${AOT_GEN_DIR}/aot_ll_manifest.txt" "${LIFTED_OBJ}" -j ${MALI_AOT_COMPILE_JOBS}
            DEPENDS ${_LIFT_DEPS}
            COMMENT "Lifting r54p3 cmpbe closure from ${MALI_DDK_SO} via bionic2llvm (optimized=${MALI_ORACLE_OPTIMIZED}, full_closure=${MALI_ORACLE_FULL_CLOSURE})"
        )
        add_custom_target(r54p3_lift_cmpbe DEPENDS "${LIFTED_OBJ}")

        # 3b. Lift libc++_shared.so -> r54p3_libcpp_{plt_imports,exports}.inc
        #     (consumed by src/ddk_compiler/mali_plt_dispatch.cpp). Mirrors the
        #     runtime lookup order in mali_icd_internal.h: $MALI_AOT_LIBCPP_SO,
        #     then <oracles>/ddk/libc++_shared.so, then <oracles>/libc++_shared.so.
        if(NOT DEFINED MALI_LIBCPP_SO)
            if(DEFINED ENV{MALI_AOT_LIBCPP_SO} AND EXISTS "$ENV{MALI_AOT_LIBCPP_SO}")
                set(MALI_LIBCPP_SO "$ENV{MALI_AOT_LIBCPP_SO}")
            elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/ddk/libc++_shared.so")
                set(MALI_LIBCPP_SO "${CMAKE_CURRENT_SOURCE_DIR}/ddk/libc++_shared.so")
            elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/libc++_shared.so")
                set(MALI_LIBCPP_SO "${CMAKE_CURRENT_SOURCE_DIR}/libc++_shared.so")
            endif()
        endif()
        if(DEFINED MALI_LIBCPP_SO AND EXISTS "${MALI_LIBCPP_SO}")
            message(STATUS "Using libc++_shared.so: ${MALI_LIBCPP_SO}")
            set(LIBCPP_LIFTED_OBJ "${AOT_GEN_DIR}/r54p3_libcpp_lifted.o")
            add_custom_command(
                OUTPUT "${AOT_GEN_DIR}/r54p3_libcpp_plt_imports.inc"
                       "${AOT_GEN_DIR}/r54p3_libcpp_exports.inc"
                       "${LIBCPP_LIFTED_OBJ}"
                COMMAND ${CMAKE_COMMAND} -E env MALI_AOT_JOBS=${MALI_AOT_LIFT_JOBS} --
                    $<TARGET_FILE:bionic2llvm> --lift-libcpp "${MALI_LIBCPP_SO}" "${AOT_GEN_DIR}"
                    --closure-mode minimal --closure-depth 2
                    ${_LIFT_OPT_ARGS}
                    --emit-ll-only
                COMMAND $<TARGET_FILE:bionic2llvm> --compile-ll-dir "${AOT_GEN_DIR}/libcpp_ll_manifest.txt" "${LIBCPP_LIFTED_OBJ}" -j ${MALI_AOT_COMPILE_JOBS}
                DEPENDS bionic2llvm "${MALI_LIBCPP_SO}"
                COMMENT "Lifting libc++_shared.so PLT/exports from ${MALI_LIBCPP_SO} via bionic2llvm"
            )
            add_custom_target(r54p3_lift_libcpp DEPENDS
                "${AOT_GEN_DIR}/r54p3_libcpp_plt_imports.inc"
                "${AOT_GEN_DIR}/r54p3_libcpp_exports.inc"
                "${LIBCPP_LIFTED_OBJ}")
            set(PANTHOR_LIBCPP_DEP r54p3_lift_libcpp)
            set(PANTHOR_LIBCPP_OBJ "${LIBCPP_LIFTED_OBJ}")
        else()
            message(WARNING
                "libc++_shared.so not found; ddk_google_r54p3_compiler will fail to compile "
                "(missing r54p3_libcpp_plt_imports.inc / r54p3_libcpp_exports.inc). "
                "Place it at oracles/ddk/libc++_shared.so or set -DMALI_LIBCPP_SO=...")
        endif()
    endif()

    # Helper to pack a guest AArch64 .so into a zlib-compressed .incbin .S file.
    # Non-JIT full-closure builds strip .text/.plt/.eh_frame* to keep binary size
    # small; JIT builds keep .text so libmali_jit.so can lift directly from memfd.
    function(mali_embed_guest_so TARGET_TAG INPUT_SO SYMBOL_PREFIX OUT_DIR OUT_ASM_VAR OUT_DEP_VAR)
        set(_BIN "${OUT_DIR}/${SYMBOL_PREFIX}.zlib")
        set(_ASM "${OUT_DIR}/${SYMBOL_PREFIX}.S")
        if(MALI_ORACLE_FULL_CLOSURE)
            set(_MODE_FLAG --strip-text)
        else()
            set(_MODE_FLAG --keep-text)
        endif()
        add_custom_command(
            OUTPUT "${_BIN}" "${_ASM}"
            COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_guest_so.py"
                --input "${INPUT_SO}"
                --symbol-prefix "${SYMBOL_PREFIX}"
                --out-bin "${_BIN}"
                --out-asm "${_ASM}"
                ${_MODE_FLAG}
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_guest_so.py" "${INPUT_SO}"
            COMMENT "Embedding guest library ${INPUT_SO} for ${TARGET_TAG} (${_MODE_FLAG})"
        )
        add_custom_target(${TARGET_TAG}_embed_${SYMBOL_PREFIX} DEPENDS "${_BIN}" "${_ASM}")
        set(${OUT_ASM_VAR} "${_ASM}" PARENT_SCOPE)
        set(${OUT_DEP_VAR} "${TARGET_TAG}_embed_${SYMBOL_PREFIX}" PARENT_SCOPE)
    endfunction()

    set(PANTHOR_EMBED_LIBCPP_ASM "")
    set(PANTHOR_EMBED_LIBCPP_DEP "")
    if(MALI_ORACLE_EMBED_GUEST_SO AND EXISTS "${MALI_LIBCPP_SO}")
        mali_embed_guest_so(common "${MALI_LIBCPP_SO}" mali_embedded_libcpp_so "${AOT_GEN_DIR}"
            PANTHOR_EMBED_LIBCPP_ASM PANTHOR_EMBED_LIBCPP_DEP)
    endif()

    set(R54P3_EMBED_DRIVER_ASM "")
    set(R54P3_EMBED_DRIVER_DEP "")
    if(MALI_ORACLE_EMBED_GUEST_SO AND EXISTS "${MALI_DDK_SO}")
        mali_embed_guest_so(r54p3 "${MALI_DDK_SO}" mali_embedded_driver_so "${AOT_GEN_DIR}"
            R54P3_EMBED_DRIVER_ASM R54P3_EMBED_DRIVER_DEP)
    endif()

    # 4. ddk_google_r54p3_compiler (embedded AOT cmpbe + MBS2 oracle)
    add_executable(ddk_google_r54p3_compiler
        src/ddk_compiler/panthor_r54p3_oracle.cpp
        src/ddk_compiler/profiles/ddk_profile_google_r54p3.cpp
        src/ddk_compiler/r54p3_pass_hooks.cpp
        src/ddk_compiler/mali_compiler_runtime_core.cpp
        src/ddk_compiler/mali_compiler_kbase_stubs.cpp
        src/ddk_compiler/mali_compiler_jit_runtime.cpp
        src/ddk_compiler/mali_plt_dispatch.cpp
        src/ddk_compiler/host_dispatcher.cpp
        src/ddk_compiler/generated/mali_aot_forwarders_autogen.cpp
        src/ddk_compiler/generated/mali_plt_thunks_autogen.cpp
        "${LIFTED_OBJ}"
        "${BIONIC_RUNTIME_HELPERS_OBJ}"
        ${PANTHOR_LIBCPP_OBJ}
        ${R54P3_EMBED_DRIVER_ASM}
        ${PANTHOR_EMBED_LIBCPP_ASM}
    )
    if(R54P3_EMBED_DRIVER_DEP)
        add_dependencies(ddk_google_r54p3_compiler ${R54P3_EMBED_DRIVER_DEP})
    endif()
    if(PANTHOR_EMBED_LIBCPP_DEP)
        add_dependencies(ddk_google_r54p3_compiler ${PANTHOR_EMBED_LIBCPP_DEP})
    endif()
    add_dependencies(ddk_google_r54p3_compiler bionic_runtime_helpers)
    if(MALI_ORACLE_FULL_CLOSURE)
        add_dependencies(ddk_google_r54p3_compiler r54p3_lift_cmpbe)
    else()
        add_dependencies(ddk_google_r54p3_compiler r54p3_lift_cmpbe mali_jit)
    endif()
    if(DEFINED PANTHOR_LIBCPP_DEP)
        add_dependencies(ddk_google_r54p3_compiler ${PANTHOR_LIBCPP_DEP})
    endif()
    target_compile_definitions(ddk_google_r54p3_compiler PRIVATE MALI_NO_VK_WSI=1)
    if(MALI_ORACLE_FULL_CLOSURE)
        target_compile_definitions(ddk_google_r54p3_compiler PRIVATE MALI_AOT_NO_JIT=1)
    endif()
    if(MALI_ORACLE_OPTIMIZED)
        target_compile_options(ddk_google_r54p3_compiler PRIVATE -O3)
    else()
        target_compile_options(ddk_google_r54p3_compiler PRIVATE -O2)
    endif()
    target_include_directories(ddk_google_r54p3_compiler PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_compiler"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/mali_kbase_abi"
        "${AOT_INC_DIR}"
        "${VULKAN_INCLUDE_DIR}"
    )
    set_target_properties(ddk_google_r54p3_compiler PROPERTIES ENABLE_EXPORTS ON)
    target_link_libraries(ddk_google_r54p3_compiler PRIVATE mali_trace mali_bionic_runtime valhall_disasm_r54p3 z atomic ${CMAKE_DL_LIBS} pthread m)

    # Reusable multi-DDK oracle builder: lifts a minimal cmpbe closure into an
    # isolated build/aot_gen_<tag>/ directory and links panthor_<tag>_oracle.
    function(add_mali_ddk_oracle DDK_TAG SO_ENV_VAR SO_DEFAULT_REL PROFILE_SRC CHUNKS_VER)
        set(_SO_VAR "MALI_${DDK_TAG}_SO")
        if(NOT DEFINED ${_SO_VAR})
            if(DEFINED ENV{${SO_ENV_VAR}} AND EXISTS "$ENV{${SO_ENV_VAR}}")
                set(${_SO_VAR} "$ENV{${SO_ENV_VAR}}")
            elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${SO_DEFAULT_REL}")
                set(${_SO_VAR} "${CMAKE_CURRENT_SOURCE_DIR}/${SO_DEFAULT_REL}")
            endif()
        endif()
        if(DEFINED ${_SO_VAR} AND EXISTS "${${_SO_VAR}}")
            set(_SO_PATH "${${_SO_VAR}}")
            message(STATUS "Using ${DDK_TAG} DDK binary: ${_SO_PATH} (cmpbe_chunks v${CHUNKS_VER})")
            set(_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/aot_gen_${DDK_TAG}")
            file(MAKE_DIRECTORY "${_GEN_DIR}")
            set(_LIFTED_OBJ "${_GEN_DIR}/r54p3_lifted.o")
            set(_DEPS bionic2llvm "${_SO_PATH}")
            if(MALI_ORACLE_FULL_CLOSURE)
                set(_CLOSURE_ARGS --closure-mode full)
            else()
                set(_CLOSURE_ARGS --closure-mode minimal --closure-depth 2 --cmpbe-only --bootstrap-seeds "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_compiler/profiles/bootstrap_seeds_${DDK_TAG}.txt")
                if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/aot_seeds_${DDK_TAG}.txt")
                    list(APPEND _CLOSURE_ARGS --seed-file "${CMAKE_CURRENT_SOURCE_DIR}/aot_seeds_${DDK_TAG}.txt")
                    list(APPEND _DEPS "${CMAKE_CURRENT_SOURCE_DIR}/aot_seeds_${DDK_TAG}.txt")
                endif()
            endif()
            add_custom_command(
                OUTPUT "${_LIFTED_OBJ}" "${_GEN_DIR}/r54p3_plt_imports.inc"
                COMMAND ${CMAKE_COMMAND} -E env MALI_AOT_JOBS=${MALI_AOT_LIFT_JOBS} --
                    $<TARGET_FILE:bionic2llvm> --lift-so "${_SO_PATH}" "${_GEN_DIR}"
                    ${_CLOSURE_ARGS}
                    ${_LIFT_OPT_ARGS}
                    --hook-Vulkan-calls --emit-ll-only
                COMMAND $<TARGET_FILE:bionic2llvm> --compile-ll-dir "${_GEN_DIR}/aot_ll_manifest.txt" "${_LIFTED_OBJ}" -j ${MALI_AOT_COMPILE_JOBS}
                DEPENDS ${_DEPS}
                COMMENT "Lifting ${DDK_TAG} cmpbe closure from ${_SO_PATH} via bionic2llvm (optimized=${MALI_ORACLE_OPTIMIZED}, full_closure=${MALI_ORACLE_FULL_CLOSURE})"
            )
            add_custom_target(${DDK_TAG}_lift_cmpbe DEPENDS "${_LIFTED_OBJ}" "${_GEN_DIR}/r54p3_plt_imports.inc")

            set(_EMBED_DRIVER_ASM "")
            set(_EMBED_DRIVER_DEP "")
            if(MALI_ORACLE_EMBED_GUEST_SO)
                mali_embed_guest_so(${DDK_TAG} "${_SO_PATH}" mali_embedded_driver_so "${_GEN_DIR}"
                    _EMBED_DRIVER_ASM _EMBED_DRIVER_DEP)
            endif()

            add_executable(ddk_${DDK_TAG}_compiler
                src/ddk_compiler/panthor_r54p3_oracle.cpp
                "${PROFILE_SRC}"
                src/ddk_compiler/r54p3_pass_hooks.cpp
                src/ddk_compiler/mali_compiler_runtime_core.cpp
        src/ddk_compiler/mali_compiler_kbase_stubs.cpp
        src/ddk_compiler/mali_compiler_jit_runtime.cpp
                src/ddk_compiler/mali_plt_dispatch.cpp
                src/ddk_compiler/host_dispatcher.cpp
                src/ddk_compiler/generated/mali_aot_forwarders_autogen.cpp
                src/ddk_compiler/generated/mali_plt_thunks_autogen.cpp
                "${_LIFTED_OBJ}"
                "${BIONIC_RUNTIME_HELPERS_OBJ}"
                ${PANTHOR_LIBCPP_OBJ}
                ${_EMBED_DRIVER_ASM}
                ${PANTHOR_EMBED_LIBCPP_ASM}
            )
            if(_EMBED_DRIVER_DEP)
                add_dependencies(ddk_${DDK_TAG}_compiler ${_EMBED_DRIVER_DEP})
            endif()
            if(PANTHOR_EMBED_LIBCPP_DEP)
                add_dependencies(ddk_${DDK_TAG}_compiler ${PANTHOR_EMBED_LIBCPP_DEP})
            endif()
            add_dependencies(ddk_${DDK_TAG}_compiler bionic_runtime_helpers)
            if(MALI_ORACLE_FULL_CLOSURE)
                add_dependencies(ddk_${DDK_TAG}_compiler ${DDK_TAG}_lift_cmpbe)
            else()
                add_dependencies(ddk_${DDK_TAG}_compiler ${DDK_TAG}_lift_cmpbe mali_jit)
            endif()
            if(DEFINED PANTHOR_LIBCPP_DEP)
                add_dependencies(ddk_${DDK_TAG}_compiler ${PANTHOR_LIBCPP_DEP})
            endif()
            target_compile_definitions(ddk_${DDK_TAG}_compiler PRIVATE MALI_NO_VK_WSI=1 CMPBE_CHUNKS_VERSION=${CHUNKS_VER})
            if(MALI_ORACLE_FULL_CLOSURE)
                target_compile_definitions(ddk_${DDK_TAG}_compiler PRIVATE MALI_AOT_NO_JIT=1)
            endif()
            if(MALI_ORACLE_OPTIMIZED)
                target_compile_options(ddk_${DDK_TAG}_compiler PRIVATE -O3)
            else()
                target_compile_options(ddk_${DDK_TAG}_compiler PRIVATE -O2)
            endif()
            target_include_directories(ddk_${DDK_TAG}_compiler PRIVATE
                "${_GEN_DIR}"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_compiler"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/mali_kbase_abi"
                "${AOT_INC_DIR}"
                "${VULKAN_INCLUDE_DIR}"
            )
            set_target_properties(ddk_${DDK_TAG}_compiler PROPERTIES ENABLE_EXPORTS ON)
            target_link_libraries(ddk_${DDK_TAG}_compiler PRIVATE mali_trace valhall_disasm_v${CHUNKS_VER} z atomic ${CMAKE_DL_LIBS} pthread m)
        endif()
    endfunction()

    add_mali_ddk_oracle(mtk_r32p1_jm-ares       MALI_AOT_MTK_R32P1_JM_SO       "ddk/libGLES_mali-ares-mtk-r32p1-jm.so"  src/ddk_compiler/profiles/ddk_profile_mtk_r32p1_jm-ares.cpp       32)
    add_mali_ddk_oracle(mtk_r38p1-corat          MALI_AOT_MTK_R38P1_SO          "ddk/libGLES_mali-corat-mtk-r38p1.so"    src/ddk_compiler/profiles/ddk_profile_mtk_r38p1-corat.cpp          38)
    add_mali_ddk_oracle(mtk_r44p1-nice          MALI_AOT_MTK_R44P1_SO          "ddk/libGLES_mali.r44p1.so"              src/ddk_compiler/profiles/ddk_profile_mtk_r44p1-nice.cpp          44)
    add_mali_ddk_oracle(mtk_r44p1-lava     MALI_AOT_MTK_R44P1_LAVA_SO     "ddk/libGLES_mali-lava-mtk-r44p1.so"     src/ddk_compiler/profiles/ddk_profile_mtk_r44p1-lava.cpp     44)
    add_mali_ddk_oracle(mtk_r44p1-rothko   MALI_AOT_MTK_R44P1_ROTHKO_SO   "ddk/libGLES_mali-rothko-mtk-r44p1.so"   src/ddk_compiler/profiles/ddk_profile_mtk_r44p1-rothko.cpp   44)
    add_mali_ddk_oracle(mtk_r49p1-dash          MALI_AOT_MTK_R49P1_SO          "ddk/libGLES_mali-dash-mtk-r49p1.so"     src/ddk_compiler/profiles/ddk_profile_mtk_r49p1-dash.cpp          49)
    add_mali_ddk_oracle(mtk_r49p1-op5aa5l1 MALI_AOT_MTK_R49P1_OP5AA5L1_SO "ddk/libGLES_mali-OP5AA5L1-mtk-r49p1.so" src/ddk_compiler/profiles/ddk_profile_mtk_r49p1-op5aa5l1.cpp 49)
    add_mali_ddk_oracle(mtk-r54p1-X6871          MALI_AOT_MTK_R54P1_SO          "ddk/libGLES_mali-X6871-mtk-r54p1.so"    src/ddk_compiler/profiles/ddk_profile_mtk-r54p1-X6871.cpp          54)

    function(add_mali_bifrost_ddk_oracle DDK_TAG SO_ENV_VAR SO_DEFAULT_REL PROFILE_SRC CHUNKS_VER)
        set(_SO_VAR "MALI_${DDK_TAG}_SO")
        if(NOT DEFINED ${_SO_VAR})
            if(DEFINED ENV{${SO_ENV_VAR}} AND EXISTS "$ENV{${SO_ENV_VAR}}")
                set(${_SO_VAR} "$ENV{${SO_ENV_VAR}}")
            elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${SO_DEFAULT_REL}")
                set(${_SO_VAR} "${CMAKE_CURRENT_SOURCE_DIR}/${SO_DEFAULT_REL}")
            endif()
        endif()
        if(DEFINED ${_SO_VAR} AND EXISTS "${${_SO_VAR}}")
            set(_SO_PATH "${${_SO_VAR}}")
            message(STATUS "Using ${DDK_TAG} Bifrost DDK binary: ${_SO_PATH} (cmpbe_chunks v${CHUNKS_VER})")
            set(_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/aot_gen_${DDK_TAG}")
            file(MAKE_DIRECTORY "${_GEN_DIR}")
            set(_LIFTED_OBJ "${_GEN_DIR}/r54p3_lifted.o")
            set(_DEPS bionic2llvm "${_SO_PATH}")
            if(MALI_ORACLE_FULL_CLOSURE)
                set(_CLOSURE_ARGS --closure-mode full)
            else()
                set(_CLOSURE_ARGS --closure-mode minimal --closure-depth 2 --cmpbe-only --bootstrap-seeds "${CMAKE_CURRENT_SOURCE_DIR}/bifrost_oracle_runtime/profiles/bootstrap_seeds_${DDK_TAG}.txt")
                if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/bifrost_oracle_runtime/profiles/aot_seeds_${DDK_TAG}.txt")
                    list(APPEND _CLOSURE_ARGS --seed-file "${CMAKE_CURRENT_SOURCE_DIR}/bifrost_oracle_runtime/profiles/aot_seeds_${DDK_TAG}.txt")
                    list(APPEND _DEPS "${CMAKE_CURRENT_SOURCE_DIR}/bifrost_oracle_runtime/profiles/aot_seeds_${DDK_TAG}.txt")
                endif()
            endif()
            add_custom_command(
                OUTPUT "${_LIFTED_OBJ}" "${_GEN_DIR}/r54p3_plt_imports.inc"
                COMMAND ${CMAKE_COMMAND} -E env MALI_AOT_JOBS=${MALI_AOT_LIFT_JOBS} --
                    $<TARGET_FILE:bionic2llvm> --lift-so "${_SO_PATH}" "${_GEN_DIR}"
                    ${_CLOSURE_ARGS}
                    ${_LIFT_OPT_ARGS}
                    --hook-Vulkan-calls --emit-ll-only
                COMMAND $<TARGET_FILE:bionic2llvm> --compile-ll-dir "${_GEN_DIR}/aot_ll_manifest.txt" "${_LIFTED_OBJ}" -j ${MALI_AOT_COMPILE_JOBS}
                DEPENDS ${_DEPS}
                COMMENT "Lifting ${DDK_TAG} Bifrost cmpbe closure from ${_SO_PATH} via bionic2llvm (optimized=${MALI_ORACLE_OPTIMIZED}, full_closure=${MALI_ORACLE_FULL_CLOSURE})"
            )
            add_custom_target(${DDK_TAG}_lift_cmpbe DEPENDS "${_LIFTED_OBJ}" "${_GEN_DIR}/r54p3_plt_imports.inc")

            set(_EMBED_DRIVER_ASM "")
            set(_EMBED_DRIVER_DEP "")
            if(MALI_ORACLE_EMBED_GUEST_SO)
                mali_embed_guest_so(${DDK_TAG} "${_SO_PATH}" mali_embedded_driver_so "${_GEN_DIR}"
                    _EMBED_DRIVER_ASM _EMBED_DRIVER_DEP)
            endif()

            add_executable(ddk_${DDK_TAG}_compiler
                bifrost_oracle_runtime/bifrost_oracle.cpp
                "${PROFILE_SRC}"
                src/ddk_compiler/r54p3_pass_hooks.cpp
                src/ddk_compiler/mali_compiler_runtime_core.cpp
        src/ddk_compiler/mali_compiler_kbase_stubs.cpp
        src/ddk_compiler/mali_compiler_jit_runtime.cpp
                src/ddk_compiler/mali_plt_dispatch.cpp
                src/ddk_compiler/host_dispatcher.cpp
                src/ddk_compiler/generated/mali_aot_forwarders_autogen.cpp
                src/ddk_compiler/generated/mali_plt_thunks_autogen.cpp
                "${_LIFTED_OBJ}"
                "${BIONIC_RUNTIME_HELPERS_OBJ}"
                ${PANTHOR_LIBCPP_OBJ}
                ${_EMBED_DRIVER_ASM}
                ${PANTHOR_EMBED_LIBCPP_ASM}
            )
            if(_EMBED_DRIVER_DEP)
                add_dependencies(ddk_${DDK_TAG}_compiler ${_EMBED_DRIVER_DEP})
            endif()
            if(PANTHOR_EMBED_LIBCPP_DEP)
                add_dependencies(ddk_${DDK_TAG}_compiler ${PANTHOR_EMBED_LIBCPP_DEP})
            endif()
            add_dependencies(ddk_${DDK_TAG}_compiler bionic_runtime_helpers)
            if(MALI_ORACLE_FULL_CLOSURE)
                add_dependencies(ddk_${DDK_TAG}_compiler ${DDK_TAG}_lift_cmpbe)
            else()
                add_dependencies(ddk_${DDK_TAG}_compiler ${DDK_TAG}_lift_cmpbe mali_jit)
            endif()
            if(DEFINED PANTHOR_LIBCPP_DEP)
                add_dependencies(ddk_${DDK_TAG}_compiler ${PANTHOR_LIBCPP_DEP})
            endif()
            target_compile_definitions(ddk_${DDK_TAG}_compiler PRIVATE
                MALI_NO_VK_WSI=1
                CMPBE_CHUNKS_VERSION=${CHUNKS_VER}
                MALI_BIFROST_ORACLE=1
            )
            if(MALI_ORACLE_FULL_CLOSURE)
                target_compile_definitions(ddk_${DDK_TAG}_compiler PRIVATE MALI_AOT_NO_JIT=1)
            endif()
            if(MALI_ORACLE_OPTIMIZED)
                target_compile_options(ddk_${DDK_TAG}_compiler PRIVATE -O3)
            else()
                target_compile_options(ddk_${DDK_TAG}_compiler PRIVATE -O2)
            endif()
            target_include_directories(ddk_${DDK_TAG}_compiler PRIVATE
                "${_GEN_DIR}"
                "${CMAKE_CURRENT_SOURCE_DIR}"
                "${CMAKE_CURRENT_SOURCE_DIR}/bifrost_oracle_runtime"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_compiler"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/mali_kbase_abi"
                "${AOT_INC_DIR}"
                "${VULKAN_INCLUDE_DIR}"
            )
            set_target_properties(ddk_${DDK_TAG}_compiler PROPERTIES ENABLE_EXPORTS ON)
            target_link_libraries(ddk_${DDK_TAG}_compiler PRIVATE mali_trace bifrost_disasm_v${CHUNKS_VER} z atomic ${CMAKE_DL_LIBS} pthread m)
        endif()
    endfunction()

    add_mali_bifrost_ddk_oracle(mtk_r32p1_bifrost-flare MALI_AOT_MTK_R32P1_BIFROST_SO "ddk/libGLES_mali-flare-mtk-r32p1-bifrost.so" bifrost_oracle_runtime/profiles/ddk_profile_mtk_r32p1_bifrost-flare.cpp 32)
    add_mali_bifrost_ddk_oracle(exynos_r38p1_bifrost-starlte MALI_AOT_EXYNOS9810_R38P1_BIFROST_SO "ddk/libGLES_mali-exynos9810-exynose-r38p1-bifrost.so" bifrost_oracle_runtime/profiles/ddk_profile_exynos_r38p1_bifrost-starlte.cpp 38)

endif()


foreach(_BIF_VER 32 38)
    add_library(bifrost_disasm_v${_BIF_VER} STATIC
        bifrost_oracle_runtime/bifrost_disasm.c
    )
    target_compile_definitions(bifrost_disasm_v${_BIF_VER} PUBLIC CMPBE_CHUNKS_VERSION=${_BIF_VER})
    target_include_directories(bifrost_disasm_v${_BIF_VER} PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/bifrost_oracle_runtime"
    )
    target_compile_options(bifrost_disasm_v${_BIF_VER} PRIVATE -O2 -Wall)
endforeach()

add_library(mali_trace STATIC
    src/ddk_compiler/trace/trace_classifier.cpp
    src/ddk_compiler/trace/trace_recorder.cpp
    src/ddk_compiler/trace/trace_model.cpp
    src/ddk_compiler/trace/trace_emitters.cpp
)
target_include_directories(mali_trace PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_compiler"
)
target_compile_options(mali_trace PRIVATE -O2 -Wall -fPIC)

enable_testing()
add_executable(test_mali_trace
    tests/test_mali_trace.cpp
)
target_link_libraries(test_mali_trace PRIVATE mali_trace pthread)
add_test(NAME test_mali_trace COMMAND test_mali_trace)

add_executable(test_driver_image_locator
    tests/test_driver_image_locator.cpp
)
target_include_directories(test_driver_image_locator PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_compiler"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/bionic_runtime/include")
target_link_libraries(test_driver_image_locator PRIVATE dl)
add_test(NAME test_driver_image_locator COMMAND test_driver_image_locator)

add_executable(test_embedded_guest_image
    tests/test_embedded_guest_image.cpp
)
target_include_directories(test_embedded_guest_image PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_compiler"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/bionic_runtime/include")
target_compile_definitions(test_embedded_guest_image PRIVATE
    MALI_EMBED_SCRIPT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_guest_so.py"
)
target_link_libraries(test_embedded_guest_image PRIVATE z)
add_test(NAME test_embedded_guest_image COMMAND test_embedded_guest_image)

foreach(_TAG google_r54p3 mtk_r32p1_jm-ares mtk_r38p1-corat mtk_r44p1-nice mtk_r44p1-lava mtk_r44p1-rothko mtk_r49p1-dash mtk_r49p1-op5aa5l1 mtk-r54p1-X6871)
    add_executable(test_ddk_profile_${_TAG}
        tests/test_ddk_profile.cpp
        src/ddk_compiler/profiles/ddk_profile_${_TAG}.cpp
    )
    target_include_directories(test_ddk_profile_${_TAG} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_compiler")
    add_test(NAME test_ddk_profile_${_TAG} COMMAND test_ddk_profile_${_TAG})
endforeach()


add_executable(test_bifrost_disasm
    tests/test_bifrost_disasm.c
)
target_link_libraries(test_bifrost_disasm PRIVATE bifrost_disasm_v32)
add_test(NAME test_bifrost_disasm COMMAND test_bifrost_disasm)

add_executable(test_ddk_profile_mtk_r32p1_bifrost-flare
    tests/test_ddk_profile.cpp
    bifrost_oracle_runtime/profiles/ddk_profile_mtk_r32p1_bifrost-flare.cpp
)
target_include_directories(test_ddk_profile_mtk_r32p1_bifrost-flare PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_compiler"
    "${CMAKE_CURRENT_SOURCE_DIR}/bifrost_oracle_runtime"
)
add_test(NAME test_ddk_profile_mtk_r32p1_bifrost-flare COMMAND test_ddk_profile_mtk_r32p1_bifrost-flare)

add_executable(test_bifrost_disasm_v38
    tests/test_bifrost_disasm.c
)
target_link_libraries(test_bifrost_disasm_v38 PRIVATE bifrost_disasm_v38)
add_test(NAME test_bifrost_disasm_v38 COMMAND test_bifrost_disasm_v38)

add_executable(test_ddk_profile_exynos_r38p1_bifrost-starlte
    tests/test_ddk_profile.cpp
    bifrost_oracle_runtime/profiles/ddk_profile_exynos_r38p1_bifrost-starlte.cpp
)
target_include_directories(test_ddk_profile_exynos_r38p1_bifrost-starlte PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ddk_compiler"
    "${CMAKE_CURRENT_SOURCE_DIR}/bifrost_oracle_runtime"
)
add_test(NAME test_ddk_profile_exynos_r38p1_bifrost-starlte COMMAND test_ddk_profile_exynos_r38p1_bifrost-starlte)

find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME test_bringup_tools COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bringup_tools.py")
    add_test(NAME test_seeds_tool COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_seeds_tool.py")
    add_test(NAME test_adc_sbc COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_adc_sbc.py")
    add_test(NAME test_cmpbe_chunks_versions COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cmpbe_chunks_versions.py")
    if(TARGET ddk_google_r54p3_compiler)
        add_test(NAME test_lir_full_no_zero_bbs COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lir_full_no_zero_bbs.py" $<TARGET_FILE:ddk_google_r54p3_compiler> "${CMAKE_CURRENT_SOURCE_DIR}/nop.spv")
    endif()
endif()

install(TARGETS mali_r55p0_pass_runner DESTINATION bin)

# Decoupled `src/` subproject hierarchy (Checkpoint v21):
#   bionic_runtime, ddk_compiler_plugins, ddk_vulkan_icd_plugins,
#   ddk_vulkan_icd (dual-mode UAPI + KBASE_EMU_DIRECT + minimal CSF test stub),
#   and testing/lifting_conformance (qemu-aarch64-static vs bionic2llvm diff harness).
add_subdirectory(src)
