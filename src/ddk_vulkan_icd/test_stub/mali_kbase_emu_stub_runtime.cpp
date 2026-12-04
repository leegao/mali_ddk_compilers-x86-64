// Self-contained CSF-capable Mali kbase test stub runtime.
// Coordinates device lifecycle (open/close/mmap/munmap/poll/read/stat) backed by
// instantiable StubDeviceState, delegating CSF ring execution to
// stub_csf_queue_engine and lifted-.ko UAPI routing to stub_ioctl_router.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "bionic_stat_abi.hpp"
#include "ko_profile_layout.hpp"
#include "lifted_csffw.h"
#include "lifted_kbase_cpu.h"
#include "mali_kbase_backend_abi.h"
#include "mali_kbase_emu_stub_internal.h"
#include "mali_kbase_uapi.h"
#include "stub_csf_queue_engine.hpp"
#include "stub_device_state.hpp"
#include "kbase_stub_config.h"
#include "stub_dmabuf_sync.hpp"
#include "stub_ioctl_router.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using mali_bionic::kbase_stub::StubContext;
using mali_bionic::kbase_stub::StubDeviceState;

bool stubTraceEnabled() {
    static int cached = -1;
    if (cached < 0) {
        cached = kbase_stub_config_from_env().stub_trace;
    }
    return cached != 0;
}

void initSimulatedKernelStructs(StubContext &ctx) {
    const auto &lay = ctx.owner ? ctx.owner->activeProfile() : mali_bionic::kbase_stub::kHuskyR54p1Layout;
    if (ctx.sim_file && ctx.sim_kfile) {
        ctx.sim_kfile[lay.kfile_kbdev_slot] = reinterpret_cast<uintptr_t>(ctx.sim_kbdev);
        ctx.sim_kfile[lay.kfile_filp_slot] = reinterpret_cast<uintptr_t>(ctx.sim_file);
        ctx.sim_kfile[lay.kfile_kctx_slot] = reinterpret_cast<uintptr_t>(ctx.sim_kctx);
        ctx.sim_kfile[lay.kfile_api_ver_slot] =
            (static_cast<uint64_t>(lay.api_major) << 16) | lay.api_minor;
        ctx.sim_kfile[lay.kfile_setup_state_slot] = lay.kfile_setup_complete_val;
        *reinterpret_cast<uint64_t *>(ctx.sim_file + 200) = reinterpret_cast<uintptr_t>(ctx.sim_kfile);
        *reinterpret_cast<uint64_t *>(ctx.sim_file + 208) = reinterpret_cast<uintptr_t>(ctx.sim_kfile);
        *reinterpret_cast<uint64_t *>(ctx.sim_file + 216) = reinterpret_cast<uintptr_t>(ctx.sim_kfile);
    }
    if (ctx.sim_kctx && ctx.sim_kbdev) {
        *reinterpret_cast<uint64_t *>(ctx.sim_kctx + lay.kctx_kbdev_off) =
            reinterpret_cast<uintptr_t>(ctx.sim_kbdev);
        *reinterpret_cast<uint32_t *>(ctx.sim_kbdev + lay.kbdev_gpu_va_bits_off) = lay.gpu_va_bits;
        *reinterpret_cast<uint32_t *>(ctx.sim_kbdev + lay.kbdev_gpu_va_bits_alt_off) = lay.gpu_va_bits;
        *reinterpret_cast<uint16_t *>(ctx.sim_kbdev + lay.kbdev_gpu_id_arch_major_off) = lay.gpu_id_arch_major;
        *reinterpret_cast<uint8_t *>(ctx.sim_kbdev + lay.kbdev_neural_support_off) = lay.neural_support;

        const struct csffw_parsed_image *fw = csffw_get_loaded_image();
        uint32_t fw_groups = (fw && fw->valid && fw->glb_group_num > 0U)
                                 ? fw->glb_group_num
                                 : lay.csf_max_groups;
        if (fw_groups > lay.csf_max_groups) fw_groups = lay.csf_max_groups;
        uint32_t fw_streams = (fw && fw->valid && fw->csg_stream_num > 0U)
                                  ? fw->csg_stream_num
                                  : 8U;
        uint8_t *glb = ctx.sim_kbdev + lay.kbdev_csf_global_iface_off;
        *reinterpret_cast<uint32_t *>(glb + lay.csf_glb_version_off) = 0x03020000U;
        *reinterpret_cast<uint32_t *>(glb + lay.csf_glb_group_num_off) = fw_groups;
        if (ctx.sim_csg_groups) {
            for (uint32_t g = 0; g < fw_groups; ++g) {
                uint8_t *grp = ctx.sim_csg_groups + g * lay.csf_group_info_stride;
                *reinterpret_cast<uint32_t *>(grp + lay.csf_group_info_stream_num_off) = fw_streams;
            }
            *reinterpret_cast<uint64_t *>(glb + lay.csf_glb_groups_ptr_off) =
                reinterpret_cast<uintptr_t>(ctx.sim_csg_groups);
        }
    }
    if (ctx.sim_kctx) {
        if (!ctx.sim_csf_groups) {
            ctx.sim_csf_groups = static_cast<uint8_t *>(std::calloc(16U, 1024U));
        }
        if (!ctx.sim_csf_queues) {
            ctx.sim_csf_queues = static_cast<uint8_t *>(std::calloc(mali_bionic::kbase_stub::kStubMaxQueues, 512U));
        }
        if (!ctx.sim_vma_region) {
            ctx.sim_vma_region = static_cast<uint8_t *>(std::calloc(1U, 256U));
        }
        // Initialize kctx->csf.queue_list as an empty circular Linux list_head.
        uint64_t qlist_addr = reinterpret_cast<uintptr_t>(ctx.sim_kctx + lay.kctx_csf_queue_list_off);
        *reinterpret_cast<uint64_t *>(ctx.sim_kctx + lay.kctx_csf_queue_list_off) = qlist_addr;
        *reinterpret_cast<uint64_t *>(ctx.sim_kctx + lay.kctx_csf_queue_list_off + 8U) = qlist_addr;
    }
    if (ctx.sim_kbdev) {
        // Initialize kbdev->csf.pending_kick_queues as an empty circular list_head.
        uint64_t pk_addr = reinterpret_cast<uintptr_t>(ctx.sim_kbdev + lay.kbdev_csf_pending_kick_queues_off);
        *reinterpret_cast<uint64_t *>(ctx.sim_kbdev + lay.kbdev_csf_pending_kick_queues_off) = pk_addr;
        *reinterpret_cast<uint64_t *>(ctx.sim_kbdev + lay.kbdev_csf_pending_kick_queues_off + 8U) = pk_addr;
    }
    if (ctx.ko_cpu) {
        lifted_kbase_cpu_init(ctx.ko_cpu, &ctx, mali_bionic::kbase_stub::stubKbaseShimHook);
    }
}

