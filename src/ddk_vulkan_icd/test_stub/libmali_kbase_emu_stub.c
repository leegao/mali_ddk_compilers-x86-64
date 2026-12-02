/*
 * Minimal, self-contained, test-only CSF-capable stub of `libmali_kbase_emu.so`.
 *
 * This stub exists ONLY so `ddk_vulkan_icd` can be tested end-to-end through
 * the CSF queue/doorbell layer inside this repository without importing the
 * full external `libmali_kbase_emu` project.
 */
#define _GNU_SOURCE
#include "mali_kbase_backend_abi.h"
#include "mali_kbase_uapi.h"
#include "lifted_csffw.h"
#include "lifted_kbase_cpu.h"
#include <poll.h>
#include <pthread.h>

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define STUB_FD_BASE 10000
#define STUB_MAX_FDS 64

#define STUB_MAX_MAPPINGS 512

typedef struct StubMapping {
    uint64_t gpu_va;
    void *host_ptr;
    size_t size;
} StubMapping;

#define STUB_MAX_QUEUES 32U

typedef struct StubCsfQueue {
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
} StubCsfQueue;

typedef struct StubContext {
    bool in_use;
    bool handshake_done;
    uint64_t next_gpu_va;
    uint32_t next_csg_handle;
    uint32_t next_bind_handle;
    uint32_t registered_queues;
    uint64_t csf_ring_gpu_va;
    uint32_t csf_ring_size;
    StubCsfQueue queues[STUB_MAX_QUEUES];
    uint32_t queue_count;
    StubMapping mappings[STUB_MAX_MAPPINGS];
    uint32_t mapping_count;
    int event_pipe[2];
    LiftedKbaseCPU *ko_cpu;
} StubContext;

static StubContext g_ctxs[STUB_MAX_FDS];
static pthread_mutex_t g_stub_mu = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint_fast64_t g_open_calls = 0;
static atomic_uint_fast64_t g_close_calls = 0;
static atomic_uint_fast64_t g_ioctl_calls = 0;
static atomic_uint_fast64_t g_mmap_calls = 0;
static atomic_uint_fast64_t g_munmap_calls = 0;
static atomic_uint_fast64_t g_csf_queues = 0;
static atomic_uint_fast64_t g_csf_groups = 0;
static atomic_uint_fast64_t g_csf_kicks = 0;
static atomic_uint_fast64_t g_csf_non_empty_kicks = 0;
static atomic_uint_fast64_t g_ko_tier1_validations = 0;
static atomic_uint_fast64_t g_ko_tier1_rejections = 0;
static atomic_uint_fast64_t g_ko_heap_resets = 0;

/* Weakly referenced lifted .ko Tier 1 leaf validators (resolved when kernel/*.ko objects are linked). */
extern void lifted_ko_kbase_check_alloc_flags(LiftedKbaseCPU *cpu) __attribute__((weak));
extern void lifted_ko_kbase_check_alloc_sizes(LiftedKbaseCPU *cpu) __attribute__((weak));
extern void lifted_ko_kbase_gpuprops_parse_gpu_id(LiftedKbaseCPU *cpu) __attribute__((weak));

static bool stub_use_lifted_ko(void) {
    const char *v = getenv("MALI_KBASE_STUB_USE_LIFTED_KO");
    return v && v[0] != '\0' && strcmp(v, "0") != 0 && strcmp(v, "false") != 0;
}

static void stub_kbase_shim_hook(LiftedKbaseCPU *cpu, const char *ko_profile, const char *callee) {
    (void)cpu;
    const char *trace = getenv("MALI_KBASE_STUB_TRACE");
    if (trace && trace[0] != '\0' && trace[0] != '0') {
        fprintf(stderr, "[kbase_emu_stub] lifted_ko shim %s::%s\n",
                ko_profile ? ko_profile : "ko", callee ? callee : "<unknown>");
    }
}

/* Tier 1 leaf validator for KBASE_IOCTL_MEM_ALLOC_EX (flags + sizes).
 * Invokes lifted .ko functions when linked, otherwise enforces identical kbase rules
 * while exercising the per-context LiftedKbaseCPU trace/profiler and heap lifecycle. */
static int stub_tier1_validate_mem_alloc_ex(StubContext *ctx, union kbase_ioctl_mem_alloc_ex *ma) {
    if (!ctx || !ctx->ko_cpu || !ma) return 0;
    LiftedKbaseCPU *cpu = ctx->ko_cpu;
    uint64_t flags = ma->in.flags;
    uint64_t va_pages = ma->in.va_pages;
    uint64_t commit_pages = ma->in.commit_pages;
    uint64_t extension = ma->in.extension;

    atomic_fetch_add(&g_ko_tier1_validations, 1);

    if (lifted_ko_kbase_check_alloc_flags) {
        cpu->cpu.x[0] = flags;
        lifted_ko_kbase_check_alloc_flags(cpu);
        if ((int64_t)cpu->cpu.x[0] == 0) {
            atomic_fetch_add(&g_ko_tier1_rejections, 1);
            errno = EINVAL;
            return -1;
        }
    } else {
        lifted_ko_trace_fn_enter(cpu, KO_PROFILE_HUSKY_R54P1, "kbase_check_alloc_flags", 0x1000ULL);
        bool ok = true;
        if (flags == 0ULL) ok = false;
        if ((flags & ~0x3FFFFFFFULL) != 0ULL) ok = false;
        if ((flags & BASE_MEM_COHERENT_SYSTEM) && (flags & BASE_MEM_COHERENT_LOCAL)) ok = false;
        if ((flags & BASE_MEM_GROW_ON_GPF) && extension == 0ULL) ok = false;
        if (ok && (flags & BASE_MEM_CSF_EVENT)) {
            ma->in.flags |= (BASE_MEM_SAME_VA | BASE_MEM_CACHED_CPU | BASE_MEM_COHERENT_SYSTEM);
        }
        lifted_ko_trace_fn_exit(cpu, KO_PROFILE_HUSKY_R54P1, "kbase_check_alloc_flags", 0x1000ULL, ok ? 1 : 0);
        if (!ok) {
            atomic_fetch_add(&g_ko_tier1_rejections, 1);
            errno = EINVAL;
            return -1;
        }
    }

    if (lifted_ko_kbase_check_alloc_sizes) {
        cpu->cpu.x[0] = 0;
        cpu->cpu.x[1] = extension;
        cpu->cpu.x[2] = va_pages;
        cpu->cpu.x[3] = commit_pages;
        lifted_ko_kbase_check_alloc_sizes(cpu);
        if ((int64_t)cpu->cpu.x[0] != 0) {
            atomic_fetch_add(&g_ko_tier1_rejections, 1);
            errno = EINVAL;
            return -1;
        }
    } else {
        lifted_ko_trace_fn_enter(cpu, KO_PROFILE_HUSKY_R54P1, "kbase_check_alloc_sizes", 0x1100ULL);
        bool ok = (va_pages > 0ULL) && (commit_pages <= va_pages);
        lifted_ko_trace_fn_exit(cpu, KO_PROFILE_HUSKY_R54P1, "kbase_check_alloc_sizes", 0x1100ULL, ok ? 0 : -EINVAL);
        if (!ok) {
            atomic_fetch_add(&g_ko_tier1_rejections, 1);
            errno = EINVAL;
            return -1;
        }
    }
    return 0;
}

