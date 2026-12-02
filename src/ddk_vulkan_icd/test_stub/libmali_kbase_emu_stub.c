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

typedef struct StubContext {
    bool in_use;
    bool handshake_done;
    uint64_t next_gpu_va;
    uint32_t next_csg_handle;
    uint32_t next_bind_handle;
    uint32_t registered_queues;
    uint64_t csf_ring_gpu_va;
    uint32_t csf_ring_size;
    uint64_t queue_vas[32];
    uint32_t queue_sizes[32];
    size_t queue_extract_off[32];
    uint32_t queue_count;
    StubMapping mappings[STUB_MAX_MAPPINGS];
    uint32_t mapping_count;
    int event_pipe[2];
    struct csffw_emu_state csffw;
    bool csffw_inited;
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

static void stub_register_queue(StubContext *ctx, uint64_t va, uint32_t sz) {
    if (!ctx || !va) return;
    uint32_t rsz = sz ? sz : 4096U;
    for (uint32_t i = 0; i < ctx->queue_count; ++i) {
        if (ctx->queue_vas[i] == va) {
            ctx->queue_sizes[i] = rsz;
            ctx->queue_extract_off[i] = 0;
            return;
        }
    }
    if (ctx->queue_count < 32U) {
        ctx->queue_vas[ctx->queue_count] = va;
        ctx->queue_sizes[ctx->queue_count] = rsz;
        ctx->queue_extract_off[ctx->queue_count] = 0;
        ctx->queue_count++;
    }
}

static size_t *stub_find_queue_extract(StubContext *ctx, uint64_t va, uint32_t *out_size) {
    if (!ctx || !va) return NULL;
    for (uint32_t i = 0; i < ctx->queue_count; ++i) {
        if (ctx->queue_vas[i] == va) {
            if (out_size) *out_size = ctx->queue_sizes[i];
            return &ctx->queue_extract_off[i];
        }
    }
    return NULL;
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
            csffw_emu_state_init(&g_ctxs[i].csffw);
            csffw_emu_set_va_translator(&g_ctxs[i].csffw, stub_translate_va, &g_ctxs[i]);
            g_ctxs[i].csffw.trace_enabled = stub_trace_enabled();
            g_ctxs[i].csffw_inited = true;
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
    pthread_mutex_unlock(&g_stub_mu);
    return rc;
}

static int mali_kbase_backend_ioctl_locked(int fd, unsigned long req, void *arg) {
    atomic_fetch_add(&g_ioctl_calls, 1);
    StubContext *ctx = lookup_ctx(fd);
    if (!ctx || !arg) {
        errno = EBADF;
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
    if (req == KBASE_IOCTL_CS_QUEUE_KICK) {
        struct kbase_ioctl_cs_queue_kick *kick = (struct kbase_ioctl_cs_queue_kick *)arg;
        atomic_fetch_add(&g_csf_kicks, 1);
        uint64_t target_va = kick->buffer_gpu_addr ? kick->buffer_gpu_addr : ctx->csf_ring_gpu_va;
        uint64_t nonzero = 0;
        size_t check_len = 0;
        uint32_t q_ring_sz = ctx->csf_ring_size;
        size_t *extract_ptr = stub_find_queue_extract(ctx, target_va, &q_ring_sz);
        size_t start_off = extract_ptr ? *extract_ptr : 0;
        size_t new_end_off = start_off;
        for (uint32_t m = 0; m < ctx->mapping_count; ++m) {
            if (ctx->mappings[m].gpu_va == target_va && ctx->mappings[m].host_ptr) {
                const uint8_t *p = (const uint8_t *)ctx->mappings[m].host_ptr;
                check_len = (q_ring_sz && q_ring_sz < ctx->mappings[m].size)
                                ? q_ring_sz
                                : ctx->mappings[m].size;
                if (start_off >= check_len) start_off = 0;
                const uint64_t *w64 = (const uint64_t *)p;
                size_t total_words = check_len / 8U;
                size_t first_word = start_off / 8U;
                size_t last_nz_word = first_word;
                for (size_t wi = first_word; wi < total_words; ++wi) {
                    if (w64[wi] != 0ULL) {
                        last_nz_word = wi + 1U;
                    }
                }
                if (last_nz_word > first_word) {
                    new_end_off = last_nz_word * 8U;
                    for (size_t b = start_off; b < new_end_off; ++b) {
                        if (p[b] != 0) nonzero++;
                    }
                }
                break;
            }
        }
        if (nonzero > 0 && new_end_off > start_off) {
            if (!ctx->csffw_inited) {
                csffw_emu_state_init(&ctx->csffw);
                ctx->csffw_inited = true;
            }
            memset(&ctx->csffw.stats, 0, sizeof(ctx->csffw.stats));
            csffw_emu_set_va_translator(&ctx->csffw, stub_translate_va, ctx);
            csffw_emu_set_gpu_run_hook(&ctx->csffw, g_custom_gpu_run_hook, g_custom_gpu_run_user);
            ctx->csffw.trace_enabled = stub_trace_enabled();

            csffw_emu_execute_ring(&ctx->csffw, target_va + start_off, new_end_off - start_off, 8192U);
            if (extract_ptr) *extract_ptr = new_end_off;

            atomic_fetch_add(&g_csf_non_empty_kicks, 1);
            atomic_store(&g_last_csf_ring_nonzero_bytes, nonzero);
            atomic_fetch_add(&g_csf_nonzero_words, ctx->csffw.stats.nonzero_words);
            atomic_fetch_add(&g_csf_move48_ops, ctx->csffw.stats.move48_ops);
            atomic_fetch_add(&g_csf_call_ops, ctx->csffw.stats.call_ops);
            atomic_fetch_add(&g_csf_run_compute_ops, ctx->csffw.stats.run_compute_ops);
            atomic_fetch_add(&g_csf_run_idvs_ops, ctx->csffw.stats.run_tiler_idvs_ops);
            atomic_fetch_add(&g_csf_run_fragment_ops, ctx->csffw.stats.run_fragment_ops);
            atomic_fetch_add(&g_csf_run_fullscreen_ops, ctx->csffw.stats.run_fullscreen_ops);
            atomic_fetch_add(&g_csf_run_compute_indirect_ops, ctx->csffw.stats.run_compute_indirect_ops);
            atomic_fetch_add(&g_csf_flush_cache_ops, ctx->csffw.stats.flush_cache_ops);
            atomic_fetch_add(&g_csf_sync_ops, ctx->csffw.stats.sync_ops);
        }
        /* Always notify the guest CSF event thread via the async event pipe. */
        stub_push_csf_event(ctx);
        if (stub_trace_enabled()) {
            fprintf(stderr,
                    "[kbase_emu_stub] CS_QUEUE_KICK(fd=%d, va=0x%llx, nonzero=%llu, words=%llu, "
                    "move48=%llu, call=%llu, compute=%llu, idvs=%llu, frag=%llu, flush=%llu, sync=%llu) total_kicks=%llu\n",
                    fd, (unsigned long long)target_va, (unsigned long long)nonzero,
                    (unsigned long long)ctx->csffw.stats.nonzero_words,
                    (unsigned long long)ctx->csffw.stats.move48_ops,
                    (unsigned long long)ctx->csffw.stats.call_ops,
                    (unsigned long long)ctx->csffw.stats.run_compute_ops,
                    (unsigned long long)ctx->csffw.stats.run_tiler_idvs_ops,
                    (unsigned long long)ctx->csffw.stats.run_fragment_ops,
                    (unsigned long long)ctx->csffw.stats.flush_cache_ops,
                    (unsigned long long)ctx->csffw.stats.sync_ops,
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
    pthread_mutex_lock(&g_stub_mu);
    for (unsigned long i = 0; i < nfds; ++i) {
        local_fds[i] = guest_fds[i];
        local_fds[i].revents = 0;
        StubContext *ctx = lookup_ctx(guest_fds[i].fd);
        if (ctx) {
            local_fds[i].fd = (ctx->event_pipe[0] >= 0) ? ctx->event_pipe[0] : -1;
        }
    }
    pthread_mutex_unlock(&g_stub_mu);
    int r = poll(local_fds, (nfds_t)nfds, timeout_ms);
    for (unsigned long i = 0; i < nfds; ++i) {
        guest_fds[i].revents = local_fds[i].revents;
    }
    return r;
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
