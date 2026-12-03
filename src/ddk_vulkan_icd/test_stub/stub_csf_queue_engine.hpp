// CSF command-stream execution telemetry and GPU run-hook registry for mali_kbase_emu_stub.
// Decomposed out of mali_kbase_emu_stub_runtime.cpp (Wave 2 Knot 6).
#pragma once

#include "mali_kbase_emu_stub_internal.h"
#include "lifted_csffw.h"

#include <cstdint>

namespace mali_kbase_stub {

void csfEngineAccumulateStats(const MaliCsfExecStats* s);
void csfEngineAddStats(MaliCsfExecStats* dst, const MaliCsfExecStats* src);
void csfEngineRecordRawKick();
void csfEngineRecordNonEmptyKick(uint64_t nonzero_bytes);
void csfEngineRecordEventPushed();
void csfEngineRecordEventRead();
uint64_t csfEngineGetKickCount();
void csfEngineGetRunHook(MaliCsfGpuRunHookFn* out_fn, void** out_ud);
void csfEngineResetStats();

} // namespace mali_kbase_stub
