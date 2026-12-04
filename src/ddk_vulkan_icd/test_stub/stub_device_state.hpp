// Instantiable per-device state container for mali_kbase_emu_stub.
// Replaces process-global g_ctxs / g_stub_mu / atomic counters so test suites
// can instantiate isolated devices or tear down all contexts deterministically.
#pragma once

#include "ko_profile_layout.hpp"
#include "lifted_csffw.h"
#include "lifted_kbase_cpu.h"
#include "lifted_kbase_vtable.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>

namespace mali_bionic::kbase_stub {

constexpr int kStubFdBase = 10000;
constexpr int kStubMaxFds = 64;
constexpr uint32_t kStubMaxMappings = 512U;
constexpr uint32_t kStubMaxQueues = 32U;

struct StubMapping {
    uint64_t gpu_va;
    void *host_ptr;
    size_t size;
};

struct StubCsfQueue {
    uint64_t gpu_va;
    uint32_t ring_size;
    uint64_t extract_off;
    uint64_t pending_end_off;
    uint64_t active_slice_start_off;
    uint64_t active_slice_end_off;
    uint64_t user_io_handle;
    void *user_io_ptr;
    struct csffw_emu_state csffw;
    bool csffw_inited;
    bool blocked_sync_wait;
    bool uses_user_io_insert;
};

struct StubDeviceState;

struct StubContext {
    bool in_use;
    bool handshake_done;
    StubDeviceState *owner;
    uint64_t next_gpu_va;
    uint32_t next_csg_handle;
    uint32_t next_bind_handle;
    uint32_t registered_queues;
    uint64_t csf_ring_gpu_va;
    uint32_t csf_ring_size;
    StubCsfQueue queues[kStubMaxQueues];
    uint32_t queue_count;
    StubMapping mappings[kStubMaxMappings];
    uint32_t mapping_count;
    int event_pipe[2];
    LiftedKbaseCPU *ko_cpu;
    uint8_t *sim_kctx;
    uint8_t *sim_kbdev;
    uint8_t *sim_csg_groups;
    uint8_t *sim_gpu_props;
    uint8_t *sim_file;
    uint64_t *sim_kfile;
    uint8_t *ioctl_bounce_buf;
    uint8_t *sim_csf_groups;
    uint8_t *sim_csf_queues;
    uint8_t *sim_vma_region;
    uint32_t sim_csf_queue_count;
    uint64_t last_alloc_va;
    bool last_alloc_ok;
};

struct StubDeviceState {
    StubContext ctxs[kStubMaxFds]{};
    std::mutex mu;
    const KbaseProfileLayout *profile_layout = &kHuskyR54p1Layout;
    const LiftedKbaseKoVtable *ko_vtable = nullptr;

    const KbaseProfileLayout &activeProfile() const {
        return profile_layout ? *profile_layout : kHuskyR54p1Layout;
    }

    void setProfile(const KbaseProfileLayout *prof) {
        profile_layout = prof ? prof : &kHuskyR54p1Layout;
        ko_vtable = lifted_kbase_find_ko_vtable(profile_layout->profile_name);
    }

    std::atomic<uint64_t> open_calls{0};
    std::atomic<uint64_t> close_calls{0};
    std::atomic<uint64_t> ioctl_calls{0};
    std::atomic<uint64_t> mmap_calls{0};
    std::atomic<uint64_t> munmap_calls{0};
    std::atomic<uint64_t> csf_queues{0};
    std::atomic<uint64_t> csf_groups{0};
    std::atomic<uint64_t> ko_tier1_validations{0};
    std::atomic<uint64_t> ko_tier1_rejections{0};
    std::atomic<uint64_t> ko_heap_resets{0};
    std::atomic<uint64_t> ko_csf_group_create_lifted_ok{0};
    std::atomic<uint64_t> ko_csf_group_create_fallbacks{0};
    std::atomic<uint64_t> ko_csf_queue_register_lifted_ok{0};
    std::atomic<uint64_t> ko_csf_queue_register_fallbacks{0};
    std::atomic<uint64_t> ko_csf_queue_bind_lifted_ok{0};
    std::atomic<uint64_t> ko_csf_queue_bind_fallbacks{0};
    std::atomic<uint64_t> ko_csf_queue_kick_lifted_ok{0};
    std::atomic<uint64_t> ko_csf_queue_kick_fallbacks{0};
    std::atomic<uint64_t> ko_csf_group_term_lifted_ok{0};
    std::atomic<uint64_t> ko_csf_group_term_fallbacks{0};

    static StubDeviceState &global() {
        static StubDeviceState s_global;
        return s_global;
    }

