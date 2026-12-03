#include "stub_ioctl_router.hpp"

#include "guest_memory_map.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

std::atomic<int> g_strict_ioctl_mode{-1};
std::atomic<uint64_t> g_ko_ioctl_router_lifted_ok{0};
std::atomic<uint64_t> g_ko_ioctl_router_fallbacks{0};

} // namespace

extern "C" void mali_kbase_stub_set_strict_mode(int enabled) {
    g_strict_ioctl_mode.store(enabled ? 1 : 0, std::memory_order_release);
}

namespace mali_kbase_stub {

bool stubStrictModeEnabled() {
    int v = g_strict_ioctl_mode.load(std::memory_order_acquire);
    if (v >= 0) return v != 0;
    const char *env = std::getenv("MALI_KBASE_STUB_STRICT");
    int resolved = (env && (env[0] == '1' || env[0] == 't' || env[0] == 'T')) ? 1 : 0;
    g_strict_ioctl_mode.store(resolved, std::memory_order_release);
    return resolved != 0;
}

int stubIoctlRouterDispatch(LiftedKbaseCPU *ko_cpu,
                            LiftedKoFn lifted_ioctl_fn,
                            KoInvokeFn invoke_fn,
                            void *sim_file,
                            uint8_t *ioctl_bounce_buf,
                            int fd,
                            unsigned long req,
                            void *arg,
                            bool trace_enabled) {
    if (ko_cpu && sim_file && lifted_ioctl_fn && invoke_fn) {
        const size_t ioc_size = static_cast<size_t>((req >> 16) & 0x3fffUL);
        const unsigned ioc_dir = static_cast<unsigned>((req >> 30) & 0x3UL);
        void *ko_arg = arg;
        bool bounced = false;
        if (arg && ioctl_bounce_buf &&
            reinterpret_cast<uintptr_t>(arg) >= mali_bionic::mem::kArm64TaskSize39 &&
            ioc_size > 0 && ioc_size <= 4096U) {
            if (ioc_dir & 1U) {
                std::memcpy(ioctl_bounce_buf, arg, ioc_size);
            } else {
                std::memset(ioctl_bounce_buf, 0, ioc_size);
            }
            ko_arg = ioctl_bounce_buf;
            bounced = true;
        }
        int32_t krc = static_cast<int32_t>(invoke_fn(
            ko_cpu, lifted_ioctl_fn,
            reinterpret_cast<uintptr_t>(sim_file),
            static_cast<uint64_t>(req),
            reinterpret_cast<uintptr_t>(ko_arg), 0, 0));
        if (krc == 0 && bounced && (ioc_dir & 2U)) {
            std::memcpy(arg, ioctl_bounce_buf, ioc_size);
        }
        if (trace_enabled) {
            std::fprintf(stderr, "[kbase_emu_stub] lifted kbase_ioctl router req=0x%lx fd=%d -> %d%s\n",
                         req, fd, krc, bounced ? " (39-bit bounced)" : "");
        }
        if (krc == 0) {
            g_ko_ioctl_router_lifted_ok.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        g_ko_ioctl_router_fallbacks.fetch_add(1, std::memory_order_relaxed);
        if (stubStrictModeEnabled()) {
            errno = (krc < 0) ? static_cast<int>(-krc) : EINVAL;
            return -1;
        }
    }
    if (trace_enabled) {
        std::fprintf(stderr, "[kbase_emu_stub] unhandled ioctl req=0x%lx on fd=%d -> 0 (stub)\n", req, fd);
    }
    if (stubStrictModeEnabled()) {
        errno = ENOTTY;
        return -1;
    }
    return 0;
}

uint64_t stubIoctlRouterGetLiftedOk() {
    return g_ko_ioctl_router_lifted_ok.load(std::memory_order_relaxed);
}

uint64_t stubIoctlRouterGetFallbacks() {
    return g_ko_ioctl_router_fallbacks.load(std::memory_order_relaxed);
}

void stubIoctlRouterResetStats() {
    g_ko_ioctl_router_lifted_ok.store(0, std::memory_order_relaxed);
    g_ko_ioctl_router_fallbacks.store(0, std::memory_order_relaxed);
}

} // namespace mali_kbase_stub

extern "C" void mali_kbase_stub_rt_get_lifted_ioctl_router_stats(uint64_t *out_lifted_ok,
                                                                 uint64_t *out_fallbacks) {
    if (out_lifted_ok) *out_lifted_ok = mali_kbase_stub::stubIoctlRouterGetLiftedOk();
    if (out_fallbacks) *out_fallbacks = mali_kbase_stub::stubIoctlRouterGetFallbacks();
}
