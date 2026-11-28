cmake_minimum_required(VERSION 3.16)
project(bionic2llvm_diff_runner C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

# Host x86-64 unit runner that dlopens libmali_jit.so to lift and run a single guest RVA.
add_executable(aot_unit_runner aot_unit_runner.cpp)
target_link_libraries(aot_unit_runner PRIVATE dl)
target_link_options(aot_unit_runner PRIVATE -Wl,--export-dynamic)

# Optional cross-build of the freestanding AArch64 qemu_unit_harness binary.
find_program(CLANG_BIN NAMES clang)
find_program(LLD_BIN NAMES ld.lld)
find_program(AARCH64_CC NAMES aarch64-linux-gnu-gcc aarch64-none-linux-gnu-gcc)

if(CLANG_BIN AND LLD_BIN)
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/qemu_unit_harness
        COMMAND ${CLANG_BIN} --target=aarch64-linux-gnu -O2 -ffreestanding -nostdlib -static -fuse-ld=lld
                ${CMAKE_CURRENT_SOURCE_DIR}/qemu_unit_harness.c
                -o ${CMAKE_CURRENT_BINARY_DIR}/qemu_unit_harness
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/qemu_unit_harness.c
        COMMENT "Cross-compiling freestanding AArch64 qemu_unit_harness with ${CLANG_BIN} + lld"
    )
    add_custom_target(qemu_unit_harness_bin ALL
        DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/qemu_unit_harness)
elseif(AARCH64_CC)
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/qemu_unit_harness
        COMMAND ${AARCH64_CC} -O2 -ffreestanding -nostdlib -static
                ${CMAKE_CURRENT_SOURCE_DIR}/qemu_unit_harness.c
                -o ${CMAKE_CURRENT_BINARY_DIR}/qemu_unit_harness
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/qemu_unit_harness.c
        COMMENT "Cross-compiling freestanding AArch64 qemu_unit_harness with ${AARCH64_CC}"
    )
    add_custom_target(qemu_unit_harness_bin ALL
        DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/qemu_unit_harness)
else()
    message(STATUS "Neither clang+ld.lld nor aarch64-linux-gnu-gcc found; run ./build_qemu_harness.sh with CLANG_AARCH64=/path/to/clang.")
endif()
