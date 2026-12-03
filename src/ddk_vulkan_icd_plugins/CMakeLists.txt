add_library(ddk_vulkan_icd_plugins STATIC
    src/ddk_vulkan_icd_plugin.cpp
    src/mali_domain_entry_discovery.cpp
)
set_target_properties(ddk_vulkan_icd_plugins PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(ddk_vulkan_icd_plugins PRIVATE -O2 -fPIC)
target_include_directories(ddk_vulkan_icd_plugins PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/src/bionic2llvm"
    "${CMAKE_SOURCE_DIR}/src"
    "${LLVM21_INC_DIR}"
)
target_link_libraries(ddk_vulkan_icd_plugins PUBLIC bionic2llvm_core)
