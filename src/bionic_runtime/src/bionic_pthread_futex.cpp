#include "bionic_stub_dsl.hpp"
#include "runtime_config.hpp"
#include "mali_bionic_runtime_abi.h"

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <linux/futex.h>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_map>

namespace mali_bionic::detail {
extern std::atomic<uint64_t> g_prop_queries;
extern std::atomic<uint64_t> g_tls_slots;
extern std::atomic<uint64_t> g_dl_lookups;
extern std::atomic<uint64_t> g_mutex_locks;
extern std::atomic<uint64_t> g_mutex_contentions;
extern std::atomic<uint64_t> g_cond_waits;
extern std::atomic<uint64_t> g_cond_wakes;
extern std::atomic<uint64_t> g_threads_created;
extern std::atomic<uint64_t> g_dsl_dispatches;
} // namespace mali_bionic::detail

namespace {

constexpr uint64_t kBionicStackCanary = 0xDEADBEEFCAFEBABEULL;
constexpr size_t kGuestThreadStackBytes = 1ULL << 20; // 1 MiB
constexpr size_t kGuestTlsBytes = 4096;
constexpr uint32_t kMaxTlsKeys = 128;

// Android-specific prctl opcodes not always present in older glibc headers
constexpr int kAndroidPrSetVma = 0x53564d41;

// Bionic sysconf(_SC_*) constants differ from glibc on Linux!
constexpr int kBionicScArgMax = 0;
constexpr int kBionicScPagesize = 39;
constexpr int kBionicScPageSize = 40;
constexpr int kBionicScNprocessorsConf = 96;
constexpr int kBionicScNprocessorsOnln = 97;
constexpr int kBionicScClkTck = 6;

inline int futex_wait(uint32_t *uaddr, uint32_t expected, const struct timespec *timeout) {
    return static_cast<int>(syscall(SYS_futex, uaddr, FUTEX_WAIT_PRIVATE, expected, timeout, nullptr, 0));
}

inline int futex_wake(uint32_t *uaddr, int count) {
    return static_cast<int>(syscall(SYS_futex, uaddr, FUTEX_WAKE_PRIVATE, count, nullptr, nullptr, 0));
}

inline std::atomic<uint32_t> *asAtomic32(uint32_t *p) {
    return reinterpret_cast<std::atomic<uint32_t> *>(p);
}

// Side-table ONLY for non-NORMAL mutexes (RECURSIVE / ERRORCHECK) and condvar clocks.
// Standard 4-byte NORMAL mutexes take the lock-free fast path without touching this map.
struct MutexMeta {
    int type = MALI_BIONIC_PTHREAD_MUTEX_NORMAL;
    pid_t owner_tid = 0;
    uint32_t recursion = 0;
};

std::mutex g_meta_mu;
std::unordered_map<uintptr_t, MutexMeta> g_mutex_meta;
std::unordered_map<uintptr_t, int> g_cond_clock;

thread_local int g_bionic_errno_tls = 0;
thread_local uint64_t g_current_tpidr_el0 = 0;
thread_local uint64_t g_tls_values[kMaxTlsKeys] = {};

std::mutex g_tls_key_mu;
bool g_tls_key_used[kMaxTlsKeys] = {};
uint64_t g_tls_key_dtor[kMaxTlsKeys] = {};

std::atomic<MaliBionicGuestEntryDispatcher> g_guest_dispatcher{nullptr};

struct GuestThreadLaunch {
    uint64_t entry_va;
    uint64_t arg;
    MaliBionicGuestEntryDispatcher dispatcher;
};

void *guestThreadBootstrap(void *raw) {
    auto *launch = static_cast<GuestThreadLaunch *>(raw);
    uint64_t entry_va = launch->entry_va;
    uint64_t arg = launch->arg;
    MaliBionicGuestEntryDispatcher dispatch = launch->dispatcher;
    delete launch;

    if (!entry_va) return nullptr;

    uint8_t *stack = static_cast<uint8_t *>(
        mmap(nullptr, kGuestThreadStackBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (!stack || stack == MAP_FAILED) return nullptr;

    uint8_t *tls = static_cast<uint8_t *>(
        mmap(nullptr, kGuestTlsBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (!tls || tls == MAP_FAILED) {
        munmap(stack, kGuestThreadStackBytes);
        return nullptr;
    }

    // Bionic AArch64 TLS layout:
    //   [TPIDR_EL0 + 0x00] = self pointer
    //   [TPIDR_EL0 + 0x08] = pthread_self() handle
    //   [TPIDR_EL0 + 0x28] = stack guard canary
    uint64_t tls_va = reinterpret_cast<uint64_t>(tls);
    *reinterpret_cast<uint64_t *>(tls + 0x00) = tls_va;
    *reinterpret_cast<uint64_t *>(tls + 0x08) = static_cast<uint64_t>(pthread_self());
    *reinterpret_cast<uint64_t *>(tls + 0x28) = kBionicStackCanary;
    g_current_tpidr_el0 = tls_va;
    std::memset(g_tls_values, 0, sizeof(g_tls_values));

    AOTCPUState tcpu{};
    uint64_t sp_top = reinterpret_cast<uint64_t>(stack + kGuestThreadStackBytes - 0x1000);
    tcpu.sp = sp_top & ~0xFULL;
    tcpu.x[29] = tcpu.sp;
    tcpu.tpidr_el0 = tls_va;
    tcpu.x[0] = arg;
    tcpu.x[30] = 0xDEAD0000ULL;

    if (dispatch) {
        dispatch(&tcpu, entry_va);
    } else {
        using DirectGuestFn = void (*)(AOTCPUState *);
        auto fn = reinterpret_cast<DirectGuestFn>(entry_va);
        fn(&tcpu);
    }

    uint64_t ret = tcpu.x[0];
    g_current_tpidr_el0 = 0;
    munmap(tls, kGuestTlsBytes);
    munmap(stack, kGuestThreadStackBytes);
    return reinterpret_cast<void *>(ret);
}

int translateBionicClockId(int bionic_clk_id) {
    switch (bionic_clk_id) {
        case 0: return CLOCK_REALTIME;
        case 1: return CLOCK_MONOTONIC;
        case 2: return CLOCK_PROCESS_CPUTIME_ID;
        case 3: return CLOCK_THREAD_CPUTIME_ID;
        case 4: return CLOCK_MONOTONIC_RAW;
        case 5: return CLOCK_REALTIME_COARSE;
        case 6: return CLOCK_MONOTONIC_COARSE;
        case 7: return CLOCK_BOOTTIME;
        default: return bionic_clk_id;
    }
}

void futexMutexLockRaw(uint32_t *guest_mutex) {
    auto *state = asAtomic32(guest_mutex);
    uint32_t expected = 0;
    if (state->compare_exchange_strong(expected, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
        return;
    }
    mali_bionic::detail::g_mutex_contentions.fetch_add(1, std::memory_order_relaxed);
    if (expected != 2) {
        expected = state->exchange(2, std::memory_order_acquire);
    }
    while (expected != 0) {
        futex_wait(guest_mutex, 2, nullptr);
        expected = state->exchange(2, std::memory_order_acquire);
    }
}

void futexMutexUnlockRaw(uint32_t *guest_mutex) {
    auto *state = asAtomic32(guest_mutex);
    if (state->fetch_sub(1, std::memory_order_release) != 1) {
        state->store(0, std::memory_order_release);
        futex_wake(guest_mutex, 1);
    }
}

// Custom AAPCS64 adapters registered in BionicStubRegistry::defaultRegistry()
void shim_pthread_mutex_init(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_mutex_init(
        reinterpret_cast<uint32_t *>(cpu->x[0]), reinterpret_cast<const uint32_t *>(cpu->x[1])));
}
void shim_pthread_mutex_destroy(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_mutex_destroy(reinterpret_cast<uint32_t *>(cpu->x[0])));
}
void shim_pthread_mutex_lock(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_mutex_lock(reinterpret_cast<uint32_t *>(cpu->x[0])));
}
void shim_pthread_mutex_trylock(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_mutex_trylock(reinterpret_cast<uint32_t *>(cpu->x[0])));
}
void shim_pthread_mutex_unlock(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_mutex_unlock(reinterpret_cast<uint32_t *>(cpu->x[0])));
}
void shim_pthread_mutexattr_init(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_mutexattr_init(reinterpret_cast<uint32_t *>(cpu->x[0])));
}
void shim_pthread_mutexattr_destroy(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_mutexattr_destroy(reinterpret_cast<uint32_t *>(cpu->x[0])));
}
void shim_pthread_mutexattr_settype(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_mutexattr_settype(
        reinterpret_cast<uint32_t *>(cpu->x[0]), static_cast<int>(cpu->x[1])));
}
void shim_pthread_cond_init(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_cond_init(
        reinterpret_cast<uint32_t *>(cpu->x[0]), reinterpret_cast<const uint32_t *>(cpu->x[1])));
}
void shim_pthread_cond_destroy(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_cond_destroy(reinterpret_cast<uint32_t *>(cpu->x[0])));
}
void shim_pthread_cond_wait(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_cond_wait(
        reinterpret_cast<uint32_t *>(cpu->x[0]), reinterpret_cast<uint32_t *>(cpu->x[1])));
}
void shim_pthread_cond_timedwait(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_cond_timedwait(
        reinterpret_cast<uint32_t *>(cpu->x[0]),
        reinterpret_cast<uint32_t *>(cpu->x[1]),
        reinterpret_cast<const struct timespec *>(cpu->x[2])));
}
void shim_pthread_cond_signal(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_cond_signal(reinterpret_cast<uint32_t *>(cpu->x[0])));
}
void shim_pthread_cond_broadcast(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_cond_broadcast(reinterpret_cast<uint32_t *>(cpu->x[0])));
}
void shim_pthread_condattr_init(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_condattr_init(reinterpret_cast<uint32_t *>(cpu->x[0])));
}
void shim_pthread_condattr_setclock(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_condattr_setclock(
        reinterpret_cast<uint32_t *>(cpu->x[0]), static_cast<int>(cpu->x[1])));
}
void shim_pthread_rwlock_init(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_rwlock_init(
        reinterpret_cast<uint32_t *>(cpu->x[0]), reinterpret_cast<const void *>(cpu->x[1])));
}
void shim_pthread_rwlock_rdlock(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_rwlock_rdlock(reinterpret_cast<uint32_t *>(cpu->x[0])));
}
void shim_pthread_rwlock_wrlock(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_rwlock_wrlock(reinterpret_cast<uint32_t *>(cpu->x[0])));
}
void shim_pthread_rwlock_unlock(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_rwlock_unlock(reinterpret_cast<uint32_t *>(cpu->x[0])));
}
void shim_pthread_once(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_once(reinterpret_cast<uint32_t *>(cpu->x[0]), cpu->x[1]));
}
void shim_pthread_create(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_create(
        reinterpret_cast<uint64_t *>(cpu->x[0]), reinterpret_cast<const void *>(cpu->x[1]), cpu->x[2], cpu->x[3]));
}
void shim_pthread_join(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_join(cpu->x[0], reinterpret_cast<uint64_t *>(cpu->x[1])));
}
void shim_pthread_detach(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_detach(cpu->x[0]));
}
void shim_pthread_self(AOTCPUState *cpu) {
    cpu->x[0] = mali_bionic_pthread_self();
}
void shim_pthread_key_create(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_key_create(reinterpret_cast<uint32_t *>(cpu->x[0]), cpu->x[1]));
}
void shim_pthread_key_delete(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_key_delete(static_cast<uint32_t>(cpu->x[0])));
}
void shim_pthread_setspecific(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_pthread_setspecific(static_cast<uint32_t>(cpu->x[0]), cpu->x[1]));
}
void shim_pthread_getspecific(AOTCPUState *cpu) {
    cpu->x[0] = mali_bionic_pthread_getspecific(static_cast<uint32_t>(cpu->x[0]));
}
void shim_errno(AOTCPUState *cpu) {
    cpu->x[0] = reinterpret_cast<uint64_t>(mali_bionic_errno());
}
void shim_clock_gettime(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_clock_gettime(
        static_cast<int>(cpu->x[0]), reinterpret_cast<struct timespec *>(cpu->x[1])));
}
void shim_prctl(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_prctl(
        static_cast<int>(cpu->x[0]),
        static_cast<unsigned long>(cpu->x[1]),
        static_cast<unsigned long>(cpu->x[2]),
        static_cast<unsigned long>(cpu->x[3]),
        static_cast<unsigned long>(cpu->x[4])));
}
void shim_sysconf(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_sysconf(static_cast<int>(cpu->x[0])));
}
void shim_gettid(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_gettid());
}
void shim_system_property_get(AOTCPUState *cpu) {
    const char *key = reinterpret_cast<const char *>(cpu->x[0]);
    char *out = reinterpret_cast<char *>(cpu->x[1]);
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_runtime_get_property(key, out, 92));
}
void shim_system_property_find(AOTCPUState *cpu) {
    cpu->x[0] = reinterpret_cast<uint64_t>(mali_bionic_runtime_find_property(reinterpret_cast<const char *>(cpu->x[0])));
}
void shim_system_property_read(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_runtime_read_property(
        reinterpret_cast<const void *>(cpu->x[0]),
        reinterpret_cast<char *>(cpu->x[1]),
        reinterpret_cast<char *>(cpu->x[2])));
}
void shim_system_property_read_callback(AOTCPUState *cpu) {
    const void *pi = reinterpret_cast<const void *>(cpu->x[0]);
    const uint64_t cb_va = cpu->x[1];
    const uint64_t cookie = cpu->x[2];
    const char *name = nullptr;
    const char *value = nullptr;
    uint32_t serial = 1;
    if (!pi || !cb_va ||
        mali_bionic_runtime_get_property_record(pi, &name, &value, &serial) != 0) {
        return;
    }
    auto dispatch = g_guest_dispatcher.load(std::memory_order_acquire);
    if (dispatch) {
        AOTCPUState cb_cpu = *cpu;
        cb_cpu.x[0] = cookie;
        cb_cpu.x[1] = reinterpret_cast<uint64_t>(name);
        cb_cpu.x[2] = reinterpret_cast<uint64_t>(value);
        cb_cpu.x[3] = static_cast<uint64_t>(serial);
        dispatch(&cb_cpu, cb_va);
    } else {
        using HostPropCb = void (*)(void *, const char *, const char *, uint32_t);
        reinterpret_cast<HostPropCb>(cb_va)(
            reinterpret_cast<void *>(cookie), name, value, serial);
    }
}
void shim_property_get(AOTCPUState *cpu) {
    const char *key = reinterpret_cast<const char *>(cpu->x[0]);
    char *out = reinterpret_cast<char *>(cpu->x[1]);
    const char *def = reinterpret_cast<const char *>(cpu->x[2]);
    int n = mali_bionic_runtime_get_property(key, out, 92);
    if (n == 0 && def && out) {
        std::strncpy(out, def, 91);
        out[91] = '\0';
        n = static_cast<int>(std::strlen(out));
    }
    cpu->x[0] = static_cast<uint64_t>(n);
}
void shim_property_get_bool(AOTCPUState *cpu) {
    const char *key = reinterpret_cast<const char *>(cpu->x[0]);
    int def = static_cast<int>(cpu->x[1]);
    char val[92]{};
    int n = mali_bionic_runtime_get_property(key, val, sizeof(val));
    if (n > 0) {
        if (std::strcmp(val, "1") == 0 || std::strcmp(val, "true") == 0 || std::strcmp(val, "y") == 0) {
            def = 1;
        } else if (std::strcmp(val, "0") == 0 || std::strcmp(val, "false") == 0 || std::strcmp(val, "n") == 0) {
            def = 0;
        }
    }
    cpu->x[0] = static_cast<uint64_t>(def ? 1 : 0);
}
void shim_cached_property_ctor(AOTCPUState *cpu) {
    mali_bionic_cached_property_ctor(cpu->x[0], reinterpret_cast<const char *>(cpu->x[1]));
}
void shim_cached_property_get(AOTCPUState *cpu) {
    const char *v = mali_bionic_cached_property_get(
        cpu->x[0], reinterpret_cast<uint8_t *>(cpu->x[1]));
    cpu->x[0] = reinterpret_cast<uint64_t>(v);
}
void shim_sched_yield(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(sched_yield());
}
void shim_nanosleep(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(nanosleep(
        reinterpret_cast<const struct timespec *>(cpu->x[0]),
        reinterpret_cast<struct timespec *>(cpu->x[1])));
}
void shim_dlopen(AOTCPUState *cpu) {
    cpu->x[0] = reinterpret_cast<uint64_t>(
        mali_bionic_dlopen(reinterpret_cast<const char *>(cpu->x[0]), static_cast<int>(cpu->x[1])));
}
void shim_dlsym(AOTCPUState *cpu) {
    cpu->x[0] = reinterpret_cast<uint64_t>(
        mali_bionic_dlsym(reinterpret_cast<void *>(cpu->x[0]), reinterpret_cast<const char *>(cpu->x[1])));
}
void shim_dlclose(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_dlclose(reinterpret_cast<void *>(cpu->x[0])));
}
void shim_dlerror(AOTCPUState *cpu) {
    cpu->x[0] = reinterpret_cast<uint64_t>(mali_bionic_dlerror());
}
void shim_getauxval(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(mali_bionic_getauxval(static_cast<unsigned long>(cpu->x[0])));
}
void shim_cxa_thread_atexit_impl(AOTCPUState *cpu) {
    cpu->x[0] = static_cast<uint64_t>(
        mali_bionic_cxa_thread_atexit_impl(cpu->x[0], cpu->x[1], cpu->x[2]));
}


