#include "crash_diagnostics.hpp"
#include "guest_memory_map.h"
#include "aot_debug_line.hpp"
#include "aot_so_profiler.hpp"
#include "runtime_config.hpp"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <execinfo.h>
#include <ucontext.h>
#include <unistd.h>

namespace {

MaliBionicCrashContext g_crash_ctx = {
    "<none>",
    "<unmapped>",
    "<none>",
    "<any>",
    mali_bionic::mem::kGuestDriverBase,
    mali_bionic::mem::kGuestLibcppBase,
    0,
    0,
};

std::atomic<int> g_in_crash_handler{0};

void copyStrField(char* dst, size_t cap, const char* src, const char* fallback) {
    if (!dst || cap == 0) return;
    const char* s = (src && src[0]) ? src : fallback;
    std::snprintf(dst, cap, "%s", s ? s : "");
}

void unifiedCrashSignalHandler(int sig, siginfo_t* si, void* ucv) {
    if (g_in_crash_handler.exchange(1, std::memory_order_acq_rel) != 0) {
        _exit(128 + sig);
    }

    void* bt[32];
    int n = backtrace(bt, 32);
    const int si_code = si ? si->si_code : 0;
    std::fprintf(stderr, "CRASH sig=%d (%s) si_code=%d (%s) addr=%p\n",
                 sig, mali_bionic::oracle::crash_signal_name(sig),
                 si_code, mali_bionic::oracle::crash_si_code_name(sig, si_code),
                 si ? si->si_addr : nullptr);
    std::fprintf(stderr, "[DRIVER] tag=%s loaded=%s build_id=%s expected_build_id=%s\n",
                 g_crash_ctx.ddk_tag[0] ? g_crash_ctx.ddk_tag : "<none>",
                 g_crash_ctx.so_path[0] ? g_crash_ctx.so_path : "<unmapped>",
                 g_crash_ctx.build_id[0] ? g_crash_ctx.build_id : "<none>",
                 g_crash_ctx.expected_build_id[0] ? g_crash_ctx.expected_build_id : "<any>");

    mali_bionic::oracle::X64CrashRegs crash_regs{};
    const mali_bionic::oracle::X64CrashRegs* regs_ptr = nullptr;
    if (ucv) {
        auto* uc = reinterpret_cast<ucontext_t*>(ucv);
        auto* g = uc->uc_mcontext.gregs;
        crash_regs.values[0]  = static_cast<uint64_t>(g[REG_RAX]);
        crash_regs.values[1]  = static_cast<uint64_t>(g[REG_RBX]);
        crash_regs.values[2]  = static_cast<uint64_t>(g[REG_RCX]);
        crash_regs.values[3]  = static_cast<uint64_t>(g[REG_RDX]);
        crash_regs.values[4]  = static_cast<uint64_t>(g[REG_RSI]);
        crash_regs.values[5]  = static_cast<uint64_t>(g[REG_RDI]);
        crash_regs.values[6]  = static_cast<uint64_t>(g[REG_RBP]);
        crash_regs.values[7]  = static_cast<uint64_t>(g[REG_RSP]);
        crash_regs.values[8]  = static_cast<uint64_t>(g[REG_R8]);
        crash_regs.values[9]  = static_cast<uint64_t>(g[REG_R9]);
        crash_regs.values[10] = static_cast<uint64_t>(g[REG_R10]);
        crash_regs.values[11] = static_cast<uint64_t>(g[REG_R11]);
        crash_regs.values[12] = static_cast<uint64_t>(g[REG_R12]);
        crash_regs.values[13] = static_cast<uint64_t>(g[REG_R13]);
        crash_regs.values[14] = static_cast<uint64_t>(g[REG_R14]);
        crash_regs.values[15] = static_cast<uint64_t>(g[REG_R15]);
        regs_ptr = &crash_regs;
        std::fprintf(stderr,
            "  RAX=%016llx RBX=%016llx RCX=%016llx RDX=%016llx\n"
            "  RSI=%016llx RDI=%016llx RBP=%016llx RSP=%016llx\n"
            "  R8 =%016llx R9 =%016llx R10=%016llx R11=%016llx\n"
            "  R12=%016llx R13=%016llx R14=%016llx R15=%016llx\n"
            "  RIP=%016llx EFL=%016llx\n",
            (unsigned long long)g[REG_RAX], (unsigned long long)g[REG_RBX],
            (unsigned long long)g[REG_RCX], (unsigned long long)g[REG_RDX],
            (unsigned long long)g[REG_RSI], (unsigned long long)g[REG_RDI],
            (unsigned long long)g[REG_RBP], (unsigned long long)g[REG_RSP],
            (unsigned long long)g[REG_R8],  (unsigned long long)g[REG_R9],
            (unsigned long long)g[REG_R10], (unsigned long long)g[REG_R11],
            (unsigned long long)g[REG_R12], (unsigned long long)g[REG_R13],
            (unsigned long long)g[REG_R14], (unsigned long long)g[REG_R15],
            (unsigned long long)g[REG_RIP], (unsigned long long)g[REG_EFL]);
    }

    const uint64_t fault_addr = si ? reinterpret_cast<uint64_t>(si->si_addr) : 0ULL;
    const uint64_t img_base = g_crash_ctx.image_base ? g_crash_ctx.image_base : mali_bionic::mem::kGuestDriverBase;
    const uint64_t libcpp_base = g_crash_ctx.libcpp_base ? g_crash_ctx.libcpp_base : mali_bionic::mem::kGuestLibcppBase;
    char diag_buf[512];
    mali_bionic::oracle::format_fault_diagnosis(
        sig, si_code, fault_addr, regs_ptr,
        g_crash_ctx.image_mapped != 0, img_base,
        g_crash_ctx.libcpp_mapped != 0, libcpp_base,
        diag_buf, sizeof(diag_buf));
    if (diag_buf[0] != '\0') {
        std::fprintf(stderr, "%s", diag_buf);
    }

    if (ucv) {
        auto* uc = reinterpret_cast<ucontext_t*>(ucv);
        void* rip_ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]));
        auto loc = mali_bionic::debug_line::resolve_host_pc(rip_ptr);
        if (loc.found) {
            if (loc.is_guest_rva) {
                std::fprintf(stderr, "[GUEST_LOC] RIP=%p -> %s guest_rva=0x%08llx (va=0x%llx)\n",
                             rip_ptr, loc.file,
                             static_cast<unsigned long long>(loc.guest_rva),
                             static_cast<unsigned long long>(img_base + loc.guest_rva));
            } else {
                std::fprintf(stderr, "[GUEST_LOC] RIP=%p -> %s:%u:%u\n",
                             rip_ptr, loc.file, loc.line, loc.column);
            }
        }
    }

    aot_so_dump_stacktrace(stderr);
    aot_so_dump_ring(stderr);
    aot_so_dump_bb_ring(stderr);

    char** syms = backtrace_symbols(bt, n);
    for (int i = 0; i < n; ++i) {
        auto loc = mali_bionic::debug_line::resolve_host_pc(bt[i]);
        const char* sym = (syms && syms[i]) ? syms[i] : "<unknown>";
        if (loc.found && loc.is_guest_rva) {
            std::fprintf(stderr, "  #%d %s [guest_rva=0x%08llx]\n",
                         i, sym, static_cast<unsigned long long>(loc.guest_rva));
        } else if (loc.found) {
            std::fprintf(stderr, "  #%d %s [%s:%u]\n",
                         i, sym, loc.file, loc.line);
        } else {
            std::fprintf(stderr, "  #%d %s\n", i, sym);
        }
    }
    if (syms) std::free(syms);
    std::fflush(stderr);
    _exit(128 + sig);
}

} // namespace

