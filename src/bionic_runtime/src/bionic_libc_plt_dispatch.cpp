#include "mali_bionic_runtime_abi.h"
#include "guest_memory_map.h"
#include "mali_kbase_backend_abi.h"
#include "bionic_stub_dsl.hpp"
#include "bionic_libcxx_string.hpp"
#include "bionic_host_callbacks.hpp"
#include "guest_vfs_bridge.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <semaphore.h>
#include <string>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <dirent.h>
#include <cmath>
#include <ctime>
#include <pwd.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <unordered_map>

extern "C" {

/** Unified guest heap allocator hooks dispatching through BionicRuntimeBindings. */
__attribute__((weak)) uint64_t __mali_guest_malloc(uint64_t size) {
    const size_t req = size ? static_cast<size_t>(size) : 16U;
    const auto &ops = mali_bionic::currentRuntimeBindings().allocator;
    if (ops.alloc) {
        return ops.alloc(req, 16U);
    }
    void *p = std::calloc(1, req);
    return reinterpret_cast<uint64_t>(p);
}

__attribute__((weak)) uint64_t __mali_guest_calloc(uint64_t n, uint64_t size) {
    const size_t cnt = n ? static_cast<size_t>(n) : 1U;
    const size_t elem = size ? static_cast<size_t>(size) : 1U;
    const size_t total = cnt * elem;
    const auto &ops = mali_bionic::currentRuntimeBindings().allocator;
    if (ops.alloc) {
        uint64_t p = ops.alloc(total ? total : 16U, 16U);
        if (p && total > 0) {
            std::memset(reinterpret_cast<void *>(p), 0, total);
        }
        return p;
    }
    void *p = std::calloc(cnt, elem);
    return reinterpret_cast<uint64_t>(p);
}

__attribute__((weak)) uint64_t __mali_guest_aligned_alloc(uint64_t size, uint64_t align) {
    const size_t req = size ? static_cast<size_t>(size) : 16U;
    const size_t a = align < sizeof(void *) ? sizeof(void *) : static_cast<size_t>(align);
    const auto &ops = mali_bionic::currentRuntimeBindings().allocator;
    if (ops.alloc) {
        return ops.alloc(req, a);
    }
    void *p = nullptr;
    if (posix_memalign(&p, a, req) == 0 && p) {
        std::memset(p, 0, req);
    }
    return reinterpret_cast<uint64_t>(p);
}

__attribute__((weak)) uint64_t __mali_guest_realloc(uint64_t ptr, uint64_t size) {
    const size_t req = size ? static_cast<size_t>(size) : 16U;
    if (ptr >= mali_bionic::mem::kGuestDriverBase && ptr < mali_bionic::mem::kGuestPltBase) {
        const size_t max_avail = static_cast<size_t>(mali_bionic::mem::kGuestPltBase - ptr);
        const size_t copy_len = req < max_avail ? req : max_avail;
        std::fprintf(stderr,
                     "[mali_bionic] WARNING: __mali_guest_realloc(0x%" PRIx64 ", size=%zu) on guest-image pointer; "
                     "allocating fresh buffer and copying %zu bytes\n",
                     ptr, req, copy_len);
        uint64_t dst = __mali_guest_malloc(req);
        if (dst && copy_len > 0) {
            std::memcpy(reinterpret_cast<void *>(dst), reinterpret_cast<const void *>(ptr), copy_len);
        }
        return dst;
    }
    const auto &ops = mali_bionic::currentRuntimeBindings().allocator;
    if (ops.realloc && (ptr == 0 || (ops.owns && ops.owns(ptr)))) {
        return ops.realloc(ptr, req);
    }
    void *p = std::realloc(reinterpret_cast<void *>(ptr), req);
    return reinterpret_cast<uint64_t>(p);
}

__attribute__((weak)) void __mali_guest_free(uint64_t ptr) {
    const auto &ops = mali_bionic::currentRuntimeBindings().allocator;
    if (ops.owns && ops.free && ops.owns(ptr)) {
        ops.free(ptr);
        return;
    }
    if (ptr >= 0x10000ULL && (ptr < mali_bionic::mem::kGuestDriverBase || ptr >= mali_bionic::mem::kGuestPltBase)) {
        std::free(reinterpret_cast<void *>(ptr));
    }
}

/** Optional guest callback dispatcher (used by `qsort`/`bsearch` comparators). */
__attribute__((weak)) bool mali_bionic_invoke_guest_va(AOTCPUState *cpu, uint64_t target_va) {
    const auto invoke = mali_bionic::currentRuntimeBindings().invoke_guest_va;
    if (invoke) {
        return invoke(cpu, target_va);
    }
    return false;
}

} // extern "C"

namespace {

constexpr uint64_t kSentinelLr = 0xdeadbeefcafebabeULL;

std::atomic<const MaliKbaseBackendOps *> g_kbase_hooks{nullptr};

bool isValidGuestPtr(uint64_t addr) {
    return addr >= 0x10000ULL && addr < 0x0000800000000000ULL;
}

bool isMaliFd(const MaliKbaseBackendOps *hooks, int fd) {
    if (hooks && hooks->is_mali_fd) return hooks->is_mali_fd(fd) != 0;
    return fd >= 10000;
}

struct GuestAapcs64VaList {
    uint64_t stack;
    uint64_t gr_top;
    uint64_t vr_top;
    int32_t gr_offs;
    int32_t vr_offs;

    uint64_t nextGpr() {
        if (gr_offs < 0) {
            uint64_t addr = gr_top + static_cast<int64_t>(gr_offs);
            gr_offs += 8;
            return isValidGuestPtr(addr) ? *reinterpret_cast<const uint64_t *>(addr) : 0ULL;
        }
        uint64_t addr = stack;
        stack += 8;
        return isValidGuestPtr(addr) ? *reinterpret_cast<const uint64_t *>(addr) : 0ULL;
    }

