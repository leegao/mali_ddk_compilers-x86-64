#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "kbase_emu_ffi.h"
#include "mali_kbase_emu.h"

static void exercise_profile(enum mali_kbase_emu_profile prof, const char *label) {
    mali_kbase_emu_reset_stats();
    kbase_emu_ffi_reset_stats();
    mali_kbase_emu_set_profile(prof);
    assert(mali_kbase_emu_get_profile() == prof);

    uint64_t fd_u64 = bionic_mali_open_stub((uint64_t)(uintptr_t)"/dev/mali0", O_RDWR);
    int fd = (int)fd_u64;
    assert(fd >= 0);
    assert(mali_kbase_emu_is_emulated_fd(fd));

    struct kbase_ioctl_version_check vc = { .major = 1, .minor = 21 };
    int rc = (int)bionic_mali_kbase_ioctl_stub(
        (uint64_t)fd, (uint64_t)KBASE_IOCTL_VERSION_CHECK, (uint64_t)(uintptr_t)&vc);
    assert(rc == 0);
    assert(vc.major >= 1);

    struct kbase_ioctl_set_flags sf = { .create_flags = 0 };
    rc = (int)bionic_mali_kbase_ioctl_stub(
        (uint64_t)fd, (uint64_t)KBASE_IOCTL_SET_FLAGS, (uint64_t)(uintptr_t)&sf);
    assert(rc == 0);

    struct kbase_ioctl_get_gpuprops gp = { 0 };
    int prop_sz = (int)bionic_mali_kbase_ioctl_stub(
        (uint64_t)fd, (uint64_t)KBASE_IOCTL_GET_GPUPROPS, (uint64_t)(uintptr_t)&gp);
    assert(prop_sz > 0);
    uint8_t *prop_buf = (uint8_t *)calloc(1, (size_t)prop_sz);
    assert(prop_buf != NULL);
    gp.buffer = (uint64_t)(uintptr_t)prop_buf;
    gp.size = (uint32_t)prop_sz;
    int prop_written = (int)bionic_mali_kbase_ioctl_stub(
        (uint64_t)fd, (uint64_t)KBASE_IOCTL_GET_GPUPROPS, (uint64_t)(uintptr_t)&gp);
    assert(prop_written > 0);
    free(prop_buf);

    union kbase_ioctl_mem_alloc ma;
    memset(&ma, 0, sizeof(ma));
    ma.in.va_pages = 4;
    ma.in.commit_pages = 4;
    ma.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR |
                  BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA;
    rc = (int)bionic_mali_kbase_ioctl_stub(
        (uint64_t)fd, (uint64_t)KBASE_IOCTL_MEM_ALLOC, (uint64_t)(uintptr_t)&ma);
    assert(rc == 0);
    assert(ma.out.gpu_va != 0);

    union kbase_ioctl_cs_get_glb_iface glb;
    memset(&glb, 0, sizeof(glb));
    rc = (int)bionic_mali_kbase_ioctl_stub(
        (uint64_t)fd, (uint64_t)KBASE_IOCTL_CS_GET_GLB_IFACE, (uint64_t)(uintptr_t)&glb);
    assert(rc == 0);

    uint64_t alloc_h = bionic_mali_create_dmabuf_heap_allocator_stub();
    assert(alloc_h != 0);
    int dmabuf_fd = (int)bionic_mali_dmabuf_heap_alloc2_stub(
        alloc_h, (uint64_t)(uintptr_t)"system", 8192, O_RDWR | O_CLOEXEC, 0);
    assert(dmabuf_fd >= 0);
    assert(bionic_mali_sync_wait_stub(dmabuf_fd, 100) == 0);
    close(dmabuf_fd);

    assert((int)bionic_mali_close_stub((uint64_t)fd) == 0);

    struct kbase_emu_stats st;
    mali_kbase_emu_get_stats(&st);
    struct kbase_emu_ffi_stats fst;
    kbase_emu_ffi_get_stats(&fst);

    printf("[kbase_emu:%s] ioctls=%u lifted_ko_calls=%u lifted_ko_insns=%llu ffi_ioctls=%llu dmabuf=%llu\n",
           label, st.ioctl_count, st.lifted_ko_calls_executed,
           (unsigned long long)st.lifted_ko_insns_executed,
           (unsigned long long)fst.ioctl_calls,
           (unsigned long long)fst.dmabuf_alloc_calls);
    assert(st.ioctl_count >= 5);
    assert(st.lifted_ko_calls_executed > 0);
    assert(st.lifted_ko_insns_executed > 0);
    assert(fst.open_calls == 1 && fst.close_calls == 1 && fst.ioctl_calls >= 5);
    assert(fst.dmabuf_alloc_calls == 1 && fst.sync_wait_calls == 1);
}

int main(void) {
    exercise_profile(MALI_EMU_PROFILE_MT6878_R44, "mt6878_r44p1");
    exercise_profile(MALI_EMU_PROFILE_HUSKY_R54, "husky_r54p1");
    printf("test_kbase_emu: PASS\n");
    return 0;
}
