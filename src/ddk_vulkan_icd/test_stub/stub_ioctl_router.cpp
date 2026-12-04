#include "stub_ioctl_router.hpp"
#include "kbase_stub_config.h"

#include "guest_memory_map.h"
#include "mali_kbase_uapi.h"
#include "stub_csf_queue_engine.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>

extern "C" {
#if defined(MALI_KBASE_STUB_HAS_LIFTED_KO) && MALI_KBASE_STUB_HAS_LIFTED_KO
#define STUB_KO_LINKAGE
#else
#define STUB_KO_LINKAGE __attribute__((weak))
#endif
#if defined(MALI_KBASE_STUB_HAS_MT6878_R44P1_KO) && MALI_KBASE_STUB_HAS_MT6878_R44P1_KO
#define STUB_MT6878_KO_LINKAGE
#else
#define STUB_MT6878_KO_LINKAGE __attribute__((weak))
#endif
#if defined(MALI_KBASE_STUB_HAS_GS201_R47P0_CSF_KO) && MALI_KBASE_STUB_HAS_GS201_R47P0_CSF_KO
#define STUB_GS201_KO_LINKAGE
#else
#define STUB_GS201_KO_LINKAGE __attribute__((weak))
#endif

#define DECLARE_LIFTED_KO_PROFILE_FNS(PREFIX, LINKAGE) \
    extern int64_t PREFIX##_kbase_check_flags(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_check_alloc_flags(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_check_alloc_sizes(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_gpuprops_parse_gpu_id(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_gpuprops_populate_user_buffer(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_api_mem_alloc(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_api_mem_alloc_ex(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_api_get_cpu_gpu_timeinfo(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_ioctl_cs_get_glb_iface(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_csf_queue_register(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_csf_queue_register_ex(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_csf_queue_bind(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_csf_queue_kick(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_csf_queue_terminate(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbasep_cs_queue_group_create_1_6(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbasep_cs_queue_group_create_1_18(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_csf_queue_group_terminate(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbasep_cs_tiler_heap_init(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbasep_cs_tiler_heap_init_1_13(LiftedKbaseCPU *cpu) LINKAGE; \
    extern int64_t PREFIX##_kbase_ioctl(LiftedKbaseCPU *cpu) LINKAGE;

DECLARE_LIFTED_KO_PROFILE_FNS(lifted_husky_r54p1, STUB_KO_LINKAGE)
DECLARE_LIFTED_KO_PROFILE_FNS(lifted_mt6878_r44p1, STUB_MT6878_KO_LINKAGE)
DECLARE_LIFTED_KO_PROFILE_FNS(lifted_gs201_r47p0_csf_5_10_198, STUB_GS201_KO_LINKAGE)
#undef DECLARE_LIFTED_KO_PROFILE_FNS
}

namespace {

#define MAKE_LIFTED_KO_VTABLE(NAME, PREFIX) { \
    NAME, \
    &PREFIX##_kbase_check_flags, \
    &PREFIX##_kbase_check_alloc_flags, \
    &PREFIX##_kbase_check_alloc_sizes, \
    &PREFIX##_kbase_gpuprops_parse_gpu_id, \
    &PREFIX##_kbase_gpuprops_populate_user_buffer, \
    &PREFIX##_kbase_api_mem_alloc, \
    &PREFIX##_kbase_api_mem_alloc_ex, \
    &PREFIX##_kbase_api_get_cpu_gpu_timeinfo, \
    &PREFIX##_kbase_ioctl_cs_get_glb_iface, \
    &PREFIX##_kbase_csf_queue_register, \
    &PREFIX##_kbase_csf_queue_register_ex, \
    &PREFIX##_kbase_csf_queue_bind, \
    &PREFIX##_kbase_csf_queue_kick, \
    &PREFIX##_kbase_csf_queue_terminate, \
    &PREFIX##_kbasep_cs_queue_group_create_1_6, \
    &PREFIX##_kbasep_cs_queue_group_create_1_18, \
    &PREFIX##_kbase_csf_queue_group_terminate, \
    &PREFIX##_kbasep_cs_tiler_heap_init, \
    &PREFIX##_kbasep_cs_tiler_heap_init_1_13, \
    &PREFIX##_kbase_ioctl, \
}

const LiftedKbaseKoVtable kHuskyR54p1Vtable = MAKE_LIFTED_KO_VTABLE("husky_r54p1", lifted_husky_r54p1);
const LiftedKbaseKoVtable kMt6878R44p1Vtable = MAKE_LIFTED_KO_VTABLE("mt6878_r44p1", lifted_mt6878_r44p1);
const LiftedKbaseKoVtable kGs201R47p0CsfVtable = MAKE_LIFTED_KO_VTABLE("gs201_r47p0_csf", lifted_gs201_r47p0_csf_5_10_198);
#undef MAKE_LIFTED_KO_VTABLE

struct BuiltinKoVtableRegistrar {
    BuiltinKoVtableRegistrar() {
        lifted_kbase_register_ko_vtable(&kHuskyR54p1Vtable);
        if (kMt6878R44p1Vtable.kbase_check_alloc_flags != nullptr) {
            lifted_kbase_register_ko_vtable(&kMt6878R44p1Vtable);
        }
        if (kGs201R47p0CsfVtable.kbase_check_alloc_flags != nullptr) {
            lifted_kbase_register_ko_vtable(&kGs201R47p0CsfVtable);
        }
    }
};
static BuiltinKoVtableRegistrar g_builtin_ko_vtable_registrar;

static constexpr LiftedKbaseKoVtable kNullKoVtable{};

const LiftedKbaseKoVtable &resolveKoOps(const mali_bionic::kbase_stub::StubDeviceState &dev) {
    if (dev.ko_vtable && dev.ko_vtable->kbase_check_alloc_flags != nullptr) {
        return *dev.ko_vtable;
    }
    if (const LiftedKbaseKoVtable *vt = lifted_kbase_find_ko_vtable(dev.activeProfile().profile_name)) {
        if (vt->kbase_check_alloc_flags != nullptr) {
            return *vt;
        }
    }
    return kNullKoVtable;
}

} // namespace