    double nextFp() {
        if (vr_offs < 0) {
            uint64_t addr = vr_top + static_cast<int64_t>(vr_offs);
            vr_offs += 16;
            return isValidGuestPtr(addr) ? *reinterpret_cast<const double *>(addr) : 0.0;
        }
        uint64_t addr = stack;
        stack += 8;
        return isValidGuestPtr(addr) ? *reinterpret_cast<const double *>(addr) : 0.0;
    }
};

template <typename NextGpr, typename NextFp>
size_t formatAapcs64Core(char *dst, size_t maxlen, const char *fmt,
                         NextGpr &&next_gpr, NextFp &&next_fp) {
    if (!fmt) {
        if (dst && maxlen > 0 && isValidGuestPtr(reinterpret_cast<uint64_t>(dst))) dst[0] = '\0';
        return 0;
    }
    std::string out;
    out.reserve(256);
    const char *p = fmt;
    while (*p) {
        if (*p != '%') {
            out.push_back(*p++);
            continue;
        }
        const char *start = p++;
        if (*p == '%') {
            out.push_back('%');
            p++;
            continue;
        }
        while (*p && std::strchr("-+ #0", *p)) p++;
        bool has_dyn_w = false, has_dyn_p = false;
        int dyn_w = 0, dyn_p = 0;
        if (*p == '*') {
            has_dyn_w = true;
            dyn_w = static_cast<int>(next_gpr());
            p++;
        } else {
            while (*p >= '0' && *p <= '9') p++;
        }
        if (*p == '.') {
            p++;
            if (*p == '*') {
                has_dyn_p = true;
                dyn_p = static_cast<int>(next_gpr());
                p++;
            } else {
                while (*p >= '0' && *p <= '9') p++;
            }
        }
        while (*p && std::strchr("hljztL", *p)) p++;
        char spec = *p ? *p++ : '\0';
        std::string subfmt(start, static_cast<size_t>(p - start));
        char buf[1024];

        auto emit_str = [&](const char *s) {
            const char *safe = (s && isValidGuestPtr(reinterpret_cast<uint64_t>(s))) ? s : "(null)";
            int n = 0;
            if (has_dyn_w && has_dyn_p) n = std::snprintf(buf, sizeof(buf), subfmt.c_str(), dyn_w, dyn_p, safe);
            else if (has_dyn_w) n = std::snprintf(buf, sizeof(buf), subfmt.c_str(), dyn_w, safe);
            else if (has_dyn_p) n = std::snprintf(buf, sizeof(buf), subfmt.c_str(), dyn_p, safe);
            else n = std::snprintf(buf, sizeof(buf), subfmt.c_str(), safe);
            if (n > 0) out.append(buf, std::min<size_t>(static_cast<size_t>(n), sizeof(buf) - 1));
        };
        auto emit_int = [&](uint64_t v) {
            int n = 0;
            if (has_dyn_w && has_dyn_p) n = std::snprintf(buf, sizeof(buf), subfmt.c_str(), dyn_w, dyn_p, v);
            else if (has_dyn_w) n = std::snprintf(buf, sizeof(buf), subfmt.c_str(), dyn_w, v);
            else if (has_dyn_p) n = std::snprintf(buf, sizeof(buf), subfmt.c_str(), dyn_p, v);
            else n = std::snprintf(buf, sizeof(buf), subfmt.c_str(), v);
            if (n > 0) out.append(buf, std::min<size_t>(static_cast<size_t>(n), sizeof(buf) - 1));
        };
        auto emit_fp = [&](double d) {
            int n = 0;
            if (has_dyn_w && has_dyn_p) n = std::snprintf(buf, sizeof(buf), subfmt.c_str(), dyn_w, dyn_p, d);
            else if (has_dyn_w) n = std::snprintf(buf, sizeof(buf), subfmt.c_str(), dyn_w, d);
            else if (has_dyn_p) n = std::snprintf(buf, sizeof(buf), subfmt.c_str(), dyn_p, d);
            else n = std::snprintf(buf, sizeof(buf), subfmt.c_str(), d);
            if (n > 0) out.append(buf, std::min<size_t>(static_cast<size_t>(n), sizeof(buf) - 1));
        };

        switch (spec) {
            case 's': emit_str(reinterpret_cast<const char *>(next_gpr())); break;
            case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p': case 'c':
                emit_int(next_gpr());
                break;
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
                emit_fp(next_fp());
                break;
            default:
                out += subfmt;
                break;
        }
    }
    if (dst && maxlen > 0 && isValidGuestPtr(reinterpret_cast<uint64_t>(dst))) {
        size_t copy_len = std::min<size_t>(maxlen - 1, out.size());
        std::memcpy(dst, out.data(), copy_len);
        dst[copy_len] = '\0';
    }
    return out.size();
}

void writeDefaultMaliCharStat(uint8_t *st) {
    std::memset(st, 0, 128);
    uint32_t mode = static_cast<uint32_t>(S_IFCHR | 0666);
    uint32_t nlink = 1U;
    uint64_t rdev = (10ULL << 8);
    std::memcpy(st + 16, &mode, sizeof(mode));
    std::memcpy(st + 20, &nlink, sizeof(nlink));
    std::memcpy(st + 40, &rdev, sizeof(rdev));
}

// Memory & heap handlers
void stub_malloc(AOTCPUState *cpu) {
    cpu->x[0] = __mali_guest_malloc(cpu->x[0]);
}
void stub_aligned_new(AOTCPUState *cpu) {
    cpu->x[0] = __mali_guest_aligned_alloc(cpu->x[0], cpu->x[1]);
}
void stub_free(AOTCPUState *cpu) { __mali_guest_free(cpu->x[0]); }
void stub_calloc(AOTCPUState *cpu) {
    cpu->x[0] = __mali_guest_calloc(cpu->x[0], cpu->x[1]);
}
void stub_realloc(AOTCPUState *cpu) { cpu->x[0] = __mali_guest_realloc(cpu->x[0], cpu->x[1]); }
void stub_posix_memalign(AOTCPUState *cpu) {
    void **out = reinterpret_cast<void **>(cpu->x[0]);
    size_t align = static_cast<size_t>(cpu->x[1]);
    size_t sz = static_cast<size_t>(cpu->x[2]);
    if (align < sizeof(void *)) align = sizeof(void *);
    int rc = out ? posix_memalign(out, align, sz ? sz : 16U) : EINVAL;
    if (rc == 0 && out && *out) std::memset(*out, 0, sz ? sz : 16U);
    cpu->x[0] = static_cast<uint64_t>(rc);
}

// String & memory operations
void stub_strcpy(AOTCPUState *cpu) {
    if (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1]))
        std::strcpy(reinterpret_cast<char *>(cpu->x[0]), reinterpret_cast<const char *>(cpu->x[1]));
}
void stub_strncpy(AOTCPUState *cpu) {
    size_t n = static_cast<size_t>(cpu->x[2]);
    if (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1]) && n)
        std::strncpy(reinterpret_cast<char *>(cpu->x[0]), reinterpret_cast<const char *>(cpu->x[1]), n);
}
void stub_strstr(AOTCPUState *cpu) {
    const char *r = (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1]))
        ? std::strstr(reinterpret_cast<const char *>(cpu->x[0]), reinterpret_cast<const char *>(cpu->x[1]))
        : nullptr;
    cpu->x[0] = reinterpret_cast<uint64_t>(r);
}
void stub_strchr(AOTCPUState *cpu) {
    const char *r = isValidGuestPtr(cpu->x[0])
        ? std::strchr(reinterpret_cast<const char *>(cpu->x[0]), static_cast<int>(cpu->x[1]))
        : nullptr;
    cpu->x[0] = reinterpret_cast<uint64_t>(r);
}
void stub_memchr(AOTCPUState *cpu) {
    const void *r = isValidGuestPtr(cpu->x[0])
        ? std::memchr(reinterpret_cast<const void *>(cpu->x[0]), static_cast<int>(cpu->x[1]), static_cast<size_t>(cpu->x[2]))
        : nullptr;
    cpu->x[0] = reinterpret_cast<uint64_t>(r);
}
void stub_memcpy(AOTCPUState *cpu) {
    size_t n = static_cast<size_t>(cpu->x[2]);
    if (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1]) && n)
        std::memcpy(reinterpret_cast<void *>(cpu->x[0]), reinterpret_cast<const void *>(cpu->x[1]), n);
}
void stub_memmove(AOTCPUState *cpu) {
    size_t n = static_cast<size_t>(cpu->x[2]);
    if (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1]) && n)
        std::memmove(reinterpret_cast<void *>(cpu->x[0]), reinterpret_cast<const void *>(cpu->x[1]), n);
}
void stub_memset(AOTCPUState *cpu) {
    size_t n = static_cast<size_t>(cpu->x[2]);
    if (isValidGuestPtr(cpu->x[0]) && n)
        std::memset(reinterpret_cast<void *>(cpu->x[0]), static_cast<int>(cpu->x[1]), n);
}
void stub_memcmp(AOTCPUState *cpu) {
    int r = (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1]))
        ? std::memcmp(reinterpret_cast<const void *>(cpu->x[0]), reinterpret_cast<const void *>(cpu->x[1]), static_cast<size_t>(cpu->x[2]))
        : 0;
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
void stub_strlen(AOTCPUState *cpu) {
    const char *s = reinterpret_cast<const char *>(cpu->x[0]);
    cpu->x[0] = (s && reinterpret_cast<uintptr_t>(s) >= 0x1000000ULL) ? static_cast<uint64_t>(std::strlen(s)) : 0ULL;
}
void stub_strnlen(AOTCPUState *cpu) {
    cpu->x[0] = isValidGuestPtr(cpu->x[0])
        ? static_cast<uint64_t>(::strnlen(reinterpret_cast<const char *>(cpu->x[0]), static_cast<size_t>(cpu->x[1])))
        : 0ULL;
}
void stub_strcmp(AOTCPUState *cpu) {
    const char *a = reinterpret_cast<const char *>(cpu->x[0]);
    const char *b = reinterpret_cast<const char *>(cpu->x[1]);
    int r = (a && b && reinterpret_cast<uintptr_t>(a) >= 0x1000000ULL && reinterpret_cast<uintptr_t>(b) >= 0x1000000ULL)
        ? std::strcmp(a, b) : 0;
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
void stub_strncmp(AOTCPUState *cpu) {
    const char *a = reinterpret_cast<const char *>(cpu->x[0]);
    const char *b = reinterpret_cast<const char *>(cpu->x[1]);
    int r = (a && b && reinterpret_cast<uintptr_t>(a) >= 0x1000000ULL && reinterpret_cast<uintptr_t>(b) >= 0x1000000ULL)
        ? std::strncmp(a, b, static_cast<size_t>(cpu->x[2])) : 0;
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
void stub_strtok_r(AOTCPUState *cpu) {
    char *str = isValidGuestPtr(cpu->x[0]) ? reinterpret_cast<char *>(cpu->x[0]) : nullptr;
    const char *delim = isValidGuestPtr(cpu->x[1]) ? reinterpret_cast<const char *>(cpu->x[1]) : "";
    char **saveptr = isValidGuestPtr(cpu->x[2]) ? reinterpret_cast<char **>(cpu->x[2]) : nullptr;
    cpu->x[0] = reinterpret_cast<uint64_t>(saveptr ? ::strtok_r(str, delim, saveptr) : nullptr);
}
void stub_wmemchr(AOTCPUState *cpu) {
    const wchar_t *r = isValidGuestPtr(cpu->x[0])
        ? std::wmemchr(reinterpret_cast<const wchar_t *>(cpu->x[0]), static_cast<wchar_t>(static_cast<int32_t>(cpu->x[1])), static_cast<size_t>(cpu->x[2]))
        : nullptr;
    cpu->x[0] = reinterpret_cast<uint64_t>(r);
}
void stub_wmemcpy(AOTCPUState *cpu) {
    size_t n = static_cast<size_t>(cpu->x[2]);
    if (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1]) && n)
        std::wmemcpy(reinterpret_cast<wchar_t *>(cpu->x[0]), reinterpret_cast<const wchar_t *>(cpu->x[1]), n);
}
void stub_wmemmove(AOTCPUState *cpu) {
    size_t n = static_cast<size_t>(cpu->x[2]);
    if (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1]) && n)
        std::wmemmove(reinterpret_cast<wchar_t *>(cpu->x[0]), reinterpret_cast<const wchar_t *>(cpu->x[1]), n);
}
void stub_wmemset(AOTCPUState *cpu) {
    size_t n = static_cast<size_t>(cpu->x[2]);
    if (isValidGuestPtr(cpu->x[0]) && n)
        std::wmemset(reinterpret_cast<wchar_t *>(cpu->x[0]), static_cast<wchar_t>(static_cast<int32_t>(cpu->x[1])), n);
}

// Formatting & numeric conversion
void stub_vsnprintf(AOTCPUState *cpu) {
    const char *fmt = isValidGuestPtr(cpu->x[2]) ? reinterpret_cast<const char *>(cpu->x[2]) : nullptr;
    const void *ap = isValidGuestPtr(cpu->x[3]) ? reinterpret_cast<const void *>(cpu->x[3]) : nullptr;
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_format_aapcs64_vsnprintf(
        reinterpret_cast<char *>(cpu->x[0]), static_cast<size_t>(cpu->x[1]), fmt, ap));
}
void stub_vsnprintf_chk(AOTCPUState *cpu) {
    const char *fmt = isValidGuestPtr(cpu->x[4]) ? reinterpret_cast<const char *>(cpu->x[4]) : nullptr;
    const void *ap = isValidGuestPtr(cpu->x[5]) ? reinterpret_cast<const void *>(cpu->x[5]) : nullptr;
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_format_aapcs64_vsnprintf(
        reinterpret_cast<char *>(cpu->x[0]), static_cast<size_t>(cpu->x[1]), fmt, ap));
}
void stub_snprintf_impl(AOTCPUState *cpu, bool is_chk) {
    char *dst = reinterpret_cast<char *>(cpu->x[0]);
    size_t sz = static_cast<size_t>(cpu->x[1]);
    uint64_t fmt_va = is_chk ? cpu->x[4] : cpu->x[2];
    const char *fmt = isValidGuestPtr(fmt_va) ? reinterpret_cast<const char *>(fmt_va) : nullptr;
    int gpr_idx = is_chk ? 5 : 3;
    int fp_idx = 0;
    uint64_t sp_cursor = cpu->sp;
    auto next_gpr = [&]() -> uint64_t {
        if (gpr_idx < 8) return cpu->x[gpr_idx++];
        uint64_t addr = sp_cursor;
        sp_cursor += 8;
        return isValidGuestPtr(addr) ? *reinterpret_cast<const uint64_t *>(addr) : 0ULL;
    };
    auto next_fp = [&]() -> double {
        if (fp_idx < 8) {
            double d = 0.0;
            std::memcpy(&d, &cpu->v[fp_idx++], sizeof(d));
            return d;
        }
        uint64_t addr = sp_cursor;
        sp_cursor += 8;
        return isValidGuestPtr(addr) ? *reinterpret_cast<const double *>(addr) : 0.0;
    };
    cpu->x[0] = static_cast<uint64_t>(formatAapcs64Core(dst, sz, fmt, next_gpr, next_fp));
}
void stub_snprintf(AOTCPUState *cpu) { stub_snprintf_impl(cpu, false); }
void stub_snprintf_chk(AOTCPUState *cpu) { stub_snprintf_impl(cpu, true); }

