// Thin CLI entrypoint for bionic2llvm.
#include "cli/cli_options.hpp"
#include "driver/aot_pipeline.hpp"
#include "driver/diagnostic_sink.hpp"
#include "ddk_compiler_plugin.hpp"
#include "ddk_vulkan_icd_plugin.hpp"

#include <cstdio>
#include <string>

int main(int argc, char** argv) {
    using namespace mali_bionic::lifter;
    mali_bionic::registerDdkCompilerPlugin();
    mali_bionic::registerDdkVulkanIcdPlugin();

    std::string parse_err;
    auto cli = AotCliConfig::parse(argc, argv, parse_err);
    if (!cli) {
        emitDiagf(defaultStderrSink(), DiagLevel::Error, "cli", "%s", parse_err.c_str());
        AotCliConfig::printUsage(argv[0]);
        return 1;
    }

    switch (cli->command) {
        case AotCliConfig::Command::Help:
            AotCliConfig::printUsage(argv[0]);
            return 0;
        case AotCliConfig::Command::DumpFn:
            return runDumpFnCommand(*cli);
        case AotCliConfig::Command::VerifyJtables:
            return runVerifyJtablesCommand(*cli);
        case AotCliConfig::Command::JitFn:
            return runJitFnCommand(*cli);
        case AotCliConfig::Command::CompileIr:
            return runCompileIrCommand(*cli);
        case AotCliConfig::Command::CompileLlDir:
            return runCompileLlDirCommand(*cli);
        case AotCliConfig::Command::LiftSo:
        case AotCliConfig::Command::LiftLibcpp:
            return runLiftSoCommand(*cli);
        case AotCliConfig::Command::LowerSingleFile:
            return runLowerSingleFileCommand(*cli);
    }
    return 1;
}
