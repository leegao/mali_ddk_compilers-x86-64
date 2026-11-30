#define _GNU_SOURCE
#include "kbase_emu_ffi.h"
#include "mali_kbase_emu.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static struct mali_kbase_drm_delegate g_drm_delegate;
static bool g_has_drm_delegate = false;

static struct kbase_emu_ffi_stats g_ffi_stats;
static int g_ffi_trace = -1;

static bool ffi_trace_enabled(void) {
    if (g_ffi_trace < 0) {
        const char *v = getenv("KBASE_EMU_FFI_TRACE");
        g_ffi_trace = (v && v[0] && strcmp(v, "0") != 0 && strcmp(v, "false") != 0) ? 1 : 0;
    }
    return g_ffi_trace != 0;
}

void mali_kbase_emu_register_drm_delegate(const struct mali_kbase_drm_delegate *delegate) {
    if (delegate) {
        g_drm_delegate = *delegate;
        g_has_drm_delegate = true;
    } else {
        memset(&g_drm_delegate, 0, sizeof(g_drm_delegate));
        g_has_drm_delegate = false;
    }
}

const struct mali_kbase_drm_delegate *mali_kbase_emu_get_drm_delegate(void) {
    return g_has_drm_delegate ? &g_drm_delegate : NULL;
}

void kbase_emu_ffi_get_stats(struct kbase_emu_ffi_stats *out) {
    if (!out) return;
    *out = g_ffi_stats;
}

void kbase_emu_ffi_reset_stats(void) {
    memset(&g_ffi_stats, 0, sizeof(g_ffi_stats));
}

uint64_t bionic_mali_open_stub(uint64_t path_addr, uint64_t flags) {
    g_ffi_stats.open_calls++;
    const char *path = (const char *)(uintptr_t)path_addr;
    int fd = mali_kbase_emu_open_direct(path, (int)flags);
    if (ffi_trace_enabled()) {
        fprintf(stderr, "[kbase_emu_ffi] open(\"%s\", 0x%x) -> %d\n",
                path ? path : "<null>", (unsigned)flags, fd);
    }
    return (fd >= 0) ? (uint64_t)fd : (uint64_t)(int64_t)-1;
}

uint64_t bionic_mali_close_stub(uint64_t fd) {
    g_ffi_stats.close_calls++;
    int rc = mali_kbase_emu_close_direct((int)fd);
    if (ffi_trace_enabled()) {
        fprintf(stderr, "[kbase_emu_ffi] close(%d) -> %d\n", (int)fd, rc);
    }
    return (uint64_t)(int64_t)rc;
}

uint64_t bionic_mali_kbase_ioctl_stub(uint64_t fd, uint64_t cmd, uint64_t arg_addr) {
    g_ffi_stats.ioctl_calls++;
    int rc = mali_kbase_emu_ioctl_direct((int)fd, (unsigned long)cmd, (void *)(uintptr_t)arg_addr);
    if (ffi_trace_enabled()) {
        fprintf(stderr, "[kbase_emu_ffi] ioctl(fd=%d, cmd=0x%lx, arg=0x%llx) -> %d\n",
                (int)fd, (unsigned long)cmd, (unsigned long long)arg_addr, rc);
    }
    return (rc == 0) ? 0ULL : (uint64_t)(int64_t)rc;
}

uint64_t bionic_mali_mmap_stub(uint64_t addr, uint64_t length, uint64_t prot,
                               uint64_t flags, uint64_t fd, uint64_t offset) {
    g_ffi_stats.mmap_calls++;
    void *p = mali_kbase_emu_mmap_direct((void *)(uintptr_t)addr, (size_t)length,
                                         (int)prot, (int)flags, (int)fd, (off_t)offset);
    if (ffi_trace_enabled()) {
        fprintf(stderr, "[kbase_emu_ffi] mmap(len=0x%llx, fd=%d, off=0x%llx) -> %p\n",
                (unsigned long long)length, (int)fd, (unsigned long long)offset, p);
    }
    return (uint64_t)(uintptr_t)p;
}

