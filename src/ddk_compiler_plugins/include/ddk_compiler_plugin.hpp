#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "lifting/foreign_function_registry.hpp"
#include "lifting/lifter_plugin.hpp"

namespace mali_bionic {

/**
 * Lifting policy plugin for DDK offline shader compilers (`cmpbe` slice of
 * `libGLES_mali.so`). Isolates compiler-specific closure filtering, wrapper
 * roots, pass-hook instrumentation, and no-op kbase FFI policy away from
 * generic `bionic2llvm`.
 */
class DdkCompilerLifterPlugin final : public AArch64LifterPlugin {
public:
    void discoverDomainEntries(ELF64LoaderAndCallGraphPass& loader) const override;
    struct Options {
        bool stub_kbase_uapi = true;
        bool enable_cmpbe_pass_hooks = false;
        std::string profile_name = "google_r54p3";
    };

    explicit DdkCompilerLifterPlugin(Options opts);

    const Options &options() const { return opts_; }

    /**
     * Populates `reg` with compiler-only foreign symbol policies (routing
     * Bionic libc helpers to shared `bionic_runtime` while stubbing `/dev/mali0`
     * kernel ioctls so the offline compiler never requires a live GPU backend).
     */
    void registerForeignSymbols(ForeignFunctionRegistry &reg) const;

    /** Returns true when `symbol_name` belongs to the `cmpbe` compiler root set. */
    static bool isCompilerRootSymbol(const std::string &symbol_name);

    /** Returns the `cmpbe_*` seed & AOT wrapper symbols owned by the compiler plugin. */
    static std::vector<std::string> compilerSeedSymbols();

    /** Returns the symbol used to auto-detect the compiler context `malloc` offset. */
    static std::string ctxMallocProbeSymbol();

    bool domainIncludeDispatchTableRoots() const override { return false; }
    std::vector<std::string> domainExtraSeedSymbols() const override { return compilerSeedSymbols(); }
    std::string domainCtxMallocProbeSymbol() const override { return ctxMallocProbeSymbol(); }

private:
    Options opts_;
};

void registerDdkCompilerPlugin();

} // namespace mali_bionic