void stub_strtoull(AOTCPUState *cpu) {
    const char *s = reinterpret_cast<const char *>(cpu->x[0]);
    char **endp = reinterpret_cast<char **>(cpu->x[1]);
    char *local_end = nullptr;
    unsigned long long v = (s && isValidGuestPtr(cpu->x[0])) ? std::strtoull(s, &local_end, static_cast<int>(cpu->x[2])) : 0ULL;
    if (endp && isValidGuestPtr(cpu->x[1])) *endp = local_end;
    cpu->x[0] = static_cast<uint64_t>(v);
}
void stub_strtoll(AOTCPUState *cpu) {
    const char *s = reinterpret_cast<const char *>(cpu->x[0]);
    char **endp = reinterpret_cast<char **>(cpu->x[1]);
    char *local_end = nullptr;
    long long v = (s && isValidGuestPtr(cpu->x[0])) ? std::strtoll(s, &local_end, static_cast<int>(cpu->x[2])) : 0LL;
    if (endp && isValidGuestPtr(cpu->x[1])) *endp = local_end;
    cpu->x[0] = static_cast<uint64_t>(v);
}
void stub_strtod(AOTCPUState *cpu) {
    const char *s = reinterpret_cast<const char *>(cpu->x[0]);
    char **endp = reinterpret_cast<char **>(cpu->x[1]);
    char *local_end = nullptr;
    double v = (s && isValidGuestPtr(cpu->x[0])) ? std::strtod(s, &local_end) : 0.0;
    if (endp && isValidGuestPtr(cpu->x[1])) *endp = local_end;
    std::memcpy(&cpu->v[0], &v, sizeof(v));
}
void stub_strtof(AOTCPUState *cpu) {
    const char *s = reinterpret_cast<const char *>(cpu->x[0]);
    char **endp = reinterpret_cast<char **>(cpu->x[1]);
    char *local_end = nullptr;
    float v = (s && isValidGuestPtr(cpu->x[0])) ? std::strtof(s, &local_end) : 0.0f;
    if (endp && isValidGuestPtr(cpu->x[1])) *endp = local_end;
    std::memcpy(&cpu->v[0], &v, sizeof(v));
}
void stub_div(AOTCPUState *cpu) {
    int n = static_cast<int>(static_cast<int32_t>(cpu->x[0]));
    int d = static_cast<int>(static_cast<int32_t>(cpu->x[1]));
    uint32_t q = d ? static_cast<uint32_t>(n / d) : 0U;
    uint32_t r = d ? static_cast<uint32_t>(n % d) : 0U;
    cpu->x[0] = static_cast<uint64_t>(q) | (static_cast<uint64_t>(r) << 32);
}

// POSIX, Mali device I/O & sync

static bool isMaliDeviceNodePath(const char *path) {
    if (!path) return false;
    return std::strncmp(path, "/dev/mali", 9) == 0;
}

static_assert(offsetof(struct dirent, d_ino) == 0, "AArch64 Bionic dirent.d_ino offset");
static_assert(offsetof(struct dirent, d_off) == 8, "AArch64 Bionic dirent.d_off offset");
static_assert(offsetof(struct dirent, d_reclen) == 16, "AArch64 Bionic dirent.d_reclen offset");
static_assert(offsetof(struct dirent, d_type) == 18, "AArch64 Bionic dirent.d_type offset");
static_assert(offsetof(struct dirent, d_name) == 19, "AArch64 Bionic dirent.d_name offset");

void stub_open_impl(AOTCPUState *cpu, bool is_openat) {
    const char *path = reinterpret_cast<const char *>(is_openat ? cpu->x[1] : cpu->x[0]);
    int flags = static_cast<int>(is_openat ? cpu->x[2] : cpu->x[1]);
    unsigned int mode = static_cast<unsigned int>(is_openat ? cpu->x[3] : cpu->x[2]);
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    if (path && isValidGuestPtr(reinterpret_cast<uint64_t>(path)) && isMaliDeviceNodePath(path)) {
        if (hooks && hooks->open_mali) {
            cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(hooks->open_mali(path, flags, mode)));
            return;
        }
    }
    int fd = -1;
    if (path && isValidGuestPtr(reinterpret_cast<uint64_t>(path))) {
        fd = mali_bionic::vfs::GuestVfsBridge::instance().openResolved(path, flags, mode, static_cast<int>(cpu->x[0]), is_openat);
    }
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(fd));
}
void stub_open(AOTCPUState *cpu) { stub_open_impl(cpu, false); }
void stub_openat(AOTCPUState *cpu) { stub_open_impl(cpu, true); }

