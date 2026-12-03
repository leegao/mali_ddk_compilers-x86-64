add_library(ddk_compiler_plugins STATIC
    src/ddk_compiler_plugin.cpp
)
set_target_properties(ddk_compiler_plugins PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(ddk_compiler_plugins PRIVATE -O2 -fPIC)
target_include_directories(ddk_compiler_plugins PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/src/bionic2llvm"
    "${LLVM21_INC_DIR}"
)

target_include_directories(ddk_compiler_plugins PRIVATE "${CMAKE_SOURCE_DIR}/src/ddk_vulkan_icd_plugins/include")
target_link_libraries(ddk_compiler_plugins PUBLIC ddk_vulkan_icd_plugins)