    // Caller must hold `mu`.
    StubContext *lookupCtxLocked(int fd) {
        int idx = fd - kStubFdBase;
        if (idx < 0 || idx >= kStubMaxFds || !ctxs[idx].in_use) {
            return nullptr;
        }
        return &ctxs[idx];
    }

    // Caller must hold `mu`.
    static void releaseContextResourcesLocked(StubContext *ctx) {
        if (!ctx || !ctx->in_use) return;
        for (uint32_t m = 0; m < ctx->mapping_count; ++m) {
            if (ctx->mappings[m].host_ptr && ctx->mappings[m].size > 0) {
                ::munmap(ctx->mappings[m].host_ptr, ctx->mappings[m].size);
                ctx->mappings[m].host_ptr = nullptr;
            }
        }
        ctx->mapping_count = 0;
        if (ctx->event_pipe[0] >= 0) { ::close(ctx->event_pipe[0]); ctx->event_pipe[0] = -1; }
        if (ctx->event_pipe[1] >= 0) { ::close(ctx->event_pipe[1]); ctx->event_pipe[1] = -1; }
        if (ctx->ko_cpu) { std::free(ctx->ko_cpu); ctx->ko_cpu = nullptr; }
        if (ctx->sim_kctx) { std::free(ctx->sim_kctx); ctx->sim_kctx = nullptr; }
        if (ctx->sim_csg_groups) { std::free(ctx->sim_csg_groups); ctx->sim_csg_groups = nullptr; }
        if (ctx->sim_kbdev) { std::free(ctx->sim_kbdev); ctx->sim_kbdev = nullptr; }
        if (ctx->sim_gpu_props) { std::free(ctx->sim_gpu_props); ctx->sim_gpu_props = nullptr; }
        if (ctx->sim_file) { std::free(ctx->sim_file); ctx->sim_file = nullptr; }
        if (ctx->sim_kfile) { std::free(ctx->sim_kfile); ctx->sim_kfile = nullptr; }
        if (ctx->ioctl_bounce_buf) { ::munmap(ctx->ioctl_bounce_buf, 4096U); ctx->ioctl_bounce_buf = nullptr; }
        if (ctx->sim_csf_groups) { std::free(ctx->sim_csf_groups); ctx->sim_csf_groups = nullptr; }
        if (ctx->sim_csf_queues) { std::free(ctx->sim_csf_queues); ctx->sim_csf_queues = nullptr; }
        if (ctx->sim_vma_region) { std::free(ctx->sim_vma_region); ctx->sim_vma_region = nullptr; }
        ctx->sim_csf_queue_count = 0;
        ctx->in_use = false;
    }

    void resetStats() {
        open_calls.store(0, std::memory_order_relaxed);
        close_calls.store(0, std::memory_order_relaxed);
        ioctl_calls.store(0, std::memory_order_relaxed);
        mmap_calls.store(0, std::memory_order_relaxed);
        munmap_calls.store(0, std::memory_order_relaxed);
        csf_queues.store(0, std::memory_order_relaxed);
        csf_groups.store(0, std::memory_order_relaxed);
        ko_tier1_validations.store(0, std::memory_order_relaxed);
        ko_tier1_rejections.store(0, std::memory_order_relaxed);
        ko_csf_group_create_lifted_ok.store(0, std::memory_order_relaxed);
        ko_csf_group_create_fallbacks.store(0, std::memory_order_relaxed);
        ko_csf_queue_register_lifted_ok.store(0, std::memory_order_relaxed);
        ko_csf_queue_register_fallbacks.store(0, std::memory_order_relaxed);
        ko_csf_queue_bind_lifted_ok.store(0, std::memory_order_relaxed);
        ko_csf_queue_bind_fallbacks.store(0, std::memory_order_relaxed);
        ko_csf_queue_kick_lifted_ok.store(0, std::memory_order_relaxed);
        ko_csf_queue_kick_fallbacks.store(0, std::memory_order_relaxed);
        ko_csf_group_term_lifted_ok.store(0, std::memory_order_relaxed);
        ko_csf_group_term_fallbacks.store(0, std::memory_order_relaxed);
    }

    void resetAll() {
        std::lock_guard<std::mutex> lk(mu);
        for (int i = 0; i < kStubMaxFds; ++i) {
            releaseContextResourcesLocked(&ctxs[i]);
        }
        resetStats();
        ko_heap_resets.store(0, std::memory_order_relaxed);
    }
};

// Populates ctx's simulated kernel structs using ctx.owner->activeProfile().
void initSimulatedKernelStructsForProfile(StubContext &ctx);

} // namespace mali_bionic::kbase_stub