void stub_close(AOTCPUState *cpu) {
    int fd = static_cast<int>(cpu->x[0]);
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    if (isMaliFd(hooks, fd) && hooks && hooks->close_mali) {
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(hooks->close_mali(fd)));
        return;
    }
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(::close(fd)));
}
void stub_ioctl(AOTCPUState *cpu) {
    int fd = static_cast<int>(cpu->x[0]);
    unsigned long req = static_cast<unsigned long>(cpu->x[1]);
    void *arg = reinterpret_cast<void *>(cpu->x[2]);
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    if (isMaliFd(hooks, fd) && hooks && hooks->ioctl_mali) {
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(hooks->ioctl_mali(fd, req, arg)));
        return;
    }
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(::ioctl(fd, req, arg)));
}
void stub_mmap(AOTCPUState *cpu) {
    void *addr = reinterpret_cast<void *>(cpu->x[0]);
    size_t len = static_cast<size_t>(cpu->x[1]);
    int prot = static_cast<int>(cpu->x[2]);
    int flags = static_cast<int>(cpu->x[3]);
    int fd = static_cast<int>(cpu->x[4]);
    int64_t off = static_cast<int64_t>(cpu->x[5]);
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    if (isMaliFd(hooks, fd) && hooks && hooks->mmap_mali) {
        cpu->x[0] = reinterpret_cast<uint64_t>(hooks->mmap_mali(addr, len, prot, flags, fd, off));
        return;
    }
    cpu->x[0] = reinterpret_cast<uint64_t>(::mmap(addr, len, prot, flags, fd, static_cast<off_t>(off)));
}
void stub_munmap(AOTCPUState *cpu) {
    void *addr = reinterpret_cast<void *>(cpu->x[0]);
    size_t len = static_cast<size_t>(cpu->x[1]);
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    if (hooks && hooks->munmap_mali) {
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(hooks->munmap_mali(addr, len)));
        return;
    }
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(::munmap(addr, len)));
}
void stub_read(AOTCPUState *cpu) {
    int fd = static_cast<int>(cpu->x[0]);
    void *buf = reinterpret_cast<void *>(cpu->x[1]);
    size_t cnt = static_cast<size_t>(cpu->x[2]);
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    if (isMaliFd(hooks, fd) && hooks && hooks->read_mali) {
        int64_t r = isValidGuestPtr(cpu->x[1]) ? hooks->read_mali(fd, buf, cnt) : -1;
        cpu->x[0] = static_cast<uint64_t>(r);
        return;
    }
    ssize_t r = (isValidGuestPtr(cpu->x[1]) && fd >= 0 && !isMaliFd(hooks, fd)) ? ::read(fd, buf, cnt) : 0;
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
void stub_write(AOTCPUState *cpu) {
    int fd = static_cast<int>(cpu->x[0]);
    const void *buf = reinterpret_cast<const void *>(cpu->x[1]);
    size_t cnt = static_cast<size_t>(cpu->x[2]);
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    ssize_t r = (isValidGuestPtr(cpu->x[1]) && fd >= 0 && !isMaliFd(hooks, fd)) ? ::write(fd, buf, cnt) : static_cast<ssize_t>(cnt);
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
void stub_poll_impl(AOTCPUState *cpu, bool is_ppoll) {
    auto *fds = reinterpret_cast<struct pollfd *>(cpu->x[0]);
    nfds_t nfds = static_cast<nfds_t>(cpu->x[1]);
    int timeout_ms = 1;
    if (!is_ppoll) {
        timeout_ms = static_cast<int>(cpu->x[2]);
    } else if (isValidGuestPtr(cpu->x[2])) {
        const auto *ts = reinterpret_cast<const struct timespec *>(cpu->x[2]);
        timeout_ms = static_cast<int>(ts->tv_sec * 1000 + ts->tv_nsec / 1000000);
    }
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    if (fds && isValidGuestPtr(cpu->x[0]) && nfds > 0 && nfds <= 64) {
        bool has_mali_fd = false;
        for (nfds_t i = 0; i < nfds; ++i) {
            if (isMaliFd(hooks, fds[i].fd)) { has_mali_fd = true; break; }
        }
        if (has_mali_fd && hooks && hooks->poll_mali) {
            int r = hooks->poll_mali(fds, static_cast<unsigned long>(nfds), timeout_ms);
            cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
            return;
        }
        if (timeout_ms < 0 || timeout_ms > 5) timeout_ms = 5;
        struct pollfd local_fds[64];
        for (nfds_t i = 0; i < nfds; ++i) {
            local_fds[i] = fds[i];
            local_fds[i].revents = 0;
            if (isMaliFd(hooks, local_fds[i].fd)) local_fds[i].fd = -1;
        }
        int r = ::poll(local_fds, nfds, timeout_ms);
        for (nfds_t i = 0; i < nfds; ++i) fds[i].revents = local_fds[i].revents;
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
        return;
    }
    cpu->x[0] = 0;
}
void stub_poll(AOTCPUState *cpu) { stub_poll_impl(cpu, false); }
void stub_ppoll(AOTCPUState *cpu) { stub_poll_impl(cpu, true); }

void stub_fcntl(AOTCPUState *cpu) {
    int fd = static_cast<int>(cpu->x[0]);
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    if (isMaliFd(hooks, fd)) { cpu->x[0] = 0; return; }
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(::fcntl(fd, static_cast<int>(cpu->x[1]), cpu->x[2])));
}
void stub_lseek(AOTCPUState *cpu) {
    int fd = static_cast<int>(cpu->x[0]);
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    off_t r = isMaliFd(hooks, fd) ? static_cast<off_t>(-1) : ::lseek(fd, static_cast<off_t>(cpu->x[1]), static_cast<int>(cpu->x[2]));
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
void stub_readlink(AOTCPUState *cpu) {
    size_t sz = static_cast<size_t>(cpu->x[2]);
    ssize_t r = (isValidGuestPtr(cpu->x[0]) && isValidGuestPtr(cpu->x[1]) && sz)
        ? ::readlink(reinterpret_cast<const char *>(cpu->x[0]), reinterpret_cast<char *>(cpu->x[1]), sz) : -1;
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
void stub_fstat(AOTCPUState *cpu) {
    int fd = static_cast<int>(cpu->x[0]);
    uint8_t *st = reinterpret_cast<uint8_t *>(cpu->x[1]);
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    if (isMaliFd(hooks, fd) && st && isValidGuestPtr(cpu->x[1])) {
        if (hooks && hooks->fstat_mali) {
            cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(hooks->fstat_mali(fd, st)));
            return;
        }
        writeDefaultMaliCharStat(st);
        cpu->x[0] = 0;
        return;
    }
    if (st && isValidGuestPtr(cpu->x[1])) {
        struct stat hst{};
        int r = ::fstat(fd, &hst);
        if (r == 0) {
            mali_bionic::writeAarch64BionicStat(st, hst);
            cpu->x[0] = 0;
            return;
        }
        *mali_bionic_errno() = errno;
    }
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(-1));
}
void stub_stat(AOTCPUState *cpu) {
    const char *p = reinterpret_cast<const char *>(cpu->x[0]);
    uint8_t *st = reinterpret_cast<uint8_t *>(cpu->x[1]);
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    if (p && isValidGuestPtr(cpu->x[0]) && isMaliDeviceNodePath(p) && st && isValidGuestPtr(cpu->x[1])) {
        if (hooks && hooks->stat_mali) {
            cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(hooks->stat_mali(p, st)));
            return;
        }
        writeDefaultMaliCharStat(st);
        cpu->x[0] = 0;
        return;
    }
    if (p && isValidGuestPtr(cpu->x[0]) && st && isValidGuestPtr(cpu->x[1])) {
        struct stat hst{};
        int r = mali_bionic::vfs::GuestVfsBridge::instance().statResolved(p, &hst, true);
        if (r == 0) {
            mali_bionic::writeAarch64BionicStat(st, hst);
            cpu->x[0] = 0;
            return;
        }
        *mali_bionic_errno() = errno;
    }
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(-1));
}
void stub_lstat(AOTCPUState *cpu) {
    const char *p = reinterpret_cast<const char *>(cpu->x[0]);
    uint8_t *st = reinterpret_cast<uint8_t *>(cpu->x[1]);
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    if (p && isValidGuestPtr(cpu->x[0]) && isMaliDeviceNodePath(p) && st && isValidGuestPtr(cpu->x[1])) {
        if (hooks && hooks->stat_mali) {
            cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(hooks->stat_mali(p, st)));
            return;
        }
        writeDefaultMaliCharStat(st);
        cpu->x[0] = 0;
        return;
    }
    if (p && isValidGuestPtr(cpu->x[0]) && st && isValidGuestPtr(cpu->x[1])) {
        struct stat hst{};
        int r = mali_bionic::vfs::GuestVfsBridge::instance().statResolved(p, &hst, false);
        if (r == 0) {
            mali_bionic::writeAarch64BionicStat(st, hst);
            cpu->x[0] = 0;
            return;
        }
        *mali_bionic_errno() = errno;
    }
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(-1));
}
void stub_opendir(AOTCPUState *cpu) {
    const char *p = reinterpret_cast<const char *>(cpu->x[0]);
    if (!p || !isValidGuestPtr(cpu->x[0])) {
        *mali_bionic_errno() = EINVAL;
        cpu->x[0] = 0;
        return;
    }
    DIR *d = nullptr;
    {
        auto vr = mali_bionic::vfs::GuestVfsBridge::instance().resolve(p);
        if (vr.action == mali_bionic::vfs::VfsAction::HostRedirect) d = ::opendir(vr.host_path.c_str());
        else if (vr.action == mali_bionic::vfs::VfsAction::DenyEnoent) { errno = vr.err ? vr.err : ENOENT; }
        else if (vr.action == mali_bionic::vfs::VfsAction::Passthrough) d = ::opendir(p);
    }
    if (!d) *mali_bionic_errno() = errno;
    cpu->x[0] = reinterpret_cast<uint64_t>(d);
}
void stub_readdir(AOTCPUState *cpu) {
    DIR *d = reinterpret_cast<DIR *>(cpu->x[0]);
    if (!d || !isValidGuestPtr(cpu->x[0])) {
        cpu->x[0] = 0;
        return;
    }
    errno = 0;
    struct dirent *de = ::readdir(d);
    if (!de && errno != 0) *mali_bionic_errno() = errno;
    cpu->x[0] = reinterpret_cast<uint64_t>(de);
}
void stub_closedir(AOTCPUState *cpu) {
    DIR *d = reinterpret_cast<DIR *>(cpu->x[0]);
    if (!d || !isValidGuestPtr(cpu->x[0])) {
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(-1));
        return;
    }
    int r = ::closedir(d);
    if (r != 0) *mali_bionic_errno() = errno;
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
void stub_fopen(AOTCPUState *cpu) {
    const char *path = reinterpret_cast<const char *>(cpu->x[0]);
    const char *mode = reinterpret_cast<const char *>(cpu->x[1]);
    if (!path || !mode || !isValidGuestPtr(cpu->x[0]) || !isValidGuestPtr(cpu->x[1])) {
        cpu->x[0] = 0;
        return;
    }
    FILE *f = nullptr;
    auto vr = mali_bionic::vfs::GuestVfsBridge::instance().resolve(path);
    if (vr.action == mali_bionic::vfs::VfsAction::VirtualMemfd) {
        int vfd = mali_bionic::vfs::GuestVfsBridge::instance().openResolved(path, O_RDONLY, 0);
        if (vfd >= 0) {
            f = ::fdopen(vfd, mode);
            if (!f) ::close(vfd);
        }
    } else if (vr.action == mali_bionic::vfs::VfsAction::HostRedirect) {
        f = ::fopen(vr.host_path.c_str(), mode);
    } else if (vr.action == mali_bionic::vfs::VfsAction::DenyEnoent) {
        errno = vr.err ? vr.err : ENOENT;
    } else {
        f = ::fopen(path, mode);
    }
    cpu->x[0] = reinterpret_cast<uint64_t>(f);
}

void stub_access(AOTCPUState *cpu) {
    const char *path = reinterpret_cast<const char *>(cpu->x[0]);
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    if (path && isValidGuestPtr(cpu->x[0]) && isMaliDeviceNodePath(path)) {
        if (hooks && hooks->access_mali) {
            cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(hooks->access_mali(path, static_cast<int>(cpu->x[1]))));
            return;
        }
        cpu->x[0] = 0;
        return;
    }
    int r = (path && isValidGuestPtr(cpu->x[0])) ? mali_bionic::vfs::GuestVfsBridge::instance().accessResolved(path, static_cast<int>(cpu->x[1])) : -1;
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
void stub_eventfd(AOTCPUState *cpu) {
    int fd = ::eventfd(static_cast<unsigned int>(cpu->x[0]), static_cast<int>(cpu->x[1]));
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(fd));
}
void stub_getenv(AOTCPUState *cpu) {
    const char *k = reinterpret_cast<const char *>(cpu->x[0]);
    cpu->x[0] = reinterpret_cast<uint64_t>(isValidGuestPtr(cpu->x[0]) ? std::getenv(k) : nullptr);
}
void stub_getpid(AOTCPUState *cpu) { cpu->x[0] = static_cast<uint64_t>(::getpid()); }
void stub_gettimeofday(AOTCPUState *cpu) {
    auto *tv = reinterpret_cast<struct timeval *>(cpu->x[0]);
    cpu->x[0] = isValidGuestPtr(cpu->x[0]) ? static_cast<uint64_t>(::gettimeofday(tv, nullptr)) : 0ULL;
}
void stub_dmabuf_create(AOTCPUState *cpu) {
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    cpu->x[0] = (hooks && hooks->dmabuf_create_allocator) ? hooks->dmabuf_create_allocator() : 0xD8A80001ULL;
}
void stub_dmabuf_alloc(AOTCPUState *cpu) {
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    if (hooks && hooks->dmabuf_alloc) {
        cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(hooks->dmabuf_alloc(
            cpu->x[0], reinterpret_cast<const char *>(cpu->x[1]), static_cast<size_t>(cpu->x[2]),
            static_cast<unsigned int>(cpu->x[3]), cpu->x[4])));
        return;
    }
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(-1));
}
void stub_sync_wait(AOTCPUState *cpu) {
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    int r = (hooks && hooks->sync_wait) ? hooks->sync_wait(static_cast<int>(cpu->x[0]), static_cast<int>(cpu->x[1])) : 0;
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
void stub_sync_merge(AOTCPUState *cpu) {
    const MaliKbaseBackendOps *hooks = g_kbase_hooks.load(std::memory_order_acquire);
    int r = (hooks && hooks->sync_merge)
        ? hooks->sync_merge(reinterpret_cast<const char *>(cpu->x[0]), static_cast<int>(cpu->x[1]), static_cast<int>(cpu->x[2]))
        : ::dup(static_cast<int>(cpu->x[1]));
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}

// POSIX semaphores (keyed by guest sem_t address)
std::mutex g_sem_mu;
std::unordered_map<uint64_t, sem_t *> g_sems;
sem_t *getOrCreateSem(uint64_t key, bool create, unsigned int init_val) {
    std::lock_guard<std::mutex> lk(g_sem_mu);
    auto it = g_sems.find(key);
    if (it != g_sems.end()) return it->second;
    if (!create) return nullptr;
    auto *s = new sem_t();
    sem_init(s, 0, init_val);
    g_sems[key] = s;
    return s;
}
void stub_sem_init(AOTCPUState *cpu) { getOrCreateSem(cpu->x[0], true, static_cast<unsigned int>(cpu->x[2])); cpu->x[0] = 0; }
void stub_sem_post(AOTCPUState *cpu) { cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(sem_post(getOrCreateSem(cpu->x[0], true, 0)))); }
void stub_sem_wait(AOTCPUState *cpu) { cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(sem_wait(getOrCreateSem(cpu->x[0], true, 0)))); }
void stub_sem_trywait(AOTCPUState *cpu) { cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(sem_trywait(getOrCreateSem(cpu->x[0], true, 0)))); }
void stub_sem_timedwait(AOTCPUState *cpu) {
    sem_t *s = getOrCreateSem(cpu->x[0], true, 0);
    auto *ts = reinterpret_cast<const struct timespec *>(cpu->x[1]);
    int r = (ts && isValidGuestPtr(cpu->x[1])) ? sem_timedwait(s, ts) : sem_trywait(s);
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}
void stub_sem_destroy(AOTCPUState *cpu) {
    std::lock_guard<std::mutex> lk(g_sem_mu);
    auto it = g_sems.find(cpu->x[0]);
    if (it != g_sems.end()) { sem_destroy(it->second); delete it->second; g_sems.erase(it); }
    cpu->x[0] = 0;
}
void stub_sem_getvalue(AOTCPUState *cpu) {
    sem_t *s = getOrCreateSem(cpu->x[0], false, 0);
    int v = 0;
    if (s) sem_getvalue(s, &v);
    if (isValidGuestPtr(cpu->x[1])) *reinterpret_cast<int *>(cpu->x[1]) = v;
    cpu->x[0] = 0;
}

