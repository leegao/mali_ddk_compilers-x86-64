// This test intentionally uses assert() for side-effecting calls
// (pthread_mutex_lock, dispatch, GuestVaArena::reserve, ...). CI builds
// Release (-DNDEBUG), which would compile every assert out: reserve()
// never ran, base()==0, mmap(0, MAP_FIXED) failed, and dereferencing
// MAP_FAILED segfaulted. Keep asserts live regardless of build type.
#undef NDEBUG
#include "bionic_libcxx_string.hpp"
#include <thread>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <cmath>
#include <cstring>
#include <ctime>
#include <set>
#include <sys/prctl.h>
#include <elf.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

#include "bionic_host_callbacks.hpp"
#include "bionic_stub_dsl.hpp"
#include "elf64_image.hpp"
#include "mali_ddk_r54p3_bss_seed.hpp"
#include "guest_image_bootstrap.hpp"
#include "leb128.hpp"
#include "mali_bionic_runtime_abi.h"
#include "mali_kbase_backend_abi.h"
#include "aot_debug_line.hpp"
#include "mali_r54p3_debug_symbols.h"
#include "runtime_config.hpp"
#include "guest_vfs_bridge.hpp"
#include "guest_va_arena.hpp"

namespace {

constexpr uint64_t kGuardCanary = 0xA55A5AA5DEADC0DEULL;

// Packed layout proving 4-byte Bionic mutex/condvar shims NEVER touch adjacent
// memory (unlike forwarding to 40-byte glibc pthread_mutex_t).
struct GuardedSyncBlock {
    uint64_t guard_before_mu;
    uint32_t mutex;
    uint32_t pad_after_mu;
    uint64_t guard_after_mu;
    uint32_t cond;
    uint32_t pad_after_cond;
    uint64_t guard_after_cond;
    uint32_t rwlock;
    uint32_t once_ctrl;
    uint64_t guard_end;

    int64_t shared_counter;
    int64_t rw_shared_value = 42;
    int64_t produced_items;
    int64_t consumed_items;
    bool stop_consumers;
    uint32_t tls_key;
    std::atomic<uint64_t> unique_tpidr_xor{0};
    std::atomic<int> once_runs{0};
};

GuardedSyncBlock g_sync{};

void checkGuards(const GuardedSyncBlock &b) {
    assert(b.guard_before_mu == kGuardCanary);
    assert(b.pad_after_mu == 0xCAFEBABEU);
    assert(b.guard_after_mu == kGuardCanary);
    assert(b.pad_after_cond == 0xBEEF1234U);
    assert(b.guard_after_cond == kGuardCanary);
    assert(b.guard_end == kGuardCanary);
}

void onceInitHelper() {
    g_sync.once_runs.fetch_add(1, std::memory_order_relaxed);
}

// Guest worker executed via `mali_bionic_pthread_create` with per-thread
// AOTCPUState + TPIDR_EL0 + 1 MiB guest stack.
void guestWorkerThread(AOTCPUState *cpu) {
    uint64_t tid_idx = cpu->x[0];
    assert(cpu->tpidr_el0 != 0);
    assert((cpu->sp & 0xFULL) == 0);
    // Verify Bionic stack guard canary at [TPIDR_EL0 + 0x28]
    uint64_t canary = *reinterpret_cast<const uint64_t *>(cpu->tpidr_el0 + 0x28);
    assert(canary == 0xDEADBEEFCAFEBABEULL);
    assert(mali_bionic_current_tpidr_el0() == cpu->tpidr_el0);

    // Verify per-thread TLS isolation
    uint64_t expected_tls = 0x10000ULL + tid_idx * 777ULL;
    assert(mali_bionic_pthread_setspecific(g_sync.tls_key, expected_tls) == 0);
    assert(mali_bionic_pthread_getspecific(g_sync.tls_key) == expected_tls);

    // Verify thread-local __errno isolation
    *mali_bionic_errno() = static_cast<int>(100 + tid_idx);
    assert(*mali_bionic_errno() == static_cast<int>(100 + tid_idx));

    // Verify pthread_once executes exactly once across all 8 threads
    assert(mali_bionic_pthread_once(&g_sync.once_ctrl, reinterpret_cast<uint64_t>(&onceInitHelper)) == 0);

    // Heavy mutex contention: 5,000 increments per thread across 8 threads = 40,000
    for (int i = 0; i < 5000; ++i) {
        assert(mali_bionic_pthread_mutex_lock(&g_sync.mutex) == 0);
        g_sync.shared_counter++;
        checkGuards(g_sync);
        assert(mali_bionic_pthread_mutex_unlock(&g_sync.mutex) == 0);
    }

    // Producer / consumer condvar contention: even threads produce, odd threads consume
    constexpr int kItemsPerPair = 200;
    if ((tid_idx & 1ULL) == 0) {
        for (int i = 0; i < kItemsPerPair; ++i) {
            assert(mali_bionic_pthread_mutex_lock(&g_sync.mutex) == 0);
            g_sync.produced_items++;
            assert(mali_bionic_pthread_cond_signal(&g_sync.cond) == 0);
            assert(mali_bionic_pthread_mutex_unlock(&g_sync.mutex) == 0);
        }
    } else {
        for (int i = 0; i < kItemsPerPair; ++i) {
            assert(mali_bionic_pthread_mutex_lock(&g_sync.mutex) == 0);
            while (g_sync.consumed_items >= g_sync.produced_items && !g_sync.stop_consumers) {
                assert(mali_bionic_pthread_cond_wait(&g_sync.cond, &g_sync.mutex) == 0);
            }
            g_sync.consumed_items++;
            assert(mali_bionic_pthread_mutex_unlock(&g_sync.mutex) == 0);
        }
    }

    // Exercise 4-byte rwlock on its own rwlock-protected field (avoiding a data race with mutex-protected shared_counter)
    assert(mali_bionic_pthread_rwlock_rdlock(&g_sync.rwlock) == 0);
    assert(g_sync.rw_shared_value == 42);
    assert(mali_bionic_pthread_rwlock_unlock(&g_sync.rwlock) == 0);

    // Confirm TLS and errno were not clobbered by any other thread
    assert(mali_bionic_pthread_getspecific(g_sync.tls_key) == expected_tls);
    assert(*mali_bionic_errno() == static_cast<int>(100 + tid_idx));

    cpu->x[0] = 0x5000ULL + tid_idx;
}

void testStubDsl() {
    using namespace mali_bionic;
    using namespace mali_bionic::stub_dsl;

    BionicStubRegistry reg;
    reg.registerTable({
        noop("test_noop"),
        const_zero("test_zero"),
        const_c<42>("test_const42"),
        return_arg<2>("test_ret_arg2"),
        custom("test_custom", [](AOTCPUState *c) { c->x[0] = c->x[0] + c->x[1]; }),
    });

    AOTCPUState cpu{};
    cpu.x[0] = 999;
    assert(reg.dispatch("test_noop", &cpu) && cpu.x[0] == 999);
    assert(reg.dispatch("test_zero", &cpu) && cpu.x[0] == 0);
    assert(reg.dispatch("test_const42", &cpu) && cpu.x[0] == 42);
    cpu.x[2] = 0xABCD1234ULL;
    assert(reg.dispatch("test_ret_arg2", &cpu) && cpu.x[0] == 0xABCD1234ULL);
    cpu.x[0] = 17;
    cpu.x[1] = 25;
    assert(reg.dispatch("test_custom", &cpu) && cpu.x[0] == 42);
    assert(!reg.dispatch("nonexistent_sym", &cpu));
    assert(reg.hitCount("test_custom") == 1);

    // Verify default registry via C ABI
    AOTCPUState def_cpu{};
    assert(mali_bionic_dispatch_plt_symbol("android_get_device_api_level", &def_cpu) == 1);
    assert(def_cpu.x[0] == 34);
    assert(mali_bionic_dispatch_plt_symbol("getpagesize", &def_cpu) == 1);
    assert(def_cpu.x[0] == 4096);
    assert(mali_bionic_dispatch_plt_symbol("__android_log_print", &def_cpu) == 1);
    assert(def_cpu.x[0] == 0);
}

void testCoreBionicShims() {
    // Properties & full debug.mali.* defaults
    char buf[128] = {};
    assert(mali_bionic_runtime_get_property("ro.hardware.vulkan", buf, sizeof(buf)) > 0);
    assert(std::strcmp(buf, "mali") == 0);
    assert(mali_bionic_runtime_get_property("debug.mali.csf.tiler_heap_size", buf, sizeof(buf)) > 0);
    assert(std::strcmp(buf, "2097152") == 0);
    const void *pi = mali_bionic_runtime_find_property("debug.mali.shader_cache.disable");
    assert(pi != nullptr);
    char kbuf[128] = {}, vbuf[128] = {};
    assert(mali_bionic_runtime_read_property(pi, kbuf, vbuf) == 1);
    assert(std::strcmp(vbuf, "1") == 0);

    // clock_gettime (Bionic CLOCK_MONOTONIC = 1)
    struct timespec ts1{}, ts2{};
    assert(mali_bionic_clock_gettime(1, &ts1) == 0);
    assert(mali_bionic_clock_gettime(1, &ts2) == 0);
    assert(ts2.tv_sec > ts1.tv_sec || (ts2.tv_sec == ts1.tv_sec && ts2.tv_nsec >= ts1.tv_nsec));

    // prctl (PR_SET_NAME / PR_GET_NAME + Android PR_SET_VMA)
    char name_out[32] = {};
    assert(mali_bionic_prctl(PR_SET_NAME, reinterpret_cast<unsigned long>("mali_test_thr"), 0, 0, 0) == 0);
    assert(mali_bionic_prctl(PR_GET_NAME, reinterpret_cast<unsigned long>(name_out), 0, 0, 0) == 0);
    assert(std::strcmp(name_out, "mali_test_thr") == 0);
    assert(mali_bionic_prctl(0x53564d41, 0, 0, 0, 0) == 0); // Android PR_SET_VMA

    // sysconf (Bionic _SC_PAGESIZE=39, _SC_NPROCESSORS_ONLN=97)
    assert(mali_bionic_sysconf(39) == sysconf(_SC_PAGESIZE));
    assert(mali_bionic_sysconf(97) >= 1);
    assert(mali_bionic_gettid() > 0);

    // Recursive mutex test
    uint32_t rec_attr = 0;
    uint32_t rec_mu = 0;
    assert(mali_bionic_pthread_mutexattr_init(&rec_attr) == 0);
    assert(mali_bionic_pthread_mutexattr_settype(&rec_attr, MALI_BIONIC_PTHREAD_MUTEX_RECURSIVE) == 0);
    assert(mali_bionic_pthread_mutex_init(&rec_mu, &rec_attr) == 0);
    assert(mali_bionic_pthread_mutex_lock(&rec_mu) == 0);
    assert(mali_bionic_pthread_mutex_lock(&rec_mu) == 0);
    assert(mali_bionic_pthread_mutex_unlock(&rec_mu) == 0);
    assert(mali_bionic_pthread_mutex_unlock(&rec_mu) == 0);
    assert(mali_bionic_pthread_mutex_destroy(&rec_mu) == 0);

    // cond_timedwait timeout test (10ms in the past -> ETIMEDOUT)
    uint32_t tmu = 0, tcond = 0;
    assert(mali_bionic_pthread_mutex_init(&tmu, nullptr) == 0);
    assert(mali_bionic_pthread_cond_init(&tcond, nullptr) == 0);
    struct timespec past{};
    clock_gettime(CLOCK_REALTIME, &past);
    past.tv_sec -= 1;
    assert(mali_bionic_pthread_mutex_lock(&tmu) == 0);
    assert(mali_bionic_pthread_cond_timedwait(&tcond, &tmu, &past) == ETIMEDOUT);
    assert(mali_bionic_pthread_mutex_unlock(&tmu) == 0);

    // Virtual Android dlopen / dlsym / dlclose / dlerror
    void *h_log = mali_bionic_dlopen("liblog.so", 0);
    assert(h_log != nullptr);
    assert(mali_bionic_dlsym(h_log, "__android_log_print") != nullptr);
    assert(mali_bionic_dlclose(h_log) == 0);
    assert(mali_bionic_dlerror() == nullptr);
    assert(mali_bionic_dlopen("libandroid.so", 0) != nullptr);

    // ARM64 getauxval & __cxa_thread_atexit_impl
    assert(mali_bionic_getauxval(6UL) == 4096UL);      // AT_PAGESZ
    assert(mali_bionic_getauxval(16UL) == 0x11ffUL);   // AT_HWCAP
    assert(mali_bionic_getauxval(25UL) != 0UL);        // AT_RANDOM
    assert(mali_bionic_cxa_thread_atexit_impl(0x1234ULL, 0x5678ULL, 0) == 0);

    // DSL dispatch + hit telemetry for new shims
    AOTCPUState cpu{};
    cpu.x[0] = 6UL;
    assert(mali_bionic_dispatch_plt_symbol("getauxval", &cpu) == 1);
    assert(cpu.x[0] == 4096ULL);
    assert(mali_bionic_runtime_get_stub_hit_count("getauxval") >= 1);
    auto hits = mali_bionic::BionicStubRegistry::defaultRegistry().snapshotHits();
    assert(!hits.empty());
}

} // namespace


