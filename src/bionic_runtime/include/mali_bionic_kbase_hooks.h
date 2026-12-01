#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Decoupled Mali device / kbase / dmabuf / sync syscall hook table registered
 * by a host runtime (`ddk_compiler` or `ddk_vulkan_icd`) into `bionic_runtime`.
 *
 * Keeps `src/bionic_runtime/` strictly independent of `libmali_kbase_emu` and
 * `ddk_vulkan_icd` while allowing unified Bionic/libc PLT dispatch to route
 * `/dev/mali*` file descriptors and Android dmabuf/sync calls to the active
 * backend.
 */
typedef struct MaliBionicKbaseHooks {
    int (*is_mali_fd)(int fd);
    int (*open_mali)(const char *path, int flags, unsigned int mode);
    int (*close_mali)(int fd);
    int (*ioctl_mali)(int fd, unsigned long req, void *arg);
    void *(*mmap_mali)(void *addr, size_t len, int prot, int flags, int fd, int64_t off);
    int (*munmap_mali)(void *addr, size_t len);
    int (*poll_mali)(void *fds, unsigned long nfds, int timeout_ms);
    int64_t (*read_mali)(int fd, void *buf, size_t count);
    int (*fstat_mali)(int fd, void *bionic_stat_buf);
    int (*stat_mali)(const char *path, void *bionic_stat_buf);
    int (*access_mali)(const char *path, int mode);
    uint64_t (*dmabuf_create)(void);
    int (*dmabuf_alloc)(uint64_t allocator, const char *heap, size_t len,
                        unsigned int fd_flags, uint64_t heap_flags);
    int (*sync_wait)(int fd, int timeout_ms);
    int (*sync_merge)(const char *name, int fd1, int fd2);
} MaliBionicKbaseHooks;

/** Registers (or clears when NULL) the active Mali device syscall hook table. */
void mali_bionic_set_kbase_hooks(const MaliBionicKbaseHooks *hooks);

/** Returns the currently registered Mali device hook table, or NULL. */
const MaliBionicKbaseHooks *mali_bionic_get_kbase_hooks(void);

/**
 * Formats an AAPCS64 `va_list` (`__stack`, `__gr_top`, `__vr_top`, `__gr_offs`,
 * `__vr_offs`) into `dst` (up to `maxlen` bytes, NUL-terminated).
 * Returns the full formatted length (standard `vsnprintf` semantics).
 */
size_t mali_bionic_format_aapcs64_vsnprintf(char *dst,
                                            size_t maxlen,
                                            const char *fmt,
                                            const void *aapcs64_va_list);

#ifdef __cplusplus
}
#endif