char android_log_prio_char(int prio) {
    switch (prio) {
        case 2: return 'V';
        case 3: return 'D';
        case 4: return 'I';
        case 5: return 'W';
        case 6: return 'E';
        case 7: return 'F';
        default: return 'I';
    }
}

bool android_log_ptr_valid(uint64_t p) {
    return p >= 0x10000ULL && p < 0x0000800000000000ULL;
}

void shim_android_log_write(AOTCPUState *cpu) {
    int prio = static_cast<int>(cpu->x[0]);
    const char *tag = android_log_ptr_valid(cpu->x[1]) ? reinterpret_cast<const char *>(cpu->x[1]) : "Mali";
    const char *text = android_log_ptr_valid(cpu->x[2]) ? reinterpret_cast<const char *>(cpu->x[2]) : "";
    if (mali_bionic::RuntimeConfig::cached().logcat_stderr) {
        std::fprintf(stderr, "[mali_logcat][%c/%s] %s\n", android_log_prio_char(prio), tag, text);
    }
    cpu->x[0] = 0;
}

void shim_android_log_print(AOTCPUState *cpu) {
    int prio = static_cast<int>(cpu->x[0]);
    const char *tag = android_log_ptr_valid(cpu->x[1]) ? reinterpret_cast<const char *>(cpu->x[1]) : "Mali";
    const char *fmt = android_log_ptr_valid(cpu->x[2]) ? reinterpret_cast<const char *>(cpu->x[2]) : "";
    if (mali_bionic::RuntimeConfig::cached().logcat_stderr) {
        char buf[1024];
        std::snprintf(buf, sizeof(buf), fmt,
                      cpu->x[3], cpu->x[4], cpu->x[5], cpu->x[6], cpu->x[7]);
        std::fprintf(stderr, "[mali_logcat][%c/%s] %s\n", android_log_prio_char(prio), tag, buf);
    }
    cpu->x[0] = 0;
}

} // namespace

