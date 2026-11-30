#include "mali_bionic_runtime_abi.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace {

std::mutex g_prop_mu;
std::unordered_map<std::string, std::string> g_props = {
    {"ro.hardware.vulkan", "mali"},
    {"ro.board.platform", "valhall"},
    {"debug.mali.trace", "0"},
};

std::atomic<uint64_t> g_prop_queries{0};
std::atomic<uint64_t> g_tls_slots{0};
std::atomic<uint64_t> g_dl_lookups{0};

} // namespace

extern "C" {

int mali_bionic_runtime_set_property(const char *key, const char *value) {
    if (!key || !value) return -1;
    std::lock_guard<std::mutex> lk(g_prop_mu);
    g_props[key] = value;
    return 0;
}

int mali_bionic_runtime_get_property(const char *key, char *out_buf, size_t out_cap) {
    g_prop_queries.fetch_add(1, std::memory_order_relaxed);
    if (!key || !out_buf || out_cap == 0) return 0;
    out_buf[0] = '\0';
    std::lock_guard<std::mutex> lk(g_prop_mu);
    auto it = g_props.find(key);
    if (it == g_props.end()) return 0;
    size_t n = it->second.size();
    if (n >= out_cap) n = out_cap - 1;
    std::memcpy(out_buf, it->second.data(), n);
    out_buf[n] = '\0';
    return static_cast<int>(n);
}

void mali_bionic_runtime_get_stats(MaliBionicRuntimeStats *out_stats) {
    if (!out_stats) return;
    out_stats->property_queries = g_prop_queries.load(std::memory_order_relaxed);
    out_stats->tls_slots_allocated = g_tls_slots.load(std::memory_order_relaxed);
    out_stats->dl_lookups = g_dl_lookups.load(std::memory_order_relaxed);
}

void mali_bionic_runtime_reset_stats(void) {
    g_prop_queries.store(0, std::memory_order_relaxed);
    g_tls_slots.store(0, std::memory_order_relaxed);
    g_dl_lookups.store(0, std::memory_order_relaxed);
}

} // extern "C"
