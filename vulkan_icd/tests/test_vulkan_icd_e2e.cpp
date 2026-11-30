#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <vulkan/vk_icd.h>
#include <vulkan/vulkan.h>

#include "kbase_emu_ffi.h"
#include "mali_kbase_emu.h"

int main() {
    mali_kbase_emu_reset_stats();
    kbase_emu_ffi_reset_stats();

    void *lib = dlopen(MALI_VULKAN_ICD_SO_PATH, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        std::fprintf(stderr, "dlopen(%s) failed: %s\n", MALI_VULKAN_ICD_SO_PATH, dlerror());
        return 1;
    }

    using NegotiateFn = VkResult(VKAPI_CALL *)(uint32_t *);
    using GipaFn = PFN_vkVoidFunction(VKAPI_CALL *)(VkInstance, const char *);
    using DiscoverFn = size_t (*)(const char *);
    using LookupRvaFn = uint64_t (*)(const char *);

    auto negotiate = reinterpret_cast<NegotiateFn>(dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion"));
    auto gipa = reinterpret_cast<GipaFn>(dlsym(lib, "vk_icdGetInstanceProcAddr"));
    auto discover = reinterpret_cast<DiscoverFn>(dlsym(lib, "mali_vulkan_icd_discover_guest_surface"));
    auto lookup_rva = reinterpret_cast<LookupRvaFn>(dlsym(lib, "mali_vulkan_icd_lookup_guest_rva"));
    assert(negotiate && gipa && discover && lookup_rva);

    // Negotiate Khronos Vulkan ICD Loader interface v5
    uint32_t ver = 5;
    assert(negotiate(&ver) == VK_SUCCESS && ver == 5);

    // If ddk/libGLES_mali.so is present, verify full 456-entrypoint Vulkan surface discovery
    std::ifstream ddk_check(MALI_VULKAN_ICD_DDK_SO_PATH, std::ios::binary);
    if (ddk_check.good()) {
        ddk_check.close();
        const size_t n_eps = discover(MALI_VULKAN_ICD_DDK_SO_PATH);
        const uint64_t rva_ci = lookup_rva("vkCreateInstance");
        const uint64_t rva_cd = lookup_rva("vkCreateDevice");
        const uint64_t rva_qs = lookup_rva("vkQueueSubmit");
        std::printf("[vulkan_icd] Discovered %zu Vulkan entrypoints in libGLES_mali.so "
                    "(vkCreateInstance=0x%llx, vkCreateDevice=0x%llx, vkQueueSubmit=0x%llx)\n",
                    n_eps,
                    static_cast<unsigned long long>(rva_ci),
                    static_cast<unsigned long long>(rva_cd),
                    static_cast<unsigned long long>(rva_qs));
        assert(n_eps >= 400U);
        assert(rva_ci != 0 && rva_cd != 0 && rva_qs != 0);
    }

    // Exercise end-to-end Vulkan Instance -> PhysicalDevice -> Device lifecycle backed by libmali_kbase_emu
    auto pEnumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(gipa(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
    auto pCreateInst = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    auto pDestroyInst = reinterpret_cast<PFN_vkDestroyInstance>(gipa(VK_NULL_HANDLE, "vkDestroyInstance"));
    auto pEnumPD = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(VK_NULL_HANDLE, "vkEnumeratePhysicalDevices"));
    auto pGetProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(VK_NULL_HANDLE, "vkGetPhysicalDeviceProperties"));
    auto pCreateDev = reinterpret_cast<PFN_vkCreateDevice>(gipa(VK_NULL_HANDLE, "vkCreateDevice"));
    auto pDestroyDev = reinterpret_cast<PFN_vkDestroyDevice>(gipa(VK_NULL_HANDLE, "vkDestroyDevice"));
    auto pGetQueue = reinterpret_cast<PFN_vkGetDeviceQueue>(gipa(VK_NULL_HANDLE, "vkGetDeviceQueue"));
    assert(pEnumVer && pCreateInst && pDestroyInst && pEnumPD && pGetProps && pCreateDev && pDestroyDev && pGetQueue);

    uint32_t api_ver = 0;
    assert(pEnumVer(&api_ver) == VK_SUCCESS && api_ver >= VK_MAKE_API_VERSION(0, 1, 3, 0));

    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    VkInstance inst = VK_NULL_HANDLE;
    assert(pCreateInst(&ici, nullptr, &inst) == VK_SUCCESS && inst != VK_NULL_HANDLE);

    uint32_t pd_count = 0;
    assert(pEnumPD(inst, &pd_count, nullptr) == VK_SUCCESS && pd_count == 1);
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    assert(pEnumPD(inst, &pd_count, &pd) == VK_SUCCESS && pd != VK_NULL_HANDLE);

    VkPhysicalDeviceProperties props{};
    pGetProps(pd, &props);
    std::printf("[vulkan_icd] PhysicalDevice: vendor=0x%04x deviceID=0x%08x name=\"%s\"\n",
                props.vendorID, props.deviceID, props.deviceName);
    assert(props.vendorID == 0x13B5U);
    assert(props.deviceID != 0U);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;

    VkDevice dev = VK_NULL_HANDLE;
    assert(pCreateDev(pd, &dci, nullptr, &dev) == VK_SUCCESS && dev != VK_NULL_HANDLE);
    VkQueue queue = VK_NULL_HANDLE;
    pGetQueue(dev, 0, 0, &queue);
    assert(queue != VK_NULL_HANDLE);

    pDestroyDev(dev, nullptr);
    pDestroyInst(inst, nullptr);

    struct kbase_emu_stats st{};
    mali_kbase_emu_get_stats(&st);
    struct kbase_emu_ffi_stats fst{};
    kbase_emu_ffi_get_stats(&fst);
    std::printf("[vulkan_icd] kbase_emu telemetry: ioctls=%u lifted_ko_calls=%u lifted_ko_insns=%llu ffi_opens=%llu\n",
                st.ioctl_count, st.lifted_ko_calls_executed,
                static_cast<unsigned long long>(st.lifted_ko_insns_executed),
                static_cast<unsigned long long>(fst.open_calls));
    assert(st.ioctl_count >= 5);
    assert(st.lifted_ko_calls_executed > 0);
    assert(st.lifted_ko_insns_executed > 0);
    assert(fst.open_calls >= 2);

    dlclose(lib);
    std::printf("[PASS] test_vulkan_icd_e2e\n");
    return 0;
}