// Guest-callback qsort / bsearch
void stub_qsort(AOTCPUState *cpu) {
    void *base = reinterpret_cast<void *>(cpu->x[0]);
    size_t nmemb = static_cast<size_t>(cpu->x[1]);
    size_t size = static_cast<size_t>(cpu->x[2]);
    uint64_t cmp_va = cpu->x[3];
    if (base && nmemb > 1 && size > 0 && cmp_va) {
        struct GuestCmpCtx { uint64_t cmp_va; AOTCPUState *caller_cpu; } gctx{cmp_va, cpu};
        auto cmp_tramp = [](const void *a, const void *b, void *arg) -> int {
            auto *c = static_cast<GuestCmpCtx *>(arg);
            AOTCPUState sub = *c->caller_cpu;
            sub.x[0] = reinterpret_cast<uint64_t>(a);
            sub.x[1] = reinterpret_cast<uint64_t>(b);
            sub.x[30] = kSentinelLr;
            if (!mali_bionic_invoke_guest_va(&sub, c->cmp_va)) return 0;
            return static_cast<int>(static_cast<int32_t>(sub.x[0]));
        };
        ::qsort_r(base, nmemb, size, cmp_tramp, &gctx);
    }
}
void stub_bsearch(AOTCPUState *cpu) {
    const void *key = reinterpret_cast<const void *>(cpu->x[0]);
    const void *base = reinterpret_cast<const void *>(cpu->x[1]);
    size_t nmemb = static_cast<size_t>(cpu->x[2]);
    size_t size = static_cast<size_t>(cpu->x[3]);
    uint64_t cmp_va = cpu->x[4];
    const void *found = nullptr;
    if (key && base && nmemb > 0 && size > 0 && cmp_va) {
        size_t lo = 0, hi = nmemb;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2U;
            const void *elem = static_cast<const uint8_t *>(base) + mid * size;
            AOTCPUState sub = *cpu;
            sub.x[0] = reinterpret_cast<uint64_t>(key);
            sub.x[1] = reinterpret_cast<uint64_t>(elem);
            sub.x[30] = kSentinelLr;
            int cmp = mali_bionic_invoke_guest_va(&sub, cmp_va)
                ? static_cast<int>(static_cast<int32_t>(sub.x[0])) : 0;
            if (cmp == 0) { found = elem; break; }
            if (cmp < 0) hi = mid; else lo = mid + 1U;
        }
    }
    cpu->x[0] = reinterpret_cast<uint64_t>(found);
}

// Android / libc++ helpers
void stub_hash_memory(AOTCPUState *cpu) {
    const uint8_t *p = reinterpret_cast<const uint8_t *>(cpu->x[0]);
    size_t len = static_cast<size_t>(cpu->x[1]);
    uint64_t h = 14695981039346656037ULL;
    if (p) {
        for (size_t i = 0; i < len; ++i) {
            h ^= static_cast<uint64_t>(p[i]);
            h *= 1099511628211ULL;
        }
    }
    cpu->x[0] = h;
}
static const char kHidlEmptyStr[] = "";

// Android HIDL hidl_string layout (16 bytes):
//   offset 0:  const char *mBuffer
//   offset 8:  uint32_t mSize
//   offset 12: bool mOwnsBuffer
static void hidlStringAssignCopy(uint64_t *dst, const char *src, size_t len) {
    if (!dst) return;
    if (!src || len == 0) {
        dst[0] = reinterpret_cast<uint64_t>(kHidlEmptyStr);
        dst[1] = 0ULL;
        return;
    }
    uint64_t buf_va = __mali_guest_malloc(len + 1U);
    if (buf_va != 0ULL) {
        char *buf = reinterpret_cast<char *>(static_cast<uintptr_t>(buf_va));
        std::memcpy(buf, src, len);
        buf[len] = '\0';
        dst[0] = buf_va;
        dst[1] = static_cast<uint64_t>(static_cast<uint32_t>(len)) | (1ULL << 32);
    } else {
        dst[0] = reinterpret_cast<uint64_t>(src);
        dst[1] = static_cast<uint64_t>(static_cast<uint32_t>(len));
    }
}

static void hidlStringRelease(uint64_t *dst) {
    if (!dst) return;
    const bool owns = (((dst[1] >> 32) & 0xFFULL) != 0ULL);
    if (owns && dst[0] != 0ULL && dst[0] != reinterpret_cast<uint64_t>(kHidlEmptyStr)) {
        __mali_guest_free(dst[0]);
    }
    dst[0] = reinterpret_cast<uint64_t>(kHidlEmptyStr);
    dst[1] = 0ULL;
}

void stub_hidl_string_ctor(AOTCPUState *cpu) {
    uint64_t *dst = reinterpret_cast<uint64_t *>(cpu->x[0]);
    const char *str = reinterpret_cast<const char *>(cpu->x[1]);
    hidlStringAssignCopy(dst, str, str ? std::strlen(str) : 0U);
}

void stub_hidl_string_default_ctor(AOTCPUState *cpu) {
    uint64_t *dst = reinterpret_cast<uint64_t *>(cpu->x[0]);
    if (dst) {
        dst[0] = reinterpret_cast<uint64_t>(kHidlEmptyStr);
        dst[1] = 0ULL;
    }
}

void stub_hidl_string_copy_ctor(AOTCPUState *cpu) {
    uint64_t *dst = reinterpret_cast<uint64_t *>(cpu->x[0]);
    const uint64_t *src = reinterpret_cast<const uint64_t *>(cpu->x[1]);
    if (!dst) return;
    if (!src || src[0] == 0ULL) {
        dst[0] = reinterpret_cast<uint64_t>(kHidlEmptyStr);
        dst[1] = 0ULL;
        return;
    }
    const char *ptr = reinterpret_cast<const char *>(static_cast<uintptr_t>(src[0]));
    const size_t len = static_cast<size_t>(src[1] & 0xFFFFFFFFULL);
    hidlStringAssignCopy(dst, ptr, len);
}

void stub_hidl_string_copy_assign(AOTCPUState *cpu) {
    uint64_t *dst = reinterpret_cast<uint64_t *>(cpu->x[0]);
    const uint64_t *src = reinterpret_cast<const uint64_t *>(cpu->x[1]);
    if (dst && dst != src) {
        const char *ptr = (src && src[0] != 0ULL)
                              ? reinterpret_cast<const char *>(static_cast<uintptr_t>(src[0]))
                              : nullptr;
        const size_t len = src ? static_cast<size_t>(src[1] & 0xFFFFFFFFULL) : 0U;
        hidlStringRelease(dst);
        hidlStringAssignCopy(dst, ptr, len);
    }
    cpu->x[0] = reinterpret_cast<uint64_t>(dst);
}

void stub_hidl_string_from_std_string(AOTCPUState *cpu) {
    uint64_t *dst = reinterpret_cast<uint64_t *>(cpu->x[0]);
    const auto *gs = reinterpret_cast<const mali_bionic::GuestLibcxxString *>(cpu->x[1]);
    if (gs) {
        hidlStringAssignCopy(dst, gs->c_str(), gs->size());
    } else {
        hidlStringAssignCopy(dst, nullptr, 0U);
    }
}

void stub_hidl_string_dtor(AOTCPUState *cpu) {
    uint64_t *dst = reinterpret_cast<uint64_t *>(cpu->x[0]);
    hidlStringRelease(dst);
}

void stub_hidl_string_to_std_string(AOTCPUState *cpu) {
    auto *out = reinterpret_cast<mali_bionic::GuestLibcxxString *>(cpu->x[8]);
    const uint64_t *hs = reinterpret_cast<const uint64_t *>(cpu->x[0]);
    if (out) {
        out->w0 = out->w1 = out->w2 = 0;
        const char *ptr = (hs && hs[0]) ? reinterpret_cast<const char *>(hs[0]) : "";
        size_t len = hs ? static_cast<size_t>(hs[1] & 0xFFFFFFFFULL) : 0U;
        out->setFromSpan(ptr, len,
                         [](size_t sz, size_t) -> uint64_t { return __mali_guest_malloc(sz); },
                         [](uint64_t p) -> bool { return p != 0ULL; },
                         &__mali_guest_free);
    }
    cpu->x[0] = cpu->x[8];
}


void stub_strncat(AOTCPUState *cpu) {
    char *r = std::strncat(reinterpret_cast<char *>(cpu->x[0]),
                           reinterpret_cast<const char *>(cpu->x[1]),
                           static_cast<size_t>(cpu->x[2]));
    cpu->x[0] = reinterpret_cast<uint64_t>(r);
}

