# Shared Mali ELF domain entrypoint discovery utility used by both
# ddk_compiler_plugins and ddk_vulkan_icd_plugins without cross-plugin coupling.
add_library(mali_ddk_discovery STATIC
    src/mali_domain_entry_discovery.cpp
)
set_target_properties(mali_ddk_discovery PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(mali_ddk_discovery PRIVATE -O2 -fPIC)
target_include_directories(mali_ddk_discovery PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/src/bionic2llvm"
    "${CMAKE_SOURCE_DIR}/src"
    "${LLVM21_INC_DIR}"
)
target_link_libraries(mali_ddk_discovery PUBLIC bionic2llvm_core)
