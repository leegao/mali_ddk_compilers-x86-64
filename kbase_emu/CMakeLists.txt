# Standalone `libmali_kbase_emu` subproject.
#
# Provides the full /dev/mali0 CSF + lifted `.ko` emulator and FFI orchestration
# layer (`kbase_emu_ffi.h`) cleanly decoupled from both the stable compiler-only
# oracle (`oracle_runtime/`) and Mesa/PanVK (`panthor_kbase_adapter`).

cmake_minimum_required(VERSION 3.16)
project(mali_kbase_emu LANGUAGES C)

set(KBASE_EMU_SRCS
    src/mali_kbase_emu.c
    src/kbase_emu_ffi.c
    src/kbase_emu_ko_aliases.c
    src/lifted_csffw.c
)

set(KBASE_EMU_KO_LIBS
    lifted_kbase_abi
    "${CMAKE_BINARY_DIR}/lifted_ko/liblifted_mali_kbase_mt6878_r44p1_ko.a"
    "${CMAKE_BINARY_DIR}/lifted_ko/liblifted_mali_kbase_husky_r54p1_ko.a"
)

add_library(mali_kbase_emu_static STATIC ${KBASE_EMU_SRCS})
set_target_properties(mali_kbase_emu_static PROPERTIES
    OUTPUT_NAME mali_kbase_emu
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(mali_kbase_emu_static PRIVATE -O2 -fPIC)
target_include_directories(mali_kbase_emu_static PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/emulator"
)
add_dependencies(mali_kbase_emu_static
    lifted_mali_kbase_mt6878_r44p1_ko_archive
    lifted_mali_kbase_husky_r54p1_ko_archive
)
target_link_libraries(mali_kbase_emu_static PUBLIC ${KBASE_EMU_KO_LIBS} pthread dl)

add_library(mali_kbase_emu SHARED ${KBASE_EMU_SRCS})
set_target_properties(mali_kbase_emu PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(mali_kbase_emu PRIVATE -O2 -fPIC)
target_include_directories(mali_kbase_emu PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/emulator"
)
add_dependencies(mali_kbase_emu
    lifted_mali_kbase_mt6878_r44p1_ko_archive
    lifted_mali_kbase_husky_r54p1_ko_archive
)
target_link_options(mali_kbase_emu PRIVATE -Wl,-Bsymbolic -Wl,-Bsymbolic-functions)
target_link_libraries(mali_kbase_emu PRIVATE ${KBASE_EMU_KO_LIBS} pthread dl)

add_executable(test_kbase_emu tests/test_kbase_emu.c)
set_target_properties(test_kbase_emu PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(test_kbase_emu PRIVATE -O2)
target_link_libraries(test_kbase_emu PRIVATE mali_kbase_emu pthread dl)
add_test(NAME test_kbase_emu COMMAND test_kbase_emu)
