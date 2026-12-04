#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "compiler_runtime_state.hpp"
#include "mali_aot_runtime.hpp"
#include "mali_legacy_icd_handles.hpp"
#include "mali_kbase_uapi.h"
#include "valhall_spirv_lifter.hpp"
#include <cstdio>
#include <cstring>
#include <cstddef>

static_assert(offsetof(VkPhysicalDeviceProperties, limits) == 296,
              "Host VkPhysicalDeviceProperties::limits offset must match ARM64 ABI (296)");
static_assert(sizeof(VkPhysicalDeviceProperties) == 824,
              "Host VkPhysicalDeviceProperties size must match ARM64 ABI (824)");

#include <cstdio>
#include <cstring>
#include <cstddef>

static_assert(offsetof(VkPhysicalDeviceProperties, limits) == 296,
              "Host VkPhysicalDeviceProperties::limits offset must match ARM64 ABI (296)");
static_assert(sizeof(VkPhysicalDeviceProperties) == 824,
              "Host VkPhysicalDeviceProperties size must match ARM64 ABI (824)");

void* MaliIcdPhysicalDevice::getAotHandle() {
    if (native_phys_dev) return native_phys_dev;
    initAotInternalLayout();
    return aot_internal;
}

void MaliIcdPhysicalDevice::initAotInternalLayout() {
    if (aot_layout_initialized) return;
    std::memset(aot_internal, 0, sizeof(aot_internal));
    std::memset(aot_inst_internal, 0, sizeof(aot_inst_internal));

    uint32_t gpu_product_id = MALI_PROFILE_G615_CSF;
    {
        const auto* kb_ops = mali_compiler_active_kbase_ops();
        int mfd = (kb_ops && kb_ops->open_mali) ? kb_ops->open_mali("/dev/mali0", 2 /* O_RDWR */, 0) : -1;
        if (mfd >= 0) {
            uint8_t tlv[2048]{};
            struct { uint64_t buffer; uint32_t size; uint32_t flags; } gp{reinterpret_cast<uint64_t>(tlv), sizeof(tlv), 0};
            int sz = (kb_ops && kb_ops->ioctl_mali) ? kb_ops->ioctl_mali(mfd, 0xc0108003UL /* KBASE_IOCTL_GET_GPUPROPS */, &gp) : -1;
            if (sz > 0 && sz <= static_cast<int>(sizeof(tlv))) {
                size_t off = 0;
                while (off + 4 <= static_cast<size_t>(sz)) {
                    uint32_t hdr = 0;
                    std::memcpy(&hdr, tlv + off, 4);
                    off += 4;
                    uint32_t prop_id = hdr >> 2;
                    uint32_t vlen = 1U << (hdr & 3U);
                    if (off + vlen > static_cast<size_t>(sz)) break;
                    if (prop_id == 1U /* PRODUCT_ID */ && vlen == 4U) {
                        std::memcpy(&gpu_product_id, tlv + off, 4);
                        break;
                    }
                    off += vlen;
                }
            }
            if (kb_ops && kb_ops->close_mali) kb_ops->close_mali(mfd);
        }
    }
    uint64_t raw_gpu_id = (static_cast<uint64_t>(gpu_product_id) << 16) | 1ULL;
    const char* gpu_model = "Arm Mali-G615";
    if (gpu_product_id == MALI_PROFILE_G76_JM) gpu_model = "Arm Mali-G76";
    else if (gpu_product_id == MALI_PROFILE_G78_JM) gpu_model = "Arm Mali-G78";
    else if (gpu_product_id == MALI_PROFILE_G925_CSF) gpu_model = "Arm Immortalis-G925";

    aot_internal[13] = 1U;
    *reinterpret_cast<uint32_t*>(aot_internal + 48) = 3U;
    *reinterpret_cast<uint32_t*>(aot_internal + 52) = 1U;
    *reinterpret_cast<uint64_t*>(aot_internal + 64) = reinterpret_cast<uint64_t>(aot_inst_internal);
    *reinterpret_cast<uint32_t*>(aot_internal + 160 + 0 * 12) = 0x07U;
    *reinterpret_cast<uint32_t*>(aot_internal + 160 + 1 * 12) = 0x0FU;
    *reinterpret_cast<uint32_t*>(aot_internal + 160 + 2 * 12) = 0x11U;
    *reinterpret_cast<uint64_t*>(aot_internal + 712) = (8ULL << 30);
    *reinterpret_cast<uint32_t*>(aot_internal + 720) = 1U;
    *reinterpret_cast<uint32_t*>(aot_internal + 0x2e0) = 4096U;
    *reinterpret_cast<uint32_t*>(aot_internal + 752) = 0xFFFFFFFFU;

    uint8_t* pbase = aot_internal + 1024 + 8;
    *reinterpret_cast<uint32_t*>(pbase + 8)  = static_cast<uint32_t>(raw_gpu_id);
    *reinterpret_cast<uint32_t*>(pbase + 12) = 0x13B5U;
    *reinterpret_cast<uint32_t*>(pbase + 20) = 65536U;
    *reinterpret_cast<uint32_t*>(pbase + 48) = (54U << 22) | (3U << 12);
    const uint8_t uuid[16] = {'M','A','L','I','-','G','6','1','5','-','R','5','4','P','3','0'};
    std::memcpy(pbase + 96, uuid, 16);
    *reinterpret_cast<uint32_t*>(pbase + 0x70) = 32U;
    *reinterpret_cast<uint32_t*>(pbase + 0x74) = 1U;
    *reinterpret_cast<uint32_t*>(pbase + 0x78) = 0x13B5U;
    *reinterpret_cast<uint32_t*>(pbase + 0x7c) = static_cast<uint32_t>(raw_gpu_id);
    std::memcpy(pbase + 0x80, uuid, 16);
    std::snprintf(reinterpret_cast<char*>(pbase + 192), 256,
                  "%s (AOT %s via mali_kbase_emu)",
                  gpu_model,
                  g_aot_rt.mapper.driver_version.c_str());
    std::memcpy(aot_internal + 8 + 192, pbase + 192, 256);
    pbase[745] = 0x80U;
    *reinterpret_cast<float*>(pbase + 748)    = 1000.0f;
    *reinterpret_cast<uint32_t*>(pbase + 752) = 0xFFFFFFFFU;
    aot_layout_initialized = true;
}