static void stub_tier1_parse_gpu_id(StubContext *ctx, uint32_t raw_gpu_id) {
    if (!ctx || !ctx->ko_cpu) return;
    LiftedKbaseCPU *cpu = ctx->ko_cpu;
    atomic_fetch_add(&g_ko_tier1_validations, 1);
    if (lifted_ko_kbase_gpuprops_parse_gpu_id) {
        cpu->cpu.x[0] = (uint64_t)(uintptr_t)&cpu->ko.dummy_global_page[0];
        cpu->cpu.x[1] = raw_gpu_id;
        lifted_ko_kbase_gpuprops_parse_gpu_id(cpu);
    } else {
        lifted_ko_trace_fn_enter(cpu, KO_PROFILE_HUSKY_R54P1, "kbase_gpuprops_parse_gpu_id", 0x1200ULL);
        uint32_t arch_major = (raw_gpu_id >> 28) & 0xFU;
        lifted_ko_trace_fn_exit(cpu, KO_PROFILE_HUSKY_R54P1, "kbase_gpuprops_parse_gpu_id", 0x1200ULL, (int64_t)arch_major);
    }
}
static atomic_uint_fast64_t g_last_csf_ring_nonzero_bytes = 0;
static atomic_uint_fast64_t g_csf_nonzero_words = 0;
static atomic_uint_fast64_t g_csf_move48_ops = 0;
static atomic_uint_fast64_t g_csf_call_ops = 0;
static atomic_uint_fast64_t g_csf_run_compute_ops = 0;
static atomic_uint_fast64_t g_csf_flush_cache_ops = 0;
static atomic_uint_fast64_t g_csf_run_idvs_ops = 0;
static atomic_uint_fast64_t g_csf_run_fragment_ops = 0;
static atomic_uint_fast64_t g_csf_run_fullscreen_ops = 0;
static atomic_uint_fast64_t g_csf_run_compute_indirect_ops = 0;
static atomic_uint_fast64_t g_csf_sync_ops = 0;
static atomic_uint_fast64_t g_csf_events_pushed = 0;
static atomic_uint_fast64_t g_csf_events_read = 0;
static MaliCsfGpuRunHookFn g_custom_gpu_run_hook = NULL;
static void *g_custom_gpu_run_user = NULL;
static atomic_uint_fast64_t g_dmabuf_allocs = 0;
static atomic_uint_fast64_t g_sync_waits = 0;

static bool stub_trace_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("MALI_KBASE_STUB_TRACE");
        cached = (env && env[0] == '1') ? 1 : 0;
    }
    return cached != 0;
}

static StubContext *lookup_ctx(int fd) {
    int idx = fd - STUB_FD_BASE;
    if (idx < 0 || idx >= STUB_MAX_FDS || !g_ctxs[idx].in_use) {
        return NULL;
    }
    return &g_ctxs[idx];
}


static void *stub_translate_va(uint64_t gpu_va, size_t len, void *user_data) {
    StubContext *ctx = (StubContext *)user_data;
    if (!ctx || gpu_va == 0ULL || len == 0 || (gpu_va + len) < gpu_va) return NULL;
    for (uint32_t m = 0; m < ctx->mapping_count; ++m) {
        uint64_t base = ctx->mappings[m].gpu_va;
        size_t msz = ctx->mappings[m].size;
        if (ctx->mappings[m].host_ptr && gpu_va >= base && (gpu_va - base) + len <= msz) {
            return (uint8_t *)ctx->mappings[m].host_ptr + (gpu_va - base);
        }
    }
    return NULL;
}

static void stub_push_csf_event(StubContext *ctx);

static StubCsfQueue *stub_find_queue(StubContext *ctx, uint64_t va) {
    if (!ctx || !va) return NULL;
    for (uint32_t i = 0; i < ctx->queue_count; ++i) {
        if (ctx->queues[i].gpu_va == va) {
            return &ctx->queues[i];
        }
    }
    return NULL;
}

static StubCsfQueue *stub_register_queue(StubContext *ctx, uint64_t va, uint32_t sz) {
    if (!ctx || !va) return NULL;
    uint32_t rsz = sz ? sz : 4096U;
    StubCsfQueue *existing = stub_find_queue(ctx, va);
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
    if (ctx->queue_count < STUB_MAX_QUEUES) {
        StubCsfQueue *q = &ctx->queues[ctx->queue_count++];
        memset(q, 0, sizeof(*q));
        q->gpu_va = va;
        q->ring_size = rsz;
        csffw_emu_state_init(&q->csffw);
        q->csffw_inited = true;
        return q;
    }
    return NULL;
}

static void stub_update_queue_user_io_extract(StubCsfQueue *q) {
    if (!q || !q->user_io_ptr) return;
    uint64_t *extract_reg = (uint64_t *)((uint8_t *)q->user_io_ptr + CS_USER_IO_CS_EXTRACT_OFFSET);
    __atomic_store_n(extract_reg, (uint64_t)q->extract_off, __ATOMIC_RELEASE);
}

static void stub_accumulate_csf_stats(const MaliCsfExecStats *s) {
    if (!s) return;
    atomic_fetch_add(&g_csf_nonzero_words, s->nonzero_words);
    atomic_fetch_add(&g_csf_move48_ops, s->move48_ops);
    atomic_fetch_add(&g_csf_call_ops, s->call_ops);
    atomic_fetch_add(&g_csf_run_compute_ops, s->run_compute_ops);
    atomic_fetch_add(&g_csf_run_idvs_ops, s->run_tiler_idvs_ops);
    atomic_fetch_add(&g_csf_run_fragment_ops, s->run_fragment_ops);
    atomic_fetch_add(&g_csf_run_fullscreen_ops, s->run_fullscreen_ops);
    atomic_fetch_add(&g_csf_run_compute_indirect_ops, s->run_compute_indirect_ops);
    atomic_fetch_add(&g_csf_flush_cache_ops, s->flush_cache_ops);
    atomic_fetch_add(&g_csf_sync_ops, s->sync_ops);
}

static void stub_add_csf_stats(MaliCsfExecStats *dst, const MaliCsfExecStats *src) {
    if (!dst || !src) return;
    dst->nonzero_words += src->nonzero_words;
    dst->move48_ops += src->move48_ops;
    dst->call_ops += src->call_ops;
    dst->run_compute_ops += src->run_compute_ops;
    dst->run_tiler_idvs_ops += src->run_tiler_idvs_ops;
    dst->run_fragment_ops += src->run_fragment_ops;
    dst->run_fullscreen_ops += src->run_fullscreen_ops;
    dst->run_compute_indirect_ops += src->run_compute_indirect_ops;
    dst->flush_cache_ops += src->flush_cache_ops;
    dst->sync_ops += src->sync_ops;
    dst->fault_ops += src->fault_ops;
}

static bool stub_run_queue_once(StubContext *ctx, StubCsfQueue *q, MaliCsfExecStats *out_stats) {
    if (out_stats) memset(out_stats, 0, sizeof(*out_stats));
    if (!ctx || !q) return false;
    if (!q->blocked_sync_wait && q->pending_end_off <= q->extract_off) return false;
    if (!q->csffw_inited) {
        csffw_emu_state_init(&q->csffw);
        q->csffw_inited = true;
    }
    csffw_emu_set_va_translator(&q->csffw, stub_translate_va, ctx);
    csffw_emu_set_gpu_run_hook(&q->csffw, g_custom_gpu_run_hook, g_custom_gpu_run_user);
    q->csffw.trace_enabled = stub_trace_enabled();

    uint64_t rsz = q->ring_size ? (uint64_t)q->ring_size : 4096ULL;
    bool made_progress = false;

    for (uint32_t slice_iter = 0; slice_iter < 4U; ++slice_iter) {
        if (!q->blocked_sync_wait && q->pending_end_off <= q->extract_off) break;
        memset(&q->csffw.stats, 0, sizeof(q->csffw.stats));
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
            size_t slice_len = (size_t)(slice_end - slice_start);
            csffw_emu_execute_ring(&q->csffw, slice_va, slice_len, 8192U);
            slice_progress = (q->csffw.stats.nonzero_words > 0) ||
                             (q->csffw.csi_state != CSFFW_CSI_BLOCKED_SYNC_WAIT);
        }

        if (slice_progress) made_progress = true;
        stub_add_csf_stats(out_stats, &q->csffw.stats);
        stub_accumulate_csf_stats(&q->csffw.stats);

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
            stub_update_queue_user_io_extract(q);
            break;
        }

        q->blocked_sync_wait = false;
        q->extract_off = q->active_slice_end_off;
        stub_update_queue_user_io_extract(q);
        if (!slice_progress) break;
    }

    return made_progress;
}