void writeAarch64BionicMaliStat(void *statbuf) {
    if (!statbuf) return;
    struct stat host_st{};
    host_st.st_mode = static_cast<mode_t>(S_IFCHR | 0666);
    host_st.st_nlink = 1;
    host_st.st_rdev = static_cast<dev_t>(10ULL << 8);
    mali_bionic::writeAarch64BionicStat(statbuf, host_st);
}

int dispatchIoctlLocked(StubDeviceState &dev, int fd, unsigned long req, void *arg) {
    dev.ioctl_calls.fetch_add(1, std::memory_order_relaxed);
    StubContext *ctx = dev.lookupCtxLocked(fd);
    if (!ctx) {
        errno = EBADF;
        return -1;
    }
    const bool trace = stubTraceEnabled();
    if (req == KBASE_IOCTL_CS_EVENT_SIGNAL) {
        mali_bionic::kbase_stub::csfEngineDrainRunnableQueues(ctx, trace);
        mali_bionic::kbase_stub::csfEnginePushEvent(ctx);
        return 0;
    }
    if (!arg) {
        errno = EFAULT;
        return -1;
    }
    if (req == KBASE_IOCTL_CS_QUEUE_BIND) {
        return mali_bionic::kbase_stub::csfEngineHandleBindIoctl(ctx, arg, trace);
    }
    if (req == KBASE_IOCTL_KCPU_QUEUE_ENQUEUE) {
        return mali_bionic::kbase_stub::csfEngineHandleKcpuEnqueueIoctl(ctx, arg, trace);
    }
    if (req == KBASE_IOCTL_CS_QUEUE_KICK) {
        return mali_bionic::kbase_stub::csfEngineHandleKickIoctl(ctx, fd, arg, trace);
    }
    return mali_bionic::kbase_stub::stubRouteIoctl(dev, ctx, fd, req, arg, trace);
}

} // namespace

