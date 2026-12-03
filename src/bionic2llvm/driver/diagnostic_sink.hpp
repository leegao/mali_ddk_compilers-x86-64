// Structured diagnostic sink for bionic2llvm library and CLI components.
#pragma once

#include <cstdarg>
#include <cstdint>
#include <string_view>

namespace mali_bionic::lifter {

enum class DiagLevel : uint8_t {
    Info = 0,
    Warning = 1,
    Error = 2,
};

// Abstract sink for library diagnostics so embedded callers (such as the Vulkan
// ICD shared library) never have host stdout corrupted by raw printf calls.
class DiagnosticSink {
public:
    virtual ~DiagnosticSink() = default;
    virtual void emit(DiagLevel level, std::string_view component, std::string_view msg) = 0;
};

DiagnosticSink& defaultStderrSink();
DiagnosticSink& nullDiagnosticSink();

void emitDiagf(DiagnosticSink& sink, DiagLevel level, std::string_view component,
               const char* fmt, ...) __attribute__((format(printf, 4, 5)));

} // namespace mali_bionic::lifter