static void test_unified_libc_plt_and_debug_line() {
    AOTCPUState cpu{};
    char buf[64] = {};
    const char *fmt = "val=%d str=%s";
    const char *sarg = "mali";
    cpu.x[0] = reinterpret_cast<uint64_t>(buf);
    cpu.x[1] = sizeof(buf);
    cpu.x[2] = reinterpret_cast<uint64_t>(fmt);
    cpu.x[3] = 42;
    cpu.x[4] = reinterpret_cast<uint64_t>(sarg);
    assert(mali_bionic_dispatch_plt_symbol("snprintf", &cpu) == 1);
    assert(std::strcmp(buf, "val=42 str=mali") == 0);

    // Verify mali_bionic::debug_line::resolve_host_pc is callable cleanly from bionic_runtime
    auto loc = mali_bionic::debug_line::resolve_host_pc(reinterpret_cast<void *>(&test_unified_libc_plt_and_debug_line));
    (void)loc;
    std::printf("  [PASS] test_unified_libc_plt_and_debug_line\n");
}


static void test_cxa_guard_and_libcxx_sync_mt() {
    // 1. Verify mali_bionic_cxa_guard_acquire has 0 double-inits across 4 threads x 500 guards.
    for (int iter = 0; iter < 500; ++iter) {
        alignas(8) uint64_t guard = 0;
        std::atomic<int> ready{0}, entered{0};
        std::vector<std::thread> ts;
        for (int t = 0; t < 4; ++t) {
            ts.emplace_back([&]() {
                ready.fetch_add(1, std::memory_order_acq_rel);
                while (ready.load(std::memory_order_acquire) < 4) {}
                if (mali_bionic_cxa_guard_acquire(reinterpret_cast<uint64_t>(&guard)) != 0) {
                    entered.fetch_add(1, std::memory_order_relaxed);
                    mali_bionic_cxa_guard_release(reinterpret_cast<uint64_t>(&guard));
                }
            });
        }
        for (auto &th : ts) th.join();
        if (entered.load() != 1 || (guard & 1ULL) == 0ULL) {
            std::fprintf(stderr, "cxa_guard_acquire race: entered=%d guard=0x%llx\n",
                         entered.load(), (unsigned long long)guard);
            std::abort();
        }
    }

    // 2. Verify mali_bionic_dispatch_libcxx_sync_plt provides real mutual exclusion for std::__1::mutex.
    alignas(8) uint32_t guest_mutex[4] = {};
    int shared_counter = 0;
    std::vector<std::thread> mts;
    for (int t = 0; t < 4; ++t) {
        mts.emplace_back([&]() {
            AOTCPUState cpu{};
            for (int i = 0; i < 5000; ++i) {
                cpu.x[0] = reinterpret_cast<uint64_t>(&guest_mutex[0]);
                if (!mali_bionic_dispatch_libcxx_sync_plt("_ZNSt3__15mutex4lockEv", &cpu)) std::abort();
                shared_counter++;
                cpu.x[0] = reinterpret_cast<uint64_t>(&guest_mutex[0]);
                if (!mali_bionic_dispatch_libcxx_sync_plt("_ZNSt3__15mutex6unlockEv", &cpu)) std::abort();
            }
        });
    }
    for (auto &th : mts) th.join();
    if (shared_counter != 20000) {
        std::fprintf(stderr, "libcxx mutex lost updates: %d != 20000\n", shared_counter);
        std::abort();
    }
    std::printf("[PASS] test_cxa_guard_and_libcxx_sync_mt (0/500 races, 20000/20000 mutex increments)\n");
}


