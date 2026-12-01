#include "mali_bionic_runtime_abi.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace mali_bionic::detail {

std::atomic<uint64_t> g_prop_queries{0};
std::atomic<uint64_t> g_tls_slots{0};
std::atomic<uint64_t> g_dl_lookups{0};
std::atomic<uint64_t> g_mutex_locks{0};
std::atomic<uint64_t> g_mutex_contentions{0};
std::atomic<uint64_t> g_cond_waits{0};
std::atomic<uint64_t> g_cond_wakes{0};
std::atomic<uint64_t> g_threads_created{0};
std::atomic<uint64_t> g_dsl_dispatches{0};

} // namespace mali_bionic::detail

namespace {

struct PropRecord {
    std::string key;
    std::string value;
};

std::mutex g_prop_mu;

std::unordered_map<std::string, std::unique_ptr<PropRecord>> &propStore() {
    static auto *store = []() {
        auto *m = new std::unordered_map<std::string, std::unique_ptr<PropRecord>>();
        auto add = [&](const char *k, const char *v) {
            auto rec = std::make_unique<PropRecord>();
            rec->key = k;
            rec->value = v;
            m->emplace(k, std::move(rec));
        };
        // Core Android identity and Vulkan hardware defaults
        add("ro.hardware.vulkan", "mali");
        add("ro.hardware.egl", "mali");
        add("ro.board.platform", "valhall");
        add("ro.build.version.sdk", "34");
        add("ro.build.version.release", "14");
        add("ro.product.cpu.abi", "arm64-v8a");

        // Complete debug.mali.* defaults queried by libGLES_mali.so r54p3+
        add("debug.mali.trace", "0");
        add("debug.mali.dump_shaders", "0");
        add("debug.mali.disable_afbc", "0");
        add("debug.mali.disable_afrc", "0");
        add("debug.mali.disable_transaction_elimination", "0");
        add("debug.mali.disable_protected_memory", "1");
        add("debug.mali.force_fp16", "0");
        add("debug.mali.shader_cache.disable", "1");
        add("debug.mali.vk.enable_validation", "0");
        add("debug.mali.vk.disable_pipeline_cache", "1");
        add("debug.mali.vk.max_worker_threads", "4");
        add("debug.mali.csf.tiler_heap_size", "2097152");
        add("debug.mali.csf.max_csg", "1");
        add("debug.mali.csf.queue_size", "65536");
        add("debug.mali.egl.swap_behavior", "0");
        add("vendor.mali.debug.enable", "0");
        add("persist.sys.mali.disable_cache", "1");
        return m;
    }();
    return *store;
}

} // namespace

extern "C" {

int mali_bionic_runtime_set_property(const char *key, const char *value) {
    if (!key || !value) return -1;
    std::lock_guard<std::mutex> lk(g_prop_mu);
    auto &m = propStore();
    auto it = m.find(key);
    if (it != m.end()) {
        it->second->value = value;
    } else {
        auto rec = std::make_unique<PropRecord>();
        rec->key = key;
        rec->value = value;
        m.emplace(key, std::move(rec));
    }
    return 0;
}

int mali_bionic_runtime_get_property(const char *key, char *out_buf, size_t out_cap) {
    mali_bionic::detail::g_prop_queries.fetch_add(1, std::memory_order_relaxed);
    if (!key || !out_buf || out_cap == 0) return 0;
    out_buf[0] = '\0';
    std::lock_guard<std::mutex> lk(g_prop_mu);
    auto &m = propStore();
    auto it = m.find(key);
    if (it == m.end()) return 0;
    size_t n = it->second->value.size();
    if (n >= out_cap) n = out_cap - 1;
    std::memcpy(out_buf, it->second->value.data(), n);
    out_buf[n] = '\0';
    return static_cast<int>(n);
}

const void *mali_bionic_runtime_find_property(const char *key) {
    mali_bionic::detail::g_prop_queries.fetch_add(1, std::memory_order_relaxed);
    if (!key) return nullptr;
    std::lock_guard<std::mutex> lk(g_prop_mu);
    auto &m = propStore();
    auto it = m.find(key);
    return (it != m.end()) ? static_cast<const void *>(it->second.get()) : nullptr;
}

int mali_bionic_runtime_read_property(const void *prop_info, char *out_name, char *out_value) {
    if (!prop_info) return 0;
    std::lock_guard<std::mutex> lk(g_prop_mu);
    const auto *rec = static_cast<const PropRecord *>(prop_info);
    if (out_name) std::strcpy(out_name, rec->key.c_str());
    if (out_value) std::strcpy(out_value, rec->value.c_str());
    return static_cast<int>(rec->value.size());
}

void mali_bionic_runtime_get_stats(MaliBionicRuntimeStats *out_stats) {
    if (!out_stats) return;
    out_stats->property_queries = mali_bionic::detail::g_prop_queries.load(std::memory_order_relaxed);
    out_stats->tls_slots_allocated = mali_bionic::detail::g_tls_slots.load(std::memory_order_relaxed);
    out_stats->dl_lookups = mali_bionic::detail::g_dl_lookups.load(std::memory_order_relaxed);
    out_stats->mutex_locks = mali_bionic::detail::g_mutex_locks.load(std::memory_order_relaxed);
    out_stats->mutex_contentions = mali_bionic::detail::g_mutex_contentions.load(std::memory_order_relaxed);
    out_stats->cond_waits = mali_bionic::detail::g_cond_waits.load(std::memory_order_relaxed);
    out_stats->cond_wakes = mali_bionic::detail::g_cond_wakes.load(std::memory_order_relaxed);
    out_stats->threads_created = mali_bionic::detail::g_threads_created.load(std::memory_order_relaxed);
    out_stats->dsl_dispatches = mali_bionic::detail::g_dsl_dispatches.load(std::memory_order_relaxed);
}

void mali_bionic_runtime_reset_stats(void) {
    mali_bionic::detail::g_prop_queries.store(0, std::memory_order_relaxed);
    mali_bionic::detail::g_tls_slots.store(0, std::memory_order_relaxed);
    mali_bionic::detail::g_dl_lookups.store(0, std::memory_order_relaxed);
    mali_bionic::detail::g_mutex_locks.store(0, std::memory_order_relaxed);
    mali_bionic::detail::g_mutex_contentions.store(0, std::memory_order_relaxed);
    mali_bionic::detail::g_cond_waits.store(0, std::memory_order_relaxed);
    mali_bionic::detail::g_cond_wakes.store(0, std::memory_order_relaxed);
    mali_bionic::detail::g_threads_created.store(0, std::memory_order_relaxed);
    mali_bionic::detail::g_dsl_dispatches.store(0, std::memory_order_relaxed);
}

} // extern "C"