void stub_sprintf(AOTCPUState *cpu) {
    char *dst = reinterpret_cast<char *>(cpu->x[0]);
    const char *fmt = reinterpret_cast<const char *>(cpu->x[1]);
    int gpr_idx = 2;
    int fp_idx = 0;
    size_t n = formatAapcs64Core(dst, 65536, fmt,
                                 [&]() -> uint64_t { return (gpr_idx < 8) ? cpu->x[gpr_idx++] : 0ULL; },
                                 [&]() -> double {
                                     if (fp_idx >= 8) return 0.0;
                                     double d = 0.0;
                                     std::memcpy(&d, &cpu->v[fp_idx++], sizeof(d));
                                     return d;
                                 });
    cpu->x[0] = static_cast<uint64_t>(n);
}

void stub_fprintf(AOTCPUState *cpu) {
    FILE *fp = reinterpret_cast<FILE *>(cpu->x[0]);
    const char *fmt = reinterpret_cast<const char *>(cpu->x[1]);
    char buf[4096];
    int gpr_idx = 2;
    int fp_idx = 0;
    size_t n = formatAapcs64Core(buf, sizeof(buf), fmt,
                                 [&]() -> uint64_t { return (gpr_idx < 8) ? cpu->x[gpr_idx++] : 0ULL; },
                                 [&]() -> double {
                                     if (fp_idx >= 8) return 0.0;
                                     double d = 0.0;
                                     std::memcpy(&d, &cpu->v[fp_idx++], sizeof(d));
                                     return d;
                                 });
    if (fp) {
        std::fwrite(buf, 1, std::min<size_t>(n, sizeof(buf) - 1), fp);
    }
    cpu->x[0] = static_cast<uint64_t>(n);
}

void stub_printf(AOTCPUState *cpu) {
    const char *fmt = reinterpret_cast<const char *>(cpu->x[0]);
    char buf[4096];
    int gpr_idx = 1;
    int fp_idx = 0;
    size_t n = formatAapcs64Core(buf, sizeof(buf), fmt,
                                 [&]() -> uint64_t { return (gpr_idx < 8) ? cpu->x[gpr_idx++] : 0ULL; },
                                 [&]() -> double {
                                     if (fp_idx >= 8) return 0.0;
                                     double d = 0.0;
                                     std::memcpy(&d, &cpu->v[fp_idx++], sizeof(d));
                                     return d;
                                 });
    std::fwrite(buf, 1, std::min<size_t>(n, sizeof(buf) - 1), stdout);
    cpu->x[0] = static_cast<uint64_t>(n);
}

void stub_vfprintf(AOTCPUState *cpu) {
    FILE *fp = reinterpret_cast<FILE *>(cpu->x[0]);
    const char *fmt = reinterpret_cast<const char *>(cpu->x[1]);
    char buf[4096];
    GuestAapcs64VaList va{};
    if (isValidGuestPtr(cpu->x[2])) {
        std::memcpy(&va, reinterpret_cast<const void *>(cpu->x[2]), sizeof(va));
    }
    size_t n = formatAapcs64Core(buf, sizeof(buf), fmt,
                                 [&]() { return va.nextGpr(); },
                                 [&]() { return va.nextFp(); });
    if (fp && n > 0) {
        std::fwrite(buf, 1, std::min<size_t>(n, sizeof(buf) - 1), fp);
    }
    cpu->x[0] = static_cast<uint64_t>(n);
}

void stub_sscanf(AOTCPUState *cpu) {
    const char *str = reinterpret_cast<const char *>(cpu->x[0]);
    const char *fmt = reinterpret_cast<const char *>(cpu->x[1]);
    int r = std::sscanf(str ? str : "", fmt ? fmt : "",
                        reinterpret_cast<void *>(cpu->x[2]),
                        reinterpret_cast<void *>(cpu->x[3]),
                        reinterpret_cast<void *>(cpu->x[4]),
                        reinterpret_cast<void *>(cpu->x[5]),
                        reinterpret_cast<void *>(cpu->x[6]),
                        reinterpret_cast<void *>(cpu->x[7]));
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}

void stub_fclose(AOTCPUState *cpu) {
    FILE *fp = reinterpret_cast<FILE *>(cpu->x[0]);
    int r = fp ? std::fclose(fp) : 0;
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}

void stub_sincosf(AOTCPUState *cpu) {
    float x = 0.0f;
    std::memcpy(&x, &cpu->v[0], 4);
    float *s = reinterpret_cast<float *>(cpu->x[0]);
    float *c = reinterpret_cast<float *>(cpu->x[1]);
    if (s && c) ::sincosf(x, s, c);
}

void stub_sincos(AOTCPUState *cpu) {
    double x = 0.0;
    std::memcpy(&x, &cpu->v[0], 8);
    double *s = reinterpret_cast<double *>(cpu->x[0]);
    double *c = reinterpret_cast<double *>(cpu->x[1]);
    if (s && c) ::sincos(x, s, c);
}

template <float (*Fn)(float)>
void stub_libm_f1(AOTCPUState *cpu) {
    float a0 = 0.0f;
    std::memcpy(&a0, &cpu->v[0], 4);
    float r = Fn(a0);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 4);
}

template <float (*Fn)(float, float)>
void stub_libm_f2(AOTCPUState *cpu) {
    float a0 = 0.0f, a1 = 0.0f;
    std::memcpy(&a0, &cpu->v[0], 4);
    std::memcpy(&a1, &cpu->v[1], 4);
    float r = Fn(a0, a1);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 4);
}

template <float (*Fn)(float, float, float)>
void stub_libm_f3(AOTCPUState *cpu) {
    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f;
    std::memcpy(&a0, &cpu->v[0], 4);
    std::memcpy(&a1, &cpu->v[1], 4);
    std::memcpy(&a2, &cpu->v[2], 4);
    float r = Fn(a0, a1, a2);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 4);
}

template <float (*Fn)(float, int)>
void stub_libm_fi(AOTCPUState *cpu) {
    float a0 = 0.0f;
    std::memcpy(&a0, &cpu->v[0], 4);
    int n = static_cast<int>(cpu->x[0]);
    float r = Fn(a0, n);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 4);
}

void stub_frexpf(AOTCPUState *cpu) {
    float a0 = 0.0f;
    std::memcpy(&a0, &cpu->v[0], 4);
    int *exp_out = reinterpret_cast<int *>(cpu->x[0]);
    int dummy = 0;
    float r = ::frexpf(a0, exp_out ? exp_out : &dummy);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 4);
}

void stub_modff(AOTCPUState *cpu) {
    float a0 = 0.0f;
    std::memcpy(&a0, &cpu->v[0], 4);
    float *iptr = reinterpret_cast<float *>(cpu->x[0]);
    float dummy = 0.0f;
    float r = ::modff(a0, iptr ? iptr : &dummy);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 4);
}

template <double (*Fn)(double)>
void stub_libm_d1(AOTCPUState *cpu) {
    double a0 = 0.0;
    std::memcpy(&a0, &cpu->v[0], 8);
    double r = Fn(a0);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 8);
}

template <double (*Fn)(double, double)>
void stub_libm_d2(AOTCPUState *cpu) {
    double a0 = 0.0, a1 = 0.0;
    std::memcpy(&a0, &cpu->v[0], 8);
    std::memcpy(&a1, &cpu->v[1], 8);
    double r = Fn(a0, a1);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 8);
}

template <double (*Fn)(double, double, double)>
void stub_libm_d3(AOTCPUState *cpu) {
    double a0 = 0.0, a1 = 0.0, a2 = 0.0;
    std::memcpy(&a0, &cpu->v[0], 8);
    std::memcpy(&a1, &cpu->v[1], 8);
    std::memcpy(&a2, &cpu->v[2], 8);
    double r = Fn(a0, a1, a2);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 8);
}

template <double (*Fn)(double, int)>
void stub_libm_di(AOTCPUState *cpu) {
    double a0 = 0.0;
    std::memcpy(&a0, &cpu->v[0], 8);
    int n = static_cast<int>(cpu->x[0]);
    double r = Fn(a0, n);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 8);
}

void stub_frexp(AOTCPUState *cpu) {
    double a0 = 0.0;
    std::memcpy(&a0, &cpu->v[0], 8);
    int *exp_out = reinterpret_cast<int *>(cpu->x[0]);
    int dummy = 0;
    double r = ::frexp(a0, exp_out ? exp_out : &dummy);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 8);
}

void stub_modf(AOTCPUState *cpu) {
    double a0 = 0.0;
    std::memcpy(&a0, &cpu->v[0], 8);
    double *iptr = reinterpret_cast<double *>(cpu->x[0]);
    double dummy = 0.0;
    double r = ::modf(a0, iptr ? iptr : &dummy);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 8);
}

template <float (*Fn)(float, long)>
void stub_libm_fl(AOTCPUState *cpu) {
    float a0 = 0.0f;
    std::memcpy(&a0, &cpu->v[0], 4);
    long n = static_cast<long>(cpu->x[0]);
    float r = Fn(a0, n);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 4);
}

template <double (*Fn)(double, long)>
void stub_libm_dl(AOTCPUState *cpu) {
    double a0 = 0.0;
    std::memcpy(&a0, &cpu->v[0], 8);
    long n = static_cast<long>(cpu->x[0]);
    double r = Fn(a0, n);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 8);
}

template <int (*Fn)(float)>
void stub_libm_f_to_i(AOTCPUState *cpu) {
    float a0 = 0.0f;
    std::memcpy(&a0, &cpu->v[0], 4);
    int r = Fn(a0);
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}

template <int (*Fn)(double)>
void stub_libm_d_to_i(AOTCPUState *cpu) {
    double a0 = 0.0;
    std::memcpy(&a0, &cpu->v[0], 8);
    int r = Fn(a0);
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}

template <long (*Fn)(float)>
void stub_libm_f_to_l(AOTCPUState *cpu) {
    float a0 = 0.0f;
    std::memcpy(&a0, &cpu->v[0], 4);
    long r = Fn(a0);
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}

template <long (*Fn)(double)>
void stub_libm_d_to_l(AOTCPUState *cpu) {
    double a0 = 0.0;
    std::memcpy(&a0, &cpu->v[0], 8);
    long r = Fn(a0);
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}

