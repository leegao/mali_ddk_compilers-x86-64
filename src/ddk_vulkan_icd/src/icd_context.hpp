#pragma once

#include "mali_vulkan_icd_surface.h"

namespace mali_vk_icd {

struct VulkanIcdContext {
    const MaliKbaseBackendOps *backend_ops = nullptr;
    MaliVulkanLiftedDispatchFn lifted_dispatch = nullptr;
};

VulkanIcdContext &icdContext();

} // namespace mali_vk_icd