namespace {

std::atomic<int> g_strict_ioctl_mode{-1};
std::atomic<uint64_t> g_ko_ioctl_router_lifted_ok{0};
std::atomic<uint64_t> g_ko_ioctl_router_fallbacks{0};

int64_t stubInvokeKo(LiftedKbaseCPU *cpu, mali_bionic::kbase_stub::LiftedKoFn fn,
                     uint64_t x0, uint64_t x1, uint64_t x2,
                     uint64_t x3, uint64_t x4) {
    cpu->cpu.sp = reinterpret_cast<uintptr_t>(&cpu->ko.stack[sizeof(cpu->ko.stack) - 256]);
    cpu->cpu.x[0] = x0;
    cpu->cpu.x[1] = x1;
    cpu->cpu.x[2] = x2;
    cpu->cpu.x[3] = x3;
    cpu->cpu.x[4] = x4;
    cpu->cpu.x[5] = 0;
    cpu->cpu.x[6] = 0;
    cpu->cpu.x[7] = 0;
    return fn(cpu);
}

uint64_t stubAllocBackingPages(mali_bionic::kbase_stub::StubContext *ctx, uint64_t va_pages) {
    uint64_t pages = va_pages ? va_pages : 1ULL;
    if (pages > 16384ULL) pages = 16384ULL;
    size_t sz = static_cast<size_t>(pages * 4096ULL);
    void *mem = ::mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint64_t va = (mem != MAP_FAILED) ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mem)) : ctx->next_gpu_va;
    if (mem == MAP_FAILED) {
        ctx->next_gpu_va += sz;
    } else if (ctx->mapping_count < mali_bionic::kbase_stub::kStubMaxMappings) {
        ctx->mappings[ctx->mapping_count].gpu_va = va;
        ctx->mappings[ctx->mapping_count].host_ptr = mem;
        ctx->mappings[ctx->mapping_count].size = sz;
        ctx->mapping_count++;
    }
    return va;
}

int stubLiftedValidateAlloc(mali_bionic::kbase_stub::StubDeviceState &dev,
                            mali_bionic::kbase_stub::StubContext *ctx,
                            uint64_t flags, uint64_t va_pages,
                            uint64_t commit_pages, uint64_t extension) {
    if (!ctx || !ctx->ko_cpu) return 0;
    dev.ko_tier1_validations.fetch_add(1, std::memory_order_relaxed);
    const LiftedKbaseKoVtable &ops = resolveKoOps(dev);
    const bool takes_kctx = dev.activeProfile().alloc_flags_takes_kctx;
    if (ops.kbase_check_alloc_flags) {
        int32_t ok = takes_kctx
            ? static_cast<int32_t>(stubInvokeKo(
                  ctx->ko_cpu, ops.kbase_check_alloc_flags,
                  reinterpret_cast<uintptr_t>(ctx->sim_kctx), flags, 0, 0, 0))
            : static_cast<int32_t>(stubInvokeKo(
                  ctx->ko_cpu, ops.kbase_check_alloc_flags,
                  flags, 0, 0, 0, 0));
        if (ok == 0 ||
            ((flags & BASE_MEM_COHERENT_SYSTEM) && (flags & BASE_MEM_COHERENT_LOCAL)) ||
            ((flags & BASE_MEM_GROW_ON_GPF) && extension == 0ULL)) {
            dev.ko_tier1_rejections.fetch_add(1, std::memory_order_relaxed);
            errno = EINVAL;
            return -1;
        }
    }
    if (ops.kbase_check_alloc_sizes) {
        int32_t rc = static_cast<int32_t>(stubInvokeKo(
            ctx->ko_cpu, ops.kbase_check_alloc_sizes,
            reinterpret_cast<uintptr_t>(ctx->sim_kctx), flags, va_pages, commit_pages, extension));
        if (rc != 0 || commit_pages > va_pages) {
            dev.ko_tier1_rejections.fetch_add(1, std::memory_order_relaxed);
            errno = EINVAL;
            return -1;
        }
    }
    return 0;
}

size_t appendGpupropU32(uint8_t *buf, size_t cap, size_t off, uint32_t prop_id, uint32_t val) {
    uint32_t hdr = (prop_id << 2) | 2U;
    if (buf && off + 8 <= cap) { std::memcpy(buf + off, &hdr, 4); std::memcpy(buf + off + 4, &val, 4); }
    return off + 8;
}
size_t appendGpupropU64(uint8_t *buf, size_t cap, size_t off, uint32_t prop_id, uint64_t val) {
    uint32_t hdr = (prop_id << 2) | 3U;
    if (buf && off + 12 <= cap) { std::memcpy(buf + off, &hdr, 4); std::memcpy(buf + off + 4, &val, 8); }
    return off + 12;
}
size_t appendGpupropU8(uint8_t *buf, size_t cap, size_t off, uint32_t prop_id, uint8_t val) {
    uint32_t hdr = (prop_id << 2) | KBASE_GPUPROP_VALUE_SIZE_U8;
    if (buf && off + 5 <= cap) { std::memcpy(buf + off, &hdr, 4); buf[off + 4] = val; }
    return off + 5;
}
size_t appendGpupropU16(uint8_t *buf, size_t cap, size_t off, uint32_t prop_id, uint16_t val) {
    uint32_t hdr = (prop_id << 2) | KBASE_GPUPROP_VALUE_SIZE_U16;
    if (buf && off + 6 <= cap) { std::memcpy(buf + off, &hdr, 4); std::memcpy(buf + off + 4, &val, 2); }
    return off + 6;
}

