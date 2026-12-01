#include "mali_icd_internal.h"

#include <cstring>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" uint64_t bionic_mali_open_stub(uint64_t path_addr, uint64_t flags) {
    int fd = mali_kbase_emu_open_direct(reinterpret_cast<const char*>(path_addr), static_cast<int>(flags));
    return (fd >= 0) ? static_cast<uint64_t>(fd) : static_cast<uint64_t>(-1LL);
}
extern "C" uint64_t bionic_mali_close_stub(uint64_t fd) {
    return static_cast<uint64_t>(static_cast<int64_t>(mali_kbase_emu_close_direct(static_cast<int>(fd))));
}
extern "C" uint64_t bionic_mali_kbase_ioctl_stub(uint64_t fd, uint64_t cmd, uint64_t arg_addr) {
    g_icd_kbase_ioctl_calls++;
    int rc = mali_kbase_emu_ioctl_direct(static_cast<int>(fd), static_cast<unsigned long>(cmd), reinterpret_cast<void*>(arg_addr));
    return (rc == 0) ? 0ULL : static_cast<uint64_t>(static_cast<int64_t>(rc));
}
extern "C" uint64_t bionic_mali_mmap_stub(uint64_t addr, uint64_t length, uint64_t prot,
                                          uint64_t flags, uint64_t fd, uint64_t offset) {
    void* p = mali_kbase_emu_mmap_direct(reinterpret_cast<void*>(addr), static_cast<size_t>(length),
                                         static_cast<int>(prot), static_cast<int>(flags),
                                         static_cast<int>(fd), static_cast<off_t>(offset));
    return reinterpret_cast<uint64_t>(p);
}
extern "C" uint64_t bionic_mali_munmap_stub(uint64_t addr, uint64_t length) {
    return static_cast<uint64_t>(static_cast<int64_t>(mali_kbase_emu_munmap_direct(reinterpret_cast<void*>(addr), static_cast<size_t>(length))));
}
extern "C" uint64_t bionic_mali_read_stub(uint64_t fd, uint64_t buf_addr, uint64_t count) {
    return static_cast<uint64_t>(static_cast<int64_t>(mali_kbase_emu_read_direct(static_cast<int>(fd), reinterpret_cast<void*>(buf_addr), static_cast<size_t>(count))));
}
extern "C" uint64_t bionic_mali_poll_stub(uint64_t fds_addr, uint64_t nfds, uint64_t timeout) {
    return static_cast<uint64_t>(static_cast<int64_t>(mali_kbase_emu_poll_direct(reinterpret_cast<void*>(fds_addr), static_cast<unsigned long>(nfds), static_cast<int>(timeout))));
}
namespace {
void writeBionicStat64(void* dst_buf, const struct stat& st) {
    if (!dst_buf) return;
    uint8_t* p = static_cast<uint8_t*>(dst_buf);
    std::memset(p, 0, 128); // AArch64 Bionic struct stat layout is 128 bytes
    auto put64 = [&](size_t off, uint64_t v) { std::memcpy(p + off, &v, 8); };
    auto put32 = [&](size_t off, uint32_t v) { std::memcpy(p + off, &v, 4); };
    put64(0x00, static_cast<uint64_t>(st.st_dev));
    put64(0x08, static_cast<uint64_t>(st.st_ino));
    put32(0x10, static_cast<uint32_t>(st.st_mode));
    put32(0x14, static_cast<uint32_t>(st.st_nlink));
    put32(0x18, static_cast<uint32_t>(st.st_uid));
    put32(0x1c, static_cast<uint32_t>(st.st_gid));
    put64(0x20, static_cast<uint64_t>(st.st_rdev));
    put64(0x30, static_cast<uint64_t>(static_cast<int64_t>(st.st_size)));
    put32(0x38, static_cast<uint32_t>(static_cast<int32_t>(st.st_blksize)));
    put64(0x40, static_cast<uint64_t>(static_cast<int64_t>(st.st_blocks)));
    put64(0x48, static_cast<uint64_t>(static_cast<int64_t>(st.st_atim.tv_sec)));
    put64(0x50, static_cast<uint64_t>(static_cast<int64_t>(st.st_atim.tv_nsec)));
    put64(0x58, static_cast<uint64_t>(static_cast<int64_t>(st.st_mtim.tv_sec)));
    put64(0x60, static_cast<uint64_t>(static_cast<int64_t>(st.st_mtim.tv_nsec)));
    put64(0x68, static_cast<uint64_t>(static_cast<int64_t>(st.st_ctim.tv_sec)));
    put64(0x70, static_cast<uint64_t>(static_cast<int64_t>(st.st_ctim.tv_nsec)));
}
} // namespace
extern "C" uint64_t bionic_mali_fstat_stub(uint64_t fd, uint64_t buf_addr) {
    struct stat st{};
    int rc = mali_kbase_emu_fstat_direct(static_cast<int>(fd), &st);
    if (rc == 0 && buf_addr) {
        writeBionicStat64(reinterpret_cast<void*>(buf_addr), st);
    }
    return (rc == 0) ? 0ULL : static_cast<uint64_t>(-1LL);
}
extern "C" uint64_t bionic_mali_stat_stub(uint64_t path_addr, uint64_t buf_addr) {
    struct stat st{};
    int rc = mali_kbase_emu_stat_direct(reinterpret_cast<const char*>(path_addr), &st);
    if (rc == 0 && buf_addr) {
        writeBionicStat64(reinterpret_cast<void*>(buf_addr), st);
    }
    return (rc == 0) ? 0ULL : static_cast<uint64_t>(-1LL);
}
extern "C" uint64_t bionic_mali_access_stub(uint64_t path_addr, uint64_t mode) {
    int rc = mali_kbase_emu_access_direct(reinterpret_cast<const char*>(path_addr), static_cast<int>(mode));
    return (rc == 0) ? 0ULL : static_cast<uint64_t>(-1LL);
}
extern "C" uint64_t bionic_mali_create_dmabuf_heap_allocator_stub(void) {
    return 0xD1A80F01ULL;
}
extern "C" uint64_t bionic_mali_dmabuf_heap_alloc2_stub(uint64_t alloc, uint64_t heap_name, uint64_t len,
                                                        uint64_t heap_flags, uint64_t fd_flags) {
    (void)alloc;
    (void)heap_name;
    (void)heap_flags;
    (void)fd_flags;
    size_t sz = len ? static_cast<size_t>(len) : 4096U;
    int fd = memfd_create("mali_dmabuf_heap", MFD_CLOEXEC);
    if (fd < 0) return static_cast<uint64_t>(-1LL);
    if (ftruncate(fd, static_cast<off_t>(sz)) != 0) {
        close(fd);
        return static_cast<uint64_t>(-1LL);
    }
    return static_cast<uint64_t>(fd);
}
extern "C" int access(const char* pathname, int mode) noexcept {
    return mali_kbase_emu_access_direct(pathname, mode);
}
