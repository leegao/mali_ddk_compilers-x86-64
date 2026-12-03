// Lifted kbase_ioctl fallback router with 39-bit ARM64 access_ok() bounce buffer
// and explicit strict_mode fail-fast enforcement (Wave 2 Knot 6).
#pragma once

#include "lifted_kbase_cpu.h"

#include <cstdint>

namespace mali_kbase_stub {

using LiftedKoFn = int64_t (*)(LiftedKbaseCPU *);
using KoInvokeFn = int64_t (*)(LiftedKbaseCPU *cpu, LiftedKoFn fn,
                                uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4);

// Returns true when strict mode is enabled (via mali_kbase_stub_set_strict_mode(1)
// or MALI_KBASE_STUB_STRICT=1), causing non-zero lifted kbase_ioctl returns to
// fail fast with errno instead of silently returning 0.
bool stubStrictModeEnabled();

// Routes an unhandled ioctl through lifted_kbase_ioctl with automatic 39-bit
// ARM64 TASK_SIZE_64 bounce buffering. Returns 0 on success or -1 (with errno)
// when strict mode rejects a failing kernel ioctl.
int stubIoctlRouterDispatch(LiftedKbaseCPU *ko_cpu,
                            LiftedKoFn lifted_ioctl_fn,
                            KoInvokeFn invoke_fn,
                            void *sim_file,
                            uint8_t *ioctl_bounce_buf,
                            int fd,
                            unsigned long req,
                            void *arg,
                            bool trace_enabled);

uint64_t stubIoctlRouterGetLiftedOk();
uint64_t stubIoctlRouterGetFallbacks();
void stubIoctlRouterResetStats();

} // namespace mali_kbase_stub

extern "C" void mali_kbase_stub_set_strict_mode(int enabled);
