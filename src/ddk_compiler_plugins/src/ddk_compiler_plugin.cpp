#include "ddk_compiler_plugin.h"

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

} // namespace mali_bionic
