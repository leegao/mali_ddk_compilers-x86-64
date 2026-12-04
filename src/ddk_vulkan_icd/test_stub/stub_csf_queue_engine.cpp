#include "stub_csf_queue_engine.hpp"

#include "mali_kbase_uapi.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

namespace {

std::atomic<uint64_t> g_csf_kicks{0};
std::atomic<uint64_t> g_csf_non_empty_kicks{0};
std::atomic<uint64_t> g_last_csf_ring_nonzero_bytes{0};
std::atomic<uint64_t> g_csf_nonzero_words{0};
std::atomic<uint64_t> g_csf_move48_ops{0};
std::atomic<uint64_t> g_csf_call_ops{0};
std::atomic<uint64_t> g_csf_run_compute_ops{0};
std::atomic<uint64_t> g_csf_flush_cache_ops{0};
std::atomic<uint64_t> g_csf_run_idvs_ops{0};
std::atomic<uint64_t> g_csf_run_fragment_ops{0};
std::atomic<uint64_t> g_csf_run_fullscreen_ops{0};
std::atomic<uint64_t> g_csf_run_compute_indirect_ops{0};
std::atomic<uint64_t> g_csf_sync_ops{0};
std::atomic<uint64_t> g_csf_events_pushed{0};
std::atomic<uint64_t> g_csf_events_read{0};

std::atomic<MaliCsfGpuRunHookFn> g_gpu_run_hook{nullptr};
std::atomic<void *> g_gpu_run_hook_ud{nullptr};

} // namespace