size_t serializeStubGpuprops(uint8_t *buf, size_t cap) {
    size_t off = 0;
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_PRODUCT_ID, 0xB883U);
    off = appendGpupropU16(buf, cap, off, KBASE_GPUPROP_VERSION_STATUS, 0U);
    off = appendGpupropU16(buf, cap, off, KBASE_GPUPROP_MINOR_REVISION, 1U);
    off = appendGpupropU16(buf, cap, off, KBASE_GPUPROP_MAJOR_REVISION, 0U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_GPU_FREQ_KHZ_MAX, 850000U);
    off = appendGpupropU8(buf, cap, off, KBASE_GPUPROP_LOG2_PROGRAM_COUNTER_SIZE, 24U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_TEXTURE_FEATURES_0, 0xFFFFFFFFU);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_TEXTURE_FEATURES_1, 0xFFFFFFFFU);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_TEXTURE_FEATURES_2, 0xFFFFFFFFU);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_TEXTURE_FEATURES_3, 0x000000FFU);
    off = appendGpupropU64(buf, cap, off, KBASE_GPUPROP_GPU_AVAILABLE_MEMORY_SIZE, 4ULL << 30);
    off = appendGpupropU8(buf, cap, off, KBASE_GPUPROP_L2_LOG2_LINE_SIZE, 6U);
    off = appendGpupropU8(buf, cap, off, KBASE_GPUPROP_L2_LOG2_CACHE_SIZE, 19U);
    off = appendGpupropU8(buf, cap, off, KBASE_GPUPROP_L2_NUM_L2_SLICES, 2U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_TILER_BIN_SIZE_BYTES, 128U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_TILER_MAX_ACTIVE_LEVELS, 8U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_MAX_THREADS, 256U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_MAX_WORKGROUP_SIZE, 256U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_MAX_BARRIER_SIZE, 256U);
    off = appendGpupropU16(buf, cap, off, KBASE_GPUPROP_MAX_REGISTERS, 65535U);
    off = appendGpupropU8(buf, cap, off, KBASE_GPUPROP_MAX_TASK_QUEUE, 16U);
    off = appendGpupropU8(buf, cap, off, KBASE_GPUPROP_MAX_THREAD_GROUP_SPLIT, 8U);
    off = appendGpupropU8(buf, cap, off, KBASE_GPUPROP_IMPL_TECH, 0U);
    off = appendGpupropU64(buf, cap, off, KBASE_GPUPROP_RAW_SHADER_PRESENT, 0xFULL);
    off = appendGpupropU64(buf, cap, off, KBASE_GPUPROP_RAW_TILER_PRESENT, 0x1ULL);
    off = appendGpupropU64(buf, cap, off, KBASE_GPUPROP_RAW_L2_PRESENT, 0x3ULL);
    off = appendGpupropU64(buf, cap, off, KBASE_GPUPROP_RAW_STACK_PRESENT, 0x1ULL);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_L2_FEATURES, 0x07130206U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_CORE_FEATURES, 0x00000000U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_MEM_FEATURES, 0x00000001U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_MMU_FEATURES, 0x00002830U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_AS_PRESENT, 0xFFU);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_TILER_FEATURES, 0x00000809U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_TEXTURE_FEATURES_0, 0xFFFFFFFFU);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_TEXTURE_FEATURES_1, 0xFFFFFFFFU);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_TEXTURE_FEATURES_2, 0xFFFFFFFFU);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_TEXTURE_FEATURES_3, 0x000000FFU);
    off = appendGpupropU64(buf, cap, off, KBASE_GPUPROP_RAW_GPU_ID, 0xB8830001ULL);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_THREAD_MAX_THREADS, 256U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_THREAD_MAX_WORKGROUP_SIZE, 256U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_THREAD_MAX_BARRIER_SIZE, 256U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_THREAD_FEATURES, 0x0A040400U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_COHERENCY_MODE, 0x1FU);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_COHERENCY_NUM_GROUPS, 1U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_COHERENCY_NUM_CORE_GROUPS, 1U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_COHERENCY_COHERENCY, 0x1FU);
    off = appendGpupropU64(buf, cap, off, KBASE_GPUPROP_COHERENCY_GROUP_0, 0xFULL);
    off = appendGpupropU8(buf, cap, off, KBASE_GPUPROP_NUM_EXEC_ENGINES, 2U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_RAW_THREAD_TLS_ALLOC, 0x200U);
    off = appendGpupropU32(buf, cap, off, KBASE_GPUPROP_TLS_ALLOC, 0x200U);
    off = appendGpupropU64(buf, cap, off, KBASE_GPUPROP_RAW_GPU_FEATURES, 0ULL);
    return off;
}

} // namespace

extern "C" void mali_kbase_stub_set_strict_mode(int enabled) {
    g_strict_ioctl_mode.store(enabled ? 1 : 0, std::memory_order_release);
}

