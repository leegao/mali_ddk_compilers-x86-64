#pragma once

#include "icd_context.hpp"
#include "icd_vk_types.hpp"

namespace mali_vk_icd {

const MaliKbaseBackendOps *activeBackend();
void ensureLiftedGuestAutoBootstrapped();

int32_t mali_vkCreateInstance_lifted_wrapper(const VkInstanceCreateInfoLocal *pCreateInfo,
                                             const void *pAllocator, void **pInstance);
int32_t mali_vkCreateDevice_lifted_wrapper(void *physicalDevice,
                                           const VkDeviceCreateInfoLocal *pCreateInfo,
                                           const void *pAllocator, void **pDevice);
int32_t mali_vkEnumerateDeviceExtensionProperties_lifted_wrapper(void *physicalDevice,
                                                               const char *pLayerName,
                                                               uint32_t *pPropertyCount,
                                                               VkExtensionPropertiesLocal *pProperties);

} // namespace mali_vk_icd
