# DDK-specific metadata library (`src/ddk_metadata/`).
# Compiles the 64k-line r54p3 debug symbol table ONCE and owns DDK-specific
# BSS seeding descriptors so neither `bionic_runtime` nor `ddk_vulkan_icd`
# depends on `src/ddk_compiler/`.

add_library(mali_ddk_metadata STATIC
    src/r54p3_debug_symbols.cpp
)
set_target_properties(mali_ddk_metadata PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(mali_ddk_metadata PRIVATE -O2 -fPIC)
target_include_directories(mali_ddk_metadata PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(mali_ddk_metadata PUBLIC mali_elf_image)
