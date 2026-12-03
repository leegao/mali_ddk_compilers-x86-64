# Zero-LLVM shared ELF64 image parser and Mali HAL discovery library.
add_library(mali_elf_image STATIC
    elf64_image.cpp
)
set_target_properties(mali_elf_image PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(mali_elf_image PRIVATE -O2 -fPIC)
target_include_directories(mali_elf_image PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
)
