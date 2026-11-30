/*
 * SPDX-License-Identifier: MIT
 *
 * Foreign-Function Interface (FFI) Orchestration Layer for `libmali_kbase_emu`.
 *
 * Houses the expanded guest-to-host FFI surface required when lifting the full
 * Vulkan 1.3 DDK surface (`libGLES_mali.so`) rather than the compiler-only
 * CMPBE subset:
 *   - /dev/mali0 Kbase UAPI & POSIX FD syscalls (open/close/ioctl/mmap/poll/...)
 *   - Android DMA-BUF heap allocator & sync_file fences
 *   - Optional pluggable DRM adapter delegate (for PanVK / /dev/dri/renderD*)
 *   - Structured FFI telemetry and tracing (`KBASE_EMU_FFI_TRACE=1`)
 */
#ifndef KBASE_EMU_FFI_H
#define KBASE_EMU_FFI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Optional pluggable delegate for virtual DRM (`/dev/dri/renderD*`) file
/// descriptors, decoupling `libmali_kbase_emu` from PanVK/Mesa at compile time.
struct mali_kbase_drm_delegate {
    int   (*open_fn)(const char *pathname, int flags);
    int   (*close_fn)(int fd);
    int   (*ioctl_fn)(int fd, unsigned long request, void *arg);
    void *(*mmap_fn)(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
    int   (*munmap_fn)(void *addr, size_t length);
    bool  (*is_virtual_drm_fd_fn)(int fd);
};

/// Registers (or clears with NULL) the optional virtual DRM adapter delegate.
void mali_kbase_emu_register_drm_delegate(const struct mali_kbase_drm_delegate *delegate);

/// Returns the currently registered DRM delegate, or NULL when running standalone.
const struct mali_kbase_drm_delegate *mali_kbase_emu_get_drm_delegate(void);

/// Per-domain FFI invocation counters for observability and end-to-end tests.
struct kbase_emu_ffi_stats {
    uint64_t open_calls;
    uint64_t close_calls;
    uint64_t ioctl_calls;
    uint64_t mmap_calls;
    uint64_t munmap_calls;
    uint64_t read_calls;
    uint64_t poll_calls;
    uint64_t stat_calls;
    uint64_t fstat_calls;
    uint64_t access_calls;
    uint64_t dmabuf_alloc_calls;
    uint64_t sync_wait_calls;
    uint64_t sync_merge_calls;
};

void kbase_emu_ffi_get_stats(struct kbase_emu_ffi_stats *out);
void kbase_emu_ffi_reset_stats(void);

/// Bionic/POSIX + Kbase UAPI FFI entrypoints invoked by lifted `libGLES_mali.so`
/// (both AOT-lowered PLT calls and JIT/runtime thunks).
uint64_t bionic_mali_open_stub(uint64_t path_addr, uint64_t flags);
uint64_t bionic_mali_close_stub(uint64_t fd);
uint64_t bionic_mali_kbase_ioctl_stub(uint64_t fd, uint64_t cmd, uint64_t arg_addr);
uint64_t bionic_mali_mmap_stub(uint64_t addr, uint64_t length, uint64_t prot,
                               uint64_t flags, uint64_t fd, uint64_t offset);
uint64_t bionic_mali_munmap_stub(uint64_t addr, uint64_t length);
uint64_t bionic_mali_read_stub(uint64_t fd, uint64_t buf_addr, uint64_t count);
uint64_t bionic_mali_poll_stub(uint64_t fds_addr, uint64_t nfds, uint64_t timeout);
uint64_t bionic_mali_stat_stub(uint64_t path_addr, uint64_t buf_addr);
uint64_t bionic_mali_fstat_stub(uint64_t fd, uint64_t buf_addr);
uint64_t bionic_mali_access_stub(uint64_t path_addr, uint64_t mode);

/// Android DMA-BUF heap and sync_file FFI entrypoints.
uint64_t bionic_mali_create_dmabuf_heap_allocator_stub(void);
uint64_t bionic_mali_dmabuf_heap_alloc2_stub(uint64_t alloc, uint64_t heap_name,
                                             uint64_t len, uint64_t fd_flags,
                                             uint64_t heap_flags);
int bionic_mali_sync_wait_stub(int fd, int timeout_ms);
int bionic_mali_sync_merge_stub(const char *name, int fd1, int fd2);

#ifdef __cplusplus
}
#endif

#endif /* KBASE_EMU_FFI_H */
