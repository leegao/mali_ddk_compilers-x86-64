# Standalone Perfetto / DOT / timeline tracing library shared by ddk_compiler and ddk_vulkan_icd.
add_library(mali_trace STATIC
    src/trace_classifier.cpp
    src/trace_recorder.cpp
    src/trace_model.cpp
    src/trace_emitters.cpp
)
set_target_properties(mali_trace PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(mali_trace PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_include_directories(mali_trace PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include/trace"
)
target_compile_options(mali_trace PRIVATE -O2 -Wall -fPIC)

target_link_libraries(mali_trace PUBLIC aarch64_abi)