namespace mali_bionic {

void registerUnifiedLibcStubsInto(BionicStubRegistry &reg);

BionicStubRegistry &BionicStubRegistry::defaultRegistry() {
    static BionicStubRegistry *reg = []() {
        auto *r = new BionicStubRegistry();
        using namespace stub_dsl;
        r->registerTable({
            // No-op stubs (void Android telemetry / abort-message / fdsan hooks)
            noop("android_set_abort_message", "void abort diagnostic message"),
            noop("atrace_begin_body", "Android systrace begin"),
            noop("atrace_end_body", "Android systrace end"),
            noop("atrace_async_begin_body", "Android systrace async begin"),
            noop("atrace_async_end_body", "Android systrace async end"),
            noop("atrace_int_body", "Android systrace counter"),
            noop("android_fdsan_exchange_owner_tag", "Android fdsan owner tag"),

            // Constant-0 stubs (log/audit/attr-destroy helpers that return 0 on success)
            custom("__android_log_print", &shim_android_log_print, "Android logcat print"),
            custom("__android_log_write", &shim_android_log_write, "Android logcat write"),
            const_zero("__android_log_vprint", "Android logcat vprint"),
            const_zero("__android_log_is_loggable", "Android logcat filter"),
            const_zero("atrace_setup", "Android systrace init"),
            const_zero("android_fdsan_close_with_tag", "Android fdsan close"),
            const_zero("pthread_attr_init", "default thread attr"),
            const_zero("pthread_attr_destroy", "destroy thread attr"),
            const_zero("pthread_attr_setdetachstate", "thread detach attr"),
            const_zero("pthread_attr_setstacksize", "thread stacksize attr"),
            const_zero("pthread_condattr_destroy", "destroy condattr"),
            const_zero("pthread_rwlock_destroy", "destroy rwlock"),
            const_zero("pthread_rwlockattr_init", "init rwlockattr"),
            const_zero("pthread_rwlockattr_destroy", "destroy rwlockattr"),

            // Constant(C) return stubs
            const_c<34>("android_get_device_api_level", "Android 14 / API 34"),
            const_c<4096>("getpagesize", "4 KiB page size"),
            const_c<1000>("getuid", "non-root Android app UID"),
            const_c<1000>("geteuid", "non-root Android app EUID"),

            // Self / argN-returning stubs (chaining / buffer-returning helpers)
            return_arg<0>("__strcpy_chk_passthrough", "returns dst (arg0)"),
            return_arg<0>("__register_atfork_self", "returns handle (arg0)"),

            // Custom-emulated Bionic runtime shims
            custom("pthread_mutex_init", &shim_pthread_mutex_init, "4-byte futex mutex init"),
            custom("pthread_mutex_destroy", &shim_pthread_mutex_destroy, "4-byte futex mutex destroy"),
            custom("pthread_mutex_lock", &shim_pthread_mutex_lock, "4-byte futex mutex lock"),
            custom("pthread_mutex_trylock", &shim_pthread_mutex_trylock, "4-byte futex mutex trylock"),
            custom("pthread_mutex_unlock", &shim_pthread_mutex_unlock, "4-byte futex mutex unlock"),
            custom("pthread_mutexattr_init", &shim_pthread_mutexattr_init, "mutexattr init"),
            custom("pthread_mutexattr_destroy", &shim_pthread_mutexattr_destroy, "mutexattr destroy"),
            custom("pthread_mutexattr_settype", &shim_pthread_mutexattr_settype, "mutexattr settype"),

            custom("pthread_cond_init", &shim_pthread_cond_init, "4-byte futex cond init"),
            custom("pthread_cond_destroy", &shim_pthread_cond_destroy, "4-byte futex cond destroy"),
            custom("pthread_cond_wait", &shim_pthread_cond_wait, "4-byte futex cond wait"),
            custom("pthread_cond_timedwait", &shim_pthread_cond_timedwait, "4-byte futex cond timedwait"),
            custom("pthread_cond_signal", &shim_pthread_cond_signal, "4-byte futex cond signal"),
            custom("pthread_cond_broadcast", &shim_pthread_cond_broadcast, "4-byte futex cond broadcast"),
            custom("pthread_condattr_init", &shim_pthread_condattr_init, "condattr init"),
            custom("pthread_condattr_setclock", &shim_pthread_condattr_setclock, "condattr setclock"),

            custom("pthread_rwlock_init", &shim_pthread_rwlock_init, "4-byte futex rwlock init"),
            custom("pthread_rwlock_rdlock", &shim_pthread_rwlock_rdlock, "4-byte futex rwlock rdlock"),
            custom("pthread_rwlock_wrlock", &shim_pthread_rwlock_wrlock, "4-byte futex rwlock wrlock"),
            custom("pthread_rwlock_unlock", &shim_pthread_rwlock_unlock, "4-byte futex rwlock unlock"),
            custom("pthread_once", &shim_pthread_once, "4-byte futex pthread_once"),

            custom("pthread_create", &shim_pthread_create, "guest thread bootstrap"),
            custom("pthread_join", &shim_pthread_join, "guest thread join"),
            custom("pthread_detach", &shim_pthread_detach, "guest thread detach"),
            custom("pthread_self", &shim_pthread_self, "guest thread self"),
            custom("pthread_key_create", &shim_pthread_key_create, "guest TLS key create"),
            custom("pthread_key_delete", &shim_pthread_key_delete, "guest TLS key delete"),
            custom("pthread_setspecific", &shim_pthread_setspecific, "guest TLS setspecific"),
            custom("pthread_getspecific", &shim_pthread_getspecific, "guest TLS getspecific"),

            custom("__errno", &shim_errno, "thread-local Bionic errno"),
            custom("clock_gettime", &shim_clock_gettime, "Bionic clockid_t translation"),
            custom("prctl", &shim_prctl, "Bionic prctl + PR_SET_VMA"),
            custom("sysconf", &shim_sysconf, "Bionic _SC_* translation"),
            custom("gettid", &shim_gettid, "Linux SYS_gettid"),
            custom("sched_yield", &shim_sched_yield, "host sched_yield"),
            custom("nanosleep", &shim_nanosleep, "host nanosleep"),

            custom("__system_property_get", &shim_system_property_get, "Android property get"),
            custom("__system_property_find", &shim_system_property_find, "Android property find"),
            custom("__system_property_read", &shim_system_property_read, "Android property read"),
            custom("__system_property_read_callback", &shim_system_property_read_callback, "Android property read_callback"),
            custom("property_get", &shim_property_get, "cutils property_get"),
            custom("property_get_bool", &shim_property_get_bool, "cutils property_get_bool"),
            custom("_ZN7android4base14CachedPropertyC1EPKc", &shim_cached_property_ctor, "libbase CachedProperty ctor"),
            custom("_ZN7android4base14CachedProperty3GetEPb", &shim_cached_property_get, "libbase CachedProperty::Get"),

            custom("dlopen", &shim_dlopen, "virtual Android dlopen"),
            custom("android_dlopen_ext", &shim_dlopen, "virtual Android dlopen_ext"),
            custom("android_load_sphal_library", &shim_dlopen, "virtual Android sphal dlopen"),
            const_zero("atrace_get_enabled_tags", "Android systrace tags disabled"),
            noop("atrace_int64_body", "Android systrace int64 counter"),
            const_zero("__system_property_set", "Android property set"),
            const_zero("__register_atfork", "atfork handler registration"),
            custom("dlsym", &shim_dlsym, "virtual Android dlsym"),
            custom("dlclose", &shim_dlclose, "virtual Android dlclose"),
            custom("dlerror", &shim_dlerror, "virtual Android dlerror"),
            custom("getauxval", &shim_getauxval, "ARM64 Bionic getauxval"),
            custom("__cxa_thread_atexit_impl", &shim_cxa_thread_atexit_impl, "TLS destructor registration"),
            const_zero("__cxa_atexit", "process atexit registration"),
        });
        registerUnifiedLibcStubsInto(*r);
        return r;
    }();
    return *reg;
}

} // namespace mali_bionic

