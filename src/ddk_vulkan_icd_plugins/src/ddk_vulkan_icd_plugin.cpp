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

void DdkVulkanIcdLifterPlugin::registerForeignSymbols(ForeignFunctionRegistry &reg) const {
    for (const std::string &guest_sym : interceptedGuestSymbols()) {
        reg.registerDirectCallee(guest_sym, resolveHostSymbol(guest_sym));
    }
}

} // namespace mali_bionic
