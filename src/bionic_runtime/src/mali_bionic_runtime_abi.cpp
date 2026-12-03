#include "mali_bionic_runtime_abi.h"

#include <atomic>
#include <cstdlib>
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
    uint32_t serial = 1;
};

struct CachedPropState {
    std::string name;
    std::string last_value;
    bool initialized = false;
};

std::mutex g_cached_prop_mu;

std::unordered_map<uint64_t, CachedPropState> &cachedPropStore() {
    static auto *m = new std::unordered_map<uint64_t, CachedPropState>();
    return *m;
}

const char *lookupEnvPropOverride(const char *key) {
    if (!key || !key[0]) return nullptr;
    std::string env_key = "MALI_PROP_";
    env_key.reserve(10 + std::strlen(key));
    for (const char *p = key; *p; ++p) {
        char c = *p;
        if (c == '.' || c == '-') c = '_';
        env_key.push_back(c);
    }
    return std::getenv(env_key.c_str());
}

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
        add("ro.build.type", "user");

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
        if (it->second->value != value) {
            it->second->value = value;
            it->second->serial++;
        }
    } else {
        auto rec = std::make_unique<PropRecord>();
        rec->key = key;
        rec->value = value;
        rec->serial = 1;
        m.emplace(key, std::move(rec));
    }
    return 0;
}

int mali_bionic_runtime_get_property(const char *key, char *out_buf, size_t out_cap) {
    mali_bionic::detail::g_prop_queries.fetch_add(1, std::memory_order_relaxed);
    if (!key || !out_buf || out_cap == 0) return 0;
    out_buf[0] = '\0';
    if (const char *env_val = lookupEnvPropOverride(key)) {
        size_t n = std::strlen(env_val);
        if (n >= out_cap) n = out_cap - 1;
        std::memcpy(out_buf, env_val, n);
        out_buf[n] = '\0';
        return static_cast<int>(n);
    }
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
    if (!key || !key[0]) return nullptr;
    const char *env_val = lookupEnvPropOverride(key);
    std::lock_guard<std::mutex> lk(g_prop_mu);
    auto &m = propStore();
    auto it = m.find(key);
    if (env_val) {
        if (it != m.end()) {
            if (it->second->value != env_val) {
                it->second->value = env_val;
                it->second->serial++;
            }
            return static_cast<const void *>(it->second.get());
        }
        auto rec = std::make_unique<PropRecord>();
        rec->key = key;
        rec->value = env_val;
        rec->serial = 1;
        const void *ptr = rec.get();
        m.emplace(key, std::move(rec));
        return ptr;
    }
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

int mali_bionic_runtime_get_property_record(const void *prop_info,
                                            const char **out_name,
                                            const char **out_value,
                                            uint32_t *out_serial) {
    if (!prop_info) return -1;
    std::lock_guard<std::mutex> lk(g_prop_mu);
    const auto *rec = static_cast<const PropRecord *>(prop_info);
    if (out_name) *out_name = rec->key.c_str();
    if (out_value) *out_value = rec->value.c_str();
    if (out_serial) *out_serial = rec->serial;
    return 0;
}

void mali_bionic_cached_property_ctor(uint64_t self_addr, const char *prop_name) {
    if (!self_addr) return;
    std::lock_guard<std::mutex> lk(g_cached_prop_mu);
    auto &entry = cachedPropStore()[self_addr];
    entry.name = prop_name ? prop_name : "";
    entry.last_value.clear();
    entry.initialized = false;
}

const char *mali_bionic_cached_property_get(uint64_t self_addr, uint8_t *out_changed) {
    if (!self_addr) {
        if (out_changed) *out_changed = 0;
        return "";
    }
    std::string prop_name;
    {
        std::lock_guard<std::mutex> lk(g_cached_prop_mu);
        auto &m = cachedPropStore();
        auto it = m.find(self_addr);
        if (it == m.end()) {
            if (out_changed) *out_changed = 0;
            return "";
        }
        prop_name = it->second.name;
    }
    char buf[512]{};
    mali_bionic_runtime_get_property(prop_name.c_str(), buf, sizeof(buf));
    std::lock_guard<std::mutex> lk(g_cached_prop_mu);
    auto &entry = cachedPropStore()[self_addr];
    const bool changed = !entry.initialized || entry.last_value != buf;
    entry.last_value = buf;
    entry.initialized = true;
    if (out_changed) *out_changed = changed ? 1U : 0U;
    return entry.last_value.c_str();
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
