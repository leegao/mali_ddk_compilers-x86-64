#include "ddk_vulkan_icd_plugin.h"

#include <utility>

namespace mali_bionic {

DdkVulkanIcdLifterPlugin::DdkVulkanIcdLifterPlugin(Options opts)
    : opts_(std::move(opts)) {}

std::vector<std::string> DdkVulkanIcdLifterPlugin::interceptedGuestSymbols() {
    return {
        "open",
        "openat",
        "close",
        "ioctl",
        "mmap",
        "munmap",
        "poll",
        "read",
        "CreateDmabufHeapAllocator",
        "DmabufHeapAlloc2",
        "sync_wait",
        "sync_merge",
    };
}

std::string DdkVulkanIcdLifterPlugin::resolveHostSymbol(const std::string &guest_symbol) const {
    if (opts_.backend_mode == VulkanBackendLoweringMode::UapiPassthrough) {
        if (guest_symbol == "open" || guest_symbol == "openat" || guest_symbol == "close" ||
            guest_symbol == "ioctl" || guest_symbol == "mmap" || guest_symbol == "munmap" ||
            guest_symbol == "poll" || guest_symbol == "read") {
            return guest_symbol;
        }
        return "mali_kbase_uapi_hook_" + guest_symbol;
    }

    if (guest_symbol == "open" || guest_symbol == "openat") return "mali_kbase_backend_open";
    if (guest_symbol == "close") return "mali_kbase_backend_close";
    if (guest_symbol == "ioctl") return "mali_kbase_backend_ioctl";
    if (guest_symbol == "mmap") return "mali_kbase_backend_mmap";
    if (guest_symbol == "munmap") return "mali_kbase_backend_munmap";
    if (guest_symbol == "poll") return "mali_kbase_backend_poll";
    if (guest_symbol == "read") return "mali_kbase_backend_read";
    if (guest_symbol == "CreateDmabufHeapAllocator") return "mali_kbase_backend_dmabuf_create";
    if (guest_symbol == "DmabufHeapAlloc2") return "mali_kbase_backend_dmabuf_alloc";
    if (guest_symbol == "sync_wait") return "mali_kbase_backend_sync_wait";
    if (guest_symbol == "sync_merge") return "mali_kbase_backend_sync_merge";
    return guest_symbol;
}

std::map<std::string, std::string> DdkVulkanIcdLifterPlugin::buildPltOverrides() const {
    std::map<std::string, std::string> overrides;
    for (const std::string &guest_sym : interceptedGuestSymbols()) {
        overrides[guest_sym] = resolveHostSymbol(guest_sym);
    }
    return overrides;
}

void DdkVulkanIcdLifterPlugin::registerForeignSymbols(ForeignFunctionRegistry &reg) const {
    for (const std::string &guest_sym : interceptedGuestSymbols()) {
        reg.registerDirectCallee(guest_sym, resolveHostSymbol(guest_sym));
    }
}

std::vector<std::string> DdkVulkanIcdLifterPlugin::vulkanSeedSymbols() {
    return {
        "cmpbe_v2_deserialize_MBS2_to_C", "cmpbe_v2_init_options", "cmpbe_v2_set_option_value",
        "cmpbe_v2_free_compilation_result", "cmpbe_v2_compile_multiple_shaders",
        "cmpbe_v2_compile_single_shader", "cmpbe_blend_shadergen_generate_shader",
        "cmpbep_v2_get_variant_info", "cmpbe_has_robustness", "cmpbep_shutdown_llvm",
        "vk_hal_open", "vkGetInstanceProcAddr", "vkGetDeviceProcAddr",
        "vkEnumerateInstanceVersion", "vkEnumerateInstanceLayerProperties",
        "vkEnumerateInstanceExtensionProperties", "vkEnumeratePhysicalDevices",
        "vkEnumeratePhysicalDeviceGroups", "vkGetPhysicalDeviceProperties",
        "vkGetPhysicalDeviceFeatures", "vkGetPhysicalDeviceFeatures2",
        "vkGetPhysicalDeviceMemoryProperties", "vkGetPhysicalDeviceMemoryProperties2",
        "vkGetPhysicalDeviceQueueFamilyProperties", "vkGetPhysicalDeviceQueueFamilyProperties2",
        "vkEnumerateDeviceExtensionProperties", "vkEnumerateDeviceLayerProperties",
        "vkGetDeviceQueue", "vkGetDeviceQueue2", "vkGetBufferMemoryRequirements",
        "vkGetBufferMemoryRequirements2", "vkGetBufferDeviceAddress",
        "vkGetImageMemoryRequirements", "vkGetImageMemoryRequirements2",
        "vkMapMemory", "vkUnmapMemory", "vkResetFences", "vkDestroyFence",
        "vkDestroyDescriptorSetLayout", "vkDestroyPipelineLayout",
        "vkCreateShaderModule", "vkDestroyShaderModule",
        "vkCmdSetBlendConstants", "vkCmdSetDepthBias", "vkCmdSetDepthBounds",
        "vkCmdSetLineWidth", "vkCmdSetStencilCompareMask", "vkCmdSetStencilReference",
        "vkCmdSetStencilWriteMask", "mali_gpu_props_get",
        "kbase_version_check_csf", "kbase_version_check_jm", "kbase_version_check_reserved",
        "kbase_set_flags", "kbase_job_submit", "kbase_post_term", "kbase_soft_event_update",
        "kbase_mem_jit_init", "kbase_mem_exec_init", "kbase_mem_alloc", "kbase_mem_free",
        "kbase_mem_query", "kbase_mem_commit", "kbase_mem_alias", "kbase_mem_import",
        "kbase_mem_flags_change", "kbase_mem_sync", "kbase_cs_get_glb_iface",
        "kbase_cs_queue_register", "kbase_cs_queue_register_ex", "kbase_cs_queue_terminate",
        "kbase_cs_queue_bind", "kbase_cs_queue_kick", "kbase_cs_queue_group_create",
        "kbase_cs_queue_group_terminate", "kbase_cs_tiler_heap_init", "kbase_cs_tiler_heap_term",
        "kbase_kcpu_queue_create", "kbase_kcpu_queue_delete", "kbase_kcpu_queue_enqueue",
    };
}

} // namespace mali_bionic
