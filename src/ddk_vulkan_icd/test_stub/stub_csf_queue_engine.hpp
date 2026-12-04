// CSF command-stream ring runner, queue table, sync-wait resume, and telemetry
// for mali_kbase_emu_stub (Wave 2 / v52-A Knot 6 decomposition).
#pragma once

#include "lifted_csffw.h"
#include "mali_kbase_emu_stub_internal.h"
#include "stub_device_state.hpp"

#include <cstddef>
#include <cstdint>

namespace mali_bionic::kbase_stub {

// Telemetry & GPU run-hook accessors.
void csfEngineAccumulateStats(const MaliCsfExecStats *s);
void csfEngineAddStats(MaliCsfExecStats *dst, const MaliCsfExecStats *src);
void csfEngineRecordRawKick();
void csfEngineRecordNonEmptyKick(uint64_t nonzero_bytes);
void csfEngineRecordEventPushed();
void csfEngineRecordEventRead();
uint64_t csfEngineGetKickCount();
void csfEngineGetRunHook(MaliCsfGpuRunHookFn *out_fn, void **out_ud);
void csfEngineResetStats();

// Queue lifecycle & VA translation helpers.
void *csfEngineTranslateVa(uint64_t gpu_va, size_t len, void *user_data);
StubCsfQueue *csfEngineFindQueue(StubContext *ctx, uint64_t va);
StubCsfQueue *csfEngineRegisterQueue(StubContext *ctx, uint64_t va, uint32_t sz);
void csfEngineUpdateUserIoExtract(StubCsfQueue *q);
void csfEnginePushEvent(StubContext *ctx);
bool csfEngineRunQueueOnce(StubContext *ctx, StubCsfQueue *q,
                           MaliCsfExecStats *out_stats, bool trace_enabled);
bool csfEngineDrainRunnableQueues(StubContext *ctx, bool trace_enabled);
bool csfEngineCtxHasBlockedQueue(const StubContext *ctx);

// CSF ioctl handlers owned by the queue engine.
int csfEngineHandleBindIoctl(StubContext *ctx, void *arg, bool trace_enabled);
int csfEngineHandleKcpuEnqueueIoctl(StubContext *ctx, void *arg, bool trace_enabled);
int csfEngineHandleKickIoctl(StubContext *ctx, int fd, void *arg, bool trace_enabled);

} // namespace mali_bionic::kbase_stub