static bool stub_drain_runnable_queues(StubContext *ctx) {
    if (!ctx) return false;
    bool any_progress_overall = false;
    for (uint32_t pass = 0; pass < 32U; ++pass) {
        bool pass_progress = false;
        for (uint32_t i = 0; i < ctx->queue_count; ++i) {
            StubCsfQueue *q = &ctx->queues[i];
            if (!q->blocked_sync_wait && q->pending_end_off <= q->extract_off) {
                continue;
            }
            if (stub_run_queue_once(ctx, q, NULL)) {
                pass_progress = true;
                any_progress_overall = true;
            }
        }
        if (!pass_progress) break;
    }
    if (any_progress_overall) {
        stub_push_csf_event(ctx);
    }
    return any_progress_overall;
}

static bool stub_ctx_has_blocked_queue(const StubContext *ctx) {
    if (!ctx) return false;
    for (uint32_t i = 0; i < ctx->queue_count; ++i) {
        if (ctx->queues[i].blocked_sync_wait) return true;
    }
    return false;
}

static void stub_push_csf_event(StubContext *ctx) {
    if (!ctx || ctx->event_pipe[1] < 0) return;
    struct base_csf_notification notif;
    memset(&notif, 0, sizeof(notif));
    notif.type = BASE_CSF_NOTIFICATION_EVENT;
    ssize_t w = write(ctx->event_pipe[1], &notif, sizeof(notif));
    if (w == (ssize_t)sizeof(notif)) {
        atomic_fetch_add(&g_csf_events_pushed, 1);
    }
}

static size_t append_gpuprop_u32(uint8_t *buf, size_t cap, size_t off, uint32_t prop_id, uint32_t val) {
    uint32_t hdr = (prop_id << 2) | 2U; /* KBASE_GPUPROP_VALUE_SIZE_U32 = 2 */
    if (buf && off + 8 <= cap) {
        memcpy(buf + off, &hdr, 4);
        memcpy(buf + off + 4, &val, 4);
    }
    return off + 8;
}

static size_t append_gpuprop_u64(uint8_t *buf, size_t cap, size_t off, uint32_t prop_id, uint64_t val) {
    uint32_t hdr = (prop_id << 2) | 3U; /* KBASE_GPUPROP_VALUE_SIZE_U64 = 3 */
    if (buf && off + 12 <= cap) {
        memcpy(buf + off, &hdr, 4);
        memcpy(buf + off + 4, &val, 8);
    }
    return off + 12;
}

static size_t append_gpuprop_u8(uint8_t *buf, size_t cap, size_t off, uint32_t prop_id, uint8_t val) {
    uint32_t hdr = (prop_id << 2) | KBASE_GPUPROP_VALUE_SIZE_U8;
    if (buf && off + 5 <= cap) {
        memcpy(buf + off, &hdr, 4);
        buf[off + 4] = val;
    }
    return off + 5;
}

static size_t append_gpuprop_u16(uint8_t *buf, size_t cap, size_t off, uint32_t prop_id, uint16_t val) {
    uint32_t hdr = (prop_id << 2) | KBASE_GPUPROP_VALUE_SIZE_U16;
    if (buf && off + 6 <= cap) {
        memcpy(buf + off, &hdr, 4);
        memcpy(buf + off + 4, &val, 2);
    }
    return off + 6;
}

/* Serialize authentic Mali-G615 (Valhall CSF, PRODUCT_ID=0xB883) GPU properties. */
static size_t serialize_stub_gpuprops(uint8_t *buf, size_t cap) {
    size_t off = 0;
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_PRODUCT_ID, 0xB883U);
    off = append_gpuprop_u16(buf, cap, off, KBASE_GPUPROP_VERSION_STATUS, 0U);
    off = append_gpuprop_u16(buf, cap, off, KBASE_GPUPROP_MINOR_REVISION, 1U);
    off = append_gpuprop_u16(buf, cap, off, KBASE_GPUPROP_MAJOR_REVISION, 0U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_GPU_FREQ_KHZ_MAX, 850000U);
    off = append_gpuprop_u8(buf, cap, off, KBASE_GPUPROP_LOG2_PROGRAM_COUNTER_SIZE, 24U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_TEXTURE_FEATURES_0, 0xFFFFFFFFU);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_TEXTURE_FEATURES_1, 0xFFFFFFFFU);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_TEXTURE_FEATURES_2, 0xFFFFFFFFU);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_TEXTURE_FEATURES_3, 0x000000FFU);
    off = append_gpuprop_u64(buf, cap, off, KBASE_GPUPROP_GPU_AVAILABLE_MEMORY_SIZE, 4ULL << 30);
    off = append_gpuprop_u8(buf, cap, off, KBASE_GPUPROP_L2_LOG2_LINE_SIZE, 6U);
    off = append_gpuprop_u8(buf, cap, off, KBASE_GPUPROP_L2_LOG2_CACHE_SIZE, 19U);
    off = append_gpuprop_u8(buf, cap, off, KBASE_GPUPROP_L2_NUM_L2_SLICES, 2U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_TILER_BIN_SIZE_BYTES, 128U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_TILER_MAX_ACTIVE_LEVELS, 8U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_MAX_THREADS, 256U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_MAX_WORKGROUP_SIZE, 256U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_MAX_BARRIER_SIZE, 256U);
    off = append_gpuprop_u16(buf, cap, off, KBASE_GPUPROP_MAX_REGISTERS, 65535U);
    off = append_gpuprop_u8(buf, cap, off, KBASE_GPUPROP_MAX_TASK_QUEUE, 16U);
    off = append_gpuprop_u8(buf, cap, off, KBASE_GPUPROP_MAX_THREAD_GROUP_SPLIT, 8U);
    off = append_gpuprop_u8(buf, cap, off, KBASE_GPUPROP_IMPL_TECH, 0U);
    off = append_gpuprop_u64(buf, cap, off, KBASE_GPUPROP_RAW_SHADER_PRESENT, 0xFULL);
    off = append_gpuprop_u64(buf, cap, off, KBASE_GPUPROP_RAW_TILER_PRESENT, 0x1ULL);
    off = append_gpuprop_u64(buf, cap, off, KBASE_GPUPROP_RAW_L2_PRESENT, 0x3ULL);
    off = append_gpuprop_u64(buf, cap, off, KBASE_GPUPROP_RAW_STACK_PRESENT, 0x1ULL);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_L2_FEATURES, 0x07130206U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_CORE_FEATURES, 0x00000000U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_MEM_FEATURES, 0x00000001U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_MMU_FEATURES, 0x00002830U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_AS_PRESENT, 0xFFU);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_TILER_FEATURES, 0x00000809U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_TEXTURE_FEATURES_0, 0xFFFFFFFFU);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_TEXTURE_FEATURES_1, 0xFFFFFFFFU);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_TEXTURE_FEATURES_2, 0xFFFFFFFFU);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_TEXTURE_FEATURES_3, 0x000000FFU);
    off = append_gpuprop_u64(buf, cap, off, KBASE_GPUPROP_RAW_GPU_ID, 0xB8830001ULL);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_THREAD_MAX_THREADS, 256U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_THREAD_MAX_WORKGROUP_SIZE, 256U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_THREAD_MAX_BARRIER_SIZE, 256U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_THREAD_FEATURES, 0x0A040400U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_COHERENCY_MODE, 0x1FU);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_COHERENCY_NUM_GROUPS, 1U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_COHERENCY_NUM_CORE_GROUPS, 1U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_COHERENCY_COHERENCY, 0x1FU);
    off = append_gpuprop_u64(buf, cap, off, KBASE_GPUPROP_COHERENCY_GROUP_0, 0xFULL);
    off = append_gpuprop_u8(buf, cap, off, KBASE_GPUPROP_NUM_EXEC_ENGINES, 2U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_RAW_THREAD_TLS_ALLOC, 0x200U);
    off = append_gpuprop_u32(buf, cap, off, KBASE_GPUPROP_TLS_ALLOC, 0x200U);
    off = append_gpuprop_u64(buf, cap, off, KBASE_GPUPROP_RAW_GPU_FEATURES, 0ULL);
    return off;
}

