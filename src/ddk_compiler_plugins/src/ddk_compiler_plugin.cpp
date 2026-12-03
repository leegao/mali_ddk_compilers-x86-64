#include "ddk_compiler_plugin.h"
#include "mali_domain_entry_discovery.hpp"

#include <utility>

namespace mali_bionic {

DdkCompilerLifterPlugin::DdkCompilerLifterPlugin(Options opts)
    : opts_(std::move(opts)) {}

void DdkCompilerLifterPlugin::registerForeignSymbols(ForeignFunctionRegistry &reg) const {
    if (!opts_.stub_kbase_uapi) {
        return;
    }
    static const char *const kStubbedKbaseSyms[] = {
        "mali_kbase_emu_open_direct",
        "mali_kbase_emu_close_direct",
        "mali_kbase_emu_ioctl_direct",
        "mali_kbase_emu_mmap_direct",
        "mali_kbase_emu_munmap_direct",
    };
    for (const char *sym : kStubbedKbaseSyms) {
        reg.registerDirectCallee(sym, sym);
    }
}

bool DdkCompilerLifterPlugin::isCompilerRootSymbol(const std::string &symbol_name) {
    return symbol_name.find("cmpbe") != std::string::npos ||
           symbol_name.find("bifrost_compile") != std::string::npos ||
           symbol_name.find("valhall_compile") != std::string::npos ||
           symbol_name.find("mali_compiler") != std::string::npos;
}

std::vector<std::string> DdkCompilerLifterPlugin::compilerSeedSymbols() {
    return {
        "cmpbe_v2_deserialize_MBS2_to_C",
        "cmpbe_v2_init_options",
        "cmpbe_v2_set_option_value",
        "cmpbe_v2_free_compilation_result",
        "cmpbe_v2_compile_multiple_shaders",
        "cmpbe_v2_compile_single_shader",
        "cmpbe_blend_shadergen_generate_shader",
        "cmpbep_v2_get_variant_info",
        "cmpbe_has_robustness",
        "cmpbep_shutdown_llvm",
    };
}

std::string DdkCompilerLifterPlugin::ctxMallocProbeSymbol() {
    return "cmpbe_v2_deserialize_MBS2_to_C";
}


void DdkCompilerLifterPlugin::discoverDomainEntries(ELF64LoaderAndCallGraphPass& loader) const {
    discoverMaliVulkanAndKbaseEntries(loader);
}

} // namespace mali_bionic
