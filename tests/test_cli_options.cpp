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

    // 1. Help on empty args
    auto h = parseArgs({"bionic2llvm"}, err);
    assert(h.has_value() && h->command == AotCliConfig::Command::Help);

    // 2. --lift-so with plugin, seed file, emit-ll-only, jobs
    auto ls = parseArgs({
        "bionic2llvm", "--lift-so", "ddk/libGLES_mali.so", "build/aot_gen",
        "--plugin=ddk_compiler", "--seed-file", "aot_seeds.txt",
        "--closure-mode=minimal", "--emit-ll-only", "-j4"
    }, err);
    assert(ls.has_value());
    assert(ls->command == AotCliConfig::Command::LiftSo);
    assert(ls->input_path == "ddk/libGLES_mali.so");
    assert(ls->output_path == "build/aot_gen");
    assert(ls->plugin_name == "ddk_compiler");
    assert(ls->seed_file == "aot_seeds.txt");
    assert(ls->closure_mode == "minimal");
    assert(ls->emit_ll_only);
    assert(ls->jobs == 4);

    // 3. --compile-ll-dir with -j and --leaf-safe
    auto cld = parseArgs({
        "bionic2llvm", "--compile-ll-dir", "manifest.txt", "out.o",
        "-j", "8", "--leaf-safe=leaf.txt"
    }, err);
    assert(cld.has_value());
    assert(cld->command == AotCliConfig::Command::CompileLlDir);
    assert(cld->jobs == 8);
    assert(cld->leaf_safe_path == "leaf.txt");

    // 4. --dump-fn with hex RVA and flags
    auto df = parseArgs({"bionic2llvm", "--dump-fn", "libGLES_mali.so", "0x12340", "--ir-only", "--opt"}, err);
    assert(df.has_value());
    assert(df->command == AotCliConfig::Command::DumpFn);
    assert(df->target_rva == 0x12340ULL);
    assert(df->ir_only && df->run_opt && !df->asm_only);

    // 5. --compile-ir with -O1 and target triple
    auto ci = parseArgs({"bionic2llvm", "--compile-ir", "in.ll", "out.o", "-O1", "--target-triple", "x86_64-pc-linux-gnu"}, err);
    assert(ci.has_value());
    assert(ci->command == AotCliConfig::Command::CompileIr);
    assert(ci->opt_pipeline == "default<O1>");
    assert(ci->target_triple == "x86_64-pc-linux-gnu");

    // 6. Error on missing required args
    auto bad = parseArgs({"bionic2llvm", "--lift-so", "only_one_arg"}, err);
    assert(!bad.has_value() && !err.empty());

    {
        const char* argv[] = {"bionic2llvm", "--lift-so", "a.so", "out.o", "--direct-llvm-lowering"};
        AotCliConfig cfg;
        std::string err;
        assert(parseAotCliOptions(5, const_cast<char**>(argv), cfg, err));
        assert(cfg.direct_llvm_lowering);
    }
    std::printf("[PASS] test_cli_options (6 CLI parsing scenarios verified)\n");
    return 0;
}