namespace mali_bionic::kbase_stub {
void initSimulatedKernelStructsForProfile(StubContext &ctx) {
    initSimulatedKernelStructs(ctx);
}
} // namespace mali_bionic::kbase_stub

extern "C" {

int mali_kbase_stub_rt_open(const char *path, int flags, unsigned int mode) {
    (void)flags;
    (void)mode;
    auto &dev = StubDeviceState::global();
    dev.open_calls.fetch_add(1, std::memory_order_relaxed);
    if (!path || std::strstr(path, "mali") == nullptr) {
        errno = ENOENT;
        return -1;
    }
    std::lock_guard<std::mutex> lk(dev.mu);
    const auto &lay = dev.activeProfile();
    for (int i = 0; i < mali_bionic::kbase_stub::kStubMaxFds; ++i) {
        if (dev.ctxs[i].in_use) continue;
        StubContext &ctx = dev.ctxs[i];
        std::memset(&ctx, 0, sizeof(ctx));
        ctx.in_use = true;
        ctx.owner = &dev;
        ctx.next_gpu_va = 0x10000000ULL;
        ctx.next_csg_handle = 1U;
        ctx.event_pipe[0] = -1;
        ctx.event_pipe[1] = -1;
        if (::pipe2(ctx.event_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
            ctx.event_pipe[0] = -1;
            ctx.event_pipe[1] = -1;
        }
        ctx.ko_cpu = static_cast<LiftedKbaseCPU *>(std::calloc(1, sizeof(LiftedKbaseCPU)));
        ctx.sim_kctx = static_cast<uint8_t *>(std::calloc(1, 65536U));
        ctx.sim_kbdev = static_cast<uint8_t *>(std::calloc(1, 65536U));
        ctx.sim_csg_groups = static_cast<uint8_t *>(std::calloc(lay.csf_max_groups, lay.csf_group_info_stride));
        ctx.sim_gpu_props = static_cast<uint8_t *>(std::calloc(1, 4096U));
        ctx.sim_file = static_cast<uint8_t *>(std::calloc(1, 4096U));
        ctx.sim_kfile = static_cast<uint64_t *>(std::calloc(8, sizeof(uint64_t)));
        void *b = ::mmap(nullptr, 4096U, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
        ctx.ioctl_bounce_buf = (b != MAP_FAILED) ? static_cast<uint8_t *>(b) : nullptr;
        initSimulatedKernelStructs(ctx);
        if (stubTraceEnabled()) {
            std::fprintf(stderr, "[kbase_emu_stub] open(\"%s\") -> fd=%d\n",
                         path, mali_bionic::kbase_stub::kStubFdBase + i);
        }
        return mali_bionic::kbase_stub::kStubFdBase + i;
    }
    errno = EMFILE;
    return -1;
}

int mali_kbase_stub_rt_close(int fd) {
    auto &dev = StubDeviceState::global();
    dev.close_calls.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(dev.mu);
        StubContext *ctx = dev.lookupCtxLocked(fd);
        if (!ctx) return ::close(fd);
        StubDeviceState::releaseContextResourcesLocked(ctx);
    }
    if (stubTraceEnabled()) {
        std::fprintf(stderr, "[kbase_emu_stub] close(fd=%d) -> 0\n", fd);
    }
    return 0;
}

int mali_kbase_stub_rt_ioctl(int fd, unsigned long req, void *arg) {
    auto &dev = StubDeviceState::global();
    std::lock_guard<std::mutex> lk(dev.mu);
    int rc = dispatchIoctlLocked(dev, fd, req, arg);
    StubContext *ctx = dev.lookupCtxLocked(fd);
    if (ctx && ctx->ko_cpu && lifted_ko_heap_reset_if_quiescent(ctx->ko_cpu)) {
        dev.ko_heap_resets.fetch_add(1, std::memory_order_relaxed);
    }
    return rc;
}

void *mali_kbase_stub_rt_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off) {
    auto &dev = StubDeviceState::global();
    dev.mmap_calls.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(dev.mu);
    StubContext *ctx = dev.lookupCtxLocked(fd);
    if (!ctx) return ::mmap(addr, len, prot, flags, fd, static_cast<off_t>(off));
    for (uint32_t m = 0; m < ctx->mapping_count; ++m) {
        if (ctx->mappings[m].gpu_va == static_cast<uint64_t>(off) && ctx->mappings[m].host_ptr) {
            return ctx->mappings[m].host_ptr;
        }
    }
    size_t sz = len ? len : 4096U;
    void *ptr = ::mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr != MAP_FAILED && ctx->mapping_count < mali_bionic::kbase_stub::kStubMaxMappings) {
        ctx->mappings[ctx->mapping_count++] = {static_cast<uint64_t>(off), ptr, sz};
    }
    return ptr;
}

