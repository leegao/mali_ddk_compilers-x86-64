#include "ddk_compiler_plugin.h"
#include "ddk_vulkan_icd_plugin.h"

namespace {
struct MaliJitBuiltinPluginRegistrar {
    MaliJitBuiltinPluginRegistrar() {
        mali_bionic::registerDdkCompilerPlugin();
        mali_bionic::registerDdkVulkanIcdPlugin();
    }
};
static MaliJitBuiltinPluginRegistrar g_mali_jit_builtin_plugin_registrar;
} // namespace