int mali_kbase_backend_open(const char *path, int flags, unsigned int mode) {
    (void)flags;
    (void)mode;
    atomic_fetch_add(&g_open_calls, 1);
    if (!path || strstr(path, "mali") == NULL) {
        errno = ENOENT;
        return -1;
    }
    pthread_mutex_lock(&g_stub_mu);
    for (int i = 0; i < STUB_MAX_FDS; ++i) {
        if (!g_ctxs[i].in_use) {
            memset(&g_ctxs[i], 0, sizeof(g_ctxs[i]));
            g_ctxs[i].in_use = true;
            g_ctxs[i].next_gpu_va = 0x10000000ULL;
            g_ctxs[i].next_csg_handle = 1U;
            g_ctxs[i].event_pipe[0] = -1;
            g_ctxs[i].event_pipe[1] = -1;
            if (pipe2(g_ctxs[i].event_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
                g_ctxs[i].event_pipe[0] = -1;
                g_ctxs[i].event_pipe[1] = -1;
            }
            g_ctxs[i].ko_cpu = (LiftedKbaseCPU *)calloc(1, sizeof(LiftedKbaseCPU));
            if (g_ctxs[i].ko_cpu) {
                lifted_kbase_cpu_init(g_ctxs[i].ko_cpu, &g_ctxs[i], stub_kbase_shim_hook);
            }

            if (stub_trace_enabled()) {
                fprintf(stderr, "[kbase_emu_stub] open(\"%s\") -> fd=%d\n", path, STUB_FD_BASE + i);
            }
            pthread_mutex_unlock(&g_stub_mu);
            return STUB_FD_BASE + i;
        }
    }
    pthread_mutex_unlock(&g_stub_mu);
    errno = EMFILE;
    return -1;
}

int mali_kbase_backend_close(int fd) {
    atomic_fetch_add(&g_close_calls, 1);
    pthread_mutex_lock(&g_stub_mu);
    StubContext *ctx = lookup_ctx(fd);
    if (!ctx) {
        pthread_mutex_unlock(&g_stub_mu);
        return close(fd);
    }
    for (uint32_t m = 0; m < ctx->mapping_count; ++m) {
        if (ctx->mappings[m].host_ptr && ctx->mappings[m].size > 0) {
            munmap(ctx->mappings[m].host_ptr, ctx->mappings[m].size);
            ctx->mappings[m].host_ptr = NULL;
        }
    }
    ctx->mapping_count = 0;
    if (ctx->event_pipe[0] >= 0) { close(ctx->event_pipe[0]); ctx->event_pipe[0] = -1; }
    if (ctx->event_pipe[1] >= 0) { close(ctx->event_pipe[1]); ctx->event_pipe[1] = -1; }
    if (ctx->ko_cpu) { free(ctx->ko_cpu); ctx->ko_cpu = NULL; }
    ctx->in_use = false;
    pthread_mutex_unlock(&g_stub_mu);
    if (stub_trace_enabled()) {
        fprintf(stderr, "[kbase_emu_stub] close(fd=%d) -> 0\n", fd);
    }
    return 0;
}

static int mali_kbase_backend_ioctl_locked(int fd, unsigned long req, void *arg);

int mali_kbase_backend_ioctl(int fd, unsigned long req, void *arg) {
    pthread_mutex_lock(&g_stub_mu);
    int rc = mali_kbase_backend_ioctl_locked(fd, req, arg);
    StubContext *ctx = lookup_ctx(fd);
    if (ctx && ctx->ko_cpu && lifted_ko_heap_reset_if_quiescent(ctx->ko_cpu)) {
        atomic_fetch_add(&g_ko_heap_resets, 1);
    }
    pthread_mutex_unlock(&g_stub_mu);
    return rc;
}

static int mali_kbase_backend_ioctl_locked(int fd, unsigned long req, void *arg) {
    atomic_fetch_add(&g_ioctl_calls, 1);
    StubContext *ctx = lookup_ctx(fd);
    if (!ctx) {
        errno = EBADF;
        return -1;
    }
    if (req == KBASE_IOCTL_CS_EVENT_SIGNAL) {
        stub_drain_runnable_queues(ctx);
        stub_push_csf_event(ctx);
        return 0;
    }
    if (!arg) {
        errno = EFAULT;
        return -1;
    }

    if (req == KBASE_IOCTL_VERSION_CHECK) {
        struct kbase_ioctl_version_check *vc = (struct kbase_ioctl_version_check *)arg;
        vc->major = 1;
        vc->minor = 21;
        ctx->handshake_done = true;
        return 0;
    }
    if (req == KBASE_IOCTL_SET_FLAGS) {
        return 0;
    }
    if (req == KBASE_IOCTL_GET_GPUPROPS || req == 0xc0108003UL) {
        if (stub_use_lifted_ko()) {
            stub_tier1_parse_gpu_id(ctx, 0xB8A20001U);
        }
        struct kbase_ioctl_get_gpuprops *gp = (struct kbase_ioctl_get_gpuprops *)arg;
        size_t needed = serialize_stub_gpuprops(NULL, 0);
        if (gp->size == 0 || gp->buffer == 0) {
            return (int)needed;
        }
        uint8_t *dst = (uint8_t *)(uintptr_t)gp->buffer;
        size_t written = serialize_stub_gpuprops(dst, gp->size);
        return (int)(written <= gp->size ? written : gp->size);
    }
    if (req == KBASE_IOCTL_MEM_ALLOC) {
        union kbase_ioctl_mem_alloc *ma = (union kbase_ioctl_mem_alloc *)arg;
        uint64_t pages = ma->in.va_pages ? ma->in.va_pages : 1ULL;
        uint64_t va = ctx->next_gpu_va;
        ctx->next_gpu_va += pages * 4096ULL;
        ma->out.gpu_va = va;
        ma->out.flags = ma->in.flags;
        return 0;
    }
    if (req == KBASE_IOCTL_MEM_ALLOC_EX) {
        union kbase_ioctl_mem_alloc_ex *ma = (union kbase_ioctl_mem_alloc_ex *)arg;
        if (stub_use_lifted_ko()) {
            if (stub_tier1_validate_mem_alloc_ex(ctx, ma) != 0) {
                return -1;
            }
        }
        uint64_t pages = ma->in.va_pages ? ma->in.va_pages : 1ULL;
        if (pages > 16384ULL) pages = 16384ULL;
        size_t sz = (size_t)(pages * 4096ULL);
        void *mem = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        uint64_t va = (mem != MAP_FAILED) ? (uint64_t)(uintptr_t)mem : ctx->next_gpu_va;
        if (mem != MAP_FAILED && ctx->mapping_count < STUB_MAX_MAPPINGS) {
            ctx->mappings[ctx->mapping_count].gpu_va = va;
            ctx->mappings[ctx->mapping_count].host_ptr = mem;
            ctx->mappings[ctx->mapping_count].size = sz;
            ctx->mapping_count++;
        }
        ma->out.flags = ma->in.flags;
        ma->out.gpu_va = va;
        if (stub_trace_enabled()) {
            fprintf(stderr, "[kbase_emu_stub] MEM_ALLOC_EX(pages=%llu, flags=0x%llx) -> va=0x%llx\n",
                    (unsigned long long)pages, (unsigned long long)ma->in.flags, (unsigned long long)va);
        }
        return 0;
    }
    if (req == KBASE_IOCTL_GET_CPU_GPU_TIMEINFO) {
        union kbase_ioctl_get_cpu_gpu_timeinfo *ti = (union kbase_ioctl_get_cpu_gpu_timeinfo *)arg;
        memset(ti, 0, sizeof(*ti));
        ti->out.sec = 1ULL;
        ti->out.nsec = 1000ULL;
        ti->out.timestamp = 1000000ULL;
        ti->out.cycle_counter = 1000000ULL;
        return 0;
    }
    if (req == KBASE_IOCTL_KCPU_QUEUE_CREATE) {
        struct kbase_ioctl_kcpu_queue_new *kq = (struct kbase_ioctl_kcpu_queue_new *)arg;
        kq->id = (uint8_t)(ctx->next_csg_handle++);
        return 0;
    }
    if (req == KBASE_IOCTL_CS_QUEUE_REGISTER_EX) {
        struct kbase_ioctl_cs_queue_register_ex *qr = (struct kbase_ioctl_cs_queue_register_ex *)arg;
        atomic_fetch_add(&g_csf_queues, 1);
        ctx->registered_queues++;
        ctx->csf_ring_gpu_va = qr->buffer_gpu_addr;
        ctx->csf_ring_size = qr->buffer_size ? qr->buffer_size : 4096U;
        stub_register_queue(ctx, qr->buffer_gpu_addr, ctx->csf_ring_size);
        return 0;
    }
    if (req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18 || req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_112) {
        union kbase_ioctl_cs_queue_group_create_1_18 *cg = (union kbase_ioctl_cs_queue_group_create_1_18 *)arg;
        atomic_fetch_add(&g_csf_groups, 1);
        cg->out.group_handle = (uint8_t)(ctx->next_csg_handle++);
        cg->out.group_uid = 0x1000U + cg->out.group_handle;
        return 0;
    }
    if (req == KBASE_IOCTL_MEM_FREE) {
        return 0;
    }
    if (req == KBASE_IOCTL_CS_GET_GLB_IFACE) {
        union kbase_ioctl_cs_get_glb_iface *glb = (union kbase_ioctl_cs_get_glb_iface *)arg;
        uint32_t max_groups = glb->in.max_group_num;
        uint32_t max_streams = glb->in.max_total_stream_num;
        uint64_t groups_ptr = glb->in.groups_ptr;
        uint64_t streams_ptr = glb->in.streams_ptr;
        if (groups_ptr != 0 && max_groups >= 1U) {
            struct basep_cs_group_control *grp = (struct basep_cs_group_control *)(uintptr_t)groups_ptr;
            grp[0].features = 0x00000101U;
            grp[0].stream_num = 4U;
            grp[0].suspend_size = 4096U;
            grp[0].padding = 0U;
        }
        if (streams_ptr != 0 && max_streams > 0U) {
            struct basep_cs_stream_control *st = (struct basep_cs_stream_control *)(uintptr_t)streams_ptr;
            uint32_t n = max_streams < 4U ? max_streams : 4U;
            for (uint32_t i = 0; i < n; ++i) {
                /* 96 work registers (0x60), 8 scoreboards (0x08), 1 timer (0x01). */
                st[i].features = 0x00010860U;
                st[i].padding = 0U;
            }
        }
        glb->out.glb_version = 0x00010004U;
        glb->out.features = 0x1U;
        glb->out.group_num = 1U;
        glb->out.prfcnt_size = 4096U;
        glb->out.total_stream_num = 4U;
        glb->out.instr_features = 0x00000043U;
        return 0;
    }
    if (req == KBASE_IOCTL_CS_QUEUE_REGISTER) {
        struct kbase_ioctl_cs_queue_register *qr = (struct kbase_ioctl_cs_queue_register *)arg;
        atomic_fetch_add(&g_csf_queues, 1);
        ctx->registered_queues++;
        ctx->csf_ring_gpu_va = qr->buffer_gpu_addr;
        ctx->csf_ring_size = qr->buffer_size ? qr->buffer_size : 4096U;
        stub_register_queue(ctx, qr->buffer_gpu_addr, ctx->csf_ring_size);
        return 0;
    }
    if (req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE) {
        union kbase_ioctl_cs_queue_group_create_1_6 *cg = (union kbase_ioctl_cs_queue_group_create_1_6 *)arg;
        atomic_fetch_add(&g_csf_groups, 1);
        cg->out.group_handle = (uint8_t)(ctx->next_csg_handle++);
        cg->out.group_uid = 0x1000U + cg->out.group_handle;
        return 0;
    }
    if (req == KBASE_IOCTL_CS_QUEUE_BIND) {
        union kbase_ioctl_cs_queue_bind *b = (union kbase_ioctl_cs_queue_bind *)arg;
        uint32_t idx = ctx->next_bind_handle++;
        uint64_t handle = 0x40000000ULL + ((uint64_t)idx << 16);
        void *user_io = mmap(NULL, 3U * 4096U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (user_io != MAP_FAILED && ctx->mapping_count < STUB_MAX_MAPPINGS) {
            ctx->mappings[ctx->mapping_count].gpu_va = handle;
            ctx->mappings[ctx->mapping_count].host_ptr = user_io;
            ctx->mappings[ctx->mapping_count].size = 3U * 4096U;
            ctx->mapping_count++;
            StubCsfQueue *q = stub_find_queue(ctx, b->in.buffer_gpu_addr);
            if (!q && b->in.buffer_gpu_addr) {
                q = stub_register_queue(ctx, b->in.buffer_gpu_addr, ctx->csf_ring_size);
            }
            if (q) {
                q->user_io_handle = handle;
                q->user_io_ptr = user_io;
                stub_update_queue_user_io_extract(q);
            }
        }
        b->out.mmap_handle = handle;
        if (stub_trace_enabled()) {
            fprintf(stderr, "[kbase_emu_stub] CS_QUEUE_BIND(va=0x%llx, grp=%u, csi=%u) -> mmap_handle=0x%llx\n",
                    (unsigned long long)b->in.buffer_gpu_addr, (unsigned)b->in.group_handle,
                    (unsigned)b->in.csi_index, (unsigned long long)handle);
        }
        return 0;
    }
    if (req == KBASE_IOCTL_CS_TILER_HEAP_INIT || req == KBASE_IOCTL_CS_TILER_HEAP_INIT_1_13) {
        union kbase_ioctl_cs_tiler_heap_init *th = (union kbase_ioctl_cs_tiler_heap_init *)arg;
        size_t chunk_sz = th->in.chunk_size ? (size_t)th->in.chunk_size : (2U * 1024U * 1024U);
        if (chunk_sz > 16U * 1024U * 1024U) chunk_sz = 16U * 1024U * 1024U;
        void *heap_mem = mmap(NULL, 65536U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        void *chunk_mem = mmap(NULL, chunk_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (heap_mem == MAP_FAILED || chunk_mem == MAP_FAILED) {
            errno = ENOMEM;
            return -1;
        }
        if (ctx->mapping_count < STUB_MAX_MAPPINGS) {
            ctx->mappings[ctx->mapping_count].gpu_va = (uint64_t)(uintptr_t)heap_mem;
            ctx->mappings[ctx->mapping_count].host_ptr = heap_mem;
            ctx->mappings[ctx->mapping_count].size = 65536U;
            ctx->mapping_count++;
        }
        if (ctx->mapping_count < STUB_MAX_MAPPINGS) {
            ctx->mappings[ctx->mapping_count].gpu_va = (uint64_t)(uintptr_t)chunk_mem;
            ctx->mappings[ctx->mapping_count].host_ptr = chunk_mem;
            ctx->mappings[ctx->mapping_count].size = chunk_sz;
            ctx->mapping_count++;
        }
        th->out.gpu_heap_va = (uint64_t)(uintptr_t)heap_mem;
        th->out.first_chunk_va = (uint64_t)(uintptr_t)chunk_mem;
        if (stub_trace_enabled()) {
            fprintf(stderr, "[kbase_emu_stub] CS_TILER_HEAP_INIT(chunk_sz=%zu) -> heap=0x%llx first_chunk=0x%llx\n",
                    chunk_sz, (unsigned long long)th->out.gpu_heap_va,
                    (unsigned long long)th->out.first_chunk_va);
        }
        return 0;
    }
    if (req == KBASE_IOCTL_CONTEXT_PRIORITY_CHECK) {
        return 0;
    }
    if (req == KBASE_IOCTL_CS_EVENT_SIGNAL) {
        stub_drain_runnable_queues(ctx);
        stub_push_csf_event(ctx);
        return 0;
    }
    if (req == KBASE_IOCTL_KCPU_QUEUE_DELETE) {
        return 0;
    }
    if (req == KBASE_IOCTL_KCPU_QUEUE_ENQUEUE) {
        struct kbase_ioctl_kcpu_queue_enqueue *enq = (struct kbase_ioctl_kcpu_queue_enqueue *)arg;
        if (enq && enq->addr && enq->nr_commands > 0 && enq->nr_commands <= 256U) {
            const struct base_kcpu_command *cmds =
                (const struct base_kcpu_command *)(uintptr_t)enq->addr;
            for (uint32_t ci = 0; ci < enq->nr_commands; ++ci) {
                const struct base_kcpu_command *cmd = &cmds[ci];
                if (cmd->type == BASE_KCPU_COMMAND_TYPE_CQS_SET &&
                    cmd->info.cqs_wait_operation.objs &&
                    cmd->info.cqs_wait_operation.nr_objs <= 64U) {
                    const uint64_t *addrs =
                        (const uint64_t *)(uintptr_t)cmd->info.cqs_wait_operation.objs;
                    for (uint32_t oi = 0; oi < cmd->info.cqs_wait_operation.nr_objs; ++oi) {
                        void *hp = stub_translate_va(addrs[oi], 4U, ctx);
                        if (hp) {
                            __atomic_fetch_add((uint32_t *)hp, 1U, __ATOMIC_RELEASE);
                        }
                    }
                } else if (cmd->type == BASE_KCPU_COMMAND_TYPE_CQS_SET_OPERATION &&
                           cmd->info.cqs_wait_operation.objs &&
                           cmd->info.cqs_wait_operation.nr_objs <= 64U) {
                    const struct base_cqs_wait_operation_info *ops =
                        (const struct base_cqs_wait_operation_info *)(uintptr_t)cmd->info.cqs_wait_operation.objs;
                    for (uint32_t oi = 0; oi < cmd->info.cqs_wait_operation.nr_objs; ++oi) {
                        bool is_64 = (ops[oi].data_type == BASEP_CQS_DATA_TYPE_U64);
                        void *hp = stub_translate_va(ops[oi].addr, is_64 ? 8U : 4U, ctx);
                        if (!hp) continue;
                        if (is_64) {
                            if (ops[oi].operation == 0U) {
                                __atomic_fetch_add((uint64_t *)hp, ops[oi].val, __ATOMIC_RELEASE);
                            } else {
                                __atomic_store_n((uint64_t *)hp, ops[oi].val, __ATOMIC_RELEASE);
                            }
                        } else {
                            if (ops[oi].operation == 0U) {
                                __atomic_fetch_add((uint32_t *)hp, (uint32_t)ops[oi].val, __ATOMIC_RELEASE);
                            } else {
                                __atomic_store_n((uint32_t *)hp, (uint32_t)ops[oi].val, __ATOMIC_RELEASE);
                            }
                        }
                    }
                }
            }
        }
        stub_drain_runnable_queues(ctx);
        stub_push_csf_event(ctx);
        return 0;
    }
    if (req == KBASE_IOCTL_CS_QUEUE_KICK) {
        struct kbase_ioctl_cs_queue_kick *kick = (struct kbase_ioctl_cs_queue_kick *)arg;
        atomic_fetch_add(&g_csf_kicks, 1);
        uint64_t target_va = kick->buffer_gpu_addr ? kick->buffer_gpu_addr : ctx->csf_ring_gpu_va;
        StubCsfQueue *q = stub_find_queue(ctx, target_va);
        if (!q && target_va) {
            q = stub_register_queue(ctx, target_va, ctx->csf_ring_size);
        }
        uint64_t nonzero = 0;
        size_t check_len = 0;
        uint32_t q_ring_sz = q ? q->ring_size : ctx->csf_ring_size;
        uint64_t prev_end_off = q ? (q->pending_end_off > q->extract_off ? q->pending_end_off : q->extract_off) : 0ULL;
        uint64_t new_end_off = prev_end_off;
        uint64_t user_io_ins = 0ULL;
        if (q && q->user_io_ptr) {
            user_io_ins = __atomic_load_n(
                (const uint64_t *)((const uint8_t *)q->user_io_ptr + CS_USER_IO_CS_INSERT_OFFSET),
                __ATOMIC_ACQUIRE);
            if (user_io_ins > 0ULL) {
                q->uses_user_io_insert = true;
            }
        }
        bool crossed_wrap = false;
        for (uint32_t m = 0; m < ctx->mapping_count; ++m) {
            if (ctx->mappings[m].gpu_va == target_va && ctx->mappings[m].host_ptr) {
                const uint8_t *p = (const uint8_t *)ctx->mappings[m].host_ptr;
                check_len = (q_ring_sz && q_ring_sz < ctx->mappings[m].size)
                                ? q_ring_sz
                                : ctx->mappings[m].size;
                if (q && q->uses_user_io_insert) {
                    if (user_io_ins > prev_end_off) {
                        uint64_t in_flight = user_io_ins - q->extract_off;
                        if (in_flight > (uint64_t)check_len) {
                            if (stub_trace_enabled()) {
                                fprintf(stderr,
                                        "[kbase_emu_stub] WARN: CS_INSERT overflow va=0x%llx ins=0x%llx extract=0x%llx ring=0x%zx\n",
                                        (unsigned long long)target_va, (unsigned long long)user_io_ins,
                                        (unsigned long long)q->extract_off, check_len);
                            }
                            new_end_off = q->extract_off + (uint64_t)check_len;
                        } else {
                            new_end_off = user_io_ins;
                        }
                        if (check_len > 0U) {
                            crossed_wrap = ((prev_end_off / (uint64_t)check_len) !=
                                            ((new_end_off - 1ULL) / (uint64_t)check_len));
                            uint64_t cur = prev_end_off;
                            while (cur < new_end_off) {
                                size_t off = (size_t)(cur % (uint64_t)check_len);
                                size_t chunk = (size_t)(new_end_off - cur);
                                if (off + chunk > check_len) chunk = check_len - off;
                                for (size_t b = 0; b < chunk; ++b) {
                                    if (p[off + b] != 0) nonzero++;
                                }
                                cur += chunk;
                            }
                        }
                    }
                } else {
                    size_t scan_start = (size_t)prev_end_off;
                    if (scan_start >= check_len && q && !q->blocked_sync_wait) {
                        q->extract_off = 0;
                        q->pending_end_off = 0;
                        scan_start = 0;
                        new_end_off = 0;
                    }
                    const uint64_t *w64 = (const uint64_t *)p;
                    size_t total_words = check_len / 8U;
                    size_t first_word = scan_start / 8U;
                    size_t last_nz_word = first_word;
                    for (size_t wi = first_word; wi < total_words; ++wi) {
                        if (w64[wi] != 0ULL) {
                            last_nz_word = wi + 1U;
                        }
                    }
                    if (last_nz_word > first_word) {
                        new_end_off = (uint64_t)(last_nz_word * 8U);
                        for (size_t b = scan_start; b < (size_t)new_end_off; ++b) {
                            if (p[b] != 0) nonzero++;
                        }
                    }
                }
                break;
            }
        }
        MaliCsfExecStats kicked_stats;
        memset(&kicked_stats, 0, sizeof(kicked_stats));
        if (q) {
            if (new_end_off > q->pending_end_off) {
                q->pending_end_off = new_end_off;
            }
            if (nonzero > 0 && q->pending_end_off > q->extract_off) {
                atomic_fetch_add(&g_csf_non_empty_kicks, 1);
                atomic_store(&g_last_csf_ring_nonzero_bytes, nonzero);
            }
            stub_run_queue_once(ctx, q, &kicked_stats);
            stub_drain_runnable_queues(ctx);
        }
        stub_push_csf_event(ctx);
        if (stub_trace_enabled()) {
            fprintf(stderr,
                    "[kbase_emu_stub] CS_QUEUE_KICK(fd=%d, va=0x%llx, nonzero=%llu, words=%llu, "
                    "move48=%llu, call=%llu, compute=%llu, idvs=%llu, frag=%llu, flush=%llu, sync=%llu, "
                    "blocked=%d, wrap=%d, ins=0x%llx, extract=0x%llx/0x%llx) total_kicks=%llu\n",
                    fd, (unsigned long long)target_va, (unsigned long long)nonzero,
                    (unsigned long long)kicked_stats.nonzero_words,
                    (unsigned long long)kicked_stats.move48_ops,
                    (unsigned long long)kicked_stats.call_ops,
                    (unsigned long long)kicked_stats.run_compute_ops,
                    (unsigned long long)kicked_stats.run_tiler_idvs_ops,
                    (unsigned long long)kicked_stats.run_fragment_ops,
                    (unsigned long long)kicked_stats.flush_cache_ops,
                    (unsigned long long)kicked_stats.sync_ops,
                    q ? (int)q->blocked_sync_wait : 0,
                    crossed_wrap ? 1 : 0,
                    (unsigned long long)user_io_ins,
                    q ? (unsigned long long)q->extract_off : 0ULL,
                    q ? (unsigned long long)q->pending_end_off : 0ULL,
                    (unsigned long long)atomic_load(&g_csf_kicks));
        }
        return 0;
    }

    if (stub_trace_enabled()) {
        fprintf(stderr, "[kbase_emu_stub] unhandled ioctl req=0x%lx on fd=%d -> 0 (stub)\n", req, fd);
    }
    return 0;
}

void *mali_kbase_backend_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off) {
    atomic_fetch_add(&g_mmap_calls, 1);
    pthread_mutex_lock(&g_stub_mu);
    StubContext *ctx = lookup_ctx(fd);
    if (!ctx) {
        pthread_mutex_unlock(&g_stub_mu);
        return mmap(addr, len, prot, flags, fd, (off_t)off);
    }
    for (uint32_t m = 0; m < ctx->mapping_count; ++m) {
        if (ctx->mappings[m].gpu_va == (uint64_t)off && ctx->mappings[m].host_ptr) {
            void *existing = ctx->mappings[m].host_ptr;
            pthread_mutex_unlock(&g_stub_mu);
            return existing;
        }
    }
    size_t sz = len ? len : 4096U;
    void *ptr = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr != MAP_FAILED && ctx->mapping_count < STUB_MAX_MAPPINGS) {
        ctx->mappings[ctx->mapping_count].gpu_va = (uint64_t)off;
        ctx->mappings[ctx->mapping_count].host_ptr = ptr;
        ctx->mappings[ctx->mapping_count].size = sz;
        ctx->mapping_count++;
    }
    pthread_mutex_unlock(&g_stub_mu);
    return ptr;
}

int mali_kbase_backend_munmap(void *addr, size_t len) {
    atomic_fetch_add(&g_munmap_calls, 1);
    size_t unmap_len = len ? len : 4096U;
    pthread_mutex_lock(&g_stub_mu);
    for (int i = 0; i < STUB_MAX_FDS; ++i) {
        if (!g_ctxs[i].in_use) continue;
        for (uint32_t m = 0; m < g_ctxs[i].mapping_count; ++m) {
            if (g_ctxs[i].mappings[m].host_ptr == addr) {
                if (g_ctxs[i].mappings[m].size > unmap_len) {
                    unmap_len = g_ctxs[i].mappings[m].size;
                }
                g_ctxs[i].mappings[m] = g_ctxs[i].mappings[g_ctxs[i].mapping_count - 1];
                g_ctxs[i].mapping_count--;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_stub_mu);
    return munmap(addr, unmap_len);
}

int mali_kbase_backend_poll(void *fds_ptr, unsigned long nfds, int timeout_ms) {
    if (!fds_ptr || nfds == 0 || nfds > 64UL) return 0;
    struct pollfd *guest_fds = (struct pollfd *)fds_ptr;
    struct pollfd local_fds[64];
    int remaining_ms = timeout_ms;
    for (;;) {
        bool any_blocked = false;
        pthread_mutex_lock(&g_stub_mu);
        for (unsigned long i = 0; i < nfds; ++i) {
            local_fds[i] = guest_fds[i];
            local_fds[i].revents = 0;
            StubContext *ctx = lookup_ctx(guest_fds[i].fd);
            if (ctx) {
                stub_drain_runnable_queues(ctx);
                if (stub_ctx_has_blocked_queue(ctx)) {
                    any_blocked = true;
                }
                local_fds[i].fd = (ctx->event_pipe[0] >= 0) ? ctx->event_pipe[0] : -1;
            }
        }
        pthread_mutex_unlock(&g_stub_mu);

        int slice_ms = remaining_ms;
        if (any_blocked && (remaining_ms < 0 || remaining_ms > 2)) {
            slice_ms = 2;
        }
        int r = poll(local_fds, (nfds_t)nfds, slice_ms);
        if (r != 0 || !any_blocked) {
            for (unsigned long i = 0; i < nfds; ++i) {
                guest_fds[i].revents = local_fds[i].revents;
            }
            return r;
        }
        if (remaining_ms >= 0) {
            remaining_ms -= slice_ms;
            if (remaining_ms <= 0) {
                for (unsigned long i = 0; i < nfds; ++i) {
                    guest_fds[i].revents = local_fds[i].revents;
                }
                return 0;
            }
        }
    }
}

int64_t mali_kbase_backend_read(int fd, void *buf, size_t count) {
    pthread_mutex_lock(&g_stub_mu);
    StubContext *ctx = lookup_ctx(fd);
    if (!ctx) {
        pthread_mutex_unlock(&g_stub_mu);
        return (int64_t)read(fd, buf, count);
    }
    int pipe_fd = ctx->event_pipe[0];
    pthread_mutex_unlock(&g_stub_mu);
    if (!buf || count == 0) return 0;
    if (pipe_fd < 0) {
        errno = EAGAIN;
        return -1;
    }
    ssize_t n = read(pipe_fd, buf, count);
    if (n > 0) {
        atomic_fetch_add(&g_csf_events_read, 1);
    }
    return (int64_t)n;
}

uint64_t mali_kbase_backend_dmabuf_create(void) {
    return 0xD8A80001ULL;
}

int mali_kbase_backend_dmabuf_alloc(uint64_t allocator, const char *heap, size_t len,
                                    unsigned int fd_flags, uint64_t heap_flags) {
    (void)allocator;
    (void)heap;
    (void)fd_flags;
    (void)heap_flags;
    atomic_fetch_add(&g_dmabuf_allocs, 1);
    int fd = memfd_create("mali_kbase_stub_dmabuf", MFD_CLOEXEC);
    if (fd >= 0 && len > 0) {
        if (ftruncate(fd, (off_t)len) != 0) {
            close(fd);
            return -1;
        }
    }
    return fd;
}

int mali_kbase_backend_sync_wait(int fd, int timeout_ms) {
    (void)fd;
    (void)timeout_ms;
    atomic_fetch_add(&g_sync_waits, 1);
    return 0;
}

int mali_kbase_backend_sync_merge(const char *name, int fd1, int fd2) {
    (void)name;
    (void)fd2;
    return dup(fd1);
}

void mali_kbase_backend_get_stats(MaliKbaseBackendStats *out_stats) {
    if (!out_stats) return;
    out_stats->open_calls = atomic_load(&g_open_calls);
    out_stats->close_calls = atomic_load(&g_close_calls);
    out_stats->ioctl_calls = atomic_load(&g_ioctl_calls);
    out_stats->mmap_calls = atomic_load(&g_mmap_calls);
    out_stats->munmap_calls = atomic_load(&g_munmap_calls);
    out_stats->csf_queues_registered = atomic_load(&g_csf_queues);
    out_stats->csf_queue_groups_created = atomic_load(&g_csf_groups);
    out_stats->csf_queue_kicks = atomic_load(&g_csf_kicks);
    out_stats->dmabuf_alloc_calls = atomic_load(&g_dmabuf_allocs);
    out_stats->sync_wait_calls = atomic_load(&g_sync_waits);
}

void mali_kbase_backend_reset_stats(void) {
    atomic_store(&g_open_calls, 0);
    atomic_store(&g_close_calls, 0);
    atomic_store(&g_ioctl_calls, 0);
    atomic_store(&g_mmap_calls, 0);
    atomic_store(&g_munmap_calls, 0);
    atomic_store(&g_csf_queues, 0);
    atomic_store(&g_csf_groups, 0);
    atomic_store(&g_csf_kicks, 0);
    atomic_store(&g_csf_non_empty_kicks, 0);
    atomic_store(&g_ko_tier1_validations, 0);
    atomic_store(&g_ko_tier1_rejections, 0);
    atomic_store(&g_ko_heap_resets, 0);
    atomic_store(&g_last_csf_ring_nonzero_bytes, 0);
    atomic_store(&g_csf_nonzero_words, 0);
    atomic_store(&g_csf_move48_ops, 0);
    atomic_store(&g_csf_call_ops, 0);
    atomic_store(&g_csf_run_compute_ops, 0);
    atomic_store(&g_csf_flush_cache_ops, 0);
    atomic_store(&g_csf_run_idvs_ops, 0);
    atomic_store(&g_csf_run_fragment_ops, 0);
    atomic_store(&g_csf_run_fullscreen_ops, 0);
    atomic_store(&g_csf_run_compute_indirect_ops, 0);
    atomic_store(&g_csf_sync_ops, 0);
    atomic_store(&g_csf_events_pushed, 0);
    atomic_store(&g_csf_events_read, 0);
    atomic_store(&g_dmabuf_allocs, 0);
    atomic_store(&g_sync_waits, 0);
}

static const MaliKbaseBackendOps g_stub_ops = {
    .abi_version = MALI_KBASE_BACKEND_ABI_VERSION,
    .backend_name = "libmali_kbase_emu_stub (test-only CSF)",
    .open_mali = mali_kbase_backend_open,
    .close_mali = mali_kbase_backend_close,
    .ioctl_mali = mali_kbase_backend_ioctl,
    .mmap_mali = mali_kbase_backend_mmap,
    .munmap_mali = mali_kbase_backend_munmap,
    .poll_mali = mali_kbase_backend_poll,
    .read_mali = mali_kbase_backend_read,
    .dmabuf_create_allocator = mali_kbase_backend_dmabuf_create,
    .dmabuf_alloc = mali_kbase_backend_dmabuf_alloc,
    .sync_wait = mali_kbase_backend_sync_wait,
    .sync_merge = mali_kbase_backend_sync_merge,
    .get_stats = mali_kbase_backend_get_stats,
    .reset_stats = mali_kbase_backend_reset_stats,
};

const MaliKbaseBackendOps *mali_kbase_backend_default_ops(void) {
    return &g_stub_ops;
}

void mali_kbase_stub_get_csf_ring_stats(uint64_t *out_non_empty_kicks,
                                        uint64_t *out_last_nonzero_bytes) {
    if (out_non_empty_kicks) {
        *out_non_empty_kicks = atomic_load(&g_csf_non_empty_kicks);
    }
    if (out_last_nonzero_bytes) {
        *out_last_nonzero_bytes = atomic_load(&g_last_csf_ring_nonzero_bytes);
    }
}

void mali_kbase_stub_get_csf_opcode_stats(uint64_t *out_nonzero_words,
                                          uint64_t *out_move48_ops,
                                          uint64_t *out_call_ops,
                                          uint64_t *out_run_compute_ops,
                                          uint64_t *out_flush_cache_ops,
                                          uint64_t *out_sync_ops) {
    if (out_nonzero_words) *out_nonzero_words = atomic_load(&g_csf_nonzero_words);
    if (out_move48_ops) *out_move48_ops = atomic_load(&g_csf_move48_ops);
    if (out_call_ops) *out_call_ops = atomic_load(&g_csf_call_ops);
    if (out_run_compute_ops) *out_run_compute_ops = atomic_load(&g_csf_run_compute_ops);
    if (out_flush_cache_ops) *out_flush_cache_ops = atomic_load(&g_csf_flush_cache_ops);
    if (out_sync_ops) *out_sync_ops = atomic_load(&g_csf_sync_ops);
}

void mali_kbase_stub_set_gpu_run_hook(MaliCsfGpuRunHookFn fn, void *user_data) {
    g_custom_gpu_run_hook = fn;
    g_custom_gpu_run_user = fn ? user_data : NULL;
}

void mali_kbase_stub_get_csf_graphics_stats(uint64_t *out_run_idvs_ops,
                                            uint64_t *out_run_fragment_ops,
                                            uint64_t *out_run_fullscreen_ops,
                                            uint64_t *out_run_compute_indirect_ops,
                                            uint64_t *out_events_pushed,
                                            uint64_t *out_events_read) {
    if (out_run_idvs_ops) *out_run_idvs_ops = atomic_load(&g_csf_run_idvs_ops);
    if (out_run_fragment_ops) *out_run_fragment_ops = atomic_load(&g_csf_run_fragment_ops);
    if (out_run_fullscreen_ops) *out_run_fullscreen_ops = atomic_load(&g_csf_run_fullscreen_ops);
    if (out_run_compute_indirect_ops) *out_run_compute_indirect_ops = atomic_load(&g_csf_run_compute_indirect_ops);
    if (out_events_pushed) *out_events_pushed = atomic_load(&g_csf_events_pushed);
    if (out_events_read) *out_events_read = atomic_load(&g_csf_events_read);
}

void mali_kbase_stub_get_ko_abi_stats(uint32_t *out_abi_version,
                                      uint64_t *out_validations,
                                      uint64_t *out_rejections,
                                      uint64_t *out_heap_resets,
                                      uint32_t *out_has_lifted_ko) {
    if (out_abi_version) *out_abi_version = lifted_kbase_cpu_abi_version();
    if (out_validations) *out_validations = atomic_load(&g_ko_tier1_validations);
    if (out_rejections) *out_rejections = atomic_load(&g_ko_tier1_rejections);
    if (out_heap_resets) *out_heap_resets = atomic_load(&g_ko_heap_resets);
    if (out_has_lifted_ko) {
        *out_has_lifted_ko = (lifted_ko_kbase_check_alloc_flags != NULL) ? 1U : 0U;
    }
}