int mali_kbase_stub_rt_munmap(void *addr, size_t len) {
    auto &dev = StubDeviceState::global();
    dev.munmap_calls.fetch_add(1, std::memory_order_relaxed);
    size_t unmap_len = len ? len : 4096U;
    {
        std::lock_guard<std::mutex> lk(dev.mu);
        for (int i = 0; i < mali_bionic::kbase_stub::kStubMaxFds; ++i) {
            if (!dev.ctxs[i].in_use) continue;
            for (uint32_t m = 0; m < dev.ctxs[i].mapping_count; ++m) {
                if (dev.ctxs[i].mappings[m].host_ptr == addr) {
                    if (dev.ctxs[i].mappings[m].size > unmap_len) {
                        unmap_len = dev.ctxs[i].mappings[m].size;
                    }
                    dev.ctxs[i].mappings[m] = dev.ctxs[i].mappings[dev.ctxs[i].mapping_count - 1];
                    dev.ctxs[i].mapping_count--;
                    break;
                }
            }
        }
    }
    return ::munmap(addr, unmap_len);
}

int mali_kbase_stub_rt_poll(void *fds_ptr, unsigned long nfds, int timeout_ms) {
    if (!fds_ptr || nfds == 0 || nfds > 64UL) return 0;
    auto &dev = StubDeviceState::global();
    auto *guest_fds = static_cast<struct pollfd *>(fds_ptr);
    struct pollfd local_fds[64];
    int remaining_ms = timeout_ms;
    const bool trace = stubTraceEnabled();
    for (;;) {
        bool any_blocked = false;
        {
            std::lock_guard<std::mutex> lk(dev.mu);
            for (unsigned long i = 0; i < nfds; ++i) {
                local_fds[i] = guest_fds[i];
                local_fds[i].revents = 0;
                StubContext *ctx = dev.lookupCtxLocked(guest_fds[i].fd);
                if (ctx) {
                    mali_bionic::kbase_stub::csfEngineDrainRunnableQueues(ctx, trace);
                    if (mali_bionic::kbase_stub::csfEngineCtxHasBlockedQueue(ctx)) any_blocked = true;
                    local_fds[i].fd = (ctx->event_pipe[0] >= 0) ? ctx->event_pipe[0] : -1;
                }
            }
        }
        int slice_ms = remaining_ms;
        if (any_blocked && (remaining_ms < 0 || remaining_ms > 2)) slice_ms = 2;
        int r = ::poll(local_fds, static_cast<nfds_t>(nfds), slice_ms);
        if (r != 0 || !any_blocked) {
            for (unsigned long i = 0; i < nfds; ++i) guest_fds[i].revents = local_fds[i].revents;
            return r;
        }
        if (remaining_ms >= 0) {
            remaining_ms -= slice_ms;
            if (remaining_ms <= 0) {
                for (unsigned long i = 0; i < nfds; ++i) guest_fds[i].revents = local_fds[i].revents;
                return 0;
            }
        }
    }
}

int64_t mali_kbase_stub_rt_read(int fd, void *buf, size_t count) {
    auto &dev = StubDeviceState::global();
    int pipe_fd = -1;
    {
        std::lock_guard<std::mutex> lk(dev.mu);
        StubContext *ctx = dev.lookupCtxLocked(fd);
        if (!ctx) return static_cast<int64_t>(::read(fd, buf, count));
        pipe_fd = ctx->event_pipe[0];
    }
    if (!buf || count == 0) return 0;
    if (pipe_fd < 0) { errno = EAGAIN; return -1; }
    ssize_t n = ::read(pipe_fd, buf, count);
    if (n > 0) mali_bionic::kbase_stub::csfEngineRecordEventRead();
    return static_cast<int64_t>(n);
}

