#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "llvm_backend.hpp"

using namespace ultrs;

int main(int argc, char** argv) {
    if ((argc >= 4 && (std::string(argv[1]) == "--lift-so" ||
                       std::string(argv[1]) == "--lift-libcpp" ||
                       std::string(argv[1]) == "--compile-ll-dir" ||
                       std::string(argv[1]) == "--jit-fn" ||
                       std::string(argv[1]) == "--dump-fn")) ||
        (argc >= 3 && std::string(argv[1]) == "--verify-jtables") ||
        (argc >= 3 && argv[1][0] != '-')) {
        extern int mali_llvm_passes_main(int argc, char **argv);
        return mali_llvm_passes_main(argc, argv);
    }

    if (argc >= 4 && std::string(argv[1]) == "--compile-ir") {
        std::string in_ll = argv[2];
        std::string out_obj = argv[3];
        std::string opt_pipe = "default<O2>";
        std::string triple = llvm_backend::default_host_triple();
        for (int i = 4; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "-O0") opt_pipe = "mem2reg";
            else if (a == "-O1") opt_pipe = "default<O1>";
            else if (a == "-O2" || a == "-O3") opt_pipe = "default<O2>";
            else if (a == "--target-triple" && i + 1 < argc) triple = argv[++i];
        }
        std::ifstream f(in_ll, std::ios::binary);
        if (!f) {
            std::fprintf(stderr, "error: cannot open %s\n", in_ll.c_str());
            return 1;
        }
        std::string ir_text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        auto res = llvm_backend::process_module(ir_text, triple, true, opt_pipe, "", "", out_obj);
        if (!res.ok) {
            std::fprintf(stderr, "error compiling %s: %s\n", in_ll.c_str(), res.error_message.c_str());
            return 1;
        }
        return 0;
    }

    std::printf("bionic2llvm (Generic AArch64-Bionic -> LLVM IR -> x86-64 Lifter Core)\n"
                "Usage:\n"
                "  %s --lift-so <guest.so> <out_dir> [--plugin <ddk_compiler|ddk_vulkan_icd>] [--emit-ll-only|--emit-bc-only] [--verify-jtables] [-j N]\n"
                "  %s --lift-libcpp <libc++_shared.so> <out_dir> [--emit-ll-only|--emit-bc-only] [-j N]\n"
                "  %s --dump-fn <libGLES_mali.so> <rva> [--asm-only] [--ir-only] [--opt]\n"
                "  %s --verify-jtables <libGLES_mali.so> [--seed-file <file>] [--closure-mode minimal|full]\n"
                "  %s --compile-ll-dir <manifest.txt> <out.o> [-j N]\n"
                "  %s --compile-ir <in.ll> <out.o> [-O0|-O2] [--target-triple TRIPLE]\n"
                "  %s <in.ll> <out.o|out.ll> [--emit-llvm] [-O0|-O2]\n",
                argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0]);
    return 0;
}
