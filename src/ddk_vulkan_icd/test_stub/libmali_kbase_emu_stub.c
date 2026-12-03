/*
 * Pure C11 `MaliKbaseBackendOps` ABI entrypoint layer for `libmali_kbase_emu_stub.so`.
 *
 * All runtime state, lifted `mali_kbase_husky_r54p1.ko` invocation, kernel shims,
 * CSF ring execution, and `mali_csffw.bin` metadata handling live in
 * `mali_kbase_emu_stub_runtime.cpp`.
 */
#include "mali_kbase_backend_abi.h"
#include "mali_kbase_emu_stub_internal.h"

int mali_kbase_backend_open(const char *path, int flags, unsigned int mode) {
    return mali_kbase_stub_rt_open(path, flags, mode);
}

int mali_kbase_backend_close(int fd) {
    return mali_kbase_stub_rt_close(fd);
}

int mali_kbase_backend_ioctl(int fd, unsigned long req, void *arg) {
    return mali_kbase_stub_rt_ioctl(fd, req, arg);
}

void *mali_kbase_backend_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off) {
    return mali_kbase_stub_rt_mmap(addr, len, prot, flags, fd, off);
}

int mali_kbase_backend_munmap(void *addr, size_t len) {
    return mali_kbase_stub_rt_munmap(addr, len);
}

int mali_kbase_backend_poll(void *fds_ptr, unsigned long nfds, int timeout_ms) {
    return mali_kbase_stub_rt_poll(fds_ptr, nfds, timeout_ms);
}

int64_t mali_kbase_backend_read(int fd, void *buf, size_t count) {
    return mali_kbase_stub_rt_read(fd, buf, count);
}

uint64_t mali_kbase_backend_dmabuf_create(void) {
    return mali_kbase_stub_rt_dmabuf_create();
}

int mali_kbase_backend_dmabuf_alloc(uint64_t allocator, const char *heap, size_t len,
                                    unsigned int fd_flags, uint64_t heap_flags) {
    return mali_kbase_stub_rt_dmabuf_alloc(allocator, heap, len, fd_flags, heap_flags);
}

int mali_kbase_backend_sync_wait(int fd, int timeout_ms) {
    return mali_kbase_stub_rt_sync_wait(fd, timeout_ms);
}

int mali_kbase_backend_sync_merge(const char *name, int fd1, int fd2) {
    return mali_kbase_stub_rt_sync_merge(name, fd1, fd2);
}

void mali_kbase_backend_get_stats(MaliKbaseBackendStats *out_stats) {
    mali_kbase_stub_rt_get_stats(out_stats);
}

void mali_kbase_backend_reset_stats(void) {
    mali_kbase_stub_rt_reset_stats();
}

static int mali_kbase_backend_is_mali_fd(int fd) {
    return mali_kbase_stub_rt_is_mali_fd(fd);
}

static int mali_kbase_backend_fstat_mali(int fd, void *statbuf) {
    return mali_kbase_stub_rt_fstat_mali(fd, statbuf);
}

static int mali_kbase_backend_stat_mali(const char *path, void *statbuf) {
    return mali_kbase_stub_rt_stat_mali(path, statbuf);
}

static int mali_kbase_backend_access_mali(const char *path, int mode) {
    return mali_kbase_stub_rt_access_mali(path, mode);
}

static const MaliKbaseBackendOps g_stub_ops = {
    .abi_version = MALI_KBASE_BACKEND_ABI_VERSION,
    .backend_name = "libmali_kbase_emu_stub (lifted husky_r54p1 + CSF)",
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
    .is_mali_fd = mali_kbase_backend_is_mali_fd,
    .fstat_mali = mali_kbase_backend_fstat_mali,
    .stat_mali = mali_kbase_backend_stat_mali,
    .access_mali = mali_kbase_backend_access_mali,
};

const MaliKbaseBackendOps *mali_kbase_backend_default_ops(void) {
    return &g_stub_ops;
}

void mali_kbase_stub_get_csf_ring_stats(uint64_t *out_non_empty_kicks,
                                        uint64_t *out_last_nonzero_bytes) {
    mali_kbase_stub_rt_get_csf_ring_stats(out_non_empty_kicks, out_last_nonzero_bytes);
}

void mali_kbase_stub_get_csf_opcode_stats(uint64_t *out_nonzero_words,
                                          uint64_t *out_move48_ops,
                                          uint64_t *out_call_ops,
                                          uint64_t *out_run_compute_ops,
                                          uint64_t *out_flush_cache_ops,
                                          uint64_t *out_sync_ops) {
    mali_kbase_stub_rt_get_csf_opcode_stats(out_nonzero_words, out_move48_ops, out_call_ops,
                                            out_run_compute_ops, out_flush_cache_ops, out_sync_ops);
}

void mali_kbase_stub_set_gpu_run_hook(MaliCsfGpuRunHookFn fn, void *user_data) {
    mali_kbase_stub_rt_set_gpu_run_hook(fn, user_data);
}

void mali_kbase_stub_get_csf_graphics_stats(uint64_t *out_run_idvs_ops,
                                            uint64_t *out_run_fragment_ops,
                                            uint64_t *out_run_fullscreen_ops,
                                            uint64_t *out_run_compute_indirect_ops,
                                            uint64_t *out_events_pushed,
                                            uint64_t *out_events_read) {
    mali_kbase_stub_rt_get_csf_graphics_stats(out_run_idvs_ops, out_run_fragment_ops,
                                              out_run_fullscreen_ops, out_run_compute_indirect_ops,
                                              out_events_pushed, out_events_read);
}

void mali_kbase_stub_get_ko_abi_stats(uint32_t *out_abi_version,
                                      uint64_t *out_validations,
                                      uint64_t *out_rejections,
                                      uint64_t *out_heap_resets,
                                      uint32_t *out_has_lifted_ko) {
    mali_kbase_stub_rt_get_ko_abi_stats(out_abi_version, out_validations, out_rejections,
                                        out_heap_resets, out_has_lifted_ko);
}

void mali_kbase_stub_get_csffw_info(uint32_t *out_loaded,
                                    uint32_t *out_ver_major,
                                    uint32_t *out_ver_minor,
                                    uint32_t *out_glb_groups,
                                    uint32_t *out_csg_streams) {
    mali_kbase_stub_rt_get_csffw_info(out_loaded, out_ver_major, out_ver_minor,
                                      out_glb_groups, out_csg_streams);
}

void mali_kbase_stub_get_csf_group_create_stats(uint64_t *out_lifted_ok,
                                                uint64_t *out_fallbacks) {
    mali_kbase_stub_rt_get_csf_group_create_stats(out_lifted_ok, out_fallbacks);
}

extern void mali_kbase_stub_rt_get_lifted_ioctl_router_stats(uint64_t *out_lifted_ok, uint64_t *out_fallbacks);

void mali_kbase_stub_get_lifted_ioctl_router_stats(uint64_t *out_lifted_ok,
                                                   uint64_t *out_fallbacks) {
    mali_kbase_stub_rt_get_lifted_ioctl_router_stats(out_lifted_ok, out_fallbacks);
}
