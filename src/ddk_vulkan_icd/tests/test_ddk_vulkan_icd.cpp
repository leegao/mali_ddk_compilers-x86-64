#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <string>

#include "ddk_vulkan_icd_plugin.h"
#include "mali_kbase_backend_abi.h"
#include "mali_vulkan_icd_surface.h"

namespace {

struct VkPhysicalDevicePropertiesCheck {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t rest[616];
};

using PFN_Negotiate = int32_t (*)(uint32_t *);
using PFN_GIPA = void *(*)(void *, const char *);
using PFN_RegisterBackend = int (*)(const MaliKbaseBackendOps *);
using PFN_GetMode = int (*)();
using PFN_Discover = int (*)(const char *, MaliVulkanGuestSurfaceInfo *);
using PFN_ExerciseCsf = int (*)(void *);

using PFN_CreateInstance = int32_t (*)(const void *, const void *, void **);
using PFN_DestroyInstance = void (*)(void *, const void *);
using PFN_EnumPhys = int32_t (*)(void *, uint32_t *, void **);
using PFN_GetProps = void (*)(void *, void *);
using PFN_CreateDevice = int32_t (*)(void *, const void *, const void *, void **);
using PFN_DestroyDevice = void (*)(void *, const void *);

void testPluginDualModeLowering() {
    mali_bionic::DdkVulkanIcdLifterPlugin uapi_plugin({
        mali_bionic::VulkanBackendLoweringMode::UapiPassthrough, true});
    assert(uapi_plugin.resolveHostSymbol("ioctl") == "ioctl");
    assert(uapi_plugin.resolveHostSymbol("open") == "open");
    assert(uapi_plugin.resolveHostSymbol("DmabufHeapAlloc2") == "mali_kbase_uapi_hook_DmabufHeapAlloc2");

    mali_bionic::DdkVulkanIcdLifterPlugin direct_plugin({
        mali_bionic::VulkanBackendLoweringMode::KbaseEmuDirect, true});
    assert(direct_plugin.resolveHostSymbol("ioctl") == "mali_kbase_backend_ioctl");
    assert(direct_plugin.resolveHostSymbol("open") == "mali_kbase_backend_open");
    assert(direct_plugin.resolveHostSymbol("DmabufHeapAlloc2") == "mali_kbase_backend_dmabuf_alloc");
}

void exerciseIcdSharedObject(const char *so_path, int expected_mode, const MaliKbaseBackendOps *override_ops) {
    void *h = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        std::fprintf(stderr, "dlopen(%s) failed: %s\n", so_path, dlerror());
        assert(false);
    }

    auto get_mode = reinterpret_cast<PFN_GetMode>(dlsym(h, "mali_vulkan_icd_get_backend_mode"));
    auto reg_backend = reinterpret_cast<PFN_RegisterBackend>(dlsym(h, "mali_vulkan_icd_register_backend"));
    auto negotiate = reinterpret_cast<PFN_Negotiate>(dlsym(h, "vk_icdNegotiateLoaderICDInterfaceVersion"));
    auto gipa = reinterpret_cast<PFN_GIPA>(dlsym(h, "vk_icdGetInstanceProcAddr"));
    auto discover = reinterpret_cast<PFN_Discover>(dlsym(h, "mali_vulkan_icd_discover_guest_surface"));
    auto exercise_csf = reinterpret_cast<PFN_ExerciseCsf>(dlsym(h, "mali_vulkan_icd_exercise_csf_queue"));
    assert(get_mode && reg_backend && negotiate && gipa && discover && exercise_csf);

    assert(get_mode() == expected_mode);
    assert(reg_backend(override_ops) == 0);

    uint32_t ver = 5;
    assert(negotiate(&ver) == 0 && ver == 5);

#ifdef MALI_VULKAN_ICD_DDK_SO_PATH
    MaliVulkanGuestSurfaceInfo info = {};
    if (discover(MALI_VULKAN_ICD_DDK_SO_PATH, &info) == 0) {
        assert(info.total_vk_entrypoints == 456);
        assert(info.vk_create_instance_vaddr != 0);
        assert(info.vk_create_device_vaddr != 0);
        assert(info.vk_queue_submit_vaddr != 0);
    }
#endif

    auto create_inst = reinterpret_cast<PFN_CreateInstance>(gipa(nullptr, "vkCreateInstance"));
    auto destroy_inst = reinterpret_cast<PFN_DestroyInstance>(gipa(nullptr, "vkDestroyInstance"));
    auto enum_phys = reinterpret_cast<PFN_EnumPhys>(gipa(nullptr, "vkEnumeratePhysicalDevices"));
    auto get_props = reinterpret_cast<PFN_GetProps>(gipa(nullptr, "vkGetPhysicalDeviceProperties"));
    auto create_dev = reinterpret_cast<PFN_CreateDevice>(gipa(nullptr, "vkCreateDevice"));
    auto destroy_dev = reinterpret_cast<PFN_DestroyDevice>(gipa(nullptr, "vkDestroyDevice"));
    assert(create_inst && destroy_inst && enum_phys && get_props && create_dev && destroy_dev);

    void *inst = nullptr;
    assert(create_inst(nullptr, nullptr, &inst) == 0 && inst != nullptr);

    uint32_t count = 0;
    assert(enum_phys(inst, &count, nullptr) == 0 && count == 1);
    void *phys = nullptr;
    assert(enum_phys(inst, &count, &phys) == 0 && phys != nullptr);

    VkPhysicalDevicePropertiesCheck props = {};
    get_props(phys, &props);
    assert(props.vendorID == 0x13b5U);

    void *dev = nullptr;
    assert(create_dev(phys, nullptr, nullptr, &dev) == 0 && dev != nullptr);
    assert(exercise_csf(dev) == 0);

    destroy_dev(dev, nullptr);
    destroy_inst(inst, nullptr);
    dlclose(h);

    std::printf("[ddk_vulkan_icd] mode=%s device=\"%s\" CSF queue+kick PASS\n",
                expected_mode == MALI_VK_BACKEND_KBASE_EMU_DIRECT ? "KBASE_EMU_DIRECT" : "UAPI_PASSTHROUGH",
                props.deviceName);
}

} // namespace

int main() {
    testPluginDualModeLowering();

    mali_kbase_backend_reset_stats();
    exerciseIcdSharedObject(MALI_VULKAN_ICD_DIRECT_SO_PATH, MALI_VK_BACKEND_KBASE_EMU_DIRECT, nullptr);

    MaliKbaseBackendStats st = {};
    mali_kbase_backend_get_stats(&st);
    assert(st.open_calls == 2 && st.close_calls == 2);
    assert(st.ioctl_calls >= 10);
    assert(st.csf_queues_registered == 1 && st.csf_queue_groups_created == 1 && st.csf_queue_kicks == 1);

    // Exercise UAPI_PASSTHROUGH build mode by injecting a client-supplied hook (our test stub vtable)
    mali_kbase_backend_reset_stats();
    exerciseIcdSharedObject(MALI_VULKAN_ICD_UAPI_SO_PATH, MALI_VK_BACKEND_UAPI_PASSTHROUGH,
                            mali_kbase_backend_default_ops());
    mali_kbase_backend_get_stats(&st);
    assert(st.csf_queue_kicks == 1);

    std::printf("[PASS] test_ddk_vulkan_icd (dual-mode UAPI_PASSTHROUGH + KBASE_EMU_DIRECT)\n");
    return 0;
}