namespace mali_bionic::kbase_stub {

bool stubStrictModeEnabled() {
    int v = g_strict_ioctl_mode.load(std::memory_order_acquire);
    if (v >= 0) return v != 0;
    int resolved = kbase_stub_config_from_env().stub_strict_mode;
    g_strict_ioctl_mode.store(resolved, std::memory_order_release);
    return resolved != 0;
}

bool stubHasLiftedKo() {
    return resolveKoOps(StubDeviceState::global()).kbase_check_alloc_flags != nullptr;
}

void stubKbaseShimHook(LiftedKbaseCPU *cpu, const char *ko_profile, const char *callee) {
    StubContext *ctx = cpu ? static_cast<StubContext *>(cpu->ko.user_ctx) : nullptr;
    if (kbase_stub_config_from_env().stub_trace) {
        std::fprintf(stderr, "[kbase_emu_stub] lifted_ko shim %s::%s(x0=0x%llx, x1=0x%llx, x2=0x%llx)\n",
                     ko_profile ? ko_profile : "ko", callee ? callee : "<unknown>",
                     static_cast<unsigned long long>(cpu->cpu.x[0]),
                     static_cast<unsigned long long>(cpu->cpu.x[1]),
                     static_cast<unsigned long long>(cpu->cpu.x[2]));
    }
    if (!cpu || !ctx || !callee) return;
    StubDeviceState &dev = ctx->owner ? *ctx->owner : StubDeviceState::global();

    if (std::strcmp(callee, "kbase_mem_alloc") == 0) {
        uint64_t va_pages = cpu->cpu.x[1];
        auto *gpu_va_ptr = reinterpret_cast<uint64_t *>(static_cast<uintptr_t>(cpu->cpu.x[5]));
        uint64_t va = stubAllocBackingPages(ctx, va_pages);
        if (gpu_va_ptr) *gpu_va_ptr = va;
        ctx->last_alloc_va = va;
        ctx->last_alloc_ok = true;
        cpu->cpu.x[0] = reinterpret_cast<uintptr_t>(ctx->sim_kctx);
        return;
    }
    if (std::strcmp(callee, "csf_queue_register_internal") == 0) {
        const auto *reg = reinterpret_cast<const struct kbase_ioctl_cs_queue_register *>(
            static_cast<uintptr_t>(cpu->cpu.x[1]));
        if (reg) {
            dev.csf_queues.fetch_add(1, std::memory_order_relaxed);
            ctx->registered_queues++;
            ctx->csf_ring_gpu_va = reg->buffer_gpu_addr;
            ctx->csf_ring_size = reg->buffer_size ? reg->buffer_size : 4096U;
            csfEngineRegisterQueue(ctx, reg->buffer_gpu_addr, ctx->csf_ring_size);
            // Populate synthetic struct kbase_queue and link into kctx->csf.queue_list
            // so lifted kbase_csf_queue_bind and kbase_csf_queue_kick execute natively.
            if (ctx->sim_kctx && ctx->sim_csf_queues && ctx->sim_csf_queue_count < kStubMaxQueues) {
                const auto &lay = dev.activeProfile();
                uint8_t *q = ctx->sim_csf_queues + ctx->sim_csf_queue_count * 512U;
                ctx->sim_csf_queue_count++;
                std::memset(q, 0, 512U);
                *reinterpret_cast<uint64_t *>(q + lay.queue_base_addr_off) = reg->buffer_gpu_addr;
                *reinterpret_cast<uint64_t *>(q + lay.queue_group_off) = 0ULL;
                *reinterpret_cast<uint32_t *>(q + lay.queue_kick_state_off) = 2U;
                // Initialize queue->pending_kick_link as self-linked empty list_head.
                uint64_t pkl = reinterpret_cast<uintptr_t>(q + lay.queue_pending_kick_link_off);
                *reinterpret_cast<uint64_t *>(q + lay.queue_pending_kick_link_off) = pkl;
                *reinterpret_cast<uint64_t *>(q + lay.queue_pending_kick_link_off + 8U) = pkl;
                // Insert queue->link at head of kctx->csf.queue_list.
                uint64_t head_addr = reinterpret_cast<uintptr_t>(ctx->sim_kctx + lay.kctx_csf_queue_list_off);
                uint64_t old_next = *reinterpret_cast<uint64_t *>(ctx->sim_kctx + lay.kctx_csf_queue_list_off);
                uint64_t node_addr = reinterpret_cast<uintptr_t>(q + lay.queue_link_off);
                *reinterpret_cast<uint64_t *>(q + lay.queue_link_off) = old_next;
                *reinterpret_cast<uint64_t *>(q + lay.queue_link_off + 8U) = head_addr;
                *reinterpret_cast<uint64_t *>(ctx->sim_kctx + lay.kctx_csf_queue_list_off) = node_addr;
                if (old_next != 0ULL) {
                    *reinterpret_cast<uint64_t *>(static_cast<uintptr_t>(old_next) + 8U) = node_addr;
                }
            }
        }
        cpu->cpu.x[0] = 0;
        return;
    }
    if (std::strcmp(callee, "create_queue_group") == 0) {
        auto *cg = reinterpret_cast<union kbase_ioctl_cs_queue_group_create_1_18 *>(
            static_cast<uintptr_t>(cpu->cpu.x[1]));
        dev.csf_groups.fetch_add(1, std::memory_order_relaxed);
        uint8_t h = static_cast<uint8_t>(ctx->next_csg_handle++);
        if (cg) {
            cg->out.group_handle = h;
            cg->out.group_uid = 0x1000U + h;
        }
        if (ctx->sim_kctx && h < 16U) {
            const auto &lay = dev.activeProfile();
            // Allocate from lifted_ko bump-heap when available so lifted kbase_csf_queue_group_terminate's
            // kfree(group) releases cleanly with zero out-of-arena warnings.
            uint8_t *grp = ctx->ko_cpu
                ? static_cast<uint8_t *>(lifted_ko_heap_alloc(ctx->ko_cpu, 1024U))
                : (ctx->sim_csf_groups ? ctx->sim_csf_groups + static_cast<size_t>(h) * 1024U : nullptr);
            if (grp) {
                std::memset(grp, 0, 1024U);
                *reinterpret_cast<uint64_t *>(grp + lay.group_kctx_off) =
                    reinterpret_cast<uintptr_t>(ctx->sim_kctx);
                *reinterpret_cast<uint8_t *>(grp + lay.group_handle_off) = h;
                *reinterpret_cast<uint32_t *>(grp + lay.group_run_state_off) = 0U;
                // Initialize group->error_fatal / timer list_head as self-linked empty list_head
                // so r47p0 inlined list_del_init() in kbase_csf_queue_group_terminate is safe.
                uint64_t lh = reinterpret_cast<uintptr_t>(grp + lay.group_timer_work_off);
                *reinterpret_cast<uint64_t *>(grp + lay.group_timer_work_off) = lh;
                *reinterpret_cast<uint64_t *>(grp + lay.group_timer_work_off + 8U) = lh;
                *reinterpret_cast<uint64_t *>(ctx->sim_kctx + lay.kctx_csf_queue_groups_off + static_cast<size_t>(h) * 8U) =
                    reinterpret_cast<uintptr_t>(grp);
            }
        }
        cpu->cpu.x[0] = h;
        return;
    }
    if (std::strcmp(callee, "kbase_region_tracker_find_region_enclosing_address") == 0) {
        uint64_t query_addr = cpu->cpu.x[1];
        const auto &lay = dev.activeProfile();
        if (ctx->sim_csf_queues && ctx->sim_vma_region) {
            for (uint32_t i = 0; i < ctx->sim_csf_queue_count; ++i) {
                uint8_t *q = ctx->sim_csf_queues + static_cast<size_t>(i) * 512U;
                uint64_t base = *reinterpret_cast<uint64_t *>(q + lay.queue_base_addr_off);
                if (base == query_addr || (base >> 12) == query_addr) {
                    std::memset(ctx->sim_vma_region, 0, 256U);
                    *reinterpret_cast<uint32_t *>(ctx->sim_vma_region + lay.vma_region_flags_off) = 0U;
                    *reinterpret_cast<uint64_t *>(ctx->sim_vma_region + lay.vma_region_queue_off) =
                        reinterpret_cast<uintptr_t>(q);
                    cpu->cpu.x[0] = reinterpret_cast<uintptr_t>(ctx->sim_vma_region);
                    return;
                }
            }
        }
        cpu->cpu.x[0] = 0;
        return;
    }
    if (std::strcmp(callee, "__list_add_valid") == 0 ||
        std::strcmp(callee, "__list_del_entry_valid") == 0) {
        cpu->cpu.x[0] = 1;
        return;
    }
    if (std::strcmp(callee, "kbase_csf_firmware_get_glb_iface") == 0) {
        auto *grp = reinterpret_cast<struct basep_cs_group_control *>(static_cast<uintptr_t>(cpu->cpu.x[1]));
        uint32_t max_groups = static_cast<uint32_t>(cpu->cpu.x[2]);
        auto *st = reinterpret_cast<struct basep_cs_stream_control *>(static_cast<uintptr_t>(cpu->cpu.x[3]));
        uint32_t max_streams = static_cast<uint32_t>(cpu->cpu.x[4]);
        auto *out_glb_ver = reinterpret_cast<uint32_t *>(static_cast<uintptr_t>(cpu->cpu.x[5]));
        auto *out_features = reinterpret_cast<uint32_t *>(static_cast<uintptr_t>(cpu->cpu.x[6]));
        auto *out_group_num = reinterpret_cast<uint32_t *>(static_cast<uintptr_t>(cpu->cpu.x[7]));
        if (grp && max_groups >= 1U) {
            grp[0].features = 0x00000101U;
            grp[0].stream_num = 4U;
            grp[0].suspend_size = 4096U;
            grp[0].padding = 0U;
        }
        if (st && max_streams > 0U) {
            uint32_t n = max_streams < 4U ? max_streams : 4U;
            for (uint32_t i = 0; i < n; ++i) {
                st[i].features = 0x00010860U;
                st[i].padding = 0U;
            }
        }
        const struct csffw_parsed_image *fw = csffw_get_loaded_image();
        uint32_t fw_groups = (fw && fw->valid && fw->glb_group_num > 0U) ? fw->glb_group_num : 1U;
        if (fw_groups > max_groups && max_groups > 0U) fw_groups = max_groups;
        uint32_t fw_streams = (fw && fw->valid && fw->csg_stream_num > 0U) ? fw->csg_stream_num : 4U;
        if (fw_streams > 4U) fw_streams = 4U;
        uint32_t fw_instr = (fw && fw->valid && fw->glb_instr_features != 0U) ? fw->glb_instr_features : 0x00000043U;
        if (out_glb_ver) *out_glb_ver = 0x00010004U;
        if (out_features) *out_features = 0x1U;
        if (out_group_num) *out_group_num = fw_groups;
        const auto *sp_args = reinterpret_cast<const uint64_t *>(static_cast<uintptr_t>(cpu->cpu.sp));
        if (sp_args) {
            auto *out_prfcnt = reinterpret_cast<uint32_t *>(static_cast<uintptr_t>(sp_args[0]));
            auto *out_instr = reinterpret_cast<uint32_t *>(static_cast<uintptr_t>(sp_args[1]));
            if (out_prfcnt) *out_prfcnt = 4096U;
            if (out_instr) *out_instr = fw_instr;
        }
        cpu->cpu.x[0] = fw_streams;
        return;
    }
    if (std::strcmp(callee, "kbase_csf_tiler_heap_init") == 0) {
        size_t chunk_sz = cpu->cpu.x[1] ? static_cast<size_t>(cpu->cpu.x[1]) : (2U * 1024U * 1024U);
        if (chunk_sz > 16U * 1024U * 1024U) chunk_sz = 16U * 1024U * 1024U;
        auto *out_heap = reinterpret_cast<uint64_t *>(static_cast<uintptr_t>(cpu->cpu.x[6]));
        auto *out_chunk = reinterpret_cast<uint64_t *>(static_cast<uintptr_t>(cpu->cpu.x[7]));
        void *heap_mem = ::mmap(nullptr, 65536U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        void *chunk_mem = ::mmap(nullptr, chunk_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (heap_mem == MAP_FAILED || chunk_mem == MAP_FAILED) {
            cpu->cpu.x[0] = static_cast<uint64_t>(static_cast<int64_t>(-ENOMEM));
            return;
        }
        if (ctx->mapping_count < kStubMaxMappings) {
            ctx->mappings[ctx->mapping_count++] = {
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(heap_mem)), heap_mem, 65536U};
        }
        if (ctx->mapping_count < kStubMaxMappings) {
            ctx->mappings[ctx->mapping_count++] = {
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(chunk_mem)), chunk_mem, chunk_sz};
        }
        if (out_heap) *out_heap = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(heap_mem));
        if (out_chunk) *out_chunk = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(chunk_mem));
        cpu->cpu.x[0] = 0;
        return;
    }
    cpu->cpu.x[0] = 0;
}

