#include "driver/diagnostic_sink.hpp"

#include <cstdio>
#include <vector>

namespace mali_bionic::lifter {

namespace {

const char* levelTag(DiagLevel level) {
    switch (level) {
        case DiagLevel::Info:    return "INFO";
        case DiagLevel::Warning: return "WARN";
        case DiagLevel::Error:   return "ERROR";
    }
    return "INFO";
}

class StderrDiagnosticSink final : public DiagnosticSink {
public:
    void emit(DiagLevel level, std::string_view component, std::string_view msg) override {
        if (!component.empty()) {
            std::fprintf(stderr, "[%.*s:%s] %.*s\n",
                         static_cast<int>(component.size()), component.data(),
                         levelTag(level),
                         static_cast<int>(msg.size()), msg.data());
        } else {
            std::fprintf(stderr, "[%s] %.*s\n",
                         levelTag(level),
                         static_cast<int>(msg.size()), msg.data());
        }
    }
};

class NullDiagnosticSink final : public DiagnosticSink {
public:
    void emit(DiagLevel, std::string_view, std::string_view) override {}
};

} // namespace

DiagnosticSink& defaultStderrSink() {
    static StderrDiagnosticSink sink;
    return sink;
}

DiagnosticSink& nullDiagnosticSink() {
    static NullDiagnosticSink sink;
    return sink;
}

void emitDiagf(DiagnosticSink& sink, DiagLevel level, std::string_view component,
               const char* fmt, ...) {
    char stack_buf[512];
    va_list args;
    va_start(args, fmt);
    va_list args_copy;
    va_copy(args_copy, args);
    int n = std::vsnprintf(stack_buf, sizeof(stack_buf), fmt, args);
    va_end(args);
    if (n < 0) {
        va_end(args_copy);
        return;
    }
    if (static_cast<size_t>(n) < sizeof(stack_buf)) {
        va_end(args_copy);
        sink.emit(level, component, std::string_view(stack_buf, static_cast<size_t>(n)));
        return;
    }
    std::vector<char> heap_buf(static_cast<size_t>(n) + 1);
    std::vsnprintf(heap_buf.data(), heap_buf.size(), fmt, args_copy);
    va_end(args_copy);
    sink.emit(level, component, std::string_view(heap_buf.data(), static_cast<size_t>(n)));
}

} // namespace mali_bionic::lifter
