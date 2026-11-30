set(DIFF_WORK_DIR "${CMAKE_CURRENT_BINARY_DIR}/diff_work")
file(MAKE_DIRECTORY "${DIFF_WORK_DIR}")

set(QEMU_AARCH64_BIN "${CMAKE_SOURCE_DIR}/qemu-static/qemu-aarch64-static")
if(EXISTS "${QEMU_AARCH64_BIN}")
    add_executable(test_bionic2llvm_qemu_diff
        test_bionic2llvm_qemu_diff.cpp
        "${CMAKE_SOURCE_DIR}/src/bionic2llvm/lifting/aarch64_mc_decoder.cpp"
        "${CMAKE_SOURCE_DIR}/src/bionic2llvm/lifting/elf_callgraph.cpp"
        "${CMAKE_SOURCE_DIR}/src/bionic2llvm/lifting/pic_jump_table.cpp"
        "${CMAKE_SOURCE_DIR}/src/bionic2llvm/lifting/wrapper_emitter.cpp"
        "${CMAKE_SOURCE_DIR}/src/bionic2llvm/lifting/aarch64_ir_lifter.cpp"
        "${CMAKE_SOURCE_DIR}/src/bionic2llvm/lifting/aarch64_ir_lifter_simd.cpp"
        "${CMAKE_SOURCE_DIR}/src/bionic2llvm/lowering/passes.cpp"
        "${CMAKE_SOURCE_DIR}/src/bionic2llvm/lowering/pass_guest_stack_alignment.cpp"
        "${CMAKE_SOURCE_DIR}/src/bionic2llvm/llvm_backend.cpp"
    )
    set_target_properties(test_bionic2llvm_qemu_diff PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
    )
    target_compile_options(test_bionic2llvm_qemu_diff PRIVATE -O2 -fPIC)
    target_compile_definitions(test_bionic2llvm_qemu_diff PRIVATE
        QEMU_AARCH64_PATH="${QEMU_AARCH64_BIN}"
        DIFF_WORK_DIR="${DIFF_WORK_DIR}"
    )
    target_include_directories(test_bionic2llvm_qemu_diff PRIVATE
        "${CMAKE_SOURCE_DIR}/src/bionic2llvm"
        "${CMAKE_SOURCE_DIR}/src/mali_kbase_abi"
        "${LLVM21_INC_DIR}"
    )
    target_link_libraries(test_bionic2llvm_qemu_diff PRIVATE
        ${LLVM21_LINK_LIBS}
        ${CMAKE_DL_LIBS}
        pthread
    )
    if(LLVM21_RPATH_DIR)
        set_target_properties(test_bionic2llvm_qemu_diff PROPERTIES
            BUILD_RPATH "${LLVM21_RPATH_DIR}"
        )
    endif()
    add_test(NAME test_bionic2llvm_qemu_diff COMMAND test_bionic2llvm_qemu_diff)
endif()
