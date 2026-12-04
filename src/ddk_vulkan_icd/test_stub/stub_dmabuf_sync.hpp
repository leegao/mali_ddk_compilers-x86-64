// DMA-BUF memfd allocator and sync_file wait/merge emulation for mali_kbase_emu_stub.
// Decomposed out of mali_kbase_emu_stub_runtime.cpp (Wave 2 Knot 6).
#pragma once

#include <cstdint>

namespace mali_bionic::kbase_stub {

uint64_t dmabufSyncGetAllocCount();
uint64_t dmabufSyncGetWaitCount();
void dmabufSyncResetStats();

} // namespace mali_bionic::kbase_stub
