#include "guest_va_arena.hpp"

#include <cerrno>
#include <sys/mman.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

extern "C" {
uint64_t g_mali_guest_driver_base = MALI_GUEST_DRIVER_BASE;
}

namespace mali_bionic {

GuestVaArena::~GuestVaArena() {
    release();
}

GuestVaArena &GuestVaArena::global() {
    static GuestVaArena *s_arena = new GuestVaArena();
    return *s_arena;
}

bool GuestVaArena::reserve(uint64_t preferred_hint, bool update_global_base) {
    std::lock_guard<std::mutex> lk(mu_);
    if (reserved_) return true;

    // 1. Fast path: attempt preferred hint with MAP_FIXED_NOREPLACE (zero relocation delta).
    if (preferred_hint != 0 && (preferred_hint & (kAlignment - 1)) == 0) {
        void *p = ::mmap(reinterpret_cast<void *>(static_cast<uintptr_t>(preferred_hint)),
                         static_cast<size_t>(kArenaSize),
                         PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
                         -1,
                         0);
        if (p != MAP_FAILED) {
            if (reinterpret_cast<uintptr_t>(p) == preferred_hint) {
                base_ = preferred_hint;
                reserved_ = true;
                if (update_global_base) g_mali_guest_driver_base = base_;
                return true;
            }
            // Older kernels that ignore MAP_FIXED_NOREPLACE may return another address.
            ::munmap(p, static_cast<size_t>(kArenaSize));
        }
    }

    // 2. Fallback path: over-reserve by kAlignment, align up to 2 MiB, unmap excess head/tail.
    const size_t raw_size = static_cast<size_t>(kArenaSize + kAlignment);
    void *raw = ::mmap(nullptr,
                       raw_size,
                       PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                       -1,
                       0);
    if (raw == MAP_FAILED) {
        return false;
    }

    const uintptr_t raw_addr = reinterpret_cast<uintptr_t>(raw);
    const uintptr_t aligned = (raw_addr + (kAlignment - 1)) & ~(static_cast<uintptr_t>(kAlignment - 1));
    const size_t head_excess = static_cast<size_t>(aligned - raw_addr);
    const size_t tail_excess = static_cast<size_t>((raw_addr + raw_size) - (aligned + kArenaSize));

    if (head_excess > 0) {
        ::munmap(reinterpret_cast<void *>(raw_addr), head_excess);
    }
    if (tail_excess > 0) {
        ::munmap(reinterpret_cast<void *>(aligned + kArenaSize), tail_excess);
    }

    base_ = static_cast<uint64_t>(aligned);
    reserved_ = true;
    if (update_global_base) g_mali_guest_driver_base = base_;
    return true;
}

void GuestVaArena::release() {
    std::lock_guard<std::mutex> lk(mu_);
    if (!reserved_ || base_ == 0) return;
    ::munmap(reinterpret_cast<void *>(static_cast<uintptr_t>(base_)), static_cast<size_t>(kArenaSize));
    base_ = 0;
    reserved_ = false;
}

} // namespace mali_bionic
