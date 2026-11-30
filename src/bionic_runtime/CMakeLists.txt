add_library(mali_bionic_runtime STATIC
    src/mali_bionic_runtime_abi.cpp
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