extern "C" {

int mali_bionic_pthread_mutexattr_init(uint32_t *guest_attr) {
    if (!guest_attr) return EINVAL;
    *guest_attr = MALI_BIONIC_PTHREAD_MUTEX_NORMAL;
    return 0;
}

int mali_bionic_pthread_mutexattr_destroy(uint32_t *guest_attr) {
    if (!guest_attr) return EINVAL;
    *guest_attr = 0;
    return 0;
}

int mali_bionic_pthread_mutexattr_settype(uint32_t *guest_attr, int type) {
    if (!guest_attr) return EINVAL;
    if (type != MALI_BIONIC_PTHREAD_MUTEX_NORMAL &&
        type != MALI_BIONIC_PTHREAD_MUTEX_RECURSIVE &&
        type != MALI_BIONIC_PTHREAD_MUTEX_ERRORCHECK) {
        return EINVAL;
    }
    *guest_attr = static_cast<uint32_t>(type);
    return 0;
}

int mali_bionic_pthread_mutexattr_gettype(const uint32_t *guest_attr, int *out_type) {
    if (!guest_attr || !out_type) return EINVAL;
    *out_type = static_cast<int>(*guest_attr);
    return 0;
}

int mali_bionic_pthread_mutex_init(uint32_t *guest_mutex, const uint32_t *guest_attr) {
    if (!guest_mutex) return EINVAL;
    asAtomic32(guest_mutex)->store(0, std::memory_order_relaxed);
    int type = MALI_BIONIC_PTHREAD_MUTEX_NORMAL;
    if (guest_attr) {
        uint32_t raw_attr = *guest_attr;
        // Accept both raw Bionic mutex type (0/1/2) and legacy 0x4D410000|type encoding.
        type = static_cast<int>(raw_attr & 0x3U);
    }
    std::lock_guard<std::mutex> lk(g_meta_mu);
    uintptr_t key = reinterpret_cast<uintptr_t>(guest_mutex);
    if (type == MALI_BIONIC_PTHREAD_MUTEX_NORMAL) {
        g_mutex_meta.erase(key);
    } else {
        g_mutex_meta[key] = MutexMeta{type, 0, 0};
    }
    return 0;
}

int mali_bionic_pthread_mutex_destroy(uint32_t *guest_mutex) {
    if (!guest_mutex) return EINVAL;
    asAtomic32(guest_mutex)->store(0, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_meta_mu);
    g_mutex_meta.erase(reinterpret_cast<uintptr_t>(guest_mutex));
    return 0;
}

int mali_bionic_pthread_mutex_lock(uint32_t *guest_mutex) {
    if (!guest_mutex) return EINVAL;
    mali_bionic::detail::g_mutex_locks.fetch_add(1, std::memory_order_relaxed);

    uintptr_t key = reinterpret_cast<uintptr_t>(guest_mutex);
    int special_type = MALI_BIONIC_PTHREAD_MUTEX_NORMAL;
    pid_t me = static_cast<pid_t>(syscall(SYS_gettid));
    {
        std::lock_guard<std::mutex> lk(g_meta_mu);
        auto it = g_mutex_meta.find(key);
        if (it == g_mutex_meta.end()) {
            // Detect Bionic static initializers in guest .data:
            // PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP = 0x4000 (1 << 14),
            // PTHREAD_ERRORCHECK_MUTEX_INITIALIZER_NP = 0x8000 (2 << 14).
            uint32_t raw = asAtomic32(guest_mutex)->load(std::memory_order_acquire);
            if (raw == 0x4000U || raw == 0x8000U) {
                int promoted_type = (raw == 0x4000U) ? MALI_BIONIC_PTHREAD_MUTEX_RECURSIVE
                                                     : MALI_BIONIC_PTHREAD_MUTEX_ERRORCHECK;
                asAtomic32(guest_mutex)->compare_exchange_strong(
                    raw, 0U, std::memory_order_acq_rel, std::memory_order_relaxed);
                it = g_mutex_meta.emplace(key, MutexMeta{promoted_type, 0, 0}).first;
            }
        }
        if (it != g_mutex_meta.end()) {
            special_type = it->second.type;
            if (it->second.owner_tid == me) {
                if (special_type == MALI_BIONIC_PTHREAD_MUTEX_RECURSIVE) {
                    it->second.recursion++;
                    return 0;
                }
                if (special_type == MALI_BIONIC_PTHREAD_MUTEX_ERRORCHECK) {
                    return EDEADLK;
                }
            }
        }
    }

    futexMutexLockRaw(guest_mutex);

    if (special_type != MALI_BIONIC_PTHREAD_MUTEX_NORMAL) {
        std::lock_guard<std::mutex> lk(g_meta_mu);
        auto it = g_mutex_meta.find(key);
        if (it != g_mutex_meta.end()) {
            it->second.owner_tid = me;
            it->second.recursion = 1;
        }
    }
    return 0;
}

int mali_bionic_pthread_mutex_trylock(uint32_t *guest_mutex) {
    if (!guest_mutex) return EINVAL;
    uintptr_t key = reinterpret_cast<uintptr_t>(guest_mutex);
    int special_type = MALI_BIONIC_PTHREAD_MUTEX_NORMAL;
    pid_t me = static_cast<pid_t>(syscall(SYS_gettid));
    {
        std::lock_guard<std::mutex> lk(g_meta_mu);
        auto it = g_mutex_meta.find(key);
        if (it == g_mutex_meta.end()) {
            uint32_t raw = asAtomic32(guest_mutex)->load(std::memory_order_acquire);
            if (raw == 0x4000U || raw == 0x8000U) {
                int promoted_type = (raw == 0x4000U) ? MALI_BIONIC_PTHREAD_MUTEX_RECURSIVE
                                                     : MALI_BIONIC_PTHREAD_MUTEX_ERRORCHECK;
                asAtomic32(guest_mutex)->compare_exchange_strong(
                    raw, 0U, std::memory_order_acq_rel, std::memory_order_relaxed);
                it = g_mutex_meta.emplace(key, MutexMeta{promoted_type, 0, 0}).first;
            }
        }
        if (it != g_mutex_meta.end()) {
            special_type = it->second.type;
            if (it->second.owner_tid == me) {
                if (special_type == MALI_BIONIC_PTHREAD_MUTEX_RECURSIVE) {
                    it->second.recursion++;
                    mali_bionic::detail::g_mutex_locks.fetch_add(1, std::memory_order_relaxed);
                    return 0;
                }
                return EBUSY;
            }
        }
    }

    uint32_t expected = 0;
    if (!asAtomic32(guest_mutex)->compare_exchange_strong(
            expected, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
        return EBUSY;
    }
    mali_bionic::detail::g_mutex_locks.fetch_add(1, std::memory_order_relaxed);
    if (special_type != MALI_BIONIC_PTHREAD_MUTEX_NORMAL) {
        std::lock_guard<std::mutex> lk(g_meta_mu);
        auto it = g_mutex_meta.find(key);
        if (it != g_mutex_meta.end()) {
            it->second.owner_tid = me;
            it->second.recursion = 1;
        }
    }
    return 0;
}

int mali_bionic_pthread_mutex_unlock(uint32_t *guest_mutex) {
    if (!guest_mutex) return EINVAL;
    uintptr_t key = reinterpret_cast<uintptr_t>(guest_mutex);
    pid_t me = static_cast<pid_t>(syscall(SYS_gettid));
    {
        std::lock_guard<std::mutex> lk(g_meta_mu);
        auto it = g_mutex_meta.find(key);
        if (it != g_mutex_meta.end()) {
            if (it->second.type == MALI_BIONIC_PTHREAD_MUTEX_ERRORCHECK && it->second.owner_tid != me) {
                return EPERM;
            }
            if (it->second.type == MALI_BIONIC_PTHREAD_MUTEX_RECURSIVE) {
                if (it->second.owner_tid != me) return EPERM;
                if (it->second.recursion > 1) {
                    it->second.recursion--;
                    return 0;
                }
            }
            it->second.owner_tid = 0;
            it->second.recursion = 0;
        }
    }
    futexMutexUnlockRaw(guest_mutex);
    return 0;
}

int mali_bionic_pthread_condattr_init(uint32_t *guest_attr) {
    if (!guest_attr) return EINVAL;
    *guest_attr = CLOCK_REALTIME;
    return 0;
}

int mali_bionic_pthread_condattr_destroy(uint32_t *guest_attr) {
    if (!guest_attr) return EINVAL;
    *guest_attr = 0;
    return 0;
}

int mali_bionic_pthread_condattr_setclock(uint32_t *guest_attr, int clock_id) {
    if (!guest_attr) return EINVAL;
    *guest_attr = static_cast<uint32_t>(clock_id);
    return 0;
}

int mali_bionic_pthread_condattr_getclock(const uint32_t *guest_attr, int *out_clock_id) {
    if (!guest_attr || !out_clock_id) return EINVAL;
    *out_clock_id = static_cast<int>(*guest_attr);
    return 0;
}

int mali_bionic_pthread_cond_init(uint32_t *guest_cond, const uint32_t *guest_attr) {
    if (!guest_cond) return EINVAL;
    asAtomic32(guest_cond)->store(0, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_meta_mu);
    uintptr_t key = reinterpret_cast<uintptr_t>(guest_cond);
    if (guest_attr && *guest_attr != CLOCK_REALTIME) {
        g_cond_clock[key] = static_cast<int>(*guest_attr);
    } else {
        g_cond_clock.erase(key);
    }
    return 0;
}

int mali_bionic_pthread_cond_destroy(uint32_t *guest_cond) {
    if (!guest_cond) return EINVAL;
    asAtomic32(guest_cond)->store(0, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_meta_mu);
    g_cond_clock.erase(reinterpret_cast<uintptr_t>(guest_cond));
    return 0;
}

int mali_bionic_pthread_cond_wait(uint32_t *guest_cond, uint32_t *guest_mutex) {
    if (!guest_cond || !guest_mutex) return EINVAL;
    mali_bionic::detail::g_cond_waits.fetch_add(1, std::memory_order_relaxed);
    uint32_t seq = asAtomic32(guest_cond)->load(std::memory_order_acquire);
    int urc = mali_bionic_pthread_mutex_unlock(guest_mutex);
    if (urc != 0) return urc;
    futex_wait(guest_cond, seq, nullptr);
    return mali_bionic_pthread_mutex_lock(guest_mutex);
}

int mali_bionic_pthread_cond_timedwait(uint32_t *guest_cond,
                                       uint32_t *guest_mutex,
                                       const struct timespec *abstime) {
    if (!guest_cond || !guest_mutex || !abstime) return EINVAL;
    if (abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000L) return EINVAL;
    mali_bionic::detail::g_cond_waits.fetch_add(1, std::memory_order_relaxed);

    int clk_id = CLOCK_REALTIME;
    {
        std::lock_guard<std::mutex> lk(g_meta_mu);
        auto it = g_cond_clock.find(reinterpret_cast<uintptr_t>(guest_cond));
        if (it != g_cond_clock.end()) clk_id = translateBionicClockId(it->second);
    }

    uint32_t seq = asAtomic32(guest_cond)->load(std::memory_order_acquire);
    struct timespec now{};
    clock_gettime(clk_id, &now);

    struct timespec rel{};
    rel.tv_sec = abstime->tv_sec - now.tv_sec;
    rel.tv_nsec = abstime->tv_nsec - now.tv_nsec;
    if (rel.tv_nsec < 0) {
        rel.tv_sec -= 1;
        rel.tv_nsec += 1000000000L;
    }

    int urc = mali_bionic_pthread_mutex_unlock(guest_mutex);
    if (urc != 0) return urc;

    int wait_err = 0;
    if (rel.tv_sec < 0 || (rel.tv_sec == 0 && rel.tv_nsec == 0)) {
        wait_err = ETIMEDOUT;
    } else {
        int frc = futex_wait(guest_cond, seq, &rel);
        if (frc < 0 && errno == ETIMEDOUT) {
            wait_err = ETIMEDOUT;
        }
    }

    int lrc = mali_bionic_pthread_mutex_lock(guest_mutex);
    return (lrc != 0) ? lrc : wait_err;
}

int mali_bionic_pthread_cond_signal(uint32_t *guest_cond) {
    if (!guest_cond) return EINVAL;
    asAtomic32(guest_cond)->fetch_add(1, std::memory_order_release);
    mali_bionic::detail::g_cond_wakes.fetch_add(1, std::memory_order_relaxed);
    futex_wake(guest_cond, 1);
    return 0;
}

int mali_bionic_pthread_cond_broadcast(uint32_t *guest_cond) {
    if (!guest_cond) return EINVAL;
    asAtomic32(guest_cond)->fetch_add(1, std::memory_order_release);
    mali_bionic::detail::g_cond_wakes.fetch_add(1, std::memory_order_relaxed);
    futex_wake(guest_cond, INT_MAX);
    return 0;
}

int mali_bionic_pthread_rwlock_init(uint32_t *guest_rwlock, const void * /*guest_attr*/) {
    if (!guest_rwlock) return EINVAL;
    asAtomic32(guest_rwlock)->store(0, std::memory_order_relaxed);
    return 0;
}

int mali_bionic_pthread_rwlock_destroy(uint32_t *guest_rwlock) {
    if (!guest_rwlock) return EINVAL;
    asAtomic32(guest_rwlock)->store(0, std::memory_order_relaxed);
    return 0;
}

int mali_bionic_pthread_rwlock_rdlock(uint32_t *guest_rwlock) {
    if (!guest_rwlock) return EINVAL;
    auto *st = asAtomic32(guest_rwlock);
    while (true) {
        uint32_t cur = st->load(std::memory_order_relaxed);
        if (cur == 0x80000000U) {
            futex_wait(guest_rwlock, cur, nullptr);
            continue;
        }
        if (st->compare_exchange_weak(cur, cur + 1, std::memory_order_acquire, std::memory_order_relaxed)) {
            return 0;
        }
    }
}

int mali_bionic_pthread_rwlock_wrlock(uint32_t *guest_rwlock) {
    if (!guest_rwlock) return EINVAL;
    auto *st = asAtomic32(guest_rwlock);
    while (true) {
        uint32_t expected = 0;
        if (st->compare_exchange_weak(expected, 0x80000000U, std::memory_order_acquire, std::memory_order_relaxed)) {
            return 0;
        }
        futex_wait(guest_rwlock, expected, nullptr);
    }
}

int mali_bionic_pthread_rwlock_unlock(uint32_t *guest_rwlock) {
    if (!guest_rwlock) return EINVAL;
    auto *st = asAtomic32(guest_rwlock);
    uint32_t cur = st->load(std::memory_order_relaxed);
    if (cur == 0x80000000U) {
        st->store(0, std::memory_order_release);
        futex_wake(guest_rwlock, INT_MAX);
        return 0;
    }
    if (st->fetch_sub(1, std::memory_order_release) == 1) {
        futex_wake(guest_rwlock, INT_MAX);
    }
    return 0;
}

int mali_bionic_pthread_once(uint32_t *once_ctrl, uint64_t init_routine_va) {
    if (!once_ctrl || !init_routine_va) return EINVAL;
    auto *st = asAtomic32(once_ctrl);
    if (st->load(std::memory_order_acquire) == 2U) return 0;

    uint32_t expected = 0;
    if (st->compare_exchange_strong(expected, 1U, std::memory_order_acquire, std::memory_order_relaxed)) {
        alignas(16) uint8_t once_stack[65536];
        AOTCPUState cpu{};
        cpu.sp = (reinterpret_cast<uintptr_t>(once_stack + sizeof(once_stack)) & ~uintptr_t(15)) - 16;
        cpu.tpidr_el0 = g_current_tpidr_el0;
        auto dispatch = g_guest_dispatcher.load(std::memory_order_acquire);
        if (dispatch) {
            dispatch(&cpu, init_routine_va);
        } else {
            using DirectInitFn = void (*)(void);
            reinterpret_cast<DirectInitFn>(init_routine_va)();
        }
        st->store(2U, std::memory_order_release);
        futex_wake(once_ctrl, INT_MAX);
        return 0;
    }

    while (st->load(std::memory_order_acquire) != 2U) {
        futex_wait(once_ctrl, 1U, nullptr);
    }
    return 0;
}

void mali_bionic_set_guest_dispatcher(MaliBionicGuestEntryDispatcher fn) {
    g_guest_dispatcher.store(fn, std::memory_order_release);
}

int mali_bionic_pthread_create(uint64_t *thread_out,
                               const void * /*guest_attr*/,
                               uint64_t start_routine_va,
                               uint64_t arg) {
    if (!start_routine_va) return EINVAL;
    auto *launch = new GuestThreadLaunch{
        start_routine_va,
        arg,
        g_guest_dispatcher.load(std::memory_order_acquire),
    };
    pthread_t host_tid = 0;
    int rc = pthread_create(&host_tid, nullptr, &guestThreadBootstrap, launch);
    if (rc != 0) {
        delete launch;
        return rc;
    }
    mali_bionic::detail::g_threads_created.fetch_add(1, std::memory_order_relaxed);
    if (thread_out) {
        *thread_out = static_cast<uint64_t>(host_tid);
    }
    return 0;
}

int mali_bionic_pthread_join(uint64_t thread_id, uint64_t *retval_out) {
    void *ret = nullptr;
    int rc = pthread_join(static_cast<pthread_t>(thread_id), retval_out ? &ret : nullptr);
    if (rc == 0 && retval_out) {
        *retval_out = reinterpret_cast<uint64_t>(ret);
    }
    return rc;
}

int mali_bionic_pthread_detach(uint64_t thread_id) {
    return pthread_detach(static_cast<pthread_t>(thread_id));
}

uint64_t mali_bionic_pthread_self(void) {
    return static_cast<uint64_t>(pthread_self());
}

uint64_t mali_bionic_current_tpidr_el0(void) {
    return g_current_tpidr_el0;
}

int mali_bionic_pthread_key_create(uint32_t *key_out, uint64_t destructor_va) {
    if (!key_out) return EINVAL;
    std::lock_guard<std::mutex> lk(g_tls_key_mu);
    for (uint32_t i = 0; i < kMaxTlsKeys; ++i) {
        if (!g_tls_key_used[i]) {
            g_tls_key_used[i] = true;
            g_tls_key_dtor[i] = destructor_va;
            *key_out = i;
            mali_bionic::detail::g_tls_slots.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
    }
    return EAGAIN;
}

int mali_bionic_pthread_key_delete(uint32_t key) {
    if (key >= kMaxTlsKeys) return EINVAL;
    std::lock_guard<std::mutex> lk(g_tls_key_mu);
    if (!g_tls_key_used[key]) return EINVAL;
    g_tls_key_used[key] = false;
    g_tls_key_dtor[key] = 0;
    return 0;
}

int mali_bionic_pthread_setspecific(uint32_t key, uint64_t value) {
    if (key >= kMaxTlsKeys) return EINVAL;
    g_tls_values[key] = value;
    return 0;
}

uint64_t mali_bionic_pthread_getspecific(uint32_t key) {
    if (key >= kMaxTlsKeys) return 0;
    return g_tls_values[key];
}

int *mali_bionic_errno(void) {
    return &g_bionic_errno_tls;
}

int mali_bionic_clock_gettime(int bionic_clk_id, struct timespec *tp) {
    if (!tp) {
        g_bionic_errno_tls = EFAULT;
        return -1;
    }
    int rc = clock_gettime(translateBionicClockId(bionic_clk_id), tp);
    if (rc != 0) g_bionic_errno_tls = errno;
    return rc;
}

int mali_bionic_prctl(int option,
                      unsigned long arg2,
                      unsigned long arg3,
                      unsigned long arg4,
                      unsigned long arg5) {
    if (option == kAndroidPrSetVma) {
        // Android anonymous VMA naming (`PR_SET_VMA_ANON_NAME`) is not enabled on
        // all host kernels; succeed cleanly rather than failing with EINVAL.
        return 0;
    }
    int rc = prctl(option, arg2, arg3, arg4, arg5);
    if (rc < 0) g_bionic_errno_tls = errno;
    return rc;
}

long mali_bionic_sysconf(int bionic_name) {
    switch (bionic_name) {
        case kBionicScArgMax:
            return sysconf(_SC_ARG_MAX);
        case kBionicScClkTck:
            return sysconf(_SC_CLK_TCK);
        case kBionicScPagesize:
        case kBionicScPageSize:
            return sysconf(_SC_PAGESIZE);
        case kBionicScNprocessorsConf:
            return sysconf(_SC_NPROCESSORS_CONF);
        case kBionicScNprocessorsOnln:
            return sysconf(_SC_NPROCESSORS_ONLN);
        default: {
            long rc = sysconf(bionic_name);
            if (rc < 0) g_bionic_errno_tls = errno;
            return rc;
        }
    }
}

int mali_bionic_gettid(void) {
    return static_cast<int>(syscall(SYS_gettid));
}


int mali_bionic_dispatch_plt_symbol(const char *symbol_name, AOTCPUState *cpu) {
    if (!symbol_name) return 0;
    mali_bionic::detail::g_dsl_dispatches.fetch_add(1, std::memory_order_relaxed);
    return mali_bionic::BionicStubRegistry::defaultRegistry().dispatch(symbol_name, cpu) ? 1 : 0;
}

uint64_t mali_bionic_runtime_get_stub_hit_count(const char *symbol_name) {
    if (!symbol_name) return 0;
    return mali_bionic::BionicStubRegistry::defaultRegistry().hitCount(symbol_name);
}

void *mali_bionic_dlopen(const char *filename, int /*flags*/) {
    mali_bionic::detail::g_dl_lookups.fetch_add(1, std::memory_order_relaxed);
    if (!filename || filename[0] == '\0') {
        return reinterpret_cast<void *>(0xD1000001ULL);
    }
    static const char *const kVirtualLibs[] = {
        "libandroid.so", "liblog.so", "libnativewindow.so",
        "libhardware.so", "libsync.so", "libdmabufheap.so",
        "libc.so", "libdl.so", "libm.so", "libz.so",
    };
    for (size_t i = 0; i < sizeof(kVirtualLibs) / sizeof(kVirtualLibs[0]); ++i) {
        if (std::strstr(filename, kVirtualLibs[i]) != nullptr) {
            return reinterpret_cast<void *>(0xD1000010ULL + i);
        }
    }
    return nullptr;
}

void *mali_bionic_dlsym(void *handle, const char *symbol) {
    mali_bionic::detail::g_dl_lookups.fetch_add(1, std::memory_order_relaxed);
    if (!handle || !symbol || symbol[0] == '\0') return nullptr;
    if (std::strcmp(symbol, "__android_log_print") == 0 ||
        std::strcmp(symbol, "__android_log_write") == 0 ||
        std::strcmp(symbol, "__android_log_vprint") == 0 ||
        std::strcmp(symbol, "android_get_device_api_level") == 0) {
        return reinterpret_cast<void *>(0xD1500001ULL);
    }
    return nullptr;
}

int mali_bionic_dlclose(void * /*handle*/) {
    return 0;
}

const char *mali_bionic_dlerror(void) {
    return nullptr;
}

unsigned long mali_bionic_getauxval(unsigned long type) {
    static const uint8_t kRandomBytes[16] = {
        0x4d, 0x61, 0x6c, 0x69, 0x52, 0x35, 0x34, 0x70,
        0x33, 0x41, 0x4f, 0x54, 0x56, 0x32, 0x36, 0x01,
    };
    switch (type) {
        case 6UL:  // AT_PAGESZ
            return 4096UL;
        case 16UL: // AT_HWCAP (FP | ASIMD | AES | PMULL | SHA1 | SHA2 | CRC32 | ATOMICS)
            return 0x11ffUL;
        case 17UL: // AT_CLKTCK
            return 100UL;
        case 23UL: // AT_SECURE
            return 0UL;
        case 25UL: // AT_RANDOM
            return reinterpret_cast<unsigned long>(kRandomBytes);
        case 26UL: // AT_HWCAP2
            return 0UL;
        default:
            return 0UL;
    }
}

namespace {
struct ThreadAtexitEntry {
    uint64_t dtor_va;
    uint64_t obj;
};
struct ThreadAtexitList {
    std::vector<ThreadAtexitEntry> entries;
    ~ThreadAtexitList() {
        entries.clear();
    }
};
thread_local ThreadAtexitList t_cxa_thread_atexit;
} // namespace

int mali_bionic_cxa_thread_atexit_impl(uint64_t dtor_va, uint64_t obj, uint64_t /*dso_handle*/) {
    t_cxa_thread_atexit.entries.push_back(ThreadAtexitEntry{dtor_va, obj});
    return 0;
}

} // extern "C"


extern "C" int64_t mali_bionic_cxa_guard_acquire(uint64_t guard_va) {
    if (!guard_va) return 0;
    auto *g = reinterpret_cast<std::atomic<uint8_t> *>(guard_va);
    for (;;) {
        uint8_t cur = g->load(std::memory_order_acquire);
        if ((cur & 1U) != 0U) return 0;
        if (cur == 0U) {
            uint8_t expected = 0U;
            if (g->compare_exchange_strong(expected, 2U,
                                           std::memory_order_acq_rel,
                                           std::memory_order_acquire)) {
                return 1;
            }
        }
        sched_yield();
    }
}

extern "C" void mali_bionic_cxa_guard_release(uint64_t guard_va) {
    if (!guard_va) return;
    auto *g = reinterpret_cast<std::atomic<uint8_t> *>(guard_va);
    g->store(1U, std::memory_order_release);
}

extern "C" void mali_bionic_cxa_guard_abort(uint64_t guard_va) {
    if (!guard_va) return;
    auto *g = reinterpret_cast<std::atomic<uint8_t> *>(guard_va);
    g->store(0U, std::memory_order_release);
}

extern "C" int mali_bionic_dispatch_libcxx_sync_plt(const char *sym, AOTCPUState *cpu) {
    if (!sym || !cpu) return 0;
    // std::__1::mutex
    if (std::strncmp(sym, "_ZNSt3__15mutex", 15) == 0) {
        auto *m = reinterpret_cast<uint32_t *>(cpu->x[0]);
        if (std::strstr(sym, "8try_lock")) {
            cpu->x[0] = (mali_bionic_pthread_mutex_trylock(m) == 0) ? 1ULL : 0ULL;
            return 1;
        }
        if (std::strstr(sym, "4lock")) {
            mali_bionic_pthread_mutex_lock(m);
            cpu->x[0] = 0;
            return 1;
        }
        if (std::strstr(sym, "6unlock")) {
            mali_bionic_pthread_mutex_unlock(m);
            cpu->x[0] = 0;
            return 1;
        }
        if (std::strstr(sym, "D1Ev") || std::strstr(sym, "D2Ev")) {
            mali_bionic_pthread_mutex_destroy(m);
            cpu->x[0] = 0;
            return 1;
        }
        cpu->x[0] = 0;
        return 1;
    }
    // std::__1::recursive_mutex
    if (std::strncmp(sym, "_ZNSt3__115recursive_mutex", 26) == 0) {
        auto *m = reinterpret_cast<uint32_t *>(cpu->x[0]);
        if (std::strstr(sym, "C1Ev") || std::strstr(sym, "C2Ev")) {
            uint32_t attr = 0;
            mali_bionic_pthread_mutexattr_init(&attr);
            mali_bionic_pthread_mutexattr_settype(&attr, MALI_BIONIC_PTHREAD_MUTEX_RECURSIVE);
            mali_bionic_pthread_mutex_init(m, &attr);
            cpu->x[0] = 0;
            return 1;
        }
        if (std::strstr(sym, "8try_lock")) {
            cpu->x[0] = (mali_bionic_pthread_mutex_trylock(m) == 0) ? 1ULL : 0ULL;
            return 1;
        }
        if (std::strstr(sym, "4lock")) {
            mali_bionic_pthread_mutex_lock(m);
            cpu->x[0] = 0;
            return 1;
        }
        if (std::strstr(sym, "6unlock")) {
            mali_bionic_pthread_mutex_unlock(m);
            cpu->x[0] = 0;
            return 1;
        }
        if (std::strstr(sym, "D1Ev") || std::strstr(sym, "D2Ev")) {
            mali_bionic_pthread_mutex_destroy(m);
            cpu->x[0] = 0;
            return 1;
        }
        cpu->x[0] = 0;
        return 1;
    }
    // std::__1::condition_variable
    if (std::strncmp(sym, "_ZNSt3__118condition_variable", 29) == 0) {
        auto *cv = reinterpret_cast<uint32_t *>(cpu->x[0]);
        if (std::strstr(sym, "10notify_one")) {
            mali_bionic_pthread_cond_signal(cv);
            cpu->x[0] = 0;
            return 1;
        }
        if (std::strstr(sym, "10notify_all")) {
            mali_bionic_pthread_cond_broadcast(cv);
            cpu->x[0] = 0;
            return 1;
        }
        if (std::strstr(sym, "4wait") && !std::strstr(sym, "timed")) {
            // unique_lock<mutex>& holds mutex* at offset 0.
            auto **ul = reinterpret_cast<uint32_t **>(cpu->x[1]);
            if (ul && *ul) {
                mali_bionic_pthread_cond_wait(cv, *ul);
            }
            cpu->x[0] = 0;
            return 1;
        }
        if (std::strstr(sym, "D1Ev") || std::strstr(sym, "D2Ev")) {
            mali_bionic_pthread_cond_destroy(cv);
            cpu->x[0] = 0;
            return 1;
        }
        cpu->x[0] = 0;
        return 1;
    }
    // std::__1::__shared_mutex_base
    if (std::strncmp(sym, "_ZNSt3__119__shared_mutex_base", 30) == 0) {
        auto *rw = reinterpret_cast<uint32_t *>(cpu->x[0]);
        if (std::strstr(sym, "11lock_shared")) {
            mali_bionic_pthread_rwlock_rdlock(rw);
            cpu->x[0] = 0;
            return 1;
        }
        if (std::strstr(sym, "13unlock_shared") || std::strstr(sym, "6unlock")) {
            mali_bionic_pthread_rwlock_unlock(rw);
            cpu->x[0] = 0;
            return 1;
        }
        if (std::strstr(sym, "4lock")) {
            mali_bionic_pthread_rwlock_wrlock(rw);
            cpu->x[0] = 0;
            return 1;
        }
        if (std::strstr(sym, "C1Ev") || std::strstr(sym, "C2Ev")) {
            mali_bionic_pthread_rwlock_init(rw, nullptr);
            cpu->x[0] = 0;
            return 1;
        }
        cpu->x[0] = 0;
        return 1;
    }
    return 0;
}