namespace mali_bionic::kbase_stub {

void csfEngineAccumulateStats(const MaliCsfExecStats *s) {
    if (!s) return;
    g_csf_nonzero_words.fetch_add(s->nonzero_words, std::memory_order_relaxed);
    g_csf_move48_ops.fetch_add(s->move48_ops, std::memory_order_relaxed);
    g_csf_call_ops.fetch_add(s->call_ops, std::memory_order_relaxed);
    g_csf_run_compute_ops.fetch_add(s->run_compute_ops, std::memory_order_relaxed);
    g_csf_flush_cache_ops.fetch_add(s->flush_cache_ops, std::memory_order_relaxed);
    g_csf_run_idvs_ops.fetch_add(s->run_tiler_idvs_ops, std::memory_order_relaxed);
    g_csf_run_fragment_ops.fetch_add(s->run_fragment_ops, std::memory_order_relaxed);
    g_csf_run_fullscreen_ops.fetch_add(s->run_fullscreen_ops, std::memory_order_relaxed);
    g_csf_run_compute_indirect_ops.fetch_add(s->run_compute_indirect_ops, std::memory_order_relaxed);
    g_csf_sync_ops.fetch_add(s->sync_ops, std::memory_order_relaxed);
}

void csfEngineAddStats(MaliCsfExecStats *dst, const MaliCsfExecStats *src) {
    if (!dst || !src) return;
    dst->nonzero_words += src->nonzero_words;
    dst->move48_ops += src->move48_ops;
    dst->call_ops += src->call_ops;
    dst->run_compute_ops += src->run_compute_ops;
    dst->run_compute_indirect_ops += src->run_compute_indirect_ops;
    dst->run_tiler_idvs_ops += src->run_tiler_idvs_ops;
    dst->run_fragment_ops += src->run_fragment_ops;
    dst->run_fullscreen_ops += src->run_fullscreen_ops;
    dst->flush_cache_ops += src->flush_cache_ops;
    dst->sync_ops += src->sync_ops;
}

void csfEngineRecordRawKick() { g_csf_kicks.fetch_add(1, std::memory_order_relaxed); }

void csfEngineRecordNonEmptyKick(uint64_t nonzero_bytes) {
    g_csf_non_empty_kicks.fetch_add(1, std::memory_order_relaxed);
    g_last_csf_ring_nonzero_bytes.store(nonzero_bytes, std::memory_order_relaxed);
}

void csfEngineRecordEventPushed() { g_csf_events_pushed.fetch_add(1, std::memory_order_relaxed); }
void csfEngineRecordEventRead() { g_csf_events_read.fetch_add(1, std::memory_order_relaxed); }
uint64_t csfEngineGetKickCount() { return g_csf_kicks.load(std::memory_order_relaxed); }

void csfEngineGetRunHook(MaliCsfGpuRunHookFn *out_fn, void **out_ud) {
    if (out_fn) *out_fn = g_gpu_run_hook.load(std::memory_order_acquire);
    if (out_ud) *out_ud = g_gpu_run_hook_ud.load(std::memory_order_acquire);
}

void csfEngineResetStats() {
    g_csf_kicks.store(0, std::memory_order_relaxed);
    g_csf_non_empty_kicks.store(0, std::memory_order_relaxed);
    g_last_csf_ring_nonzero_bytes.store(0, std::memory_order_relaxed);
    g_csf_nonzero_words.store(0, std::memory_order_relaxed);
    g_csf_move48_ops.store(0, std::memory_order_relaxed);
    g_csf_call_ops.store(0, std::memory_order_relaxed);
    g_csf_run_compute_ops.store(0, std::memory_order_relaxed);
    g_csf_flush_cache_ops.store(0, std::memory_order_relaxed);
    g_csf_run_idvs_ops.store(0, std::memory_order_relaxed);
    g_csf_run_fragment_ops.store(0, std::memory_order_relaxed);
    g_csf_run_fullscreen_ops.store(0, std::memory_order_relaxed);
    g_csf_run_compute_indirect_ops.store(0, std::memory_order_relaxed);
    g_csf_sync_ops.store(0, std::memory_order_relaxed);
    g_csf_events_pushed.store(0, std::memory_order_relaxed);
    g_csf_events_read.store(0, std::memory_order_relaxed);
}

void *csfEngineTranslateVa(uint64_t gpu_va, size_t len, void *user_data) {
    StubContext *ctx = static_cast<StubContext *>(user_data);
    if (!ctx || gpu_va == 0ULL || len == 0 || (gpu_va + len) < gpu_va) return nullptr;
    for (uint32_t m = 0; m < ctx->mapping_count; ++m) {
        uint64_t base = ctx->mappings[m].gpu_va;
        size_t msz = ctx->mappings[m].size;
        if (ctx->mappings[m].host_ptr && gpu_va >= base && (gpu_va - base) + len <= msz) {
            return static_cast<uint8_t *>(ctx->mappings[m].host_ptr) + (gpu_va - base);
        }
    }
    return nullptr;
}

StubCsfQueue *csfEngineFindQueue(StubContext *ctx, uint64_t va) {
    if (!ctx || !va) return nullptr;
    for (uint32_t i = 0; i < ctx->queue_count; ++i) {
        if (ctx->queues[i].gpu_va == va) return &ctx->queues[i];
    }
    return nullptr;
}

StubCsfQueue *csfEngineRegisterQueue(StubContext *ctx, uint64_t va, uint32_t sz) {
    if (!ctx || !va) return nullptr;
    uint32_t rsz = sz ? sz : 4096U;
    StubCsfQueue *existing = csfEngineFindQueue(ctx, va);
    if (existing) {
        existing->ring_size = rsz;
        existing->extract_off = 0;
        existing->pending_end_off = 0;
        existing->active_slice_start_off = 0;
        existing->active_slice_end_off = 0;
        existing->blocked_sync_wait = false;
        existing->uses_user_io_insert = false;
        csffw_emu_state_init(&existing->csffw);
        existing->csffw_inited = true;
        return existing;
    }
    if (ctx->queue_count < kStubMaxQueues) {
        StubCsfQueue *q = &ctx->queues[ctx->queue_count++];
        std::memset(q, 0, sizeof(*q));
        q->gpu_va = va;
        q->ring_size = rsz;
        csffw_emu_state_init(&q->csffw);
        q->csffw_inited = true;
        return q;
    }
    return nullptr;
}

void csfEngineUpdateUserIoExtract(StubCsfQueue *q) {
    if (!q || !q->user_io_ptr) return;
    uint64_t *extract_reg = reinterpret_cast<uint64_t *>(
        static_cast<uint8_t *>(q->user_io_ptr) + CS_USER_IO_CS_EXTRACT_OFFSET);
    __atomic_store_n(extract_reg, static_cast<uint64_t>(q->extract_off), __ATOMIC_RELEASE);
}

void csfEnginePushEvent(StubContext *ctx) {
    if (!ctx || ctx->event_pipe[1] < 0) return;
    struct base_csf_notification notif;
    std::memset(&notif, 0, sizeof(notif));
    notif.type = BASE_CSF_NOTIFICATION_EVENT;
    ssize_t w = ::write(ctx->event_pipe[1], &notif, sizeof(notif));
    if (w == static_cast<ssize_t>(sizeof(notif))) {
        csfEngineRecordEventPushed();
    }
}

bool csfEngineRunQueueOnce(StubContext *ctx, StubCsfQueue *q,
                           MaliCsfExecStats *out_stats, bool trace_enabled) {
    if (out_stats) std::memset(out_stats, 0, sizeof(*out_stats));
    if (!ctx || !q) return false;
    if (!q->blocked_sync_wait && q->pending_end_off <= q->extract_off) return false;
    if (!q->csffw_inited) {
        csffw_emu_state_init(&q->csffw);
        q->csffw_inited = true;
    }
    csffw_emu_set_va_translator(&q->csffw, csfEngineTranslateVa, ctx);
    MaliCsfGpuRunHookFn hook_fn = nullptr;
    void *hook_ud = nullptr;
    csfEngineGetRunHook(&hook_fn, &hook_ud);
    csffw_emu_set_gpu_run_hook(&q->csffw, hook_fn, hook_ud);
    q->csffw.trace_enabled = trace_enabled;

    uint64_t rsz = q->ring_size ? static_cast<uint64_t>(q->ring_size) : 4096ULL;
    bool made_progress = false;

    for (uint32_t slice_iter = 0; slice_iter < 4U; ++slice_iter) {
        if (!q->blocked_sync_wait && q->pending_end_off <= q->extract_off) break;
        std::memset(&q->csffw.stats, 0, sizeof(q->csffw.stats));
        bool slice_progress = false;

        if (q->blocked_sync_wait) {
            uint64_t wrap_base = (q->active_slice_start_off / rsz) * rsz;
            uint64_t wrap_end = wrap_base + rsz;
            if (q->pending_end_off > q->active_slice_end_off) {
                uint64_t extended = (q->pending_end_off < wrap_end) ? q->pending_end_off : wrap_end;
                if (extended > q->active_slice_end_off) {
                    q->active_slice_end_off = extended;
                }
            }
            uint64_t slice_end_va = q->gpu_va + (q->active_slice_end_off - wrap_base);
            uint64_t prev_pc = q->csffw.cshwif_pc;
            uint8_t prev_depth = q->csffw.csi_call_depth;
            csffw_emu_resume_ring(&q->csffw, slice_end_va, 8192U);
            slice_progress = (q->csffw.csi_state != CSFFW_CSI_BLOCKED_SYNC_WAIT) ||
                             (q->csffw.cshwif_pc != prev_pc) ||
                             (q->csffw.csi_call_depth != prev_depth);
        } else {
            uint64_t slice_start = q->extract_off;
            uint64_t wrap_base = (slice_start / rsz) * rsz;
            uint64_t wrap_end = wrap_base + rsz;
            uint64_t slice_end = (q->pending_end_off < wrap_end) ? q->pending_end_off : wrap_end;
            q->active_slice_start_off = slice_start;
            q->active_slice_end_off = slice_end;
            uint64_t slice_va = q->gpu_va + (slice_start - wrap_base);
            size_t slice_len = static_cast<size_t>(slice_end - slice_start);
            csffw_emu_execute_ring(&q->csffw, slice_va, slice_len, 8192U);
            slice_progress = (q->csffw.stats.nonzero_words > 0) ||
                             (q->csffw.csi_state != CSFFW_CSI_BLOCKED_SYNC_WAIT);
        }

        if (slice_progress) made_progress = true;
        csfEngineAddStats(out_stats, &q->csffw.stats);
        csfEngineAccumulateStats(&q->csffw.stats);

        if (q->csffw.csi_state == CSFFW_CSI_BLOCKED_SYNC_WAIT) {
            q->blocked_sync_wait = true;
            uint64_t wrap_base = (q->active_slice_start_off / rsz) * rsz;
            uint64_t slice_start_va = q->gpu_va + (q->active_slice_start_off - wrap_base);
            uint64_t slice_end_va = q->gpu_va + (q->active_slice_end_off - wrap_base);
            if (q->csffw.csi_call_depth == 0 &&
                q->csffw.cshwif_pc >= slice_start_va &&
                q->csffw.cshwif_pc <= slice_end_va) {
                q->extract_off = q->active_slice_start_off + (q->csffw.cshwif_pc - slice_start_va);
            }
            csfEngineUpdateUserIoExtract(q);
            break;
        }

        q->blocked_sync_wait = false;
        q->extract_off = q->active_slice_end_off;
        csfEngineUpdateUserIoExtract(q);
        if (!slice_progress) break;
    }

    return made_progress;
}

bool csfEngineDrainRunnableQueues(StubContext *ctx, bool trace_enabled) {
    if (!ctx) return false;
    bool any_progress_overall = false;
    for (uint32_t pass = 0; pass < 32U; ++pass) {
        bool pass_progress = false;
        for (uint32_t i = 0; i < ctx->queue_count; ++i) {
            StubCsfQueue *q = &ctx->queues[i];
            if (!q->blocked_sync_wait && q->pending_end_off <= q->extract_off) {
                continue;
            }
            if (csfEngineRunQueueOnce(ctx, q, nullptr, trace_enabled)) {
                pass_progress = true;
                any_progress_overall = true;
            }
        }
        if (!pass_progress) break;
    }
    if (any_progress_overall) {
        csfEnginePushEvent(ctx);
    }
    return any_progress_overall;
}

bool csfEngineCtxHasBlockedQueue(const StubContext *ctx) {
    if (!ctx) return false;
    for (uint32_t i = 0; i < ctx->queue_count; ++i) {
        if (ctx->queues[i].blocked_sync_wait) return true;
    }
    return false;
}

int csfEngineHandleBindIoctl(StubContext *ctx, void *arg, bool trace_enabled) {
    auto *b = static_cast<union kbase_ioctl_cs_queue_bind *>(arg);
    uint32_t idx = ctx->next_bind_handle++;
    uint64_t handle = 0x40000000ULL + (static_cast<uint64_t>(idx) << 16);
    void *user_io = ::mmap(nullptr, 3U * 4096U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (user_io != MAP_FAILED && ctx->mapping_count < kStubMaxMappings) {
        ctx->mappings[ctx->mapping_count].gpu_va = handle;
        ctx->mappings[ctx->mapping_count].host_ptr = user_io;
        ctx->mappings[ctx->mapping_count].size = 3U * 4096U;
        ctx->mapping_count++;
        StubCsfQueue *q = csfEngineFindQueue(ctx, b->in.buffer_gpu_addr);
        if (!q && b->in.buffer_gpu_addr) {
            q = csfEngineRegisterQueue(ctx, b->in.buffer_gpu_addr, ctx->csf_ring_size);
        }
        if (q) {
            q->user_io_handle = handle;
            q->user_io_ptr = user_io;
            csfEngineUpdateUserIoExtract(q);
        }
    }
    b->out.mmap_handle = handle;
    if (trace_enabled) {
        std::fprintf(stderr, "[kbase_emu_stub] CS_QUEUE_BIND(va=0x%llx, grp=%u, csi=%u) -> mmap_handle=0x%llx\n",
                     static_cast<unsigned long long>(b->in.buffer_gpu_addr),
                     static_cast<unsigned>(b->in.group_handle),
                     static_cast<unsigned>(b->in.csi_index),
                     static_cast<unsigned long long>(handle));
    }
    return 0;
}

int csfEngineHandleKcpuEnqueueIoctl(StubContext *ctx, void *arg, bool trace_enabled) {
    auto *enq = static_cast<struct kbase_ioctl_kcpu_queue_enqueue *>(arg);
    if (enq && enq->addr && enq->nr_commands > 0 && enq->nr_commands <= 256U) {
        const auto *cmds = reinterpret_cast<const struct base_kcpu_command *>(static_cast<uintptr_t>(enq->addr));
        for (uint32_t ci = 0; ci < enq->nr_commands; ++ci) {
            const struct base_kcpu_command *cmd = &cmds[ci];
            if (cmd->type == BASE_KCPU_COMMAND_TYPE_CQS_SET &&
                cmd->info.cqs_wait_operation.objs &&
                cmd->info.cqs_wait_operation.nr_objs <= 64U) {
                const auto *addrs =
                    reinterpret_cast<const uint64_t *>(static_cast<uintptr_t>(cmd->info.cqs_wait_operation.objs));
                for (uint32_t oi = 0; oi < cmd->info.cqs_wait_operation.nr_objs; ++oi) {
                    void *hp = csfEngineTranslateVa(addrs[oi], 4U, ctx);
                    if (hp) {
                        __atomic_fetch_add(static_cast<uint32_t *>(hp), 1U, __ATOMIC_RELEASE);
                    }
                }
            } else if (cmd->type == BASE_KCPU_COMMAND_TYPE_CQS_SET_OPERATION &&
                       cmd->info.cqs_wait_operation.objs &&
                       cmd->info.cqs_wait_operation.nr_objs <= 64U) {
                const auto *ops = reinterpret_cast<const struct base_cqs_wait_operation_info *>(
                    static_cast<uintptr_t>(cmd->info.cqs_wait_operation.objs));
                for (uint32_t oi = 0; oi < cmd->info.cqs_wait_operation.nr_objs; ++oi) {
                    bool is_64 = (ops[oi].data_type == BASEP_CQS_DATA_TYPE_U64);
                    void *hp = csfEngineTranslateVa(ops[oi].addr, is_64 ? 8U : 4U, ctx);
                    if (!hp) continue;
                    if (is_64) {
                        if (ops[oi].operation == 0U) {
                            __atomic_fetch_add(static_cast<uint64_t *>(hp), ops[oi].val, __ATOMIC_RELEASE);
                        } else {
                            __atomic_store_n(static_cast<uint64_t *>(hp), ops[oi].val, __ATOMIC_RELEASE);
                        }
                    } else {
                        if (ops[oi].operation == 0U) {
                            __atomic_fetch_add(static_cast<uint32_t *>(hp),
                                               static_cast<uint32_t>(ops[oi].val), __ATOMIC_RELEASE);
                        } else {
                            __atomic_store_n(static_cast<uint32_t *>(hp),
                                             static_cast<uint32_t>(ops[oi].val), __ATOMIC_RELEASE);
                        }
                    }
                }
            }
        }
    }
    csfEngineDrainRunnableQueues(ctx, trace_enabled);
    csfEnginePushEvent(ctx);
    return 0;
}

int csfEngineHandleKickIoctl(StubContext *ctx, int fd, void *arg, bool trace_enabled) {
    auto *kick = static_cast<struct kbase_ioctl_cs_queue_kick *>(arg);
    csfEngineRecordRawKick();
    uint64_t target_va = kick->buffer_gpu_addr ? kick->buffer_gpu_addr : ctx->csf_ring_gpu_va;
    StubCsfQueue *q = csfEngineFindQueue(ctx, target_va);
    if (!q && target_va) {
        q = csfEngineRegisterQueue(ctx, target_va, ctx->csf_ring_size);
    }
    uint64_t nonzero = 0;
    size_t check_len = 0;
    uint32_t q_ring_sz = q ? q->ring_size : ctx->csf_ring_size;
    uint64_t prev_end_off = q ? (q->pending_end_off > q->extract_off ? q->pending_end_off : q->extract_off) : 0ULL;
    uint64_t new_end_off = prev_end_off;
    uint64_t user_io_ins = 0ULL;
    if (q && q->user_io_ptr) {
        user_io_ins = __atomic_load_n(
            reinterpret_cast<const uint64_t *>(
                static_cast<const uint8_t *>(q->user_io_ptr) + CS_USER_IO_CS_INSERT_OFFSET),
            __ATOMIC_ACQUIRE);
        if (user_io_ins > 0ULL) {
            q->uses_user_io_insert = true;
        }
    }
    bool crossed_wrap = false;
    for (uint32_t m = 0; m < ctx->mapping_count; ++m) {
        if (ctx->mappings[m].gpu_va == target_va && ctx->mappings[m].host_ptr) {
            const auto *p = static_cast<const uint8_t *>(ctx->mappings[m].host_ptr);
            check_len = (q_ring_sz && q_ring_sz < ctx->mappings[m].size)
                            ? q_ring_sz
                            : ctx->mappings[m].size;
            if (q && q->uses_user_io_insert) {
                if (user_io_ins > prev_end_off) {
                    uint64_t in_flight = user_io_ins - q->extract_off;
                    if (in_flight > static_cast<uint64_t>(check_len)) {
                        if (trace_enabled) {
                            std::fprintf(stderr,
                                         "[kbase_emu_stub] WARN: CS_INSERT overflow va=0x%llx ins=0x%llx extract=0x%llx ring=0x%zx\n",
                                         static_cast<unsigned long long>(target_va),
                                         static_cast<unsigned long long>(user_io_ins),
                                         static_cast<unsigned long long>(q->extract_off), check_len);
                        }
                        new_end_off = q->extract_off + static_cast<uint64_t>(check_len);
                    } else {
                        new_end_off = user_io_ins;
                    }
                    if (check_len > 0U) {
                        crossed_wrap = ((prev_end_off / static_cast<uint64_t>(check_len)) !=
                                        ((new_end_off - 1ULL) / static_cast<uint64_t>(check_len)));
                        uint64_t cur = prev_end_off;
                        while (cur < new_end_off) {
                            size_t off = static_cast<size_t>(cur % static_cast<uint64_t>(check_len));
                            size_t chunk = static_cast<size_t>(new_end_off - cur);
                            if (off + chunk > check_len) chunk = check_len - off;
                            for (size_t b = 0; b < chunk; ++b) {
                                if (p[off + b] != 0) nonzero++;
                            }
                            cur += chunk;
                        }
                    }
                }
            } else {
                size_t scan_start = static_cast<size_t>(prev_end_off);
                if (scan_start >= check_len && q && !q->blocked_sync_wait) {
                    q->extract_off = 0;
                    q->pending_end_off = 0;
                    scan_start = 0;
                    new_end_off = 0;
                }
                const auto *w64 = reinterpret_cast<const uint64_t *>(p);
                size_t total_words = check_len / 8U;
                size_t first_word = scan_start / 8U;
                size_t last_nz_word = first_word;
                for (size_t wi = first_word; wi < total_words; ++wi) {
                    if (w64[wi] != 0ULL) last_nz_word = wi + 1U;
                }
                if (last_nz_word > first_word) {
                    new_end_off = static_cast<uint64_t>(last_nz_word * 8U);
                    for (size_t b = scan_start; b < static_cast<size_t>(new_end_off); ++b) {
                        if (p[b] != 0) nonzero++;
                    }
                }
            }
            break;
        }
    }
    MaliCsfExecStats kicked_stats{};
    if (q) {
        if (new_end_off > q->pending_end_off) q->pending_end_off = new_end_off;
        if (nonzero > 0 && q->pending_end_off > q->extract_off) {
            csfEngineRecordNonEmptyKick(nonzero);
        }
        csfEngineRunQueueOnce(ctx, q, &kicked_stats, trace_enabled);
        csfEngineDrainRunnableQueues(ctx, trace_enabled);
    }
    csfEnginePushEvent(ctx);
    if (trace_enabled) {
        std::fprintf(stderr,
                     "[kbase_emu_stub] CS_QUEUE_KICK(fd=%d, va=0x%llx, nonzero=%llu, words=%llu, "
                     "move48=%llu, call=%llu, compute=%llu, idvs=%llu, frag=%llu, flush=%llu, sync=%llu, "
                     "blocked=%d, wrap=%d, ins=0x%llx, extract=0x%llx/0x%llx) total_kicks=%llu\n",
                     fd, static_cast<unsigned long long>(target_va), static_cast<unsigned long long>(nonzero),
                     static_cast<unsigned long long>(kicked_stats.nonzero_words),
                     static_cast<unsigned long long>(kicked_stats.move48_ops),
                     static_cast<unsigned long long>(kicked_stats.call_ops),
                     static_cast<unsigned long long>(kicked_stats.run_compute_ops),
                     static_cast<unsigned long long>(kicked_stats.run_tiler_idvs_ops),
                     static_cast<unsigned long long>(kicked_stats.run_fragment_ops),
                     static_cast<unsigned long long>(kicked_stats.flush_cache_ops),
                     static_cast<unsigned long long>(kicked_stats.sync_ops),
                     q ? static_cast<int>(q->blocked_sync_wait) : 0,
                     crossed_wrap ? 1 : 0,
                     static_cast<unsigned long long>(user_io_ins),
                     q ? static_cast<unsigned long long>(q->extract_off) : 0ULL,
                     q ? static_cast<unsigned long long>(q->pending_end_off) : 0ULL,
                     static_cast<unsigned long long>(csfEngineGetKickCount()));
    }
    return 0;
}

} // namespace mali_bionic::kbase_stub

extern "C" void mali_kbase_stub_rt_set_gpu_run_hook(MaliCsfGpuRunHookFn fn, void *user_data) {
    g_gpu_run_hook_ud.store(user_data, std::memory_order_release);
    g_gpu_run_hook.store(fn, std::memory_order_release);
}

extern "C" void mali_kbase_stub_rt_get_csf_ring_stats(uint64_t *out_non_empty_kicks,
                                                      uint64_t *out_last_nonzero_bytes) {
    if (out_non_empty_kicks) *out_non_empty_kicks = g_csf_non_empty_kicks.load(std::memory_order_relaxed);
    if (out_last_nonzero_bytes) *out_last_nonzero_bytes = g_last_csf_ring_nonzero_bytes.load(std::memory_order_relaxed);
}

extern "C" void mali_kbase_stub_rt_get_csf_opcode_stats(uint64_t *out_nonzero_words,
                                                        uint64_t *out_move48_ops,
                                                        uint64_t *out_call_ops,
                                                        uint64_t *out_run_compute_ops,
                                                        uint64_t *out_flush_cache_ops,
                                                        uint64_t *out_sync_ops) {
    if (out_nonzero_words) *out_nonzero_words = g_csf_nonzero_words.load(std::memory_order_relaxed);
    if (out_move48_ops) *out_move48_ops = g_csf_move48_ops.load(std::memory_order_relaxed);
    if (out_call_ops) *out_call_ops = g_csf_call_ops.load(std::memory_order_relaxed);
    if (out_run_compute_ops) *out_run_compute_ops = g_csf_run_compute_ops.load(std::memory_order_relaxed);
    if (out_flush_cache_ops) *out_flush_cache_ops = g_csf_flush_cache_ops.load(std::memory_order_relaxed);
    if (out_sync_ops) *out_sync_ops = g_csf_sync_ops.load(std::memory_order_relaxed);
}

extern "C" void mali_kbase_stub_rt_get_csf_graphics_stats(uint64_t *out_run_idvs_ops,
                                                          uint64_t *out_run_fragment_ops,
                                                          uint64_t *out_run_fullscreen_ops,
                                                          uint64_t *out_run_compute_indirect_ops,
                                                          uint64_t *out_events_pushed,
                                                          uint64_t *out_events_read) {
    if (out_run_idvs_ops) *out_run_idvs_ops = g_csf_run_idvs_ops.load(std::memory_order_relaxed);
    if (out_run_fragment_ops) *out_run_fragment_ops = g_csf_run_fragment_ops.load(std::memory_order_relaxed);
    if (out_run_fullscreen_ops) *out_run_fullscreen_ops = g_csf_run_fullscreen_ops.load(std::memory_order_relaxed);
    if (out_run_compute_indirect_ops) *out_run_compute_indirect_ops = g_csf_run_compute_indirect_ops.load(std::memory_order_relaxed);
    if (out_events_pushed) *out_events_pushed = g_csf_events_pushed.load(std::memory_order_relaxed);
    if (out_events_read) *out_events_read = g_csf_events_read.load(std::memory_order_relaxed);
}

extern "C" void mali_kbase_stub_rt_get_csffw_info(uint32_t *out_loaded,
                                                  uint32_t *out_major,
                                                  uint32_t *out_minor,
                                                  uint32_t *out_group_num,
                                                  uint32_t *out_stream_num) {
    const struct csffw_parsed_image *fw = csffw_get_loaded_image();
    if (out_loaded) *out_loaded = (fw && fw->valid) ? 1U : 0U;
    if (out_major) *out_major = (fw && fw->valid) ? fw->ver_major : 0U;
    if (out_minor) *out_minor = (fw && fw->valid) ? fw->ver_minor : 0U;
    if (out_group_num) *out_group_num = (fw && fw->valid) ? fw->glb_group_num : 0U;
    if (out_stream_num) *out_stream_num = (fw && fw->valid) ? fw->csg_stream_num : 0U;
}
