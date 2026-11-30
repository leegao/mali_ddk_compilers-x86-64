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
endif()
