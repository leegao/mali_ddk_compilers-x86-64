#include "cli/cli_options.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "llvm_backend.hpp"

namespace mali_bionic::lifter {

void AotCliConfig::printUsage(const char* argv0) {
    const char* prog = argv0 ? argv0 : "bionic2llvm";
    std::printf(
        "bionic2llvm (Generic AArch64-Bionic -> LLVM IR -> x86-64 Lifter Core)\n"
        "Usage:\n"
        "  %s --lift-so <guest.so> <out_dir> [--plugin <ddk_compiler|ddk_vulkan_icd>] [--emit-ll-only|--emit-bc-only] [--verify-jtables] [-j N]\n"
        "  %s --lift-libcpp <libc++_shared.so> <out_dir> [--emit-ll-only|--emit-bc-only] [-j N]\n"
        "  %s --dump-fn <libGLES_mali.so> <rva> [--asm-only] [--ir-only] [--opt]\n"
        "  %s --verify-jtables <libGLES_mali.so> [--seed-file <file>] [--closure-mode minimal|full]\n"
        "  %s --jit-fn <libGLES_mali.so> <rva> <cache_dir>\n"
        "  %s --compile-ll-dir <manifest.txt> <out.o> [-j N] [--leaf-safe <file>]\n"
        "  %s --compile-ir <in.ll> <out.o> [-O0|-O1|-O2] [--target-triple TRIPLE]\n"
        "  %s <in.ll> <out.o|out.ll> [--emit-llvm] [--no-o2]\n",
        prog, prog, prog, prog, prog, prog, prog, prog);
}

std::optional<AotCliConfig> AotCliConfig::parse(int argc, char** argv, std::string& out_error) {
    out_error.clear();
    AotCliConfig cfg;
    if (argc < 2 || !argv[1] || std::strcmp(argv[1], "-h") == 0 || std::strcmp(argv[1], "--help") == 0) {
        cfg.command = Command::Help;
        return cfg;
    }

    const char* cmd = argv[1];

    if (std::strcmp(cmd, "--dump-fn") == 0) {
        if (argc < 4) {
            out_error = "--dump-fn requires <so_path> <hex_rva>";
            return std::nullopt;
        }
        cfg.command = Command::DumpFn;
        cfg.input_path = argv[2];
        cfg.target_rva = std::strtoull(argv[3], nullptr, 16);
        for (int i = 4; i < argc; ++i) {
            if (std::strcmp(argv[i], "--asm-only") == 0) cfg.asm_only = true;
            else if (std::strcmp(argv[i], "--ir-only") == 0) cfg.ir_only = true;
            else if (std::strcmp(argv[i], "--opt") == 0) cfg.run_opt = true;
        }
        return cfg;
    }

    if (std::strcmp(cmd, "--verify-jtables") == 0) {
        if (argc < 3) {
            out_error = "--verify-jtables requires <so_path>";
            return std::nullopt;
        }
        cfg.command = Command::VerifyJtables;
        cfg.input_path = argv[2];
        for (int i = 3; i < argc; ++i) {
            if (std::strcmp(argv[i], "--seed-file") == 0 && i + 1 < argc) {
                cfg.seed_file = argv[++i];
            } else if (std::strncmp(argv[i], "--seed-file=", 12) == 0) {
                cfg.seed_file = argv[i] + 12;
            } else if (std::strcmp(argv[i], "--closure-mode") == 0 && i + 1 < argc) {
                cfg.closure_mode = argv[++i];
            } else if (std::strncmp(argv[i], "--closure-mode=", 15) == 0) {
                cfg.closure_mode = argv[i] + 15;
            }
        }
        return cfg;
    }

    if (std::strcmp(cmd, "--jit-fn") == 0) {
        if (argc < 5) {
            out_error = "--jit-fn requires <so_path> <hex_rva> <cache_dir>";
            return std::nullopt;
        }
        cfg.command = Command::JitFn;
        cfg.input_path = argv[2];
        cfg.target_rva = std::strtoull(argv[3], nullptr, 16);
        cfg.cache_dir = argv[4];
        return cfg;
    }

    if (std::strcmp(cmd, "--compile-ir") == 0) {
        if (argc < 4) {
            out_error = "--compile-ir requires <in.ll> <out.o>";
            return std::nullopt;
        }
        cfg.command = Command::CompileIr;
        cfg.input_path = argv[2];
        cfg.output_path = argv[3];
        cfg.target_triple = default_host_triple();
        for (int i = 4; i < argc; ++i) {
            if (std::strcmp(argv[i], "-O0") == 0) cfg.opt_pipeline = "mem2reg";
            else if (std::strcmp(argv[i], "-O1") == 0) cfg.opt_pipeline = "default<O1>";
            else if (std::strcmp(argv[i], "-O2") == 0 || std::strcmp(argv[i], "-O3") == 0) {
                cfg.opt_pipeline = "default<O2>";
            } else if (std::strcmp(argv[i], "--target-triple") == 0 && i + 1 < argc) {
                cfg.target_triple = argv[++i];
            }
        }
        return cfg;
    }

    if (std::strcmp(cmd, "--compile-ll-dir") == 0) {
        if (argc < 4) {
            out_error = "--compile-ll-dir requires <manifest.txt> <out.o>";
            return std::nullopt;
        }
        cfg.command = Command::CompileLlDir;
        cfg.input_path = argv[2];
        cfg.output_path = argv[3];
        for (int i = 4; i < argc; ++i) {
            if ((std::strcmp(argv[i], "-j") == 0 || std::strcmp(argv[i], "--jobs") == 0) && i + 1 < argc) {
                size_t parsed = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
                if (parsed >= 1) cfg.jobs = parsed;
            } else if (std::strncmp(argv[i], "-j", 2) == 0 && argv[i][2] >= '0' && argv[i][2] <= '9') {
                size_t parsed = static_cast<size_t>(std::strtoull(argv[i] + 2, nullptr, 10));
                if (parsed >= 1) cfg.jobs = parsed;
            } else if (std::strcmp(argv[i], "--leaf-safe") == 0 && i + 1 < argc) {
                cfg.leaf_safe_path = argv[++i];
            } else if (std::strncmp(argv[i], "--leaf-safe=", 12) == 0) {
                cfg.leaf_safe_path = argv[i] + 12;
            } else if (std::strcmp(argv[i], "--plugin") == 0 && i + 1 < argc) {
                cfg.plugin_name = argv[++i];
            } else if (std::strncmp(argv[i], "--plugin=", 9) == 0) {
                cfg.plugin_name = argv[i] + 9;
            }
        }
        return cfg;
    }

    if (std::strcmp(cmd, "--lift-so") == 0 || std::strcmp(cmd, "--lift-libcpp") == 0) {
        if (argc < 4) {
            out_error = std::string(cmd) + " requires <guest.so> <out_dir>";
            return std::nullopt;
        }
        cfg.command = (std::strcmp(cmd, "--lift-libcpp") == 0) ? Command::LiftLibcpp : Command::LiftSo;
        cfg.input_path = argv[2];
        cfg.output_path = argv[3];
        for (int i = 4; i < argc; ++i) {
            if (std::strcmp(argv[i], "--closure-mode") == 0 && i + 1 < argc) {
                cfg.closure_mode = argv[++i];
            } else if (std::strncmp(argv[i], "--closure-mode=", 15) == 0) {
                cfg.closure_mode = argv[i] + 15;
            } else if (std::strcmp(argv[i], "--closure-depth") == 0 && i + 1 < argc) {
                cfg.closure_depth = std::atoi(argv[++i]);
            } else if (std::strncmp(argv[i], "--closure-depth=", 16) == 0) {
                cfg.closure_depth = std::atoi(argv[i] + 16);
            } else if (std::strcmp(argv[i], "--seed-file") == 0 && i + 1 < argc) {
                cfg.seed_file = argv[++i];
            } else if (std::strncmp(argv[i], "--seed-file=", 12) == 0) {
                cfg.seed_file = argv[i] + 12;
            } else if (std::strcmp(argv[i], "--bootstrap-seeds") == 0 && i + 1 < argc) {
                cfg.bootstrap_seeds_file = argv[++i];
            } else if (std::strncmp(argv[i], "--bootstrap-seeds=", 18) == 0) {
                cfg.bootstrap_seeds_file = argv[i] + 18;
            } else if (std::strcmp(argv[i], "--plugin=ddk_compiler") == 0 ||
                       std::strcmp(argv[i], "--cmpbe-only") == 0) {
                cfg.plugin_name = "ddk_compiler";
            } else if (std::strcmp(argv[i], "--plugin=ddk_vulkan_icd") == 0) {
                cfg.plugin_name = "ddk_vulkan_icd";
            } else if (std::strcmp(argv[i], "--plugin") == 0 && i + 1 < argc) {
                cfg.plugin_name = argv[++i];
            } else if (std::strcmp(argv[i], "--backend-mode") == 0 && i + 1 < argc) {
                cfg.backend_mode = argv[++i];
            } else if (std::strncmp(argv[i], "--backend-mode=", 15) == 0) {
                cfg.backend_mode = argv[i] + 15;
            } else if (std::strcmp(argv[i], "--out-obj-name") == 0 && i + 1 < argc) {
                cfg.out_obj_name = argv[++i];
            } else if (std::strncmp(argv[i], "--out-obj-name=", 15) == 0) {
                cfg.out_obj_name = argv[i] + 15;
            } else if (std::strcmp(argv[i], "--emit-ll-only") == 0) {
                cfg.emit_ll_only = true;
            } else if (std::strcmp(argv[i], "--emit-bc-only") == 0) {
                cfg.emit_bc_only = true;
            } else if (std::strcmp(argv[i], "--direct-llvm-lowering") == 0) {
                cfg.direct_llvm_lowering = true;
            } else if (std::strcmp(argv[i], "--verify-jtables") == 0) {
                cfg.verify_jtables = true;
            } else if ((std::strcmp(argv[i], "-j") == 0 || std::strcmp(argv[i], "--jobs") == 0) && i + 1 < argc) {
                size_t parsed = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
                if (parsed >= 1) cfg.jobs = parsed;
            } else if (std::strncmp(argv[i], "-j", 2) == 0 && argv[i][2] >= '0' && argv[i][2] <= '9') {
                size_t parsed = static_cast<size_t>(std::strtoull(argv[i] + 2, nullptr, 10));
                if (parsed >= 1) cfg.jobs = parsed;
            }
        }
        return cfg;
    }

    if (argc >= 3 && cmd[0] != '-') {
        cfg.command = Command::LowerSingleFile;
        cfg.input_path = argv[1];
        cfg.output_path = argv[2];
        for (int i = 3; i < argc; ++i) {
            if (std::strcmp(argv[i], "--emit-llvm") == 0) cfg.emit_llvm = true;
            else if (std::strcmp(argv[i], "--no-o2") == 0) cfg.run_o2 = false;
        }
        return cfg;
    }

    out_error = std::string("Unrecognized command or missing arguments: ") + cmd;
    return std::nullopt;
}

} // namespace mali_bionic::lifter
