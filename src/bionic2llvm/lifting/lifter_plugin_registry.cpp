#include "lifting/lifter_plugin_registry.hpp"

#include <mutex>
#include <unordered_map>

namespace mali_bionic::lifter {

namespace {
struct RegistryState {
    mutable std::mutex mu;
    std::unordered_map<std::string, LifterPluginRegistry::Factory> factories;
};

RegistryState& state() {
    static RegistryState s;
    return s;
}
} // namespace

LifterPluginRegistry& LifterPluginRegistry::instance() {
    static LifterPluginRegistry reg;
    return reg;
}

void LifterPluginRegistry::registerPlugin(std::string_view name, Factory factory) {
    if (name.empty() || !factory) return;
    std::lock_guard<std::mutex> lk(state().mu);
    state().factories[std::string(name)] = std::move(factory);
}

bool LifterPluginRegistry::hasPlugin(std::string_view name) const {
    std::lock_guard<std::mutex> lk(state().mu);
    return state().factories.find(std::string(name)) != state().factories.end();
}

std::unique_ptr<AArch64LifterPlugin> LifterPluginRegistry::create(std::string_view name,
                                                                  std::string_view options) const {
    Factory fn;
    {
        std::lock_guard<std::mutex> lk(state().mu);
        auto it = state().factories.find(std::string(name));
        if (it == state().factories.end()) return nullptr;
        fn = it->second;
    }
    return fn(options);
}

std::vector<std::string> LifterPluginRegistry::registeredNames() const {
    std::lock_guard<std::mutex> lk(state().mu);
    std::vector<std::string> names;
    names.reserve(state().factories.size());
    for (const auto& kv : state().factories) names.push_back(kv.first);
    return names;
}

} // namespace mali_bionic::lifter
