#pragma once

#include <map>
#include <string>
#include <vector>

#include "lifting/foreign_function_registry.hpp"
#include "lifting/lifter_plugin.hpp"

namespace mali_bionic {

/**
 * Selects how lifted Vulkan ICD code lowers `/dev/mali0` & Android DMA-BUF/sync
 * foreign calls at the boundary between `ddk_vulkan_icd` and external backends.
 */
enum class VulkanBackendLoweringMode {
    /**
     * Emits standard POSIX/UAPI symbols (`open`, `close`, `ioctl`, `mmap`,
     * `munmap`, `poll`, `read`) expecting a client-specific runtime hook or
     * `LD_PRELOAD` interposer.
     */
    UapiPassthrough = 0,

    /**
     * Standardizes the ABI to `mali_kbase_backend_abi.h` and routes guest
     * kernel/DMA-BUF/sync calls directly to `mali_kbase_backend_*` (backed by
     * external `libmali_kbase_emu.{a,so}` or the local CSF test stub).
     */
    KbaseEmuDirect = 1,
};

/**
 * Generalization of `DdkCompilerLifterPlugin` to the full 456-entrypoint
 * Vulkan 1.3 ICD surface of `libGLES_mali.so`. Owns ONLY lifting/lowering
 * policy (root discovery filtering, wrapper symbols, and dual-mode UAPI vs
 * `kbase_emu` foreign symbol binding); contains zero emulator or hardware
 * backend logic.
 */
class DdkVulkanIcdLifterPlugin final : public AArch64LifterPlugin {
public:
    void discoverDomainEntries(ELF64LoaderAndCallGraphPass& loader) const override;
    struct Options {
        VulkanBackendLoweringMode backend_mode = VulkanBackendLoweringMode::KbaseEmuDirect;
        bool include_wsi_entrypoints = true;
    };

    explicit DdkVulkanIcdLifterPlugin(Options opts);

    VulkanBackendLoweringMode backendMode() const { return opts_.backend_mode; }

    /**
     * Registers foreign symbol lowering mappings for `/dev/mali0` UAPI,
     * Android DMA-BUF heap, and `sync_file` calls according to `backendMode()`.
     */
    void registerForeignSymbols(ForeignFunctionRegistry &reg) const;

    /**
     * Builds the guest-PLT -> host-symbol override map passed to `LifterConfig`
     * so `bionic2llvm` lowers intercepted PLT calls directly to POSIX or
     * `mali_kbase_backend_*` symbols according to `backendMode()`.
     */
    std::map<std::string, std::string> buildPltOverrides() const;

    /** Returns the target host symbol name for a guest UAPI/FFI symbol. */
    std::string resolveHostSymbol(const std::string &guest_symbol) const;

    /** Lists all canonical UAPI/FFI guest symbols intercepted by this plugin. */
    static std::vector<std::string> interceptedGuestSymbols();

    /** Lowers Mali kbase backend / UAPI hook foreign calls via native LLVM IRBuilder. */
    ForeignCallLoweringResult tryLowerForeignPltCall(
        llvm::IRBuilder<> &irb,
        llvm::Module &mod,
        llvm::StringRef host_sym,
        llvm::Value *cpu_ptr) override;

    /** Returns the full Vulkan + kbase + cmpbe seed & wrapper symbol list. */
    static std::vector<std::string> vulkanSeedSymbols();

    bool domainIncludeDispatchTableRoots() const override { return true; }
    std::vector<std::string> domainExtraSeedSymbols() const override { return vulkanSeedSymbols(); }
    std::string domainCtxMallocProbeSymbol() const override { return "_ZN4llvm11LLVMContextC1Ev"; }
    std::map<std::string, std::string> domainPltOverrides() const override { return buildPltOverrides(); }

private:
    Options opts_;
};

void registerDdkVulkanIcdPlugin();

} // namespace mali_bionic