extern "C" {

void mali_bionic_set_crash_context(const MaliBionicCrashContext* ctx) {
    if (!ctx) return;
    copyStrField(g_crash_ctx.ddk_tag, sizeof(g_crash_ctx.ddk_tag), ctx->ddk_tag, "<none>");
    copyStrField(g_crash_ctx.so_path, sizeof(g_crash_ctx.so_path), ctx->so_path, "<unmapped>");
    copyStrField(g_crash_ctx.build_id, sizeof(g_crash_ctx.build_id), ctx->build_id, "<none>");
    copyStrField(g_crash_ctx.expected_build_id, sizeof(g_crash_ctx.expected_build_id), ctx->expected_build_id, "<any>");
    g_crash_ctx.image_base = ctx->image_base ? ctx->image_base : mali_bionic::mem::kGuestDriverBase;
    g_crash_ctx.libcpp_base = ctx->libcpp_base ? ctx->libcpp_base : mali_bionic::mem::kGuestLibcppBase;
    g_crash_ctx.image_mapped = ctx->image_mapped;
    g_crash_ctx.libcpp_mapped = ctx->libcpp_mapped;
}

int mali_bionic_install_crash_handler(void) {
    if (mali_bionic::RuntimeConfig::fromEnvironment().no_crash_handler) {
        return 0;
    }
    struct sigaction sa{};
    sa.sa_sigaction = &unifiedCrashSignalHandler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
    return 1;
}

} // extern "C"