MaliIcdInstance* icdGetInstance(const void* handle) {
    if (!handle) return nullptr;
    if (auto* s = icdGetSidecar<MaliIcdInstance>(handle, MALI_SIDECAR_TAG_INSTANCE)) {
        return s;
    }
    const auto* raw = static_cast<const MaliIcdInstance*>(handle);
    if (raw->loader_magic == ICD_LOADER_MAGIC && raw->sidecar_tag == MALI_SIDECAR_TAG_INSTANCE) {
        return const_cast<MaliIcdInstance*>(raw);
    }
    return nullptr;
}

MaliIcdPhysicalDevice* icdGetPhysicalDevice(const void* handle) {
    if (!handle) return nullptr;
    if (auto* s = icdGetSidecar<MaliIcdPhysicalDevice>(handle, MALI_SIDECAR_TAG_PHYSDEV)) {
        return s;
    }
    const auto* raw = static_cast<const MaliIcdPhysicalDevice*>(handle);
    if (raw->loader_magic == ICD_LOADER_MAGIC && raw->sidecar_tag == MALI_SIDECAR_TAG_PHYSDEV) {
        return const_cast<MaliIcdPhysicalDevice*>(raw);
    }
    return nullptr;
}

MaliIcdDevice* icdGetDevice(const void* handle) {
    if (!handle) return nullptr;
    if (auto* s = icdGetSidecar<MaliIcdDevice>(handle, MALI_SIDECAR_TAG_DEVICE)) {
        return s;
    }
    const auto* raw = static_cast<const MaliIcdDevice*>(handle);
    if (raw->loader_magic == ICD_LOADER_MAGIC && raw->sidecar_tag == MALI_SIDECAR_TAG_DEVICE) {
        return const_cast<MaliIcdDevice*>(raw);
    }
    return nullptr;
}

MaliIcdQueue* icdGetQueue(const void* handle) {
    if (!handle) return nullptr;
    if (auto* s = icdGetSidecar<MaliIcdQueue>(handle, MALI_SIDECAR_TAG_QUEUE)) {
        return s;
    }
    const auto* raw = static_cast<const MaliIcdQueue*>(handle);
    if (raw->loader_magic == ICD_LOADER_MAGIC && raw->sidecar_tag == MALI_SIDECAR_TAG_QUEUE) {
        return const_cast<MaliIcdQueue*>(raw);
    }
    return nullptr;
}

MaliIcdCommandBuffer* icdGetCommandBuffer(const void* handle) {
    if (!handle) return nullptr;
    if (auto* s = icdGetSidecar<MaliIcdCommandBuffer>(handle, MALI_SIDECAR_TAG_CMDBUF)) {
        return s;
    }
    const auto* raw = static_cast<const MaliIcdCommandBuffer*>(handle);
    if (raw->loader_magic == ICD_LOADER_MAGIC && raw->sidecar_tag == MALI_SIDECAR_TAG_CMDBUF) {
        return const_cast<MaliIcdCommandBuffer*>(raw);
    }
    return nullptr;
}

void* resolveAotHandle(void* handle) {
    if (!handle) return nullptr;
    if (icdHasSidecarSlot(handle)) return handle;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(handle);
    if (addr < 0x10000ULL || (addr & 0x7ULL) != 0ULL) return handle;
    const auto* words = static_cast<const uint64_t*>(handle);
    switch (words[1]) {
        case MALI_SIDECAR_TAG_INSTANCE: {
            const auto* s = static_cast<const MaliIcdInstance*>(handle);
            return s->native_instance ? s->native_instance : handle;
        }
        case MALI_SIDECAR_TAG_PHYSDEV: {
            const auto* s = static_cast<const MaliIcdPhysicalDevice*>(handle);
            return s->native_phys_dev ? s->native_phys_dev : handle;
        }
        case MALI_SIDECAR_TAG_DEVICE: {
            const auto* s = static_cast<const MaliIcdDevice*>(handle);
            return s->native_device ? s->native_device : handle;
        }
        case MALI_SIDECAR_TAG_QUEUE: {
            const auto* s = static_cast<const MaliIcdQueue*>(handle);
            return s->native_queue ? s->native_queue : handle;
        }
        case MALI_SIDECAR_TAG_CMDBUF: {
            const auto* s = static_cast<const MaliIcdCommandBuffer*>(handle);
            return s->native_cmdbuf ? s->native_cmdbuf : handle;
        }
        default:
            return handle;
    }
}
