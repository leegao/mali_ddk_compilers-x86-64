#include "stub_csf_queue_engine.hpp"

#include <atomic>

namespace {

std::atomic<uint64_t> g_csf_kicks{0};
std::atomic<uint64_t> g_csf_non_empty_kicks{0};
std::atomic<uint64_t> g_last_csf_ring_nonzero_bytes{0};
std::atomic<uint64_t> g_csf_nonzero_words{0};
std::atomic<uint64_t> g_csf_move48_ops{0};
std::atomic<uint64_t> g_csf_call_ops{0};
std::atomic<uint64_t> g_csf_run_compute_ops{0};
std::atomic<uint64_t> g_csf_flush_cache_ops{0};
std::atomic<uint64_t> g_csf_run_idvs_ops{0};
std::atomic<uint64_t> g_csf_run_fragment_ops{0};
std::atomic<uint64_t> g_csf_run_fullscreen_ops{0};
std::atomic<uint64_t> g_csf_run_compute_indirect_ops{0};
std::atomic<uint64_t> g_csf_sync_ops{0};
std::atomic<uint64_t> g_csf_events_pushed{0};
std::atomic<uint64_t> g_csf_events_read{0};

std::atomic<MaliCsfGpuRunHookFn> g_gpu_run_hook{nullptr};
std::atomic<void *> g_gpu_run_hook_ud{nullptr};

} // namespace

namespace mali_kbase_stub {

void csfEngineAccumulateStats(const MaliCsfExecStats *s) {
    if (!s) return;
    g_csf_nonzero_words.fetch_add(s->nonzero_words, std::memory_order_relaxed);
    g_csf_move48_ops.fetch_add(s->move48_ops, std::memory_order_relaxed);
    g_csf_call_ops.fetch_add(s->call_ops, std::memory_order_relaxed);
    g_csf_run_compute_ops.fetch_add(s->run_compute_ops, std::memory_order_relaxed);
    g_csf_flush_cache_ops.fetch_add(s->flush_cache_ops, std::memory_order_relaxed);
    g_csf_run_idvs_ops.fetch_add(s->run_tiler_idvs_ops, std::memory_order_relaxed);
    g_csf_run_fragment_ops.fetch_add(s->run_fragment_ops, std::memory_order_relaxed);
    g_csf_run_fullscreen_ops.fetch_add(s->run_fullscreen_ops, std::memory_order_relaxed);
    g_csf_run_compute_indirect_ops.fetch_add(s->run_compute_indirect_ops, std::memory_order_relaxed);
    g_csf_sync_ops.fetch_add(s->sync_ops, std::memory_order_relaxed);
}

void csfEngineAddStats(MaliCsfExecStats *dst, const MaliCsfExecStats *src) {
    if (!dst || !src) return;
    dst->nonzero_words += src->nonzero_words;
    dst->move48_ops += src->move48_ops;
    dst->call_ops += src->call_ops;
    dst->run_compute_ops += src->run_compute_ops;
    dst->run_compute_indirect_ops += src->run_compute_indirect_ops;
    dst->run_tiler_idvs_ops += src->run_tiler_idvs_ops;
    dst->run_fragment_ops += src->run_fragment_ops;
    dst->run_fullscreen_ops += src->run_fullscreen_ops;
    dst->flush_cache_ops += src->flush_cache_ops;
    dst->sync_ops += src->sync_ops;
}

void csfEngineRecordRawKick() {
    g_csf_kicks.fetch_add(1, std::memory_order_relaxed);
}

void csfEngineRecordNonEmptyKick(uint64_t nonzero_bytes) {
    g_csf_non_empty_kicks.fetch_add(1, std::memory_order_relaxed);
    g_last_csf_ring_nonzero_bytes.store(nonzero_bytes, std::memory_order_relaxed);
}

void csfEngineRecordEventPushed() {
    g_csf_events_pushed.fetch_add(1, std::memory_order_relaxed);
}

void csfEngineRecordEventRead() {
    g_csf_events_read.fetch_add(1, std::memory_order_relaxed);
}

uint64_t csfEngineGetKickCount() {
    return g_csf_kicks.load(std::memory_order_relaxed);
}

void csfEngineGetRunHook(MaliCsfGpuRunHookFn *out_fn, void **out_ud) {
    if (out_fn) *out_fn = g_gpu_run_hook.load(std::memory_order_acquire);
    if (out_ud) *out_ud = g_gpu_run_hook_ud.load(std::memory_order_acquire);
}

void csfEngineResetStats() {
    g_csf_kicks.store(0, std::memory_order_relaxed);
    g_csf_non_empty_kicks.store(0, std::memory_order_relaxed);
    g_last_csf_ring_nonzero_bytes.store(0, std::memory_order_relaxed);
    g_csf_nonzero_words.store(0, std::memory_order_relaxed);
    g_csf_move48_ops.store(0, std::memory_order_relaxed);
    g_csf_call_ops.store(0, std::memory_order_relaxed);
    g_csf_run_compute_ops.store(0, std::memory_order_relaxed);
    g_csf_flush_cache_ops.store(0, std::memory_order_relaxed);
    g_csf_run_idvs_ops.store(0, std::memory_order_relaxed);
    g_csf_run_fragment_ops.store(0, std::memory_order_relaxed);
    g_csf_run_fullscreen_ops.store(0, std::memory_order_relaxed);
    g_csf_run_compute_indirect_ops.store(0, std::memory_order_relaxed);
    g_csf_sync_ops.store(0, std::memory_order_relaxed);
    g_csf_events_pushed.store(0, std::memory_order_relaxed);
    g_csf_events_read.store(0, std::memory_order_relaxed);
}

} // namespace mali_kbase_stub

