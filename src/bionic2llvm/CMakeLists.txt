# Core AArch64-to-x86-64 lifting libraries exported for all downstream targets
# (bionic2llvm, mali_jit, bionic2llvm_ko, Vulkan ICD, and conformance tests).

add_library(bionic2llvm_decoder STATIC
    lifting/aarch64_mc_decoder.cpp
    driver/diagnostic_sink.cpp
)
set_target_properties(bionic2llvm_decoder PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(bionic2llvm_decoder PRIVATE -O2 -fPIC)
target_include_directories(bionic2llvm_decoder PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${LLVM21_INC_DIR}"
)
target_link_libraries(bionic2llvm_decoder PUBLIC
    ${LLVM21_LINK_LIBS}
)

add_library(bionic2llvm_core STATIC
    ir/lifted_ir_builder.cpp
    ir/lifted_ir_printer.cpp
    cli/cli_options.cpp
    driver/chunk_cache.cpp
    driver/lifting_session.cpp
    lifting/elf_callgraph.cpp
    lifting/lifter_plugin_registry.cpp
    lifting/pic_jump_table.cpp
    lifting/wrapper_emitter.cpp
    lifting/aarch64_ir_lifter.cpp
    lifting/lift_scalar_alu.cpp
    lifting/lift_memory_atomic.cpp
    lifting/lift_branch_sys.cpp
    lifting/aarch64_ir_lifter_simd.cpp
    lowering/bionic_llvm_passes.cpp
    lowering/lowering_pipeline.cpp
    lowering/aarch64_opt_passes.cpp
    lowering/passes.cpp
    lowering/pass_guest_stack_alignment.cpp
    llvm_backend.cpp
)
set_target_properties(bionic2llvm_core PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(bionic2llvm_core PRIVATE -O2 -fPIC)
target_include_directories(bionic2llvm_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/src/aarch64_abi"
    "${CMAKE_SOURCE_DIR}/src/mali_kbase_abi"
)
target_link_libraries(bionic2llvm_core PUBLIC
    bionic2llvm_decoder
    mali_elf_image
)

add_test(
    NAME test_lifted_ir_header_hygiene
    COMMAND ${CMAKE_CXX_COMPILER} -std=c++20 -fsyntax-only -Wno-pragma-once-outside-header
            -x c++-header -I "${CMAKE_CURRENT_SOURCE_DIR}"
            "${CMAKE_CURRENT_SOURCE_DIR}/ir/lifted_ir.hpp"
)

add_executable(test_chunk_cache "${CMAKE_SOURCE_DIR}/tests/test_chunk_cache.cpp")
set_target_properties(test_chunk_cache PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
target_compile_options(test_chunk_cache PRIVATE -O2 -fPIC)
target_link_libraries(test_chunk_cache PRIVATE bionic2llvm_core)
if(LLVM21_RPATH_DIR)
    set_target_properties(test_chunk_cache PROPERTIES BUILD_RPATH "${LLVM21_RPATH_DIR}")
endif()
add_test(NAME test_chunk_cache COMMAND test_chunk_cache)

add_executable(test_cli_options "${CMAKE_SOURCE_DIR}/tests/test_cli_options.cpp")
set_target_properties(test_cli_options PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
target_compile_options(test_cli_options PRIVATE -O2 -fPIC)
target_link_libraries(test_cli_options PRIVATE bionic2llvm_core)
if(LLVM21_RPATH_DIR)
    set_target_properties(test_cli_options PROPERTIES BUILD_RPATH "${LLVM21_RPATH_DIR}")
endif()
add_test(NAME test_cli_options COMMAND test_cli_options)

add_executable(test_aot_jit_ir_equivalence "${CMAKE_SOURCE_DIR}/tests/test_aot_jit_ir_equivalence.cpp")
set_target_properties(test_aot_jit_ir_equivalence PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
target_compile_options(test_aot_jit_ir_equivalence PRIVATE -O2 -fPIC)
target_link_libraries(test_aot_jit_ir_equivalence PRIVATE bionic2llvm_core)
if(LLVM21_RPATH_DIR)
    set_target_properties(test_aot_jit_ir_equivalence PROPERTIES BUILD_RPATH "${LLVM21_RPATH_DIR}")
endif()
add_test(NAME test_aot_jit_ir_equivalence COMMAND test_aot_jit_ir_equivalence)

add_executable(test_direct_vs_text_lowering
    ${CMAKE_SOURCE_DIR}/tests/test_direct_vs_text_lowering.cpp
)
set_target_properties(test_direct_vs_text_lowering PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
target_compile_options(test_direct_vs_text_lowering PRIVATE -O2 -fPIC)
target_link_libraries(test_direct_vs_text_lowering PRIVATE bionic2llvm_core)
if(LLVM21_RPATH_DIR)
    set_target_properties(test_direct_vs_text_lowering PROPERTIES BUILD_RPATH "${LLVM21_RPATH_DIR}")
endif()
add_test(NAME test_direct_vs_text_lowering COMMAND test_direct_vs_text_lowering)
