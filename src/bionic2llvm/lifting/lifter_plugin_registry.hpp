// Self-registering factory registry for domain AArch64LifterPlugin implementations.
// Breaks circular dependencies between bionic2llvm_core and domain plugins.
#pragma once

#include "lifting/lifter_plugin.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mali_bionic::lifter {

class LifterPluginRegistry {
public:
    using Factory = std::function<std::unique_ptr<AArch64LifterPlugin>(std::string_view options)>;

    static LifterPluginRegistry& instance();

    void registerPlugin(std::string_view name, Factory factory);
    bool hasPlugin(std::string_view name) const;
    std::unique_ptr<AArch64LifterPlugin> create(std::string_view name,
                                                std::string_view options = {}) const;
    std::vector<std::string> registeredNames() const;

private:
    LifterPluginRegistry() = default;
};

struct LifterPluginRegistrar {
    LifterPluginRegistrar(std::string_view name, LifterPluginRegistry::Factory fn) {
        LifterPluginRegistry::instance().registerPlugin(name, std::move(fn));
    }
};

} // namespace mali_bionic::lifter