template <long long (*Fn)(float)>
void stub_libm_f_to_ll(AOTCPUState *cpu) {
    float a0 = 0.0f;
    std::memcpy(&a0, &cpu->v[0], 4);
    long long r = Fn(a0);
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}

template <long long (*Fn)(double)>
void stub_libm_d_to_ll(AOTCPUState *cpu) {
    double a0 = 0.0;
    std::memcpy(&a0, &cpu->v[0], 8);
    long long r = Fn(a0);
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}

void stub_remquof(AOTCPUState *cpu) {
    float a0 = 0.0f, a1 = 0.0f;
    std::memcpy(&a0, &cpu->v[0], 4);
    std::memcpy(&a1, &cpu->v[1], 4);
    int *quo = reinterpret_cast<int *>(cpu->x[0]);
    int dummy = 0;
    float r = ::remquof(a0, a1, quo ? quo : &dummy);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 4);
}

void stub_remquo(AOTCPUState *cpu) {
    double a0 = 0.0, a1 = 0.0;
    std::memcpy(&a0, &cpu->v[0], 8);
    std::memcpy(&a1, &cpu->v[1], 8);
    int *quo = reinterpret_cast<int *>(cpu->x[0]);
    int dummy = 0;
    double r = ::remquo(a0, a1, quo ? quo : &dummy);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 8);
}

void stub_lgammaf_r(AOTCPUState *cpu) {
    float a0 = 0.0f;
    std::memcpy(&a0, &cpu->v[0], 4);
    int *signp = reinterpret_cast<int *>(cpu->x[0]);
    int dummy = 0;
    float r = ::lgammaf_r(a0, signp ? signp : &dummy);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 4);
}

void stub_lgamma_r(AOTCPUState *cpu) {
    double a0 = 0.0;
    std::memcpy(&a0, &cpu->v[0], 8);
    int *signp = reinterpret_cast<int *>(cpu->x[0]);
    int dummy = 0;
    double r = ::lgamma_r(a0, signp ? signp : &dummy);
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 8);
}

void stub_nanf(AOTCPUState *cpu) {
    const char *tagp = reinterpret_cast<const char *>(cpu->x[0]);
    float r = ::nanf(tagp ? tagp : "");
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 4);
}

void stub_nan(AOTCPUState *cpu) {
    const char *tagp = reinterpret_cast<const char *>(cpu->x[0]);
    double r = ::nan(tagp ? tagp : "");
    std::memset(&cpu->v[0], 0, sizeof(cpu->v[0]));
    std::memcpy(&cpu->v[0], &r, 8);
}

void stub_gnu_strerror_r(AOTCPUState *cpu) {
    char *r = ::strerror_r(static_cast<int>(cpu->x[0]),
                           reinterpret_cast<char *>(cpu->x[1]),
                           static_cast<size_t>(cpu->x[2]));
    cpu->x[0] = reinterpret_cast<uint64_t>(r);
}

void stub_localtime(AOTCPUState *cpu) {
    const time_t *tp = reinterpret_cast<const time_t *>(cpu->x[0]);
    cpu->x[0] = reinterpret_cast<uint64_t>(tp ? std::localtime(tp) : nullptr);
}

void stub_localtime_r(AOTCPUState *cpu) {
    const time_t *tp = reinterpret_cast<const time_t *>(cpu->x[0]);
    struct tm *res = reinterpret_cast<struct tm *>(cpu->x[1]);
    cpu->x[0] = reinterpret_cast<uint64_t>((tp && res) ? ::localtime_r(tp, res) : nullptr);
}

void stub_strftime(AOTCPUState *cpu) {
    size_t r = std::strftime(reinterpret_cast<char *>(cpu->x[0]),
                             static_cast<size_t>(cpu->x[1]),
                             reinterpret_cast<const char *>(cpu->x[2]),
                             reinterpret_cast<const struct tm *>(cpu->x[3]));
    cpu->x[0] = static_cast<uint64_t>(r);
}

void stub_getpwuid(AOTCPUState *cpu) {
    cpu->x[0] = reinterpret_cast<uint64_t>(::getpwuid(static_cast<uid_t>(cpu->x[0])));
}

void stub_getpwnam(AOTCPUState *cpu) {
    const char *name = reinterpret_cast<const char *>(cpu->x[0]);
    cpu->x[0] = reinterpret_cast<uint64_t>(name ? ::getpwnam(name) : nullptr);
}

void stub_prctl(AOTCPUState *cpu) {
    int op = static_cast<int>(cpu->x[0]);
    if (op == 0x53564d41) { cpu->x[0] = 0; return; }
    int r = ::prctl(op, cpu->x[1], cpu->x[2], cpu->x[3], cpu->x[4]);
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}