uint64_t bionic_mali_munmap_stub(uint64_t addr, uint64_t length) {
    g_ffi_stats.munmap_calls++;
    int rc = mali_kbase_emu_munmap_direct((void *)(uintptr_t)addr, (size_t)length);
    return (uint64_t)(int64_t)rc;
}

uint64_t bionic_mali_read_stub(uint64_t fd, uint64_t buf_addr, uint64_t count) {
    g_ffi_stats.read_calls++;
    ssize_t rc = mali_kbase_emu_read_direct((int)fd, (void *)(uintptr_t)buf_addr, (size_t)count);
    return (uint64_t)(int64_t)rc;
}

uint64_t bionic_mali_poll_stub(uint64_t fds_addr, uint64_t nfds, uint64_t timeout) {
    g_ffi_stats.poll_calls++;
    int rc = mali_kbase_emu_poll_direct((void *)(uintptr_t)fds_addr, (unsigned long)nfds, (int)timeout);
    return (uint64_t)(int64_t)rc;
}

uint64_t bionic_mali_stat_stub(uint64_t path_addr, uint64_t buf_addr) {
    g_ffi_stats.stat_calls++;
    int rc = mali_kbase_emu_stat_direct((const char *)(uintptr_t)path_addr, (struct stat *)(uintptr_t)buf_addr);
    return (uint64_t)(int64_t)rc;
}

uint64_t bionic_mali_fstat_stub(uint64_t fd, uint64_t buf_addr) {
    g_ffi_stats.fstat_calls++;
    int rc = mali_kbase_emu_fstat_direct((int)fd, (struct stat *)(uintptr_t)buf_addr);
    return (uint64_t)(int64_t)rc;
}

uint64_t bionic_mali_access_stub(uint64_t path_addr, uint64_t mode) {
    g_ffi_stats.access_calls++;
    int rc = mali_kbase_emu_access_direct((const char *)(uintptr_t)path_addr, (int)mode);
    return (uint64_t)(int64_t)rc;
}

uint64_t bionic_mali_create_dmabuf_heap_allocator_stub(void) {
    static uint64_t g_fake_allocator_obj = 0x444D414255460001ULL;
    return (uint64_t)(uintptr_t)&g_fake_allocator_obj;
}

uint64_t bionic_mali_dmabuf_heap_alloc2_stub(uint64_t alloc, uint64_t heap_name,
                                             uint64_t len, uint64_t fd_flags,
                                             uint64_t heap_flags) {
    (void)alloc;
    (void)fd_flags;
    (void)heap_flags;
    g_ffi_stats.dmabuf_alloc_calls++;
    const char *hname = (const char *)(uintptr_t)heap_name;
    size_t aligned_len = (size_t)((len + 4095ULL) & ~4095ULL);
    if (aligned_len == 0) aligned_len = 4096;

    int fd = memfd_create(hname ? hname : "mali_dmabuf", MFD_CLOEXEC);
    if (fd >= 0) {
        if (ftruncate(fd, (off_t)aligned_len) != 0) {
            close(fd);
            return (uint64_t)(int64_t)-errno;
        }
    }
    if (ffi_trace_enabled()) {
        fprintf(stderr, "[kbase_emu_ffi] dmabuf_alloc(heap=\"%s\", len=%zu) -> fd=%d\n",
                hname ? hname : "system", aligned_len, fd);
    }
    return (fd >= 0) ? (uint64_t)fd : (uint64_t)(int64_t)-1;
}

int bionic_mali_sync_wait_stub(int fd, int timeout_ms) {
    (void)fd;
    (void)timeout_ms;
    g_ffi_stats.sync_wait_calls++;
    // Emulated CSF queue execution is synchronous/signaled on wait.
    return 0;
}

int bionic_mali_sync_merge_stub(const char *name, int fd1, int fd2) {
    (void)fd2;
    g_ffi_stats.sync_merge_calls++;
    int fd = memfd_create(name ? name : "mali_sync_merge", MFD_CLOEXEC);
    if (fd < 0 && fd1 >= 0) {
        fd = dup(fd1);
    }
    return fd;
}