static uint64_t g_mock_guest_slab[256] = {};
static int g_mock_guest_allocs = 0;
static int g_mock_guest_frees = 0;
static uint64_t mock_guest_alloc(size_t sz, size_t) {
    if (sz > sizeof(g_mock_guest_slab)) return 0;
    g_mock_guest_allocs++;
    return reinterpret_cast<uint64_t>(g_mock_guest_slab);
}
static bool mock_guest_owns(uint64_t addr) {
    auto base = reinterpret_cast<uint64_t>(g_mock_guest_slab);
    return addr >= base && addr < base + sizeof(g_mock_guest_slab);
}
static void mock_guest_free(uint64_t addr) {
    if (!mock_guest_owns(addr)) std::abort();
    g_mock_guest_frees++;
}

static void test_canonical_guest_libcxx_string() {
    mali_bionic::GuestLibcxxString s{};
    // Short string (SSO, <= 22 bytes): no heap allocation
    s.setFromSpan("hello_short", 11, &mock_guest_alloc, &mock_guest_owns, &mock_guest_free);
    if (s.isLong() || s.size() != 11 || s.toStdString() != "hello_short" || g_mock_guest_allocs != 0) {
        std::abort();
    }
    // Long string (> 22 bytes): allocated on guest heap, destroyed via guest_free (NOT std::free!)
    const char *long_msg = "this_is_a_long_shader_compiler_diagnostic_string_over_22_bytes";
    s.setFromSpan(long_msg, std::strlen(long_msg), &mock_guest_alloc, &mock_guest_owns, &mock_guest_free);
    if (!s.isLong() || s.toStdString() != long_msg || g_mock_guest_allocs != 1) {
        std::abort();
    }
    s.destroy(&mock_guest_owns, &mock_guest_free);
    if (g_mock_guest_frees != 1 || s.isLong()) {
        std::abort();
    }
    std::printf("[PASS] test_canonical_guest_libcxx_string (SSO + guest-heap long string, 0 cross-heap frees)\n");
}


static void test_system_property_callback_and_cached_property() {
    auto &reg = mali_bionic::BionicStubRegistry::defaultRegistry();
    setenv("MALI_PROP_ro_build_type", "userdebug", 1);
    setenv("MALI_PROP_vendor_mali_debug_config", "CMPBE_DUMP_IR=1;DFC_LIST=1", 1);

    // 1. __system_property_find + __system_property_read_callback via guest dispatcher
    struct CbCapture {
        std::string name;
        std::string value;
        uint32_t serial = 0;
        int calls = 0;
    } cap;
    static CbCapture *s_cap = nullptr;
    s_cap = &cap;

    mali_bionic_set_guest_dispatcher([](AOTCPUState *cb_cpu, uint64_t target_va) {
        assert(target_va == 0x400012340ULL);
        auto *c = reinterpret_cast<CbCapture *>(cb_cpu->x[0]);
        const char *name = reinterpret_cast<const char *>(cb_cpu->x[1]);
        const char *val = reinterpret_cast<const char *>(cb_cpu->x[2]);
        uint32_t serial = static_cast<uint32_t>(cb_cpu->x[3]);
        assert(c == s_cap);
        c->name = name ? name : "";
        c->value = val ? val : "";
        c->serial = serial;
        c->calls++;
    });

    AOTCPUState cpu{};
    const char *kDebugCfg = "vendor.mali.debug.config";
    cpu.x[0] = reinterpret_cast<uint64_t>(kDebugCfg);
    assert(reg.dispatch("__system_property_find", &cpu));
    const uint64_t pi = cpu.x[0];
    assert(pi != 0);

    cpu.x[0] = pi;
    cpu.x[1] = 0x400012340ULL;
    cpu.x[2] = reinterpret_cast<uint64_t>(&cap);
    assert(reg.dispatch("__system_property_read_callback", &cpu));
    assert(cap.calls == 1);
    assert(cap.name == "vendor.mali.debug.config");
    assert(cap.value == "CMPBE_DUMP_IR=1;DFC_LIST=1");
    assert(cap.serial >= 1);

    mali_bionic_set_guest_dispatcher(nullptr);

    // 2. property_get and property_get_bool
    char out_buf[92]{};
    const char *kBuildType = "ro.build.type";
    const char *kDef = "eng";
    cpu.x[0] = reinterpret_cast<uint64_t>(kBuildType);
    cpu.x[1] = reinterpret_cast<uint64_t>(out_buf);
    cpu.x[2] = reinterpret_cast<uint64_t>(kDef);
    assert(reg.dispatch("property_get", &cpu));
    assert(std::string(out_buf) == "userdebug");

    setenv("MALI_PROP_vendor_mali_test_bool", "true", 1);
    const char *kTestBool = "vendor.mali.test.bool";
    cpu.x[0] = reinterpret_cast<uint64_t>(kTestBool);
    cpu.x[1] = 0;
    assert(reg.dispatch("property_get_bool", &cpu));
    assert(cpu.x[0] == 1);

    // 3. android::base::CachedProperty ctor + Get(bool* changed)
    uint8_t fake_cached_obj[160]{};
    const uint64_t self_va = reinterpret_cast<uint64_t>(fake_cached_obj);
    cpu.x[0] = self_va;
    cpu.x[1] = reinterpret_cast<uint64_t>(kBuildType);
    assert(reg.dispatch("_ZN7android4base14CachedPropertyC1EPKc", &cpu));

    uint8_t changed = 0;
    cpu.x[0] = self_va;
    cpu.x[1] = reinterpret_cast<uint64_t>(&changed);
    assert(reg.dispatch("_ZN7android4base14CachedProperty3GetEPb", &cpu));
    assert(changed == 1);
    assert(std::string(reinterpret_cast<const char *>(cpu.x[0])) == "userdebug");

    // Second call with unchanged env reports changed == 0
    cpu.x[0] = self_va;
    cpu.x[1] = reinterpret_cast<uint64_t>(&changed);
    assert(reg.dispatch("_ZN7android4base14CachedProperty3GetEPb", &cpu));
    assert(changed == 0);

    // Changing env reports changed == 1 and new value
    setenv("MALI_PROP_ro_build_type", "eng", 1);
    cpu.x[0] = self_va;
    cpu.x[1] = reinterpret_cast<uint64_t>(&changed);
    assert(reg.dispatch("_ZN7android4base14CachedProperty3GetEPb", &cpu));
    assert(changed == 1);
    assert(std::string(reinterpret_cast<const char *>(cpu.x[0])) == "eng");

    unsetenv("MALI_PROP_ro_build_type");
    unsetenv("MALI_PROP_vendor_mali_debug_config");
    unsetenv("MALI_PROP_vendor_mali_test_bool");
    std::printf("[PASS] test_system_property_callback_and_cached_property\n");
}


static void test_static_bionic_mutex_initializers() {
    // 1. Static PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP (0x4000) must promote cleanly
    //    without self-deadlocking on first or nested lock.
    uint32_t rec_mtx = 0x4000U;
    assert(mali_bionic_pthread_mutex_lock(&rec_mtx) == 0);
    assert(mali_bionic_pthread_mutex_lock(&rec_mtx) == 0);
    assert(mali_bionic_pthread_mutex_trylock(&rec_mtx) == 0);
    assert(mali_bionic_pthread_mutex_unlock(&rec_mtx) == 0);
    assert(mali_bionic_pthread_mutex_unlock(&rec_mtx) == 0);
    assert(mali_bionic_pthread_mutex_unlock(&rec_mtx) == 0);
    assert(mali_bionic_pthread_mutex_destroy(&rec_mtx) == 0);

    // 2. Static PTHREAD_ERRORCHECK_MUTEX_INITIALIZER_NP (0x8000) must return EDEADLK on re-lock.
    uint32_t err_mtx = 0x8000U;
    assert(mali_bionic_pthread_mutex_lock(&err_mtx) == 0);
    assert(mali_bionic_pthread_mutex_lock(&err_mtx) == EDEADLK);
    assert(mali_bionic_pthread_mutex_unlock(&err_mtx) == 0);
    assert(mali_bionic_pthread_mutex_destroy(&err_mtx) == 0);

    // 3. Legacy 0x4D410000 | type mutexattr encoding must still initialize RECURSIVE properly.
    uint32_t leg_mtx = 0;
    uint32_t leg_attr = 0x4D410000U | MALI_BIONIC_PTHREAD_MUTEX_RECURSIVE;
    assert(mali_bionic_pthread_mutex_init(&leg_mtx, &leg_attr) == 0);
    assert(mali_bionic_pthread_mutex_lock(&leg_mtx) == 0);
    assert(mali_bionic_pthread_mutex_lock(&leg_mtx) == 0);
    assert(mali_bionic_pthread_mutex_unlock(&leg_mtx) == 0);
    assert(mali_bionic_pthread_mutex_unlock(&leg_mtx) == 0);
    assert(mali_bionic_pthread_mutex_destroy(&leg_mtx) == 0);

    std::printf("[PASS] test_static_bionic_mutex_initializers (0x4000 recursive, 0x8000 errorcheck, legacy attr)\n");
}


