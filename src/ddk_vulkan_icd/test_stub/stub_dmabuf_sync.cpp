#include "stub_dmabuf_sync.hpp"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {

std::atomic<uint64_t> g_dmabuf_next_alloc{1};
std::atomic<uint64_t> g_dmabuf_allocs{0};
std::atomic<uint64_t> g_sync_waits{0};

} // namespace

namespace mali_bionic::kbase_stub {

uint64_t dmabufSyncGetAllocCount() {
    return g_dmabuf_allocs.load(std::memory_order_relaxed);
}

uint64_t dmabufSyncGetWaitCount() {
    return g_sync_waits.load(std::memory_order_relaxed);
}

void dmabufSyncResetStats() {
    g_dmabuf_allocs.store(0, std::memory_order_relaxed);
    g_sync_waits.store(0, std::memory_order_relaxed);
}

} // namespace mali_bionic::kbase_stub

extern "C" uint64_t mali_kbase_stub_rt_dmabuf_create(void) {
    return g_dmabuf_next_alloc.fetch_add(1ULL, std::memory_order_relaxed);
}

extern "C" int mali_kbase_stub_rt_dmabuf_alloc(uint64_t allocator, const char *heap, size_t len,
                                               unsigned int fd_flags, uint64_t heap_flags) {
    (void)allocator;
    (void)heap;
    (void)fd_flags;
    (void)heap_flags;
    if (len == 0) {
        errno = EINVAL;
        return -1;
    }
    g_dmabuf_allocs.fetch_add(1, std::memory_order_relaxed);
    int fd = memfd_create("mali_kbase_stub_dmabuf", MFD_CLOEXEC);
    if (fd >= 0) {
        if (ftruncate(fd, static_cast<off_t>(len)) != 0) {
            close(fd);
            return -1;
        }
    }
    return fd;
}

extern "C" int mali_kbase_stub_rt_sync_wait(int fd, int timeout_ms) {
    g_sync_waits.fetch_add(1, std::memory_order_relaxed);
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    struct pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    int r = poll(&pfd, 1, timeout_ms >= 0 ? (timeout_ms > 5 ? 5 : timeout_ms) : 0);
    if (r < 0 && errno != EINTR) return -1;
    return 0;
}

extern "C" int mali_kbase_stub_rt_sync_merge(const char *name, int fd1, int fd2) {
    (void)name;
    if (fd1 < 0 && fd2 < 0) {
        errno = EBADF;
        return -1;
    }
    if (fd1 >= 0 && fd2 < 0) return dup(fd1);
    if (fd1 < 0 && fd2 >= 0) return dup(fd2);
    int efd = eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC);
    return (efd >= 0) ? efd : dup(fd1);
}
