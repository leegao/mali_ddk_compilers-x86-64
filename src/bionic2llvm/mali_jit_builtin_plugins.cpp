#include "ddk_compiler_plugin.hpp"
#include "ddk_vulkan_icd_plugin.hpp"

namespace {
struct MaliJitBuiltinPluginRegistrar {
    MaliJitBuiltinPluginRegistrar() {
        mali_bionic::registerDdkCompilerPlugin();
        mali_bionic::registerDdkVulkanIcdPlugin();
    }
};
static MaliJitBuiltinPluginRegistrar g_mali_jit_builtin_plugin_registrar;
} // namespace
