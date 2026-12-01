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
    uint32_t registered_queues;
    uint64_t csf_ring_gpu_va;
    uint32_t csf_ring_size;
    StubMapping mappings[STUB_MAX_MAPPINGS];
    uint32_t mapping_count;
} StubContext;

static StubContext g_ctxs[STUB_MAX_FDS];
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

static size_t serialize_stub_gpuprops(uint8_t *buf, size_t cap) {
    size_t off = 0;
    /* Property IDs from Mali kbase UAPI: PRODUCT_ID=1, L2_FEATURES=3, CORE_FEATURES=7, RAW_GPU_ID=55 */
    off = append_gpuprop_u32(buf, cap, off, 1U, 0x1086U);
    off = append_gpuprop_u32(buf, cap, off, 3U, 0x07130206U);
    off = append_gpuprop_u32(buf, cap, off, 7U, 0x00000000U);
    off = append_gpuprop_u64(buf, cap, off, 55U, 0x10860000ULL);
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
    for (int i = 0; i < STUB_MAX_FDS; ++i) {
        if (!g_ctxs[i].in_use) {
            memset(&g_ctxs[i], 0, sizeof(g_ctxs[i]));
            g_ctxs[i].in_use = true;
            g_ctxs[i].next_gpu_va = 0x10000000ULL;
            g_ctxs[i].next_csg_handle = 1U;
            if (stub_trace_enabled()) {
                fprintf(stderr, "[kbase_emu_stub] open(\"%s\") -> fd=%d\n", path, STUB_FD_BASE + i);
            }
            return STUB_FD_BASE + i;
        }
    }
    errno = EMFILE;
    return -1;
}

int mali_kbase_backend_close(int fd) {
    atomic_fetch_add(&g_close_calls, 1);
    StubContext *ctx = lookup_ctx(fd);
    if (!ctx) {
        return close(fd);
    }
    ctx->in_use = false;
    if (stub_trace_enabled()) {
        fprintf(stderr, "[kbase_emu_stub] close(fd=%d) -> 0\n", fd);
    }
    return 0;
}

int mali_kbase_backend_ioctl(int fd, unsigned long req, void *arg) {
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
        glb->out.glb_version = 0x00010004U;
        glb->out.features = 0x1U;
        glb->out.group_num = 1U;
        glb->out.prfcnt_size = 4096U;
        glb->out.total_stream_num = 4U;
        return 0;
    }
    if (req == KBASE_IOCTL_CS_QUEUE_REGISTER) {
        struct kbase_ioctl_cs_queue_register *qr = (struct kbase_ioctl_cs_queue_register *)arg;
        atomic_fetch_add(&g_csf_queues, 1);
        ctx->registered_queues++;
        ctx->csf_ring_gpu_va = qr->buffer_gpu_addr;
        ctx->csf_ring_size = qr->buffer_size ? qr->buffer_size : 4096U;
        return 0;
    }
    if (req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE) {
        union kbase_ioctl_cs_queue_group_create_1_6 *cg = (union kbase_ioctl_cs_queue_group_create_1_6 *)arg;
        atomic_fetch_add(&g_csf_groups, 1);
        cg->out.group_handle = (uint8_t)(ctx->next_csg_handle++);
        cg->out.group_uid = 0x1000U + cg->out.group_handle;
        return 0;
    }
    if (req == KBASE_IOCTL_CS_QUEUE_KICK) {
        struct kbase_ioctl_cs_queue_kick *kick = (struct kbase_ioctl_cs_queue_kick *)arg;
        atomic_fetch_add(&g_csf_kicks, 1);
        uint64_t target_va = kick->buffer_gpu_addr ? kick->buffer_gpu_addr : ctx->csf_ring_gpu_va;
        uint64_t nonzero = 0;
        for (uint32_t m = 0; m < ctx->mapping_count; ++m) {
            if (ctx->mappings[m].gpu_va == target_va && ctx->mappings[m].host_ptr) {
                const uint8_t *p = (const uint8_t *)ctx->mappings[m].host_ptr;
                size_t check_len = ctx->csf_ring_size && ctx->csf_ring_size < ctx->mappings[m].size
                                       ? ctx->csf_ring_size
                                       : ctx->mappings[m].size;
                for (size_t b = 0; b < check_len; ++b) {
                    if (p[b] != 0) nonzero++;
                }
                break;
            }
        }
        if (nonzero > 0) {
            atomic_fetch_add(&g_csf_non_empty_kicks, 1);
            atomic_store(&g_last_csf_ring_nonzero_bytes, nonzero);
        }
        if (stub_trace_enabled()) {
            fprintf(stderr, "[kbase_emu_stub] CS_QUEUE_KICK(fd=%d, va=0x%llx, nonzero=%llu) total_kicks=%llu\n",
                    fd, (unsigned long long)target_va, (unsigned long long)nonzero,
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
    StubContext *ctx = lookup_ctx(fd);
    if (!ctx) {
        return mmap(addr, len, prot, flags, fd, (off_t)off);
    }
    for (uint32_t m = 0; m < ctx->mapping_count; ++m) {
        if (ctx->mappings[m].gpu_va == (uint64_t)off && ctx->mappings[m].host_ptr) {
            return ctx->mappings[m].host_ptr;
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
    return ptr;
}

int mali_kbase_backend_munmap(void *addr, size_t len) {
    atomic_fetch_add(&g_munmap_calls, 1);
    return munmap(addr, len ? len : 4096U);
}

int mali_kbase_backend_poll(void *fds, unsigned long nfds, int timeout_ms) {
    (void)fds;
    (void)nfds;
    (void)timeout_ms;
    return 1;
}

int64_t mali_kbase_backend_read(int fd, void *buf, size_t count) {
    (void)fd;
    if (buf && count > 0) {
        memset(buf, 0, count);
    }
    return 0;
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
