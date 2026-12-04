// Lifted kbase_ioctl router, kernel-module shim hook, and GPU properties TLV
// serializer for mali_kbase_emu_stub (Wave 2 / v52-A Knot 6 decomposition).
#pragma once

#include "lifted_kbase_cpu.h"
#include "stub_device_state.hpp"

#include <cstddef>
#include <cstdint>

namespace mali_bionic::kbase_stub {

using LiftedKoFn = int64_t (*)(LiftedKbaseCPU *);
using KoInvokeFn = int64_t (*)(LiftedKbaseCPU *cpu, LiftedKoFn fn,
                               uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4);

bool stubStrictModeEnabled();
bool stubHasLiftedKo();

// Kernel shim hook passed to lifted_kbase_cpu_init().
void stubKbaseShimHook(LiftedKbaseCPU *cpu, const char *ko_profile, const char *callee);

// Routes all lifted-.ko-backed ioctls (SET_FLAGS, GET_GPUPROPS, MEM_ALLOC*,
// GET_CPU_GPU_TIMEINFO, CS_GET_GLB_IFACE, CS_QUEUE_REGISTER*, CS_QUEUE_GROUP_CREATE*,
// CS_TILER_HEAP_INIT*, and generic kbase_ioctl fallback with 39-bit bounce).
int stubRouteIoctl(StubDeviceState &dev, StubContext *ctx, int fd,
                   unsigned long req, void *arg, bool trace_enabled);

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

} // namespace mali_bionic::kbase_stub

extern "C" void mali_kbase_stub_set_strict_mode(int enabled);
