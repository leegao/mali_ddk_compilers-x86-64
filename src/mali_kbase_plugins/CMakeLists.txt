if(TARGET lifted_mali_kbase_mt6878_r44p1_ko_archive AND TARGET lifted_mali_kbase_husky_r54p1_ko_archive)
    add_executable(test_mali_kbase_ko_workload
        test_mali_kbase_ko_workload.cpp
    )
    set_target_properties(test_mali_kbase_ko_workload PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
    )
    target_compile_options(test_mali_kbase_ko_workload PRIVATE -O2)
    target_include_directories(test_mali_kbase_ko_workload PRIVATE
        "${CMAKE_SOURCE_DIR}/src/mali_kbase_abi"
    )
    add_dependencies(test_mali_kbase_ko_workload
        lifted_mali_kbase_mt6878_r44p1_ko_archive
        lifted_mali_kbase_husky_r54p1_ko_archive
    )
    target_link_libraries(test_mali_kbase_ko_workload PRIVATE
        lifted_kbase_abi
        "${CMAKE_BINARY_DIR}/lifted_ko/liblifted_mali_kbase_mt6878_r44p1_ko.a"
        "${CMAKE_BINARY_DIR}/lifted_ko/liblifted_mali_kbase_husky_r54p1_ko.a"
        pthread
    )
    add_test(NAME test_mali_kbase_ko_workload COMMAND test_mali_kbase_ko_workload)

    set(QEMU_AARCH64_BIN "${CMAKE_SOURCE_DIR}/qemu-static/qemu-aarch64-static")
    if(EXISTS "${QEMU_AARCH64_BIN}")
        set(KO_DIFF_WORK_DIR "${CMAKE_CURRENT_BINARY_DIR}/ko_diff_work")
        file(MAKE_DIRECTORY "${KO_DIFF_WORK_DIR}")
        add_executable(test_ko_qemu_diff
            test_ko_qemu_diff.cpp
            elf_ko_loader.cpp
            "${CMAKE_SOURCE_DIR}/src/bionic2llvm/lifting/aarch64_mc_decoder.cpp"
        )
        set_target_properties(test_ko_qemu_diff PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
        )
        target_compile_options(test_ko_qemu_diff PRIVATE -O2 -fPIC)
        target_compile_definitions(test_ko_qemu_diff PRIVATE
            QEMU_AARCH64_PATH="${QEMU_AARCH64_BIN}"
            KO_DIFF_WORK_DIR="${KO_DIFF_WORK_DIR}"
            KO_KERNEL_DIR="${CMAKE_SOURCE_DIR}/kernel"
        )
        target_include_directories(test_ko_qemu_diff PRIVATE
            "${CMAKE_SOURCE_DIR}/src"
            "${CMAKE_SOURCE_DIR}/src/bionic2llvm"
            "${CMAKE_SOURCE_DIR}/src/mali_kbase_abi"
            "${LLVM21_INC_DIR}"
        )
        set(_ko_diff_deps
            lifted_mali_kbase_mt6878_r44p1_ko_archive
            lifted_mali_kbase_husky_r54p1_ko_archive
        )
        set(_ko_diff_libs
            "${CMAKE_BINARY_DIR}/lifted_ko/liblifted_mali_kbase_mt6878_r44p1_ko.a"
            "${CMAKE_BINARY_DIR}/lifted_ko/liblifted_mali_kbase_husky_r54p1_ko.a"
        )
        if(TARGET lifted_mali_kbase_gs201_r47p0_csf_5_10_198_ko_archive)
            list(APPEND _ko_diff_deps lifted_mali_kbase_gs201_r47p0_csf_5_10_198_ko_archive)
            list(APPEND _ko_diff_libs "${CMAKE_BINARY_DIR}/lifted_ko/liblifted_mali_kbase_gs201_r47p0_csf_5_10_198_ko.a")
            target_compile_definitions(test_ko_qemu_diff PRIVATE HAVE_KO_GS201_CSF=1)
        endif()
        if(TARGET lifted_mali_kbase_gs101_r47p0_jm_5_10_198_ko_archive)
            list(APPEND _ko_diff_deps lifted_mali_kbase_gs101_r47p0_jm_5_10_198_ko_archive)
            list(APPEND _ko_diff_libs "${CMAKE_BINARY_DIR}/lifted_ko/liblifted_mali_kbase_gs101_r47p0_jm_5_10_198_ko.a")
            target_compile_definitions(test_ko_qemu_diff PRIVATE HAVE_KO_GS101_JM=1)
        endif()
        add_dependencies(test_ko_qemu_diff ${_ko_diff_deps})
        target_link_libraries(test_ko_qemu_diff PRIVATE
            lifted_kbase_abi
            ${_ko_diff_libs}
            ${LLVM21_LINK_LIBS}
            pthread
        )
        if(LLVM21_RPATH_DIR)
            set_target_properties(test_ko_qemu_diff PROPERTIES
                BUILD_RPATH "${LLVM21_RPATH_DIR}"
            )
        endif()
        add_test(NAME test_ko_qemu_diff COMMAND test_ko_qemu_diff)
    endif()
endif()