int stubRouteIoctl(StubDeviceState &dev, StubContext *ctx, int fd,
                   unsigned long req, void *arg, bool trace_enabled) {
    const LiftedKbaseKoVtable &ops = resolveKoOps(dev);
    if (req == KBASE_IOCTL_VERSION_CHECK) {
        auto *vc = static_cast<struct kbase_ioctl_version_check *>(arg);
        vc->major = 1;
        vc->minor = 21;
        ctx->handshake_done = true;
        return 0;
    }
    if (req == KBASE_IOCTL_SET_FLAGS) {
        const auto *sf = static_cast<const struct kbase_ioctl_set_flags *>(arg);
        if (ctx->ko_cpu && ops.kbase_check_flags) {
            dev.ko_tier1_validations.fetch_add(1, std::memory_order_relaxed);
            int32_t rc = static_cast<int32_t>(stubInvokeKo(
                ctx->ko_cpu, ops.kbase_check_flags, sf->create_flags, 0, 0, 0, 0));
            if (rc < 0 && sf->create_flags != 0U) {
                dev.ko_tier1_rejections.fetch_add(1, std::memory_order_relaxed);
                errno = EINVAL;
                return -1;
            }
        }
        return 0;
    }
    if (req == KBASE_IOCTL_GET_GPUPROPS || req == 0xc0108003UL) {
        if (ctx->ko_cpu && ctx->sim_gpu_props && ops.kbase_gpuprops_parse_gpu_id) {
            dev.ko_tier1_validations.fetch_add(1, std::memory_order_relaxed);
            (void)stubInvokeKo(ctx->ko_cpu, ops.kbase_gpuprops_parse_gpu_id,
                               reinterpret_cast<uintptr_t>(ctx->sim_gpu_props), 0x10860000ULL, 0, 0, 0);
        }
        if (ctx->ko_cpu && ctx->sim_kbdev && ops.kbase_gpuprops_populate_user_buffer) {
            (void)stubInvokeKo(ctx->ko_cpu, ops.kbase_gpuprops_populate_user_buffer,
                               reinterpret_cast<uintptr_t>(ctx->sim_kbdev), 0, 0, 0, 0);
        }
        auto *gp = static_cast<struct kbase_ioctl_get_gpuprops *>(arg);
        size_t needed = serializeStubGpuprops(nullptr, 0);
        if (gp->size == 0 || gp->buffer == 0) return static_cast<int>(needed);
        auto *dst = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(gp->buffer));
        size_t written = serializeStubGpuprops(dst, gp->size);
        return static_cast<int>(written <= gp->size ? written : gp->size);
    }
    if (req == KBASE_IOCTL_MEM_ALLOC) {
        auto *ma = static_cast<union kbase_ioctl_mem_alloc *>(arg);
        uint64_t in_flags = ma->in.flags;
        uint64_t va_pages = ma->in.va_pages ? ma->in.va_pages : 1ULL;
        if (stubLiftedValidateAlloc(dev, ctx, in_flags, va_pages, ma->in.commit_pages, ma->in.extension) != 0) {
            return -1;
        }
        if (ctx->ko_cpu && ops.kbase_api_mem_alloc) {
            (void)stubInvokeKo(ctx->ko_cpu, ops.kbase_api_mem_alloc,
                               reinterpret_cast<uintptr_t>(ctx->sim_kctx), reinterpret_cast<uintptr_t>(ma), 0, 0, 0);
        }
        uint64_t va = ctx->next_gpu_va;
        ctx->next_gpu_va += va_pages * 4096ULL;
        ma->out.gpu_va = va;
        ma->out.flags = in_flags;
        return 0;
    }
    if (req == KBASE_IOCTL_MEM_ALLOC_EX) {
        auto *ma = static_cast<union kbase_ioctl_mem_alloc_ex *>(arg);
        uint64_t in_flags = ma->in.flags;
        uint64_t va_pages = ma->in.va_pages;
        if (stubLiftedValidateAlloc(dev, ctx, in_flags, va_pages, ma->in.commit_pages, ma->in.extension) != 0) {
            return -1;
        }
        ctx->last_alloc_ok = false;
        ctx->last_alloc_va = 0;
        if (ctx->ko_cpu && ops.kbase_api_mem_alloc_ex) {
            (void)stubInvokeKo(ctx->ko_cpu, ops.kbase_api_mem_alloc_ex,
                               reinterpret_cast<uintptr_t>(ctx->sim_kctx), reinterpret_cast<uintptr_t>(ma), 0, 0, 0);
        }
        if (!ctx->last_alloc_ok) {
            ma->out.gpu_va = stubAllocBackingPages(ctx, va_pages);
            ma->out.flags = in_flags;
        }
        return 0;
    }
    if (req == KBASE_IOCTL_GET_CPU_GPU_TIMEINFO) {
        auto *ti = static_cast<union kbase_ioctl_get_cpu_gpu_timeinfo *>(arg);
        if (ctx->ko_cpu && ops.kbase_api_get_cpu_gpu_timeinfo) {
            (void)stubInvokeKo(ctx->ko_cpu, ops.kbase_api_get_cpu_gpu_timeinfo,
                               reinterpret_cast<uintptr_t>(ctx->sim_kctx), reinterpret_cast<uintptr_t>(ti), 0, 0, 0);
        }
        if (ti->out.timestamp == 0ULL) {
            ti->out.sec = 1ULL;
            ti->out.nsec = 1000ULL;
            ti->out.timestamp = 1000000ULL;
            ti->out.cycle_counter = 1000000ULL;
        }
        return 0;
    }
    if (req == KBASE_IOCTL_KCPU_QUEUE_CREATE) {
        auto *kq = static_cast<struct kbase_ioctl_kcpu_queue_new *>(arg);
        kq->id = static_cast<uint8_t>(ctx->next_csg_handle++);
        return 0;
    }
    if (req == KBASE_IOCTL_CS_QUEUE_REGISTER_EX || req == KBASE_IOCTL_CS_QUEUE_REGISTER) {
        const bool is_ex = (req == KBASE_IOCTL_CS_QUEUE_REGISTER_EX);
        uint32_t before = ctx->registered_queues;
        LiftedKoFn reg_fn = is_ex ? ops.kbase_csf_queue_register_ex
                                  : ops.kbase_csf_queue_register;
        int32_t lifted_rc = -1;
        if (ctx->ko_cpu && reg_fn) {
            lifted_rc = static_cast<int32_t>(stubInvokeKo(
                ctx->ko_cpu, reg_fn, reinterpret_cast<uintptr_t>(ctx->sim_kctx),
                reinterpret_cast<uintptr_t>(arg), 0, 0, 0));
            if (lifted_rc < 0 && ctx->registered_queues == before) {
                errno = -lifted_rc;
                return -1;
            }
        }
        if (lifted_rc == 0 && ctx->registered_queues > before) {
            dev.ko_csf_queue_register_lifted_ok.fetch_add(1, std::memory_order_relaxed);
        } else {
            dev.ko_csf_queue_register_fallbacks.fetch_add(1, std::memory_order_relaxed);
            if (ctx->registered_queues == before) {
                const auto *qr = static_cast<const struct kbase_ioctl_cs_queue_register *>(arg);
                dev.csf_queues.fetch_add(1, std::memory_order_relaxed);
                ctx->registered_queues++;
                ctx->csf_ring_gpu_va = qr->buffer_gpu_addr;
                ctx->csf_ring_size = qr->buffer_size ? qr->buffer_size : 4096U;
                csfEngineRegisterQueue(ctx, qr->buffer_gpu_addr, ctx->csf_ring_size);
            }
        }
        return 0;
    }
    if (req == KBASE_IOCTL_CS_QUEUE_BIND) {
        int32_t lifted_rc = -1;
        if (ctx->ko_cpu && ops.kbase_csf_queue_bind) {
            lifted_rc = static_cast<int32_t>(stubInvokeKo(
                ctx->ko_cpu, ops.kbase_csf_queue_bind,
                reinterpret_cast<uintptr_t>(ctx->sim_kctx),
                reinterpret_cast<uintptr_t>(arg), 0, 0, 0));
        }
        if (lifted_rc == 0) {
            // Complete bind state (1 -> 2, KBASE_CSF_QUEUE_BOUND) matching USER_IO mmap.
            if (ctx->sim_csf_queues) {
                const auto &lay = dev.activeProfile();
                for (uint32_t i = 0; i < ctx->sim_csf_queue_count; ++i) {
                    uint8_t *q = ctx->sim_csf_queues + static_cast<size_t>(i) * 512U;
                    auto *st = reinterpret_cast<uint32_t *>(q + lay.queue_bind_state_off);
                    if (*st == 1U) *st = 2U;
                }
            }
            dev.ko_csf_queue_bind_lifted_ok.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        dev.ko_csf_queue_bind_fallbacks.fetch_add(1, std::memory_order_relaxed);
        return csfEngineHandleBindIoctl(ctx, arg, trace_enabled);
    }
    if (req == KBASE_IOCTL_CS_QUEUE_KICK) {
        int32_t lifted_rc = -1;
        if (ctx->ko_cpu && ops.kbase_csf_queue_kick) {
            lifted_rc = static_cast<int32_t>(stubInvokeKo(
                ctx->ko_cpu, ops.kbase_csf_queue_kick,
                reinterpret_cast<uintptr_t>(ctx->sim_kctx),
                reinterpret_cast<uintptr_t>(arg), 0, 0, 0));
        }
        if (lifted_rc == 0) {
            dev.ko_csf_queue_kick_lifted_ok.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        dev.ko_csf_queue_kick_fallbacks.fetch_add(1, std::memory_order_relaxed);
        return csfEngineHandleKickIoctl(ctx, fd, arg, trace_enabled);
    }
    if (req == KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE) {
        const auto *term = static_cast<const struct kbase_ioctl_cs_queue_group_term *>(arg);
        int32_t lifted_rc = -1;
        if (ctx->ko_cpu && ops.kbase_csf_queue_group_terminate) {
            lifted_rc = static_cast<int32_t>(stubInvokeKo(
                ctx->ko_cpu, ops.kbase_csf_queue_group_terminate,
                reinterpret_cast<uintptr_t>(ctx->sim_kctx),
                static_cast<uint64_t>(term->group_handle), 0, 0, 0));
        }
        if (lifted_rc == 0) {
            dev.ko_csf_group_term_lifted_ok.fetch_add(1, std::memory_order_relaxed);
            g_ko_ioctl_router_lifted_ok.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        dev.ko_csf_group_term_fallbacks.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    if (req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18 || req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_112 ||
        req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE) {
        const bool is_118 = (req != KBASE_IOCTL_CS_QUEUE_GROUP_CREATE);
        uint64_t before = dev.csf_groups.load(std::memory_order_relaxed);
        int32_t lifted_rc = -1;
        LiftedKoFn grp_fn = is_118 ? ops.kbasep_cs_queue_group_create_1_18
                                   : ops.kbasep_cs_queue_group_create_1_6;
        if (ctx->ko_cpu && grp_fn) {
            lifted_rc = static_cast<int32_t>(stubInvokeKo(
                ctx->ko_cpu, grp_fn, reinterpret_cast<uintptr_t>(ctx->sim_kctx),
                reinterpret_cast<uintptr_t>(arg), 0, 0, 0));
        }
        if (lifted_rc == 0 && dev.csf_groups.load(std::memory_order_relaxed) > before) {
            dev.ko_csf_group_create_lifted_ok.fetch_add(1, std::memory_order_relaxed);
        } else {
            dev.ko_csf_group_create_fallbacks.fetch_add(1, std::memory_order_relaxed);
            if (dev.csf_groups.load(std::memory_order_relaxed) == before) {
                dev.csf_groups.fetch_add(1, std::memory_order_relaxed);
                uint8_t h = static_cast<uint8_t>(ctx->next_csg_handle++);
                if (is_118) {
                    auto *cg = static_cast<union kbase_ioctl_cs_queue_group_create_1_18 *>(arg);
                    cg->out.group_handle = h;
                    cg->out.group_uid = 0x1000U + h;
                } else {
                    auto *cg = static_cast<union kbase_ioctl_cs_queue_group_create_1_6 *>(arg);
                    cg->out.group_handle = h;
                    cg->out.group_uid = 0x1000U + h;
                }
            }
        }
        return 0;
    }
    if (req == KBASE_IOCTL_MEM_FREE || req == KBASE_IOCTL_CONTEXT_PRIORITY_CHECK ||
        req == KBASE_IOCTL_KCPU_QUEUE_DELETE) {
        return 0;
    }
    if (req == KBASE_IOCTL_CS_GET_GLB_IFACE) {
        auto *glb = static_cast<union kbase_ioctl_cs_get_glb_iface *>(arg);
        uint32_t max_groups = glb->in.max_group_num;
        uint32_t max_streams = glb->in.max_total_stream_num;
        uint64_t groups_ptr = glb->in.groups_ptr;
        uint64_t streams_ptr = glb->in.streams_ptr;
        if (ctx->ko_cpu && ops.kbase_ioctl_cs_get_glb_iface) {
            int32_t rc = static_cast<int32_t>(stubInvokeKo(
                ctx->ko_cpu, ops.kbase_ioctl_cs_get_glb_iface,
                reinterpret_cast<uintptr_t>(ctx->sim_kctx), reinterpret_cast<uintptr_t>(glb), 0, 0, 0));
            if (rc == 0 && glb->out.glb_version != 0U) return 0;
        }
        if (groups_ptr != 0 && max_groups >= 1U) {
            auto *grp = reinterpret_cast<struct basep_cs_group_control *>(static_cast<uintptr_t>(groups_ptr));
            grp[0].features = 0x00000101U;
            grp[0].stream_num = 4U;
            grp[0].suspend_size = 4096U;
            grp[0].padding = 0U;
        }
        if (streams_ptr != 0 && max_streams > 0U) {
            auto *st = reinterpret_cast<struct basep_cs_stream_control *>(static_cast<uintptr_t>(streams_ptr));
            uint32_t n = max_streams < 4U ? max_streams : 4U;
            for (uint32_t i = 0; i < n; ++i) {
                st[i].features = 0x00010860U;
                st[i].padding = 0U;
            }
        }
        glb->out.glb_version = 0x00010004U;
        glb->out.features = 0x1U;
        glb->out.group_num = 1U;
        glb->out.prfcnt_size = 4096U;
        glb->out.total_stream_num = 4U;
        glb->out.instr_features = 0x00000043U;
        return 0;
    }
    if (req == KBASE_IOCTL_CS_TILER_HEAP_INIT || req == KBASE_IOCTL_CS_TILER_HEAP_INIT_1_13) {
        auto *th = static_cast<union kbase_ioctl_cs_tiler_heap_init *>(arg);
        LiftedKoFn tfn = (req == KBASE_IOCTL_CS_TILER_HEAP_INIT_1_13)
                             ? ops.kbasep_cs_tiler_heap_init_1_13
                             : ops.kbasep_cs_tiler_heap_init;
        if (ctx->ko_cpu && tfn) {
            int32_t rc = static_cast<int32_t>(stubInvokeKo(
                ctx->ko_cpu, tfn, reinterpret_cast<uintptr_t>(ctx->sim_kctx),
                reinterpret_cast<uintptr_t>(th), 0, 0, 0));
            if (rc == 0 && th->out.gpu_heap_va != 0ULL && th->out.first_chunk_va != 0ULL) return 0;
        }
        size_t chunk_sz = th->in.chunk_size ? static_cast<size_t>(th->in.chunk_size) : (2U * 1024U * 1024U);
        if (chunk_sz > 16U * 1024U * 1024U) chunk_sz = 16U * 1024U * 1024U;
        void *heap_mem = ::mmap(nullptr, 65536U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        void *chunk_mem = ::mmap(nullptr, chunk_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (heap_mem == MAP_FAILED || chunk_mem == MAP_FAILED) { errno = ENOMEM; return -1; }
        if (ctx->mapping_count < kStubMaxMappings) {
            ctx->mappings[ctx->mapping_count++] = {
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(heap_mem)), heap_mem, 65536U};
        }
        if (ctx->mapping_count < kStubMaxMappings) {
            ctx->mappings[ctx->mapping_count++] = {
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(chunk_mem)), chunk_mem, chunk_sz};
        }
        th->out.gpu_heap_va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(heap_mem));
        th->out.first_chunk_va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(chunk_mem));
        return 0;
    }

    return stubIoctlRouterDispatch(
        ctx->ko_cpu, ops.kbase_ioctl, &stubInvokeKo,
        ctx->sim_file, ctx->ioctl_bounce_buf, fd, req, arg, trace_enabled);
}

int stubIoctlRouterDispatch(LiftedKbaseCPU *ko_cpu,
                            LiftedKoFn lifted_ioctl_fn,
                            KoInvokeFn invoke_fn,
                            void *sim_file,
                            uint8_t *ioctl_bounce_buf,
                            int fd,
                            unsigned long req,
                            void *arg,
                            bool trace_enabled) {
    if (ko_cpu && sim_file && lifted_ioctl_fn && invoke_fn) {
        const size_t ioc_size = static_cast<size_t>((req >> 16) & 0x3fffUL);
        const unsigned ioc_dir = static_cast<unsigned>((req >> 30) & 0x3UL);
        void *ko_arg = arg;
        bool bounced = false;
        if (arg && ioctl_bounce_buf &&
            reinterpret_cast<uintptr_t>(arg) >= mali_bionic::mem::kArm64TaskSize39 &&
            ioc_size > 0 && ioc_size <= 4096U) {
            if (ioc_dir & 1U) {
                std::memcpy(ioctl_bounce_buf, arg, ioc_size);
            } else {
                std::memset(ioctl_bounce_buf, 0, ioc_size);
            }
            ko_arg = ioctl_bounce_buf;
            bounced = true;
        }
        int32_t krc = static_cast<int32_t>(invoke_fn(
            ko_cpu, lifted_ioctl_fn,
            reinterpret_cast<uintptr_t>(sim_file),
            static_cast<uint64_t>(req),
            reinterpret_cast<uintptr_t>(ko_arg), 0, 0));
        if (krc == 0 && bounced && (ioc_dir & 2U)) {
            std::memcpy(arg, ioctl_bounce_buf, ioc_size);
        }
        if (trace_enabled) {
            std::fprintf(stderr, "[kbase_emu_stub] lifted kbase_ioctl router req=0x%lx fd=%d -> %d%s\n",
                         req, fd, krc, bounced ? " (39-bit bounced)" : "");
        }
        if (krc == 0) {
            g_ko_ioctl_router_lifted_ok.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        g_ko_ioctl_router_fallbacks.fetch_add(1, std::memory_order_relaxed);
        if (stubStrictModeEnabled()) {
            errno = (krc < 0) ? static_cast<int>(-krc) : EINVAL;
            return -1;
        }
    }
    if (trace_enabled) {
        std::fprintf(stderr, "[kbase_emu_stub] unhandled ioctl req=0x%lx on fd=%d -> 0 (stub)\n", req, fd);
    }
    if (stubStrictModeEnabled()) {
        errno = ENOTTY;
        return -1;
    }
    return 0;
}

uint64_t stubIoctlRouterGetLiftedOk() { return g_ko_ioctl_router_lifted_ok.load(std::memory_order_relaxed); }
uint64_t stubIoctlRouterGetFallbacks() { return g_ko_ioctl_router_fallbacks.load(std::memory_order_relaxed); }

void stubIoctlRouterResetStats() {
    g_ko_ioctl_router_lifted_ok.store(0, std::memory_order_relaxed);
    g_ko_ioctl_router_fallbacks.store(0, std::memory_order_relaxed);
}

} // namespace mali_bionic::kbase_stub

extern "C" void mali_kbase_stub_rt_get_lifted_ioctl_router_stats(uint64_t *out_lifted_ok,
                                                                 uint64_t *out_fallbacks) {
    if (out_lifted_ok) *out_lifted_ok = mali_bionic::kbase_stub::stubIoctlRouterGetLiftedOk();
    if (out_fallbacks) *out_fallbacks = mali_bionic::kbase_stub::stubIoctlRouterGetFallbacks();
}