extern "C" void mali_kbase_stub_rt_set_gpu_run_hook(MaliCsfGpuRunHookFn fn, void *user_data) {
    g_gpu_run_hook_ud.store(user_data, std::memory_order_release);
    g_gpu_run_hook.store(fn, std::memory_order_release);
}

extern "C" void mali_kbase_stub_rt_get_csf_ring_stats(uint64_t *out_non_empty_kicks,
                                                      uint64_t *out_last_nonzero_bytes) {
    if (out_non_empty_kicks) *out_non_empty_kicks = g_csf_non_empty_kicks.load(std::memory_order_relaxed);
    if (out_last_nonzero_bytes) *out_last_nonzero_bytes = g_last_csf_ring_nonzero_bytes.load(std::memory_order_relaxed);
}

extern "C" void mali_kbase_stub_rt_get_csf_opcode_stats(uint64_t *out_nonzero_words,
                                                        uint64_t *out_move48_ops,
                                                        uint64_t *out_call_ops,
                                                        uint64_t *out_run_compute_ops,
                                                        uint64_t *out_flush_cache_ops,
                                                        uint64_t *out_sync_ops) {
    if (out_nonzero_words) *out_nonzero_words = g_csf_nonzero_words.load(std::memory_order_relaxed);
    if (out_move48_ops) *out_move48_ops = g_csf_move48_ops.load(std::memory_order_relaxed);
    if (out_call_ops) *out_call_ops = g_csf_call_ops.load(std::memory_order_relaxed);
    if (out_run_compute_ops) *out_run_compute_ops = g_csf_run_compute_ops.load(std::memory_order_relaxed);
    if (out_flush_cache_ops) *out_flush_cache_ops = g_csf_flush_cache_ops.load(std::memory_order_relaxed);
    if (out_sync_ops) *out_sync_ops = g_csf_sync_ops.load(std::memory_order_relaxed);
}

extern "C" void mali_kbase_stub_rt_get_csf_graphics_stats(uint64_t *out_run_idvs_ops,
                                                          uint64_t *out_run_fragment_ops,
                                                          uint64_t *out_run_fullscreen_ops,
                                                          uint64_t *out_run_compute_indirect_ops,
                                                          uint64_t *out_events_pushed,
                                                          uint64_t *out_events_read) {
    if (out_run_idvs_ops) *out_run_idvs_ops = g_csf_run_idvs_ops.load(std::memory_order_relaxed);
    if (out_run_fragment_ops) *out_run_fragment_ops = g_csf_run_fragment_ops.load(std::memory_order_relaxed);
    if (out_run_fullscreen_ops) *out_run_fullscreen_ops = g_csf_run_fullscreen_ops.load(std::memory_order_relaxed);
    if (out_run_compute_indirect_ops) *out_run_compute_indirect_ops = g_csf_run_compute_indirect_ops.load(std::memory_order_relaxed);
    if (out_events_pushed) *out_events_pushed = g_csf_events_pushed.load(std::memory_order_relaxed);
    if (out_events_read) *out_events_read = g_csf_events_read.load(std::memory_order_relaxed);
}

extern "C" void mali_kbase_stub_rt_get_csffw_info(uint32_t *out_loaded,
                                                  uint32_t *out_major,
                                                  uint32_t *out_minor,
                                                  uint32_t *out_group_num,
                                                  uint32_t *out_stream_num) {
    const struct csffw_parsed_image *fw = csffw_get_loaded_image();
    if (out_loaded) *out_loaded = (fw && fw->valid) ? 1U : 0U;
    if (out_major) *out_major = (fw && fw->valid) ? fw->ver_major : 0U;
    if (out_minor) *out_minor = (fw && fw->valid) ? fw->ver_minor : 0U;
    if (out_group_num) *out_group_num = (fw && fw->valid) ? fw->glb_group_num : 0U;
    if (out_stream_num) *out_stream_num = (fw && fw->valid) ? fw->csg_stream_num : 0U;
}
