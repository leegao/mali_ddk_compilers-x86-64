set(MALI_BIONIC_RUNTIME_SRCS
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
    src/guest_vfs_bridge.cpp
    src/guest_va_arena.cpp
)

add_library(mali_bionic_runtime STATIC ${MALI_BIONIC_RUNTIME_SRCS})
set_target_properties(mali_bionic_runtime PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(mali_bionic_runtime PRIVATE -O2 -fPIC)
target_include_directories(mali_bionic_runtime PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(mali_bionic_runtime PUBLIC aarch64_abi mali_elf_image m z pthread ${CMAKE_DL_LIBS})
target_link_libraries(mali_bionic_runtime PRIVATE mali_ddk_bss_metadata)

add_executable(test_bionic_runtime_mt
    tests/test_bionic_runtime_mt.cpp
)
set_target_properties(test_bionic_runtime_mt PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
)
# -UNDEBUG: test_bionic_runtime_mt.cpp relies on assert() for side-effecting
# calls (lock/dispatch/reserve); Release -DNDEBUG would compile them out and
# the arena test then dereferenced MAP_FAILED. The source also #undefs NDEBUG.
target_compile_options(test_bionic_runtime_mt PRIVATE -O2 -UNDEBUG)
target_link_libraries(test_bionic_runtime_mt PRIVATE mali_bionic_runtime mali_ddk_metadata pthread)
add_test(NAME test_bionic_runtime_mt COMMAND test_bionic_runtime_mt)

option(MALI_ENABLE_TSAN_RUNTIME_TEST "Build and register ThreadSanitizer variant of test_bionic_runtime_mt" OFF)
if(MALI_ENABLE_TSAN_RUNTIME_TEST)
    add_executable(test_bionic_runtime_mt_tsan
        tests/test_bionic_runtime_mt.cpp
        ${MALI_BIONIC_RUNTIME_SRCS}
    )
    set_target_properties(test_bionic_runtime_mt_tsan PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
    )
    target_include_directories(test_bionic_runtime_mt_tsan PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_SOURCE_DIR}/src/aarch64_abi"
    )
    target_compile_options(test_bionic_runtime_mt_tsan PRIVATE -O1 -g -fsanitize=thread -UNDEBUG)
    target_link_options(test_bionic_runtime_mt_tsan PRIVATE -fsanitize=thread)
    target_link_libraries(test_bionic_runtime_mt_tsan PRIVATE aarch64_abi mali_elf_image mali_ddk_metadata m z pthread ${CMAKE_DL_LIBS})
    add_test(NAME test_bionic_runtime_mt_tsan COMMAND test_bionic_runtime_mt_tsan)
endif()
