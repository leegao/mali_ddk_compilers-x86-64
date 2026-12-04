// Unit tests for AotCliConfig::parse across all bionic2llvm CLI subcommands.
#include "cli/cli_options.hpp"

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

using namespace mali_bionic::lifter;

static std::optional<AotCliConfig> parseArgs(std::vector<std::string> args, std::string& err) {
    std::vector<char*> argv;
    argv.reserve(args.size());
    for (auto& s : args) argv.push_back(s.data());
    return AotCliConfig::parse(static_cast<int>(argv.size()), argv.data(), err);
}

int main() {
    std::string err;

    // Help on empty args
    auto h = parseArgs({"bionic2llvm"}, err);
    assert(h.has_value() && h->command == AotCliConfig::Command::Help);

    // --lift-so with plugin, seed file, emit-ll-only, jobs, and --hook-Vulkan-calls
    auto ls = parseArgs({
        "bionic2llvm", "--lift-so", "ddk/libGLES_mali.so", "build/aot_gen",
        "--plugin=ddk_compiler", "--seed-file", "aot_seeds.txt",
        "--closure-mode=minimal", "--hook-Vulkan-calls", "--emit-ll-only", "-j4"
    }, err);
    assert(ls.has_value());
    assert(ls->command == AotCliConfig::Command::LiftSo);
    assert(ls->input_path == "ddk/libGLES_mali.so");
    assert(ls->output_path == "build/aot_gen");
    assert(ls->plugin_name == "ddk_compiler");
    assert(ls->seed_file == "aot_seeds.txt");
    assert(ls->closure_mode == "minimal");
    assert(ls->hook_vulkan_calls);
    assert(ls->emit_ll_only);
    assert(ls->jobs == 4);
    assert(!ls->optimized);
    assert(ls->instrument_calls_override == -1);
    assert(ls->emit_debug_info_override == -1);

    // --lift-so with --optimized disables call instrumentation and debug info
    auto opt = parseArgs({
        "bionic2llvm", "--lift-so", "ddk/libGLES_mali.so", "build/aot_gen",
        "--closure-mode", "full", "--optimized", "--emit-ll-only"
    }, err);
    assert(opt.has_value());
    assert(opt->optimized);
    assert(opt->instrument_calls_override == 0);
    assert(opt->emit_debug_info_override == 0);

    // Explicit --instrument-calls / --no-instrument-calls / --no-debug-info overrides
    auto no_inst = parseArgs({
        "bionic2llvm", "--lift-so", "ddk/libGLES_mali.so", "build/vk_aot",
        "--plugin=ddk_vulkan_icd", "--backend-mode=kbase_direct",
        "--closure-mode", "full", "--no-instrument-calls", "--no-debug-info", "--emit-ll-only"
    }, err);
    assert(no_inst.has_value());
    assert(no_inst->backend_mode == "kbase_direct");
    assert(no_inst->instrument_calls_override == 0);
    assert(no_inst->emit_debug_info_override == 0);

    auto opt_with_inst = parseArgs({
        "bionic2llvm", "--lift-so", "ddk/libGLES_mali.so", "build/vk_aot",
        "--optimized", "--instrument-calls", "--debug-info"
    }, err);
    assert(opt_with_inst.has_value());
    assert(opt_with_inst->optimized);
    assert(opt_with_inst->instrument_calls_override == 1);
    assert(opt_with_inst->emit_debug_info_override == 1);

    // --compile-ll-dir with -j, --leaf-safe, --plugin, --backend-mode
    auto cld = parseArgs({
        "bionic2llvm", "--compile-ll-dir", "manifest.txt", "out.o",
        "-j", "8", "--leaf-safe=leaf.txt", "--plugin=ddk_vulkan_icd", "--backend-mode=uapi"
    }, err);
    assert(cld.has_value());
    assert(cld->command == AotCliConfig::Command::CompileLlDir);
    assert(cld->jobs == 8);
    assert(cld->leaf_safe_path == "leaf.txt");
    assert(cld->plugin_name == "ddk_vulkan_icd");
    assert(cld->backend_mode == "uapi");

    // --dump-fn with hex RVA and flags
    auto df = parseArgs({"bionic2llvm", "--dump-fn", "libGLES_mali.so", "0x12340", "--ir-only", "--opt"}, err);
    assert(df.has_value());
    assert(df->command == AotCliConfig::Command::DumpFn);
    assert(df->target_rva == 0x12340ULL);
    assert(df->ir_only && df->run_opt && !df->asm_only);

    // --compile-ir with -O1 and target triple
    auto ci = parseArgs({"bionic2llvm", "--compile-ir", "in.ll", "out.o", "-O1", "--target-triple", "x86_64-pc-linux-gnu"}, err);
    assert(ci.has_value());
    assert(ci->command == AotCliConfig::Command::CompileIr);
    assert(ci->opt_pipeline == "default<O1>");
    assert(ci->target_triple == "x86_64-pc-linux-gnu");

    // Error on missing required args
    auto bad = parseArgs({"bionic2llvm", "--lift-so", "only_one_arg"}, err);
    assert(!bad.has_value() && !err.empty());

    // Fail-closed on unrecognized flags across all subcommands
    auto unk_lift = parseArgs({"bionic2llvm", "--lift-so", "a.so", "out", "--bogus-flag"}, err);
    assert(!unk_lift.has_value() && err.find("--bogus-flag") != std::string::npos);

    auto unk_cld = parseArgs({"bionic2llvm", "--compile-ll-dir", "m.txt", "out.o", "--unknown-opt"}, err);
    assert(!unk_cld.has_value() && err.find("--unknown-opt") != std::string::npos);

    auto unk_dump = parseArgs({"bionic2llvm", "--dump-fn", "a.so", "0x1000", "--nope"}, err);
    assert(!unk_dump.has_value() && err.find("--nope") != std::string::npos);

    auto missing_val = parseArgs({"bionic2llvm", "--lift-so", "a.so", "out", "--plugin"}, err);
    assert(!missing_val.has_value() && err.find("--plugin") != std::string::npos);

    auto dl = parseArgs({"bionic2llvm", "--lift-so", "a.so", "out.o", "--direct-llvm-lowering"}, err);
    assert(dl.has_value());
    assert(dl->direct_llvm_lowering);

    {
        auto res = parseArgs({"bionic2llvm", "--lift-so", "in.so", "out_dir", "--relocatable-guest-base"}, err);
        assert(res.has_value() && res->relocatable_guest_base == true);
        auto res2 = parseArgs({"bionic2llvm", "--lift-so", "in.so", "out_dir", "--relocatable-guest-base", "--fixed-guest-base"}, err);
        assert(res2.has_value() && res2->relocatable_guest_base == false);
    }
    std::printf("[PASS] test_cli_options (12 CLI parsing & fail-closed scenarios verified)\n");
    return 0;
}
