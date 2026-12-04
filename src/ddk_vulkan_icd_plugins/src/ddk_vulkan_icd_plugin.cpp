#include "ddk_vulkan_icd_plugin.hpp"
#include "lifting/lifter_plugin_registry.hpp"
#include "mali_domain_entry_discovery.hpp"

#include <cstddef>
#include <utility>

#include "lifting/lifter_ir_helper.hpp"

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


AArch64LifterPlugin::ForeignCallLoweringResult DdkVulkanIcdLifterPlugin::tryLowerForeignPltCall(
    llvm::IRBuilder<> &irb,
    llvm::Module &mod,
    llvm::StringRef host_sym,
    llvm::Value *cpu_ptr) {
    LifterIRHelper helper(irb, mod);
    llvm::Type *i32_ty = helper.i32Ty();
    llvm::Type *i64_ty = helper.i64Ty();
    llvm::Type *ptr_ty = helper.ptrTy();

    auto loadReg64 = [&](unsigned idx) -> llvm::Value * {
        return helper.loadX(cpu_ptr, idx);
    };
    auto storeReg64 = [&](unsigned idx, llvm::Value *val) {
        helper.storeX(cpu_ptr, idx, val);
    };
    auto callI64 = [&](llvm::StringRef sym_name, int nargs) -> llvm::Value * {
        std::vector<llvm::Type *> ptys(static_cast<size_t>(nargs), i64_ty);
        auto *fty = llvm::FunctionType::get(i64_ty, ptys, false);
        llvm::FunctionCallee fn = mod.getOrInsertFunction(sym_name, fty);
        std::vector<llvm::Value *> args;
        args.reserve(static_cast<size_t>(nargs));
        for (int a = 0; a < nargs; ++a) args.push_back(loadReg64(static_cast<unsigned>(a)));
        llvm::Value *res = irb.CreateCall(fn, args);
        storeReg64(0, res);
        return res;
    };

    if (host_sym == "mali_kbase_backend_open") {
        auto *fty = llvm::FunctionType::get(i32_ty, {ptr_ty, i32_ty, i32_ty}, false);
        llvm::FunctionCallee fn = mod.getOrInsertFunction(host_sym, fty);
        llvm::Value *res = irb.CreateCall(fn, {
            irb.CreateIntToPtr(loadReg64(0), ptr_ty),
            irb.CreateTrunc(loadReg64(1), i32_ty),
            irb.CreateTrunc(loadReg64(2), i32_ty),
        });
        llvm::Value *sext = irb.CreateSExt(res, i64_ty);
        storeReg64(0, sext);
        return {true, sext};
    }
    if (host_sym == "mali_kbase_backend_close") {
        auto *fty = llvm::FunctionType::get(i32_ty, {i32_ty}, false);
        llvm::FunctionCallee fn = mod.getOrInsertFunction(host_sym, fty);
        llvm::Value *res = irb.CreateCall(fn, {irb.CreateTrunc(loadReg64(0), i32_ty)});
        llvm::Value *sext = irb.CreateSExt(res, i64_ty);
        storeReg64(0, sext);
        return {true, sext};
    }
    if (host_sym == "mali_kbase_backend_ioctl") {
        auto *fty = llvm::FunctionType::get(i32_ty, {i32_ty, i64_ty, ptr_ty}, false);
        llvm::FunctionCallee fn = mod.getOrInsertFunction(host_sym, fty);
        llvm::Value *res = irb.CreateCall(fn, {
            irb.CreateTrunc(loadReg64(0), i32_ty),
            loadReg64(1),
            irb.CreateIntToPtr(loadReg64(2), ptr_ty),
        });
        llvm::Value *sext = irb.CreateSExt(res, i64_ty);
        storeReg64(0, sext);
        return {true, sext};
    }
    if (host_sym == "mali_kbase_backend_mmap") {
        auto *fty = llvm::FunctionType::get(ptr_ty, {ptr_ty, i64_ty, i32_ty, i32_ty, i32_ty, i64_ty}, false);
        llvm::FunctionCallee fn = mod.getOrInsertFunction(host_sym, fty);
        llvm::Value *res = irb.CreateCall(fn, {
            irb.CreateIntToPtr(loadReg64(0), ptr_ty),
            loadReg64(1),
            irb.CreateTrunc(loadReg64(2), i32_ty),
            irb.CreateTrunc(loadReg64(3), i32_ty),
            irb.CreateTrunc(loadReg64(4), i32_ty),
            loadReg64(5),
        });
        llvm::Value *p2i = irb.CreatePtrToInt(res, i64_ty);
        storeReg64(0, p2i);
        return {true, p2i};
    }
    if (host_sym == "mali_kbase_backend_munmap") {
        auto *fty = llvm::FunctionType::get(i32_ty, {ptr_ty, i64_ty}, false);
        llvm::FunctionCallee fn = mod.getOrInsertFunction(host_sym, fty);
        llvm::Value *res = irb.CreateCall(fn, {
            irb.CreateIntToPtr(loadReg64(0), ptr_ty),
            loadReg64(1),
        });
        llvm::Value *sext = irb.CreateSExt(res, i64_ty);
        storeReg64(0, sext);
        return {true, sext};
    }
    if (host_sym == "mali_kbase_backend_poll") {
        auto *fty = llvm::FunctionType::get(i32_ty, {ptr_ty, i64_ty, i32_ty}, false);
        llvm::FunctionCallee fn = mod.getOrInsertFunction(host_sym, fty);
        llvm::Value *res = irb.CreateCall(fn, {
            irb.CreateIntToPtr(loadReg64(0), ptr_ty),
            loadReg64(1),
            irb.CreateTrunc(loadReg64(2), i32_ty),
        });
        llvm::Value *sext = irb.CreateSExt(res, i64_ty);
        storeReg64(0, sext);
        return {true, sext};
    }
    if (host_sym == "mali_kbase_backend_read") {
        auto *fty = llvm::FunctionType::get(i64_ty, {i32_ty, ptr_ty, i64_ty}, false);
        llvm::FunctionCallee fn = mod.getOrInsertFunction(host_sym, fty);
        llvm::Value *res = irb.CreateCall(fn, {
            irb.CreateTrunc(loadReg64(0), i32_ty),
            irb.CreateIntToPtr(loadReg64(1), ptr_ty),
            loadReg64(2),
        });
        storeReg64(0, res);
        return {true, res};
    }
    if (host_sym == "mali_kbase_backend_dmabuf_create" ||
        host_sym == "mali_kbase_uapi_hook_CreateDmabufHeapAllocator") {
        return {true, callI64(host_sym, 0)};
    }
    if (host_sym == "mali_kbase_backend_dmabuf_alloc" ||
        host_sym == "mali_kbase_uapi_hook_DmabufHeapAlloc2") {
        return {true, callI64(host_sym, 5)};
    }
    if (host_sym == "mali_kbase_backend_sync_wait" ||
        host_sym == "mali_kbase_uapi_hook_sync_wait") {
        return {true, callI64(host_sym, 2)};
    }
    if (host_sym == "mali_kbase_backend_sync_merge" ||
        host_sym == "mali_kbase_uapi_hook_sync_merge") {
        return {true, callI64(host_sym, 3)};
    }
    return {};
}