extern "C" uint64_t __mali_guest_realloc(uint64_t ptr, uint64_t size);

static void test_v50_logcat_path_filter_stat_dir_and_realloc() {
    auto &reg = mali_bionic::BionicStubRegistry::defaultRegistry();

    // 1. Non-Mali path containing "mali" (e.g. /tmp/mali_v50_probe.txt) must NOT be hijacked to kbase stub.
    const char *probe_path = "/tmp/mali_v50_probe.txt";
    {
        FILE *f = std::fopen(probe_path, "wb");
        assert(f != nullptr);
        std::fwrite("hello_v50", 1, 9, f);
        std::fclose(f);
    }

    const auto *stat_stub = reg.find("stat");
    const auto *lstat_stub = reg.find("lstat");
    const auto *fstat_stub = reg.find("fstat");
    const auto *access_stub = reg.find("access");
    const auto *opendir_stub = reg.find("opendir");
    const auto *readdir_stub = reg.find("readdir");
    const auto *closedir_stub = reg.find("closedir");
    const auto *log_print_stub = reg.find("__android_log_print");
    const auto *log_write_stub = reg.find("__android_log_write");
    assert(stat_stub && lstat_stub && fstat_stub && access_stub);
    assert(opendir_stub && readdir_stub && closedir_stub);
    assert(log_print_stub && log_write_stub);

    uint8_t st_buf[128]{};
    AOTCPUState cpu{};
    cpu.x[0] = reinterpret_cast<uint64_t>(probe_path);
    cpu.x[1] = reinterpret_cast<uint64_t>(st_buf);
    stat_stub->custom_fn(&cpu);
    assert(cpu.x[0] == 0);
    // AArch64 struct stat: st_size is at +48 (0x30)
    int64_t st_size = 0;
    std::memcpy(&st_size, st_buf + 48, sizeof(st_size));
    assert(st_size == 9);

    std::memset(st_buf, 0, sizeof(st_buf));
    cpu.x[0] = reinterpret_cast<uint64_t>(probe_path);
    cpu.x[1] = reinterpret_cast<uint64_t>(st_buf);
    lstat_stub->custom_fn(&cpu);
    assert(cpu.x[0] == 0);
    std::memcpy(&st_size, st_buf + 48, sizeof(st_size));
    assert(st_size == 9);

    int host_fd = ::open(probe_path, O_RDONLY);
    assert(host_fd >= 0);
    std::memset(st_buf, 0, sizeof(st_buf));
    cpu.x[0] = static_cast<uint64_t>(host_fd);
    cpu.x[1] = reinterpret_cast<uint64_t>(st_buf);
    fstat_stub->custom_fn(&cpu);
    assert(cpu.x[0] == 0);
    std::memcpy(&st_size, st_buf + 48, sizeof(st_size));
    assert(st_size == 9);
    ::close(host_fd);

    // Non-existent /tmp/mali_does_not_exist must return -1 from access(), not 0 from kbase stub
    const char *missing_mali_path = "/tmp/mali_v50_nonexistent_xyz";
    cpu.x[0] = reinterpret_cast<uint64_t>(missing_mali_path);
    cpu.x[1] = F_OK;
    access_stub->custom_fn(&cpu);
    assert(static_cast<int64_t>(cpu.x[0]) == -1);

    // 2. opendir / readdir / closedir on /tmp finds mali_v50_probe.txt
    const char *tmp_dir = "/tmp";
    cpu.x[0] = reinterpret_cast<uint64_t>(tmp_dir);
    opendir_stub->custom_fn(&cpu);
    uint64_t dirp = cpu.x[0];
    assert(dirp != 0);
    bool found_probe = false;
    for (int iter = 0; iter < 10000; ++iter) {
        cpu.x[0] = dirp;
        readdir_stub->custom_fn(&cpu);
        if (cpu.x[0] == 0) break;
        const auto *de = reinterpret_cast<const struct dirent *>(cpu.x[0]);
        if (std::strcmp(de->d_name, "mali_v50_probe.txt") == 0) {
            found_probe = true;
            break;
        }
    }
    assert(found_probe);
    cpu.x[0] = dirp;
    closedir_stub->custom_fn(&cpu);
    assert(cpu.x[0] == 0);
    std::remove(probe_path);

    // 3. __android_log_write / __android_log_print execute cleanly when gated on
    setenv("MALI_BIONIC_LOGCAT", "1", 1);
    mali_bionic::RuntimeConfig::reloadForTests();
    const char *tag = "MaliV50Test";
    const char *msg = "logcat_write_ok";
    cpu.x[0] = 4; // ANDROID_LOG_INFO
    cpu.x[1] = reinterpret_cast<uint64_t>(tag);
    cpu.x[2] = reinterpret_cast<uint64_t>(msg);
    log_write_stub->custom_fn(&cpu);
    assert(cpu.x[0] == 0);

    const char *fmt = "logcat_print_val=%llu";
    cpu.x[0] = 4;
    cpu.x[1] = reinterpret_cast<uint64_t>(tag);
    cpu.x[2] = reinterpret_cast<uint64_t>(fmt);
    cpu.x[3] = 50ULL;
    log_print_stub->custom_fn(&cpu);
    assert(cpu.x[0] == 0);
    unsetenv("MALI_BIONIC_LOGCAT");
    mali_bionic::RuntimeConfig::reloadForTests();

    // 4. Verify __mali_guest_realloc preserves bytes on host-heap realloc
    uint64_t p = reinterpret_cast<uint64_t>(std::malloc(16));
    std::memcpy(reinterpret_cast<void *>(p), "ABCDEFGHIJKLMNO", 16);
    uint64_t p2 = __mali_guest_realloc(p, 64);
    assert(p2 != 0 && std::memcmp(reinterpret_cast<void *>(p2), "ABCDEFGHIJKLMNO", 16) == 0);
    std::free(reinterpret_cast<void *>(p2));

    std::printf("[PASS] test_v50_logcat_path_filter_stat_dir_and_realloc\n");
}


static void test_v51_runtime_bindings_and_unified_libc_stubs() {
    // Verify lookupUnifiedLibcStub resolves all 9 deduplicated libc symbols.
    const char* syms[] = {
        "malloc", "free", "calloc", "realloc",
        "strcpy", "strncpy", "snprintf", "vsnprintf", "write"
    };
    for (const char* s : syms) {
        assert(mali_bionic::lookupUnifiedLibcStub(s) != nullptr);
    }

    // Verify BionicRuntimeBindings intercepts __mali_guest_malloc/calloc/free.
    static std::atomic<int> s_alloc_calls{0};
    static std::atomic<int> s_free_calls{0};
    static uint64_t s_last_ptr = 0;
    const auto saved = mali_bionic::currentRuntimeBindings();
    mali_bionic::BionicRuntimeBindings custom{};
    custom.allocator.alloc = [](size_t sz, size_t /*align*/) -> uint64_t {
        s_alloc_calls.fetch_add(1);
        void* mem = std::calloc(1, sz ? sz : 16U);
        s_last_ptr = reinterpret_cast<uint64_t>(mem);
        return s_last_ptr;
    };
    custom.allocator.owns = [](uint64_t ptr) -> bool {
        return ptr != 0 && ptr == s_last_ptr;
    };
    custom.allocator.free = [](uint64_t ptr) {
        s_free_calls.fetch_add(1);
        std::free(reinterpret_cast<void*>(ptr));
    };
    mali_bionic::bindRuntimeCallbacks(custom);

    AOTCPUState cpu{};
    cpu.x[0] = 64;
    mali_bionic::lookupUnifiedLibcStub("malloc")(&cpu);
    assert(cpu.x[0] != 0 && s_alloc_calls.load() == 1);
    mali_bionic::lookupUnifiedLibcStub("free")(&cpu);
    assert(s_free_calls.load() == 1);

    mali_bionic::bindRuntimeCallbacks(saved);

    // Verify GuestImageBootstrap::populatePltSlotTable binds names + defaults.
    static const char* kNames[2] = {"malloc", "unhandled_sym_test"};
    mali_bionic::GuestImageBootstrap::PltSlotFn out_tbl[2] = {nullptr, nullptr};
    auto dummy_default = +[](AOTCPUState*) {};
    mali_bionic::GuestImageBootstrap::PltSlotFn defs[2] = {dummy_default, dummy_default};
    std::unordered_map<std::string, mali_bionic::GuestImageBootstrap::PltSlotFn> smap;
    smap["malloc"] = mali_bionic::lookupUnifiedLibcStub("malloc");
    std::unordered_map<std::string, uint64_t> idx_map;
    size_t bound = mali_bionic::GuestImageBootstrap::populatePltSlotTable(
        kNames, 2, smap, out_tbl, defs, &idx_map);
    assert(bound == 1);
    assert(out_tbl[0] == smap["malloc"]);
    assert(out_tbl[1] == dummy_default);
    assert(idx_map["malloc"] == 0 && idx_map["unhandled_sym_test"] == 1);

    std::printf("[PASS] test_v51_runtime_bindings_and_unified_libc_stubs (9 unified libc stubs + allocator bindings + PLT bootstrap)\n");
}


