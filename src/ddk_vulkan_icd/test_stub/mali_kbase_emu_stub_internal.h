/*
 * Internal C/C++ bridge between the C++ lifted-kbase stub runtime
 * (`mali_kbase_emu_stub_runtime.cpp`) and the C11 `MaliKbaseBackendOps`
 * table (`libmali_kbase_emu_stub.c`).
 */
#ifndef MALI_KBASE_EMU_STUB_INTERNAL_H
#define MALI_KBASE_EMU_STUB_INTERNAL_H

#include "mali_kbase_backend_abi.h"
#include "lifted_csffw.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int mali_kbase_stub_rt_open(const char *path, int flags, unsigned int mode);
int mali_kbase_stub_rt_close(int fd);
int mali_kbase_stub_rt_ioctl(int fd, unsigned long req, void *arg);
void *mali_kbase_stub_rt_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off);
int mali_kbase_stub_rt_munmap(void *addr, size_t len);
int mali_kbase_stub_rt_poll(void *fds_ptr, unsigned long nfds, int timeout_ms);
int64_t mali_kbase_stub_rt_read(int fd, void *buf, size_t count);
uint64_t mali_kbase_stub_rt_dmabuf_create(void);
int mali_kbase_stub_rt_dmabuf_alloc(uint64_t allocator, const char *heap, size_t len,
                                    unsigned int fd_flags, uint64_t heap_flags);
int mali_kbase_stub_rt_sync_wait(int fd, int timeout_ms);
int mali_kbase_stub_rt_sync_merge(const char *name, int fd1, int fd2);
void mali_kbase_stub_rt_get_stats(MaliKbaseBackendStats *out_stats);
void mali_kbase_stub_rt_reset_stats(void);
int mali_kbase_stub_rt_is_mali_fd(int fd);
int mali_kbase_stub_rt_fstat_mali(int fd, void *statbuf);
int mali_kbase_stub_rt_stat_mali(const char *path, void *statbuf);
int mali_kbase_stub_rt_access_mali(const char *path, int mode);

void mali_kbase_stub_rt_get_csf_ring_stats(uint64_t *out_non_empty_kicks,
                                           uint64_t *out_last_nonzero_bytes);
void mali_kbase_stub_rt_get_csf_opcode_stats(uint64_t *out_nonzero_words,
                                             uint64_t *out_move48_ops,
                                             uint64_t *out_call_ops,
                                             uint64_t *out_run_compute_ops,
                                             uint64_t *out_flush_cache_ops,
                                             uint64_t *out_sync_ops);
void mali_kbase_stub_rt_set_gpu_run_hook(MaliCsfGpuRunHookFn fn, void *user_data);
void mali_kbase_stub_rt_get_csf_graphics_stats(uint64_t *out_run_idvs_ops,
                                               uint64_t *out_run_fragment_ops,
                                               uint64_t *out_run_fullscreen_ops,
                                               uint64_t *out_run_compute_indirect_ops,
                                               uint64_t *out_events_pushed,
                                               uint64_t *out_events_read);
void mali_kbase_stub_rt_get_ko_abi_stats(uint32_t *out_abi_version,
                                         uint64_t *out_validations,
                                         uint64_t *out_rejections,
                                         uint64_t *out_heap_resets,
                                         uint32_t *out_has_lifted_ko);
void mali_kbase_stub_rt_get_csffw_info(uint32_t *out_loaded,
                                       uint32_t *out_ver_major,
                                       uint32_t *out_ver_minor,
                                       uint32_t *out_glb_groups,
                                       uint32_t *out_csg_streams);
void mali_kbase_stub_rt_get_csf_group_create_stats(uint64_t *out_lifted_ok,
                                                 uint64_t *out_fallbacks);


#ifdef __cplusplus
}
#endif

#endif /* MALI_KBASE_EMU_STUB_INTERNAL_H */