void DdkVulkanIcdLifterPlugin::discoverDomainEntries(ELF64LoaderAndCallGraphPass& loader) const {
    discoverMaliVulkanAndKbaseEntries(loader);
}


static std::unique_ptr<AArch64LifterPlugin> makeVulkanIcdPlugin(std::string_view options) {
    DdkVulkanIcdLifterPlugin::Options vk_opts;
    if (options == "uapi" || options == "uapi_passthrough") {
        vk_opts.backend_mode = VulkanBackendLoweringMode::UapiPassthrough;
    } else {
        vk_opts.backend_mode = VulkanBackendLoweringMode::KbaseEmuDirect;
    }
    return std::make_unique<DdkVulkanIcdLifterPlugin>(vk_opts);
}

void registerDdkVulkanIcdPlugin() {
    auto &reg = mali_bionic::lifter::LifterPluginRegistry::instance();
    reg.registerPlugin("ddk_vulkan_icd", &makeVulkanIcdPlugin);
    reg.registerPlugin("default", &makeVulkanIcdPlugin);
}

namespace {
static const mali_bionic::lifter::LifterPluginRegistrar kDdkVulkanIcdRegistrar(
    "ddk_vulkan_icd", &makeVulkanIcdPlugin);
static const mali_bionic::lifter::LifterPluginRegistrar kDefaultPluginRegistrar(
    "default", &makeVulkanIcdPlugin);
} // namespace

} // namespace mali_bionic
