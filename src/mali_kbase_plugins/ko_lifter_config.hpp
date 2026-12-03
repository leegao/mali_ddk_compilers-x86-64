#pragma once

#include <cstdlib>
#include <cstring>
#include <optional>

namespace mali_bionic::ko_lifter {

/**
 * Centralized environment configuration for `bionic2llvm_ko` kernel-module
 * lifting (`ko_main.cpp`, `ko_lifter.cpp`, `ko_lifter_plugin.cpp`).
 */
struct KoLifterConfig {
    bool verbose = false;
    std::optional<bool> full_indirect_dispatch;
    std::optional<bool> count_insns;
    std::optional<bool> instrument_calls;

    static std::optional<bool> parseOptionalBoolEnv(const char *name) {
        const char *v = std::getenv(name);
        if (!v || !v[0]) return std::nullopt;
        if (std::strcmp(v, "1") == 0 || std::strcmp(v, "true") == 0) return true;
        if (std::strcmp(v, "0") == 0 || std::strcmp(v, "false") == 0) return false;
        return std::nullopt;
    }

    static bool envFlagOn(const char *name) {
        const char *v = std::getenv(name);
        return v && v[0] && std::strcmp(v, "0") != 0 && std::strcmp(v, "false") != 0;
    }

    static KoLifterConfig fromEnvironment() {
        KoLifterConfig cfg;
        cfg.verbose = envFlagOn("BIONIC2LLVM_KO_VERBOSE");
        cfg.full_indirect_dispatch = parseOptionalBoolEnv("BIONIC2LLVM_KO_FULL_INDIRECT_DISPATCH");
        cfg.count_insns = parseOptionalBoolEnv("BIONIC2LLVM_KO_COUNT_INSNS");
        cfg.instrument_calls = parseOptionalBoolEnv("BIONIC2LLVM_KO_INSTRUMENT_CALLS");
        return cfg;
    }
};

} // namespace mali_bionic::ko_lifter
