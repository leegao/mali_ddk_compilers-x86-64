add_library(mali_bionic_runtime STATIC
    src/mali_bionic_runtime_abi.cpp
    src/bionic_pthread_futex.cpp
    src/bionic_libc_plt_dispatch.cpp
    src/aot_so_profiler.cpp
    src/crash_diagnostics.cpp
    src/jit_fallback_session.cpp
    src/plt_dispatch_registry.cpp
    src/guest_image_bootstrap.cpp
    src/aot_debug_line.cpp
    src/mali_guest_image_mapper.cpp
)
set_target_properties(mali_bionic_runtime PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(mali_bionic_runtime PRIVATE -O2 -fPIC)
target_include_directories(mali_bionic_runtime PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(mali_bionic_runtime PUBLIC aarch64_abi mali_elf_image z pthread ${CMAKE_DL_LIBS})

add_executable(test_bionic_runtime_mt
    tests/test_bionic_runtime_mt.cpp
)
set_target_properties(test_bionic_runtime_mt PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
)
target_compile_options(test_bionic_runtime_mt PRIVATE -O2)
target_link_libraries(test_bionic_runtime_mt PRIVATE mali_bionic_runtime pthread)
add_test(NAME test_bionic_runtime_mt COMMAND test_bionic_runtime_mt)

option(MALI_ENABLE_TSAN_RUNTIME_TEST "Build and register ThreadSanitizer variant of test_bionic_runtime_mt" OFF)
if(MALI_ENABLE_TSAN_RUNTIME_TEST)
    add_executable(test_bionic_runtime_mt_tsan
        tests/test_bionic_runtime_mt.cpp
        src/mali_bionic_runtime_abi.cpp
        src/bionic_pthread_futex.cpp
        src/bionic_libc_plt_dispatch.cpp
        src/aot_so_profiler.cpp
        src/crash_diagnostics.cpp
        src/jit_fallback_session.cpp
        src/plt_dispatch_registry.cpp
        src/guest_image_bootstrap.cpp
    src/aot_debug_line.cpp
    src/mali_guest_image_mapper.cpp
    )
    set_target_properties(test_bionic_runtime_mt_tsan PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
    )
    target_include_directories(test_bionic_runtime_mt_tsan PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_SOURCE_DIR}/src/aarch64_abi"
        )
    target_compile_options(test_bionic_runtime_mt_tsan PRIVATE -O1 -g -fsanitize=thread)
    target_link_options(test_bionic_runtime_mt_tsan PRIVATE -fsanitize=thread)
    target_link_libraries(test_bionic_runtime_mt_tsan PRIVATE aarch64_abi mali_elf_image z pthread ${CMAKE_DL_LIBS})
    add_test(NAME test_bionic_runtime_mt_tsan COMMAND test_bionic_runtime_mt_tsan)
endif()