void stub_syscall(AOTCPUState *cpu) {
    long nr = static_cast<long>(cpu->x[0]);
    long r = -1;
    switch (nr) {
        case 178: r = ::syscall(SYS_gettid); break;
        case 172: r = ::syscall(SYS_getpid); break;
        case 98:  r = ::syscall(SYS_futex, cpu->x[1], cpu->x[2], cpu->x[3], cpu->x[4], cpu->x[5], cpu->x[6]); break;
        case 278: r = ::syscall(SYS_getrandom, cpu->x[1], cpu->x[2], cpu->x[3]); break;
        default: errno = ENOSYS; r = -1; break;
    }
    cpu->x[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
}

void registerUnifiedLibcStubs(mali_bionic::BionicStubRegistry &reg) {
    using namespace mali_bionic::stub_dsl;
    reg.registerTable({
        // Heap / C++ operators
        custom("malloc", stub_malloc),
        custom("_Znwm", stub_malloc),
        custom("_Znam", stub_malloc),
        custom("_ZnwmSt11align_val_t", stub_aligned_new),
        custom("free", stub_free),
        custom("_ZdlPv", stub_free),
        custom("_ZdaPv", stub_free),
        custom("_ZdlPvm", stub_free),
        custom("_ZdlPvmSt11align_val_t", stub_free),
        custom("calloc", stub_calloc),
        custom("realloc", stub_realloc),
        custom("posix_memalign", stub_posix_memalign),

        // Memory / string
        custom("strcpy", stub_strcpy),
        custom("__strcpy_chk", stub_strcpy),
        custom("strncpy", stub_strncpy),
        custom("__strncpy_chk", stub_strncpy),
        custom("__strncpy_chk2", stub_strncpy),
        custom("strstr", stub_strstr),
        custom("strchr", stub_strchr),
        custom("__strchr_chk", stub_strchr),
        custom("memchr", stub_memchr),
        custom("__memchr_chk", stub_memchr),
        custom("memcpy", stub_memcpy),
        custom("__memcpy_chk", stub_memcpy),
        custom("memmove", stub_memmove),
        custom("__memmove_chk", stub_memmove),
        custom("memset", stub_memset),
        custom("__memset_chk", stub_memset),
        custom("memcmp", stub_memcmp),
        custom("strlen", stub_strlen),
        custom("__strlen_chk", stub_strlen),
        custom("strnlen", stub_strnlen),
        custom("strcmp", stub_strcmp),
        custom("strncmp", stub_strncmp),
        custom("strtok_r", stub_strtok_r),
        custom("strncat", stub_strncat),
        custom("__strncat_chk", stub_strncat),
        custom("wmemchr", stub_wmemchr),
        custom("wmemcpy", stub_wmemcpy),
        custom("wmemmove", stub_wmemmove),
        custom("wmemset", stub_wmemset),

        // Formatting / numeric conversion
        custom("vsnprintf", stub_vsnprintf),
        custom("__vsnprintf_chk", stub_vsnprintf_chk),
        custom("snprintf", stub_snprintf),
        custom("__snprintf_chk", stub_snprintf_chk),
        custom("sprintf", stub_sprintf),
        custom("fprintf", stub_fprintf),
        custom("printf", stub_printf),
        custom("vfprintf", stub_vfprintf),
        custom("sscanf", stub_sscanf),
        // Math (libm — float & double AAPCS64 adapters)
        custom("sincosf", stub_sincosf),
        custom("sincos", stub_sincos),
        custom("powf", stub_libm_f2<::powf>),
        custom("pow", stub_libm_d2<::pow>),
        custom("expf", stub_libm_f1<::expf>),
        custom("exp", stub_libm_d1<::exp>),
        custom("exp2f", stub_libm_f1<::exp2f>),
        custom("exp2", stub_libm_d1<::exp2>),
        custom("expm1f", stub_libm_f1<::expm1f>),
        custom("expm1", stub_libm_d1<::expm1>),
        custom("logf", stub_libm_f1<::logf>),
        custom("log", stub_libm_d1<::log>),
        custom("log2f", stub_libm_f1<::log2f>),
        custom("log2", stub_libm_d1<::log2>),
        custom("log10f", stub_libm_f1<::log10f>),
        custom("log10", stub_libm_d1<::log10>),
        custom("log1pf", stub_libm_f1<::log1pf>),
        custom("log1p", stub_libm_d1<::log1p>),
        custom("sinf", stub_libm_f1<::sinf>),
        custom("sin", stub_libm_d1<::sin>),
        custom("cosf", stub_libm_f1<::cosf>),
        custom("cos", stub_libm_d1<::cos>),
        custom("tanf", stub_libm_f1<::tanf>),
        custom("tan", stub_libm_d1<::tan>),
        custom("asinf", stub_libm_f1<::asinf>),
        custom("asin", stub_libm_d1<::asin>),
        custom("acosf", stub_libm_f1<::acosf>),
        custom("acos", stub_libm_d1<::acos>),
        custom("atanf", stub_libm_f1<::atanf>),
        custom("atan", stub_libm_d1<::atan>),
        custom("atan2f", stub_libm_f2<::atan2f>),
        custom("atan2", stub_libm_d2<::atan2>),
        custom("sinhf", stub_libm_f1<::sinhf>),
        custom("sinh", stub_libm_d1<::sinh>),
        custom("coshf", stub_libm_f1<::coshf>),
        custom("cosh", stub_libm_d1<::cosh>),
        custom("tanhf", stub_libm_f1<::tanhf>),
        custom("tanh", stub_libm_d1<::tanh>),
        custom("asinhf", stub_libm_f1<::asinhf>),
        custom("asinh", stub_libm_d1<::asinh>),
        custom("acoshf", stub_libm_f1<::acoshf>),
        custom("acosh", stub_libm_d1<::acosh>),
        custom("atanhf", stub_libm_f1<::atanhf>),
        custom("atanh", stub_libm_d1<::atanh>),
        custom("sqrtf", stub_libm_f1<::sqrtf>),
        custom("sqrt", stub_libm_d1<::sqrt>),
        custom("cbrtf", stub_libm_f1<::cbrtf>),
        custom("cbrt", stub_libm_d1<::cbrt>),
        custom("hypotf", stub_libm_f2<::hypotf>),
        custom("hypot", stub_libm_d2<::hypot>),
        custom("fmodf", stub_libm_f2<::fmodf>),
        custom("fmod", stub_libm_d2<::fmod>),
        custom("remainderf", stub_libm_f2<::remainderf>),
        custom("remainder", stub_libm_d2<::remainder>),
        custom("ldexpf", stub_libm_fi<::ldexpf>),
        custom("ldexp", stub_libm_di<::ldexp>),
        custom("scalbnf", stub_libm_fi<::scalbnf>),
        custom("scalbn", stub_libm_di<::scalbn>),
        custom("frexpf", stub_frexpf),
        custom("frexp", stub_frexp),
        custom("modff", stub_modff),
        custom("modf", stub_modf),
        custom("nextafterf", stub_libm_f2<::nextafterf>),
        custom("nextafter", stub_libm_d2<::nextafter>),
        custom("copysignf", stub_libm_f2<::copysignf>),
        custom("copysign", stub_libm_d2<::copysign>),
        custom("fmaf", stub_libm_f3<::fmaf>),
        custom("fma", stub_libm_d3<::fma>),
        custom("floorf", stub_libm_f1<::floorf>),
        custom("floor", stub_libm_d1<::floor>),
        custom("ceilf", stub_libm_f1<::ceilf>),
        custom("ceil", stub_libm_d1<::ceil>),
        custom("roundf", stub_libm_f1<::roundf>),
        custom("round", stub_libm_d1<::round>),
        custom("truncf", stub_libm_f1<::truncf>),
        custom("trunc", stub_libm_d1<::trunc>),
        custom("rintf", stub_libm_f1<::rintf>),
        custom("rint", stub_libm_d1<::rint>),
        custom("nearbyintf", stub_libm_f1<::nearbyintf>),
        custom("nearbyint", stub_libm_d1<::nearbyint>),
        custom("fabsf", stub_libm_f1<::fabsf>),
        custom("fabs", stub_libm_d1<::fabs>),
        custom("fdimf", stub_libm_f2<::fdimf>),
        custom("fdim", stub_libm_d2<::fdim>),
        custom("fmaxf", stub_libm_f2<::fmaxf>),
        custom("fmax", stub_libm_d2<::fmax>),
        custom("fminf", stub_libm_f2<::fminf>),
        custom("fmin", stub_libm_d2<::fmin>),
        custom("erff", stub_libm_f1<::erff>),
        custom("erf", stub_libm_d1<::erf>),
        custom("erfcf", stub_libm_f1<::erfcf>),
        custom("erfc", stub_libm_d1<::erfc>),
        custom("lgammaf", stub_libm_f1<::lgammaf>),
        custom("lgamma", stub_libm_d1<::lgamma>),
        custom("lgammaf_r", stub_lgammaf_r),
        custom("lgamma_r", stub_lgamma_r),
        custom("tgammaf", stub_libm_f1<::tgammaf>),
        custom("tgamma", stub_libm_d1<::tgamma>),
        custom("logbf", stub_libm_f1<::logbf>),
        custom("logb", stub_libm_d1<::logb>),
        custom("ilogbf", stub_libm_f_to_i<::ilogbf>),
        custom("ilogb", stub_libm_d_to_i<::ilogb>),
        custom("scalblnf", stub_libm_fl<::scalblnf>),
        custom("scalbln", stub_libm_dl<::scalbln>),
        custom("remquof", stub_remquof),
        custom("remquo", stub_remquo),
        custom("lrintf", stub_libm_f_to_l<::lrintf>),
        custom("lrint", stub_libm_d_to_l<::lrint>),
        custom("llrintf", stub_libm_f_to_ll<::llrintf>),
        custom("llrint", stub_libm_d_to_ll<::llrint>),
        custom("lroundf", stub_libm_f_to_l<::lroundf>),
        custom("lround", stub_libm_d_to_l<::lround>),
        custom("llroundf", stub_libm_f_to_ll<::llroundf>),
        custom("llround", stub_libm_d_to_ll<::llround>),
        custom("nanf", stub_nanf),
        custom("nan", stub_nan),
        custom("exp10f", stub_libm_f1<::exp10f>),
        custom("exp10", stub_libm_d1<::exp10>),
        custom("__gnu_strerror_r", stub_gnu_strerror_r),
        custom("strtoull", stub_strtoull),
        custom("strtoul", stub_strtoull),
        custom("strtoll", stub_strtoll),
        custom("strtol", stub_strtoll),
        custom("strtod", stub_strtod),
        custom("strtof", stub_strtof),
        custom("div", stub_div),
        return_arg<2>("fwrite"),
        return_arg<2>("__fwrite_chk"),
        const_zero("fflush"),

        // POSIX / Mali device / sync
        custom("open", stub_open),
        custom("open64", stub_open),
        custom("__open_2", stub_open),
        custom("openat", stub_openat),
        custom("close", stub_close),
        custom("ioctl", stub_ioctl),
        custom("mmap", stub_mmap),
        custom("mmap64", stub_mmap),
        custom("munmap", stub_munmap),
        custom("read", stub_read),
        custom("__read_chk", stub_read),
        custom("write", stub_write),
        custom("__write_chk", stub_write),
        custom("poll", stub_poll),
        custom("__poll_chk", stub_poll),
        custom("ppoll", stub_ppoll),
        custom("__ppoll_chk", stub_ppoll),
        custom("fcntl", stub_fcntl),
        custom("lseek", stub_lseek),
        custom("lseek64", stub_lseek),
        custom("readlink", stub_readlink),
        custom("fstat", stub_fstat),
        custom("fstat64", stub_fstat),
        custom("stat", stub_stat),
        custom("stat64", stub_stat),
        custom("lstat", stub_lstat),
        custom("lstat64", stub_lstat),
        custom("opendir", stub_opendir),
        custom("readdir", stub_readdir),
        custom("readdir64", stub_readdir),
        custom("closedir", stub_closedir),
        custom("access", stub_access),
        custom("fopen", stub_fopen),
        custom("fclose", stub_fclose),
        custom("localtime", stub_localtime),
        custom("localtime_r", stub_localtime_r),
        custom("strftime", stub_strftime),
        custom("getpwuid", stub_getpwuid),
        custom("getpwnam", stub_getpwnam),
        custom("prctl", stub_prctl),
        custom("syscall", stub_syscall),
        custom("eventfd", stub_eventfd),
        custom("getenv", stub_getenv),
        custom("getpid", stub_getpid),
        custom("gettimeofday", stub_gettimeofday),
        custom("CreateDmabufHeapAllocator", stub_dmabuf_create),
        custom("DmabufHeapAlloc2", stub_dmabuf_alloc),
        custom("sync_wait", stub_sync_wait),
        custom("sync_merge", stub_sync_merge),

        // Threading / semaphores / locale / sort
        const_zero("pthread_setname_np"),
        const_zero("pthread_setschedparam"),
        const_zero("setpriority"),
        const_zero("usleep"),
        const_zero("newlocale"),
        const_zero("uselocale"),
        const_zero("freelocale"),
        const_zero("mbtowc"),
        custom("sem_init", stub_sem_init),
        custom("sem_post", stub_sem_post),
        custom("sem_wait", stub_sem_wait),
        custom("sem_trywait", stub_sem_trywait),
        custom("sem_timedwait", stub_sem_timedwait),
        custom("sem_destroy", stub_sem_destroy),
        custom("sem_getvalue", stub_sem_getvalue),
        custom("qsort", stub_qsort),
        custom("bsearch", stub_bsearch),

        // Android / libc++ helpers
        custom("_ZNSt3__113__hash_memoryEPKvm", stub_hash_memory),
        custom("_ZN7android8hardware11hidl_stringC1EPKc", stub_hidl_string_ctor),
        custom("_ZN7android8hardware11hidl_stringC1Ev", stub_hidl_string_default_ctor),
        custom("_ZN7android8hardware11hidl_stringC1ERKS1_", stub_hidl_string_copy_ctor),
        custom("_ZN7android8hardware11hidl_stringaSERKS1_", stub_hidl_string_copy_assign),
        custom("_ZN7android8hardware11hidl_stringC1ERKNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEE", stub_hidl_string_from_std_string),
        custom("_ZNK7android8hardware11hidl_stringcvNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEEEv", stub_hidl_string_to_std_string),
        custom("_ZN7android8hardware11hidl_stringD1Ev", stub_hidl_string_dtor),
    });
}


} // namespace

namespace mali_bionic {
void registerUnifiedLibcStubsInto(BionicStubRegistry &reg) {
    registerUnifiedLibcStubs(reg);
}

UnifiedStubFn lookupUnifiedLibcStub(std::string_view symbol) {
    return BionicStubRegistry::defaultRegistry().lookupCustomFn(std::string(symbol));
}

void exportUnifiedLibcStubs(std::unordered_map<std::string, UnifiedStubFn> &out) {
    BionicStubRegistry::defaultRegistry().exportAllStubs(out);
}
} // namespace mali_bionic

extern "C" {

void mali_bionic_set_kbase_backend_ops(const MaliKbaseBackendOps *hooks) {
    g_kbase_hooks.store(hooks, std::memory_order_release);
}

const MaliKbaseBackendOps *mali_bionic_get_kbase_backend_ops(void) {
    return g_kbase_hooks.load(std::memory_order_acquire);
}

size_t mali_bionic_format_aapcs64_vsnprintf(char *dst,
                                            size_t maxlen,
                                            const char *fmt,
                                            const void *aapcs64_va_list) {
    GuestAapcs64VaList va{};
    if (aapcs64_va_list && isValidGuestPtr(reinterpret_cast<uint64_t>(aapcs64_va_list))) {
        std::memcpy(&va, aapcs64_va_list, sizeof(va));
    }
    return formatAapcs64Core(dst, maxlen, fmt,
                             [&]() { return va.nextGpr(); },
                             [&]() { return va.nextFp(); });
}

} // extern "C"
