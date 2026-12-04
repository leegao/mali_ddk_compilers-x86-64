# DDK-specific metadata library (`src/ddk_metadata/`).
# Splits header-only Build-ID-guarded BSS descriptors (`mali_ddk_bss_metadata`)
# from the compiled-once 64k-line r54p3 debug symbol table (`mali_ddk_metadata`)
# so `bionic_runtime` does not force the symbol table onto DDK-agnostic consumers.

add_library(mali_ddk_bss_metadata INTERFACE)
target_include_directories(mali_ddk_bss_metadata INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(mali_ddk_bss_metadata INTERFACE mali_elf_image)

add_library(mali_ddk_metadata STATIC
    src/r54p3_debug_symbols.cpp
)
set_target_properties(mali_ddk_metadata PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(mali_ddk_metadata PRIVATE -O2 -fPIC)
target_link_libraries(mali_ddk_metadata PUBLIC mali_ddk_bss_metadata)
