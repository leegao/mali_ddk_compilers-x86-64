// Mali Vulkan ICD & kbase domain-specific entry discovery (extracted from core ELF loader).
#pragma once

namespace mali_bionic {
class ELF64LoaderAndCallGraphPass;

// Scans Android HAL Module Info (HMI->methods->open), .data.rel.ro Vulkan
// dispatch tables, and Mali kbase ioctl wrappers on a loaded DDK guest image.
void discoverMaliVulkanAndKbaseEntries(ELF64LoaderAndCallGraphPass& loader);
} // namespace mali_bionic