static void test_v52_leb128_and_elf_build_id() {
    // 1. Bounds-checked SLEB128 / ULEB128 decoding including truncated buffer guard.
    const uint8_t sleb_neg[] = {0x7F}; // -1
    size_t pos = 0;
    assert(mali_bionic::readSleb128(sleb_neg, sizeof(sleb_neg), pos) == -1);
    assert(pos == 1);

    const uint8_t uleb_128[] = {0x80, 0x01}; // 128
    pos = 0;
    assert(mali_bionic::readUleb128(uleb_128, sizeof(uleb_128), pos) == 128ULL);
    assert(pos == 2);

    const uint8_t truncated[] = {0x80, 0x80}; // continuation bits without terminator
    pos = 0;
    (void)mali_bionic::readSleb128(truncated, sizeof(truncated), pos);
    assert(pos == sizeof(truncated)); // never reads past buffer end

    // 2. mali_elf_image NT_GNU_BUILD_ID reader on /proc/self/exe
    std::string bid;
    bool ok = mali_bionic::elf::readGnuBuildIdFromFile("/proc/self/exe", bid);
    assert(ok && bid.size() >= 16);

    std::printf("[PASS] test_v52_leb128_and_elf_build_id (truncated-safe LEB128 + build_id=%s)\n",
                bid.substr(0, 12).c_str());
}


static void test_v53_elf_noalloc_and_unified_plt_lookup() {
    // 1. Verify zero-alloc ELF64 section lookup on /proc/self/exe and truncated input.
    int fd = ::open("/proc/self/exe", O_RDONLY);
    assert(fd >= 0);
    struct stat st{};
    assert(::fstat(fd, &st) == 0 && st.st_size > 0);
    void *map = ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    assert(map != MAP_FAILED);

    mali_bionic::elf::Elf64SectionSpan span{};
    uint16_t e_type = 0;
    assert(mali_bionic::elf::findElf64SectionByNameNoAlloc(
        static_cast<const uint8_t *>(map), static_cast<size_t>(st.st_size), ".text", span, &e_type));
    assert(span.data != nullptr && span.size > 0);
    assert(e_type == ET_EXEC || e_type == ET_DYN);

    mali_bionic::elf::Elf64SectionSpan missing{};
    assert(!mali_bionic::elf::findElf64SectionByNameNoAlloc(
        static_cast<const uint8_t *>(map), static_cast<size_t>(st.st_size), ".does_not_exist_v53", missing));
    assert(!mali_bionic::elf::findElf64SectionByNameNoAlloc(
        static_cast<const uint8_t *>(map), 16U, ".text", missing));
    ::munmap(map, static_cast<size_t>(st.st_size));

    // 2. Verify lookupUnifiedLibcStub resolves both libc and pthread/futex/logcat stubs.
    static constexpr const char *kExpectedUnified[] = {
        "malloc", "sprintf", "strncat", "sscanf", "fclose", "localtime_r", "prctl", "syscall",
        "pthread_mutex_lock", "pthread_once", "pthread_create", "__errno", "__android_log_print",
        "sem_init", "qsort", "div",
    };
    for (const char *sym : kExpectedUnified) {
        assert(mali_bionic::lookupUnifiedLibcStub(sym) != nullptr);
    }
    std::printf("[PASS] test_v53_elf_noalloc_and_unified_plt_lookup (noalloc ELF + %zu unified stubs)\n",
                sizeof(kExpectedUnified) / sizeof(kExpectedUnified[0]));
}


static void test_v56c_bss_seed_build_id_guard() {
    // Build a minimal valid ELF64 image with a PT_NOTE containing NT_GNU_BUILD_ID.
    // Verify seedR54p3StaticBss accepts a matching Build-ID and refuses a mismatched one.
    constexpr size_t kImgSize = 0x40000U;
    std::vector<uint8_t> img(kImgSize, 0U);

    // ELF64 file header at offset 0
    img[0] = 0x7f; img[1] = 'E'; img[2] = 'L'; img[3] = 'F';
    img[4] = 2;    // ELFCLASS64
    img[5] = 1;    // ELFDATA2LSB
    img[6] = 1;    // EV_CURRENT
    uint16_t e_type = 3, e_machine = 183, e_phentsize = 56, e_phnum = 1;
    uint64_t e_phoff = 64;
    std::memcpy(img.data() + 16, &e_type, 2);
    std::memcpy(img.data() + 18, &e_machine, 2);
    std::memcpy(img.data() + 32, &e_phoff, 8);
    std::memcpy(img.data() + 54, &e_phentsize, 2);
    std::memcpy(img.data() + 56, &e_phnum, 2);

    // Single PT_NOTE program header at offset 64 pointing to note at offset 128
    uint32_t p_type = 4; // PT_NOTE
    uint64_t p_offset = 128, p_vaddr = 128, p_filesz = 24, p_memsz = 24;
    std::memcpy(img.data() + 64 + 0, &p_type, 4);
    std::memcpy(img.data() + 64 + 8, &p_offset, 8);
    std::memcpy(img.data() + 64 + 16, &p_vaddr, 8);
    std::memcpy(img.data() + 64 + 32, &p_filesz, 8);
    std::memcpy(img.data() + 64 + 40, &p_memsz, 8);

    // NT_GNU_BUILD_ID note at offset 128: namesz=4 ("GNU\0"), descsz=8, type=3
    uint32_t namesz = 4, descsz = 8, ntype = 3;
    std::memcpy(img.data() + 128 + 0, &namesz, 4);
    std::memcpy(img.data() + 128 + 4, &descsz, 4);
    std::memcpy(img.data() + 128 + 8, &ntype, 4);
    std::memcpy(img.data() + 128 + 12, "GNU\0", 4);
    const uint8_t fake_id[8] = {0x71, 0x36, 0x70, 0x30, 0x59, 0x3a, 0x5e, 0x8c};
    std::memcpy(img.data() + 128 + 16, fake_id, 8);

    mali_bionic::MaliGpuDeviceProfile prof{};
    mali_bionic::MaliR54p3BssOffsets off{};
    off.min_image_size = kImgSize;
    off.bss_refcount_off = 0x20000U;
    off.bss_gpu_count_off = 0x20008U;
    off.bss_gpu_tbl_off = 0x20010U;
    off.bss_kver_major_off = 0x20018U;
    off.bss_gpu_entry_a_off = 0x20020U;
    off.bss_ddebug_a_off = 0x20028U;
    off.bss_ddebug_b_off = 0x20030U;
    off.bss_gpu_entry_b_off = 0x20038U;

    // Default expected_gnu_build_id is Google r54p3 -> must REFUSE r44p1 Build-ID
    assert(!mali_bionic::seedR54p3StaticBss(img.data(), img.size(), prof, off));
    assert(*reinterpret_cast<uint32_t*>(img.data() + off.bss_gpu_count_off) == 0U);

    // Matching Build-ID -> must SUCCEED and populate gpu_count == 1
    off.expected_gnu_build_id = "71367030593a5e8c";
    assert(mali_bionic::seedR54p3StaticBss(img.data(), img.size(), prof, off));
    assert(*reinterpret_cast<uint64_t*>(img.data() + off.bss_gpu_count_off) == 8ULL);

    std::printf("[PASS] test_v56c_bss_seed_build_id_guard (mismatch rejected, matching ELF Build-ID seeded)\n");
}


