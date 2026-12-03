// High-level AOT subcommand runners for the bionic2llvm CLI driver.
#pragma once

#include "cli/cli_options.hpp"
#include "driver/diagnostic_sink.hpp"

namespace mali_bionic::lifter {

int runCompileIrCommand(const AotCliConfig& cli, DiagnosticSink& diag = defaultStderrSink());
int runCompileLlDirCommand(const AotCliConfig& cli, DiagnosticSink& diag = defaultStderrSink());
int runLiftSoCommand(const AotCliConfig& cli, DiagnosticSink& diag = defaultStderrSink());
int runDumpFnCommand(const AotCliConfig& cli, DiagnosticSink& diag = defaultStderrSink());
int runVerifyJtablesCommand(const AotCliConfig& cli, DiagnosticSink& diag = defaultStderrSink());
int runJitFnCommand(const AotCliConfig& cli, DiagnosticSink& diag = defaultStderrSink());
int runLowerSingleFileCommand(const AotCliConfig& cli, DiagnosticSink& diag = defaultStderrSink());

} // namespace mali_bionic::lifter