int mali_kbase_stub_rt_is_mali_fd(int fd) {
    auto &dev = StubDeviceState::global();
    std::lock_guard<std::mutex> lk(dev.mu);
    return (dev.lookupCtxLocked(fd) != nullptr) ? 1 : 0;
}

int mali_kbase_stub_rt_fstat_mali(int fd, void *statbuf) {
    if (!statbuf || !mali_kbase_stub_rt_is_mali_fd(fd)) { errno = EBADF; return -1; }
    writeAarch64BionicMaliStat(statbuf);
    return 0;
}

int mali_kbase_stub_rt_stat_mali(const char *path, void *statbuf) {
    if (!path || !statbuf || std::strstr(path, "mali") == nullptr) { errno = ENOENT; return -1; }
    writeAarch64BionicMaliStat(statbuf);
    return 0;
}

int mali_kbase_stub_rt_access_mali(const char *path, int mode) {
    (void)mode;
    if (!path || std::strstr(path, "mali") == nullptr) { errno = ENOENT; return -1; }
    return 0;
}

void mali_kbase_stub_rt_get_stats(MaliKbaseBackendStats *out_stats) {
    if (!out_stats) return;
    auto &dev = StubDeviceState::global();
    out_stats->open_calls = dev.open_calls.load(std::memory_order_relaxed);
    out_stats->close_calls = dev.close_calls.load(std::memory_order_relaxed);
    out_stats->ioctl_calls = dev.ioctl_calls.load(std::memory_order_relaxed);
    out_stats->mmap_calls = dev.mmap_calls.load(std::memory_order_relaxed);
    out_stats->munmap_calls = dev.munmap_calls.load(std::memory_order_relaxed);
    out_stats->csf_queues_registered = dev.csf_queues.load(std::memory_order_relaxed);
    out_stats->csf_queue_groups_created = dev.csf_groups.load(std::memory_order_relaxed);
    out_stats->csf_queue_kicks = mali_bionic::kbase_stub::csfEngineGetKickCount();
    out_stats->dmabuf_alloc_calls = mali_bionic::kbase_stub::dmabufSyncGetAllocCount();
    out_stats->sync_wait_calls = mali_bionic::kbase_stub::dmabufSyncGetWaitCount();
}

void mali_kbase_stub_rt_reset_stats(void) {
    StubDeviceState::global().resetStats();
    mali_bionic::kbase_stub::dmabufSyncResetStats();
    mali_bionic::kbase_stub::csfEngineResetStats();
    mali_bionic::kbase_stub::stubIoctlRouterResetStats();
}

void mali_kbase_stub_rt_get_ko_abi_stats(uint32_t *out_abi_version,
                                         uint64_t *out_validations,
                                         uint64_t *out_rejections,
                                         uint64_t *out_heap_resets,
                                         uint32_t *out_has_lifted_ko) {
    auto &dev = StubDeviceState::global();
    if (out_abi_version) *out_abi_version = lifted_kbase_cpu_abi_version();
    if (out_validations) *out_validations = dev.ko_tier1_validations.load(std::memory_order_relaxed);
    if (out_rejections) *out_rejections = dev.ko_tier1_rejections.load(std::memory_order_relaxed);
    if (out_heap_resets) *out_heap_resets = dev.ko_heap_resets.load(std::memory_order_relaxed);
    if (out_has_lifted_ko) *out_has_lifted_ko = mali_bionic::kbase_stub::stubHasLiftedKo() ? 1U : 0U;
}

void mali_kbase_stub_rt_get_csf_group_create_stats(uint64_t *out_lifted_ok,
                                                   uint64_t *out_fallbacks) {
    auto &dev = StubDeviceState::global();
    if (out_lifted_ok) *out_lifted_ok = dev.ko_csf_group_create_lifted_ok.load(std::memory_order_relaxed);
    if (out_fallbacks) *out_fallbacks = dev.ko_csf_group_create_fallbacks.load(std::memory_order_relaxed);
}

} // extern "C"
