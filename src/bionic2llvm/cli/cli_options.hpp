// Typed CLI option parser for the bionic2llvm driver executable.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "lifting/lifter_config.hpp"

namespace mali_bionic::lifter {

struct AotCliConfig {
    enum class Command : uint8_t {
        Help = 0,
        DumpFn,
        VerifyJtables,
        JitFn,
        CompileIr,
        CompileLlDir,
        LiftSo,
        LiftLibcpp,
        LowerSingleFile,
    };

    Command command = Command::Help;
    std::string input_path;
    std::string output_path;
    std::string cache_dir;

    // --dump-fn / --jit-fn
    uint64_t target_rva = 0;
    bool asm_only = false;
    bool ir_only = false;
    bool run_opt = false;

    // --compile-ir / --compile-ll-dir / LowerSingleFile
    std::string opt_pipeline = "default<O2>";
    std::string target_triple;
    std::string cpu_arch;
    bool emit_llvm = false;
    bool run_o2 = true;
    bool direct_llvm_lowering = true;
    bool relocatable_guest_base = false;

    // --compile-ll-dir / --lift-so / --lift-libcpp
    size_t jobs = 0; // 0 => inherit from LifterConfig::fromEnvironment()
    std::string leaf_safe_path;
    std::string plugin_name = "default";
    std::string backend_mode = "default";
    bool emit_ll_only = false;
    bool emit_bc_only = false;
    bool verify_jtables = false;
    int max_unhandled = -1; // -1 => unlimited (or MALI_AOT_MAX_UNHANDLED env var)

    // Codegen / release-mode CLI overrides (-1 = inherit from environment/default, 0 = off, 1 = on)
    bool optimized = false;
    bool hook_vulkan_calls = false;
    int instrument_calls_override = -1;
    int emit_debug_info_override = -1;
    std::string prefix_override;
    size_t chunk_size_mb = 0;

    // LifterConfig overrides parsed from CLI flags
    std::string closure_mode;
    int closure_depth = -1;
    std::string seed_file;
    std::string bootstrap_seeds_file;
    std::string out_obj_name;

    static std::optional<AotCliConfig> parse(int argc, char** argv, std::string& out_error);
    static void printUsage(const char* argv0);
};

} // namespace mali_bionic::lifter