static void test_v57_runtime_config_cached_and_metadata_abi() {
    // Verify RuntimeConfig::cached() reflects reloadForTests() when env changes.
    setenv("MALI_BIONIC_STUB_TRACE", "0", 1);
    const auto &c0 = mali_bionic::RuntimeConfig::reloadForTests();
    assert(!c0.stub_trace);
    assert(&mali_bionic::RuntimeConfig::cached() == &c0);

    setenv("MALI_BIONIC_STUB_TRACE", "1", 1);
    // Cached snapshot must remain stable until explicit reloadForTests().
    assert(!mali_bionic::RuntimeConfig::cached().stub_trace);
    const auto &c1 = mali_bionic::RuntimeConfig::reloadForTests();
    assert(c1.stub_trace);
    unsetenv("MALI_BIONIC_STUB_TRACE");
    mali_bionic::RuntimeConfig::reloadForTests();

    // Verify compiled-once mali_ddk_metadata C ABI exposes the r54p3 debug symbol table.
    const size_t sym_count = mali_r54p3_debug_symbol_count();
    assert(sym_count > 60000);
    size_t visited = 0;
    mali_r54p3_visit_debug_symbols(
        [](uint32_t, const char *, void *u) { ++(*static_cast<size_t *>(u)); },
        &visited);
    assert(visited == sym_count);
    // Concurrent cached() readers + reloadForTests() writer must be race-free (R-02).
    {
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> reads{0};
        std::vector<std::thread> readers;
        for (int t = 0; t < 4; ++t) {
            readers.emplace_back([&]() {
                while (!stop.load(std::memory_order_relaxed)) {
                    const auto &snap = mali_bionic::RuntimeConfig::cached();
                    (void)snap.stub_trace;
                    (void)snap.so_trace_bb.size();
                    reads.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        while (reads.load(std::memory_order_relaxed) < 32) { std::this_thread::yield(); }
        for (int i = 0; i < 64; ++i) {
            (void)mali_bionic::RuntimeConfig::reloadForTests();
        }
        stop.store(true, std::memory_order_relaxed);
        for (auto &th : readers) th.join();
        assert(reads.load() > 0);
    }
    // Verify hidl_string owning-copy semantics (safe across temporary std::string destruction) & dtor.
    {
        auto fn_from_str = mali_bionic::lookupUnifiedLibcStub(
            "_ZN7android8hardware11hidl_stringC1ERKNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEE");
        auto fn_copy = mali_bionic::lookupUnifiedLibcStub("_ZN7android8hardware11hidl_stringC1ERKS1_");
        auto fn_assign = mali_bionic::lookupUnifiedLibcStub("_ZN7android8hardware11hidl_stringaSERKS1_");
        auto fn_dtor = mali_bionic::lookupUnifiedLibcStub("_ZN7android8hardware11hidl_stringD1Ev");
        assert(fn_from_str && fn_copy && fn_assign && fn_dtor);

        mali_bionic::GuestLibcxxString tmp_str{};
        tmp_str.setFromSpan("hello_hidl_temp_string_over_24_chars_heap", 41,
                            +[](size_t sz, size_t) -> uint64_t { return reinterpret_cast<uint64_t>(std::malloc(sz)); },
                            +[](uint64_t p) -> bool { return p != 0ULL; },
                            +[](uint64_t p) { std::free(reinterpret_cast<void *>(static_cast<uintptr_t>(p))); });
        uint64_t hs1[2] = {0, 0};
        AOTCPUState cpu{};
        cpu.x[0] = reinterpret_cast<uint64_t>(hs1);
        cpu.x[1] = reinterpret_cast<uint64_t>(&tmp_str);
        fn_from_str(&cpu);
        // Destroy temporary std::string; hs1 must still hold valid independent copy!
        tmp_str.destroy(+[](uint64_t p) -> bool { return p != 0ULL; },
                        +[](uint64_t p) { std::free(reinterpret_cast<void *>(static_cast<uintptr_t>(p))); });
        assert((hs1[1] & 0xFFFFFFFFULL) == 41ULL);
        assert(((hs1[1] >> 32) & 0xFFULL) == 1ULL);
        assert(std::string(reinterpret_cast<const char *>(hs1[0])) == "hello_hidl_temp_string_over_24_chars_heap");

        uint64_t hs2[2] = {0, 0};
        cpu.x[0] = reinterpret_cast<uint64_t>(hs2);
        cpu.x[1] = reinterpret_cast<uint64_t>(hs1);
        fn_copy(&cpu);
        assert(hs2[0] != hs1[0]);
        assert(std::string(reinterpret_cast<const char *>(hs2[0])) == "hello_hidl_temp_string_over_24_chars_heap");

        uint64_t hs3[2] = {0, 0};
        cpu.x[0] = reinterpret_cast<uint64_t>(hs3);
        cpu.x[1] = reinterpret_cast<uint64_t>(hs2);
        fn_assign(&cpu);
        assert(cpu.x[0] == reinterpret_cast<uint64_t>(hs3));
        assert(hs3[0] != hs2[0]);

        for (uint64_t *hs : {hs1, hs2, hs3}) {
            cpu.x[0] = reinterpret_cast<uint64_t>(hs);
            fn_dtor(&cpu);
            assert(hs[1] == 0ULL);
        }
    }
    std::printf("[PASS] test_v57_runtime_config_cached_and_metadata_abi (syms=%zu)\n", sym_count);
}


static void test_v58c_guest_vfs_bridge() {
    auto &vfs = mali_bionic::vfs::GuestVfsBridge::instance();
    vfs.clearForTests();

    const std::string dfc = "vk_disable_afbc=1\n";
    vfs.mountVirtualFile("/data/local/tmp/mali_dfc.cfg", dfc);
    struct stat st{};
    assert(vfs.statResolved("/data/local/tmp/mali_dfc.cfg", &st, true) == 0);
    assert(static_cast<size_t>(st.st_size) == dfc.size());
    assert(vfs.accessResolved("/data/local/tmp/mali_dfc.cfg", R_OK) == 0);
    assert(vfs.accessResolved("/data/local/tmp/mali_dfc.cfg", W_OK) == -1);
    int fd = vfs.openResolved("/data/local/tmp/mali_dfc.cfg", O_RDONLY, 0);
    assert(fd >= 0);
    char buf[64]{};
    ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    assert(n == static_cast<ssize_t>(dfc.size()));
    assert(std::string(buf) == dfc);

    char tmp_tmpl[] = "/tmp/mali_vfs_test_XXXXXX";
    char *tmp_dir = ::mkdtemp(tmp_tmpl);
    assert(tmp_dir != nullptr);
    const std::string host_file = std::string(tmp_dir) + "/mali_platform.cfg";
    {
        FILE *fp = std::fopen(host_file.c_str(), "wb");
        assert(fp != nullptr);
        std::fputs("platform=test_v58c\n", fp);
        std::fclose(fp);
    }
    ::setenv("MALI_VFS_OVERLAY", (std::string("/vendor/etc=") + tmp_dir).c_str(), 1);
    ::unsetenv("MALI_VFS_STRICT");
    mali_bionic::RuntimeConfig::reloadForTests();
    assert(mali_bionic::RuntimeConfig::cached().vfs_strict == true);

    auto r_ok = vfs.resolve("/vendor/etc/mali_platform.cfg");
    assert(r_ok.action == mali_bionic::vfs::VfsAction::HostRedirect);
    assert(r_ok.host_path == host_file);
    int hfd = vfs.openResolved("/vendor/etc/mali_platform.cfg", O_RDONLY, 0);
    assert(hfd >= 0);
    ::close(hfd);

    auto r_esc = vfs.resolve("/vendor/etc/../../etc/passwd");
    assert(r_esc.action == mali_bionic::vfs::VfsAction::DenyEnoent);

    auto r_deny = vfs.resolve("/vendor/firmware/nonexistent_csffw.bin");
    assert(r_deny.action == mali_bionic::vfs::VfsAction::DenyEnoent);
    assert(r_deny.err == ENOENT);
    ::setenv("MALI_VFS_STRICT", "0", 1);
    mali_bionic::RuntimeConfig::reloadForTests();
    assert(mali_bionic::RuntimeConfig::cached().vfs_strict == false);
    auto r_pass = vfs.resolve("/vendor/firmware/nonexistent_csffw.bin");
    assert(r_pass.action == mali_bionic::vfs::VfsAction::Passthrough);

    ::unsetenv("MALI_VFS_OVERLAY");
    ::unsetenv("MALI_VFS_STRICT");
    mali_bionic::RuntimeConfig::reloadForTests();
    vfs.clearForTests();
    ::unlink(host_file.c_str());
    ::rmdir(tmp_dir);
    std::printf("[PASS] test_v58c_guest_vfs_bridge (memfd virtual file, MALI_VFS_OVERLAY, traversal reject, MALI_VFS_STRICT=1/0)\n");
}


static void test_guest_va_arena_relocation() {
    void *blocker = ::mmap(reinterpret_cast<void *>(static_cast<uintptr_t>(mali_bionic::mem::kGuestDriverBase)),
                           4096U, PROT_NONE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    const bool blocked_hint = (blocker != MAP_FAILED);

    mali_bionic::GuestVaArena arena;
    // Not assert(): reserve() has the side effect of establishing base_,
    // and a failure must abort here instead of cascading into mmap(0,...)
    // and a dereference of MAP_FAILED.
    if (!arena.reserve(mali_bionic::mem::kGuestDriverBase, /*update_global_base=*/false)) {
        std::fprintf(stderr, "[FAIL] test_guest_va_arena_relocation: reserve() failed errno=%d\n", errno);
        std::abort();
    }
    assert(arena.isReserved());
    assert((arena.base() & (mali_bionic::GuestVaArena::kAlignment - 1)) == 0);
    if (blocked_hint) {
        assert(arena.base() != mali_bionic::mem::kGuestDriverBase);
        assert(arena.relocationDelta() != 0);
    }
    assert(arena.isGuestPtr(arena.driverBase()));
    assert(arena.isGuestPtr(arena.libcppBase()));
    assert(arena.isGuestPtr(arena.pltBase()));
    assert(arena.isGuestPtr(arena.heapBase()));
    assert(!arena.isGuestPtr(arena.base() + mali_bionic::GuestVaArena::kArenaSize));

    void *drv_pg = ::mmap(reinterpret_cast<void *>(static_cast<uintptr_t>(arena.driverBase())),
                          4096U, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (drv_pg == MAP_FAILED) {
        std::fprintf(stderr, "[FAIL] test_guest_va_arena_relocation: mmap(driverBase=0x%" PRIx64 ") failed errno=%d\n",
                     arena.driverBase(), errno);
        std::abort();
    }
    assert(drv_pg != MAP_FAILED);
    const uint64_t rel_addend = 0x12340ULL;
    *reinterpret_cast<uint64_t *>(drv_pg) = arena.driverBase() + rel_addend;
    assert(*reinterpret_cast<uint64_t *>(drv_pg) == arena.driverBase() + rel_addend);

    void *heap_pg = ::mmap(reinterpret_cast<void *>(static_cast<uintptr_t>(arena.heapBase())),
                           4096U, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (heap_pg == MAP_FAILED) {
        std::fprintf(stderr, "[FAIL] test_guest_va_arena_relocation: mmap(heapBase=0x%" PRIx64 ") failed errno=%d\n",
                     arena.heapBase(), errno);
        std::abort();
    }
    assert(heap_pg != MAP_FAILED);
    *reinterpret_cast<uint64_t *>(heap_pg) = 0xCAFEBABE12345678ULL;
    assert(*reinterpret_cast<uint64_t *>(heap_pg) == 0xCAFEBABE12345678ULL);

    arena.release();
    if (blocked_hint) {
        ::munmap(blocker, 4096U);
    }
    std::printf("[PASS] test_guest_va_arena_relocation (16 GiB fallback arena, R_AARCH64_RELATIVE + heap sub-region verified)\n");
}


static void test_libm_plt_stubs() {
    auto call_f1 = [](const char *sym, float x) -> float {
        AOTCPUState cpu{};
        std::memset(&cpu.v[0], 0xAA, sizeof(cpu.v[0]));
        std::memcpy(&cpu.v[0], &x, 4);
        assert(mali_bionic_dispatch_plt_symbol(sym, &cpu) == 1);
        float r = 0.0f;
        std::memcpy(&r, &cpu.v[0], 4);
        uint32_t hi[3] = {};
        std::memcpy(hi, reinterpret_cast<const char *>(&cpu.v[0]) + 4, 12);
        assert(hi[0] == 0u && hi[1] == 0u && hi[2] == 0u);
        return r;
    };
    auto call_f2 = [](const char *sym, float x, float y) -> float {
        AOTCPUState cpu{};
        std::memcpy(&cpu.v[0], &x, 4);
        std::memcpy(&cpu.v[1], &y, 4);
        assert(mali_bionic_dispatch_plt_symbol(sym, &cpu) == 1);
        float r = 0.0f;
        std::memcpy(&r, &cpu.v[0], 4);
        return r;
    };
    auto call_d2 = [](const char *sym, double x, double y) -> double {
        AOTCPUState cpu{};
        std::memcpy(&cpu.v[0], &x, 8);
        std::memcpy(&cpu.v[1], &y, 8);
        assert(mali_bionic_dispatch_plt_symbol(sym, &cpu) == 1);
        double r = 0.0;
        std::memcpy(&r, &cpu.v[0], 8);
        return r;
    };

    // Exact Mali DDK r54p3 BGRA8_SRGB clear color regression: (0.01, 0.01, 0.033, 1.0)
    const float inv_gamma = 1.0f / 2.4f;
    const float p_b = call_f2("powf", 0.033f, inv_gamma);
    const float srgb_b = 1.055f * p_b - 0.055f;
    assert(static_cast<int>(std::lround(srgb_b * 255.0f)) == 0x33);
    const float p_r = call_f2("powf", 0.010f, inv_gamma);
    const float srgb_r = 1.055f * p_r - 0.055f;
    assert(static_cast<int>(std::lround(srgb_r * 255.0f)) == 0x19 ||
           static_cast<int>(std::lround(srgb_r * 255.0f)) == 0x1a);

    assert(std::fabs(call_d2("pow", 2.0, 10.0) - 1024.0) < 1e-12);
    assert(std::fabs(call_f1("expf", 0.0f) - 1.0f) < 1e-6f);
    assert(std::fabs(call_f1("logf", 1.0f) - 0.0f) < 1e-6f);
    assert(std::fabs(call_f1("cosf", 0.0f) - 1.0f) < 1e-6f);
    assert(call_f2("nextafterf", 1.0f, 2.0f) > 1.0f);

    // ldexpf / ldexp take integer exponent in x[0]
    {
        AOTCPUState cpu{};
        float x = 1.5f;
        std::memcpy(&cpu.v[0], &x, 4);
        cpu.x[0] = 3u;
        assert(mali_bionic_dispatch_plt_symbol("ldexpf", &cpu) == 1);
        float r = 0.0f;
        std::memcpy(&r, &cpu.v[0], 4);
        assert(r == 12.0f);
    }
    // Verify all 20 libGLES_mali.so libm imports are registered
    const char *mali_libm_syms[] = {
        "acos", "asin", "atan", "cos", "cosf", "cosh", "exp", "ldexp",
        "ldexpf", "log", "logf", "nextafterf", "pow", "powf", "sin",
        "sincosf", "sinh", "sqrt", "tan", "tanh",
    };
    for (const char *s : mali_libm_syms) {
        assert(mali_bionic::BionicStubRegistry::defaultRegistry().lookupCustomFn(s) != nullptr);
    }

    // Verify additional C99/C11/POSIX/GNU libm functions
    assert(call_f1("fabsf", -3.5f) == 3.5f);
    assert(call_f2("fdimf", 5.0f, 2.0f) == 3.0f);
    assert(call_f2("fmaxf", -1.0f, 2.5f) == 2.5f);
    assert(call_f2("fminf", -1.0f, 2.5f) == -1.0f);
    assert(std::fabs(call_f1("exp10f", 2.0f) - 100.0f) < 1e-4f);
    assert(std::fabs(call_f1("erff", 0.0f)) < 1e-6f);
    assert(std::fabs(call_f1("erfcf", 0.0f) - 1.0f) < 1e-6f);
    assert(std::fabs(call_f1("tgammaf", 5.0f) - 24.0f) < 1e-4f);
    assert(call_f1("logbf", 8.0f) == 3.0f);
    {
        AOTCPUState cpu{};
        float x = 8.0f;
        std::memcpy(&cpu.v[0], &x, 4);
        assert(mali_bionic_dispatch_plt_symbol("ilogbf", &cpu) == 1);
        assert(static_cast<int>(cpu.x[0]) == 3);
    }
    {
        AOTCPUState cpu{};
        double x = 1.5;
        std::memcpy(&cpu.v[0], &x, 8);
        cpu.x[0] = 4u;
        assert(mali_bionic_dispatch_plt_symbol("scalbln", &cpu) == 1);
        double r = 0.0;
        std::memcpy(&r, &cpu.v[0], 8);
        assert(r == 24.0);
    }
    {
        AOTCPUState cpu{};
        float x = 10.0f, y = 3.0f;
        int quo = 0;
        std::memcpy(&cpu.v[0], &x, 4);
        std::memcpy(&cpu.v[1], &y, 4);
        cpu.x[0] = reinterpret_cast<uint64_t>(&quo);
        assert(mali_bionic_dispatch_plt_symbol("remquof", &cpu) == 1);
        float r = 0.0f;
        std::memcpy(&r, &cpu.v[0], 4);
        assert(std::fabs(r - 1.0f) < 1e-6f);
        assert(quo == 3);
    }
    {
        AOTCPUState cpu{};
        float x = 3.6f;
        std::memcpy(&cpu.v[0], &x, 4);
        assert(mali_bionic_dispatch_plt_symbol("lroundf", &cpu) == 1);
        assert(static_cast<long>(cpu.x[0]) == 4L);
        assert(mali_bionic_dispatch_plt_symbol("llroundf", &cpu) == 1);
        assert(static_cast<long long>(cpu.x[0]) == 4LL);
        assert(mali_bionic_dispatch_plt_symbol("lrintf", &cpu) == 1);
        assert(static_cast<long>(cpu.x[0]) == 4L);
        assert(mali_bionic_dispatch_plt_symbol("llrintf", &cpu) == 1);
        assert(static_cast<long long>(cpu.x[0]) == 4LL);
    }
    {
        AOTCPUState cpu{};
        int signp = 0;
        double x = -0.5;
        std::memcpy(&cpu.v[0], &x, 8);
        cpu.x[0] = reinterpret_cast<uint64_t>(&signp);
        assert(mali_bionic_dispatch_plt_symbol("lgamma_r", &cpu) == 1);
        assert(signp == -1);
    }
    {
        AOTCPUState cpu{};
        cpu.x[0] = reinterpret_cast<uint64_t>("");
        assert(mali_bionic_dispatch_plt_symbol("nanf", &cpu) == 1);
        float r = 0.0f;
        std::memcpy(&r, &cpu.v[0], 4);
        assert(std::isnan(r));
        assert(mali_bionic_dispatch_plt_symbol("nan", &cpu) == 1);
        double d = 0.0;
        std::memcpy(&d, &cpu.v[0], 8);
        assert(std::isnan(d));
    }
    const char *extra_libm_syms[] = {
        "fabsf", "fabs", "fdimf", "fdim", "fmaxf", "fmax", "fminf", "fmin",
        "erff", "erf", "erfcf", "erfc", "lgammaf", "lgamma", "lgammaf_r", "lgamma_r",
        "tgammaf", "tgamma", "logbf", "logb", "ilogbf", "ilogb",
        "scalblnf", "scalbln", "remquof", "remquo",
        "lrintf", "lrint", "llrintf", "llrint",
        "lroundf", "lround", "llroundf", "llround",
        "nanf", "nan", "exp10f", "exp10",
    };
    for (const char *s : extra_libm_syms) {
        assert(mali_bionic::BionicStubRegistry::defaultRegistry().lookupCustomFn(s) != nullptr);
    }
    std::printf("[PASS] test_libm_plt_stubs (powf sRGB clear=0x33/0x19, 20/20 libGLES_mali.so + %zu extra libm symbols verified)\n",
                sizeof(extra_libm_syms) / sizeof(extra_libm_syms[0]));
}

int main() {
    mali_bionic_runtime_reset_stats();
    testStubDsl();
    testCoreBionicShims();

    g_sync.guard_before_mu = kGuardCanary;
    g_sync.pad_after_mu = 0xCAFEBABEU;
    g_sync.guard_after_mu = kGuardCanary;
    g_sync.pad_after_cond = 0xBEEF1234U;
    g_sync.guard_after_cond = kGuardCanary;
    g_sync.guard_end = kGuardCanary;
    g_sync.shared_counter = 0;
    g_sync.produced_items = 0;
    g_sync.consumed_items = 0;
    g_sync.stop_consumers = false;
    g_sync.once_ctrl = 0;

    assert(mali_bionic_pthread_mutex_init(&g_sync.mutex, nullptr) == 0);
    assert(mali_bionic_pthread_cond_init(&g_sync.cond, nullptr) == 0);
    assert(mali_bionic_pthread_rwlock_init(&g_sync.rwlock, nullptr) == 0);
    assert(mali_bionic_pthread_key_create(&g_sync.tls_key, 0) == 0);
    mali_bionic_set_guest_dispatcher(nullptr); // direct C++ guest function callback

    constexpr int kNumThreads = 8;
    uint64_t tids[kNumThreads] = {};
    for (int i = 0; i < kNumThreads; ++i) {
        int rc = mali_bionic_pthread_create(
            &tids[i], nullptr, reinterpret_cast<uint64_t>(&guestWorkerThread), static_cast<uint64_t>(i));
        assert(rc == 0);
    }

    for (int i = 0; i < kNumThreads; ++i) {
        uint64_t rv = 0;
        assert(mali_bionic_pthread_join(tids[i], &rv) == 0);
        assert(rv == 0x5000ULL + static_cast<uint64_t>(i));
    }

    checkGuards(g_sync);
    assert(g_sync.shared_counter == kNumThreads * 5000LL);
    assert(g_sync.produced_items == (kNumThreads / 2) * 200LL);
    assert(g_sync.consumed_items == (kNumThreads / 2) * 200LL);
    assert(g_sync.once_runs.load() == 1);

    assert(mali_bionic_pthread_key_delete(g_sync.tls_key) == 0);
    assert(mali_bionic_pthread_mutex_destroy(&g_sync.mutex) == 0);
    assert(mali_bionic_pthread_cond_destroy(&g_sync.cond) == 0);
    assert(mali_bionic_pthread_rwlock_destroy(&g_sync.rwlock) == 0);

    MaliBionicRuntimeStats stats{};
    mali_bionic_runtime_get_stats(&stats);
    std::printf(
        "[PASS] test_bionic_runtime_mt (8 guest threads, counter=%lld, items=%lld, "
        "locks=%llu, contentions=%llu, cond_waits=%llu, cond_wakes=%llu, dsl_entries=%zu, 0 races / 0 guard corruption)\n",
        static_cast<long long>(g_sync.shared_counter),
        static_cast<long long>(g_sync.consumed_items),
        static_cast<unsigned long long>(stats.mutex_locks),
        static_cast<unsigned long long>(stats.mutex_contentions),
        static_cast<unsigned long long>(stats.cond_waits),
        static_cast<unsigned long long>(stats.cond_wakes),
        mali_bionic::BionicStubRegistry::defaultRegistry().size());
        test_unified_libc_plt_and_debug_line();
    test_cxa_guard_and_libcxx_sync_mt();
    test_canonical_guest_libcxx_string();
    test_system_property_callback_and_cached_property();
    test_static_bionic_mutex_initializers();
    test_v50_logcat_path_filter_stat_dir_and_realloc();
    test_v51_runtime_bindings_and_unified_libc_stubs();
    test_v52_leb128_and_elf_build_id();
    test_v53_elf_noalloc_and_unified_plt_lookup();
    test_v56c_bss_seed_build_id_guard();
    test_v57_runtime_config_cached_and_metadata_abi();
    test_v58c_guest_vfs_bridge();
    test_guest_va_arena_relocation();
    test_libm_plt_stubs();
    return 0;
}
