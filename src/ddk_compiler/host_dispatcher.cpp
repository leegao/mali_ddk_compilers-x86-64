// host_dispatcher.cpp — Host-side helper that compiles SPIR-V and deserializes
// MBS2 using the auto-generated typed AOT forwarders in
// oracle_runtime/generated/mali_aot_forwarders_autogen.{h,cpp}.
//
// Compile and deserialize MUST run together in the same guest context because
// the output stream produced by cmpbe_v2_compile_multiple_shaders embeds guest
// pointers that only cmpbe_v2_deserialize_MBS2_to_C / cmpbe_chunk_read_MBS2 can
// follow.

#ifndef CMPBE_CHUNKS_VERSION
#define CMPBE_CHUNKS_VERSION 54
#endif
#include "compiler_runtime_state.hpp"
#include "mali_aot_runtime.hpp"
#include "guest_heap_allocator.hpp"
#include "aot_so_profiler.hpp"
#include "ddk_profile.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "cmpbe_chunks.h"
#include "r54p3_pass_hooks.hpp"
#include "trace/trace_recorder.hpp"
#include "generated/mali_aot_forwarders_autogen.h"
#include "mali_r54p3_debug_symbols.h"
#include "trace/trace_classifier.hpp"
#include "aot_so_profiler.hpp"

#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
struct R54p3ProfilerSymbolRegistrar {
    R54p3ProfilerSymbolRegistrar() {
        aot_so_profiler_set_symbol_resolver(&mali_r54p3_lookup_debug_symbol_by_va);
        if (mali_r54p3_debug_symbol_count() > 0) {
            mali_trace_set_debug_symbol_provider(
                &mali_r54p3_lookup_debug_symbol_by_va,
                [](MaliTraceSymbolVisitorFn visitor, void* user) {
                    mali_r54p3_visit_debug_symbols(visitor, user);
                },
                mali_r54p3_debug_symbol_count());
        }
    }
};
static R54p3ProfilerSymbolRegistrar g_r54p3_profiler_symbol_registrar;
} // namespace

extern "C" {
void aot_cmpbe_v2_compile_multiple_shaders(AOTCPUState* cpu);
}

struct ShaderDesc {
    const char* entrypoint_name;
    uint64_t    spec_info_0;
    uint64_t    spec_info_1;
    const void* options_ptr;
    uint64_t    reserved;
};

static uint32_t stage_to_val(const char* stage) {
    if (!stage) return 5;
    if (!std::strcmp(stage, "vertex") || !std::strcmp(stage, "vert")) return 1;
    if (!std::strcmp(stage, "tessellation_control") || !std::strcmp(stage, "tesc") || !std::strcmp(stage, "tcs")) return 2;
    if (!std::strcmp(stage, "tessellation_evaluation") || !std::strcmp(stage, "tese") || !std::strcmp(stage, "tes")) return 3;
    if (!std::strcmp(stage, "geometry") || !std::strcmp(stage, "geom")) return 4;
    if (!std::strcmp(stage, "compute") || !std::strcmp(stage, "comp")) return 6;
    return 5;
}

static inline void set_hw_feature_bit(uint8_t* opts, uint32_t bit) {
    auto* words = reinterpret_cast<uint32_t*>(opts + 4);
    words[bit >> 5] |= (1U << (bit & 31U));
}

extern "C" {

// Guest heap allocator (called from lifted code via BionicToGlibcLibcLoweringPass).
uint64_t __mali_guest_malloc(uint64_t size) {
    return guest_heap_alloc(static_cast<size_t>(size));
}

uint64_t __mali_guest_aligned_alloc(uint64_t size, uint64_t align) {
    return guest_heap_alloc(static_cast<size_t>(size), static_cast<size_t>(align));
}

uint64_t __mali_guest_calloc(uint64_t nmemb, uint64_t size) {
    return guest_heap_calloc(static_cast<size_t>(nmemb), static_cast<size_t>(size));
}

uint64_t __mali_guest_realloc(uint64_t ptr, uint64_t size) {
    return guest_heap_realloc(ptr, static_cast<size_t>(size));
}

void __mali_guest_free(uint64_t ptr) {
    guest_heap_free(ptr);
}

int host_dispatch_compile_and_deserialize_ex(
    AOTCPUState* cpu,
    uint64_t ctx,
    uint64_t opts,
    uint32_t gpu_id,
    const void* spv,
    size_t spv_len,
    const char* stage,
    const char* entrypoint,
    uint64_t* c_str_out,
    const cmpbe_chunk_MBS2** mbs2_out)
{
    if (!spv || spv_len == 0 || !c_str_out) return 1;
    *c_str_out = 0;
    if (mbs2_out) *mbs2_out = nullptr;

    auto* opts_ptr = reinterpret_cast<uint8_t*>(opts);
    auto* ctx_ptr = reinterpret_cast<void*>(ctx);

    aot_forward_cmpbe_v2_init_options(cpu, opts_ptr, gpu_id, 0);

    // Enable the full set of Valhall / 5th-gen SPIR-V capability feature bits
    // queried by mali_spirv_is_capability_supported (0x01dfbbb0 -> 0x40fb44):
    //   bit 24  : ShaderViewportIndexLayerEXT (cap 4422)
    //   bit 32  : Valhall/modern capability column selector (f2)
    //   bit 73  : cap 6022
    //   bit 78  : ray/modern caps (4472, 4478, 4479, 5336, 5381, 5391, 6020)
    //   bit 120 : cap 69
    set_hw_feature_bit(opts_ptr, 24);
    set_hw_feature_bit(opts_ptr, 32);
    set_hw_feature_bit(opts_ptr, 73);
    set_hw_feature_bit(opts_ptr, 78);
    set_hw_feature_bit(opts_ptr, 120);

    aot_forward_cmpbe_v2_set_option_value(cpu, opts_ptr, 9, 1);
    aot_forward_cmpbe_v2_set_option_value(cpu, opts_ptr, 11, 1);

    const void* src_ptr = spv;
    size_t      src_len = spv_len;
    ShaderDesc  desc = {
        (entrypoint && entrypoint[0]) ? entrypoint : "main",
        0, 0, opts_ptr, 0
    };
    uint32_t stage_val = stage_to_val(stage);
    uint64_t out_error_logs = 0;
    uint64_t out_results = 0;

    const auto& stk_prof = mali_bionic::oracle::get_ddk_profile();
    cpu->sp -= 0x40;
    *reinterpret_cast<uint64_t*>(cpu->sp + 0x00) = reinterpret_cast<uint64_t>(&out_error_logs);
    *reinterpret_cast<uint64_t*>(cpu->sp + 0x08) = 0;
    *reinterpret_cast<uint64_t*>(cpu->sp + 0x10) = 0;
    *reinterpret_cast<uint64_t*>(cpu->sp + stk_prof.compile_out_results_stack_offset) =
        reinterpret_cast<uint64_t>(&out_results);

    cpu->x[0] = ctx;
    cpu->x[1] = 1;
    cpu->x[2] = reinterpret_cast<uint64_t>(&src_ptr);
    cpu->x[3] = reinterpret_cast<uint64_t>(&src_len);
    cpu->x[4] = reinterpret_cast<uint64_t>(&desc);
    cpu->x[5] = reinterpret_cast<uint64_t>(&stage_val);
    cpu->x[6] = 7; // compile_flags_0: 0x1 | 0x2 | 0x4 (full compile)
    cpu->x[7] = 0;
    cpu->x[30] = mali_bionic::mem::kHleMallocMagic;

    sigjmp_buf stop_env;
    if (sigsetjmp(stop_env, 1) != 0) {
        mali_bionic::r54p3::set_stop_at_jmp_buf(nullptr);
        mali_bionic::trace::TraceRecorder::instance().unwind_all();
        return 0;
    }
    mali_bionic::r54p3::set_stop_at_jmp_buf(&stop_env);
    aot_cmpbe_v2_compile_multiple_shaders(cpu);
    mali_bionic::r54p3::set_stop_at_jmp_buf(nullptr);

    if (cpu->x[0] != 0 || !out_results) {
        if (out_results) {
            const char* err_str = *reinterpret_cast<const char* const*>(out_results + 0x08);
            if (err_str && err_str[0]) {
                std::fprintf(stderr, "[cmpbe_v2 error] %s\n", err_str);
            }
        }
        return static_cast<int>(cpu->x[0]) ? static_cast<int>(cpu->x[0]) : 1;
    }

    if (mbs2_out) {
        const auto& prof = mali_bionic::oracle::get_ddk_profile();
        uint64_t mbs2_ptr = *reinterpret_cast<const uint64_t*>(out_results + 0x10);
        uint32_t mbs2_len = *reinterpret_cast<const uint32_t*>(out_results + 0x18);
        if (mbs2_ptr && mbs2_len &&
            prof.rva_mempool_tracker_init && prof.rva_mempool_init &&
            prof.rva_mempool_alloc && prof.rva_chunk_stream_init_for_read &&
            prof.rva_chunk_read_MBS2) {
            uint64_t alloc_fn = *reinterpret_cast<const uint64_t*>(ctx + prof.ctx_malloc_offset);
            uint64_t free_fn  = *reinterpret_cast<const uint64_t*>(ctx + prof.ctx_free_offset);
            alignas(16) uint8_t tracker[24]{};
            alignas(16) uint8_t mempool[24]{};
            alignas(16) uint8_t stream[64]{};
            uint64_t parsed_mbs2 = 0;

            cpu->x[0] = reinterpret_cast<uint64_t>(tracker);
            cpu->x[1] = alloc_fn;
            cpu->x[2] = free_fn;
            aot_indirect_dispatch(cpu, prof.image_base + prof.rva_mempool_tracker_init);

            cpu->x[0] = reinterpret_cast<uint64_t>(mempool);
            cpu->x[1] = 0;
            cpu->x[2] = reinterpret_cast<uint64_t>(tracker);
            aot_indirect_dispatch(cpu, prof.image_base + prof.rva_mempool_init);
            if (static_cast<int>(cpu->x[0]) == prof.mempool_init_ok_val) {
                cpu->x[0] = reinterpret_cast<uint64_t>(stream);
                cpu->x[1] = prof.image_base + prof.rva_mempool_alloc;
                cpu->x[2] = 0;
                cpu->x[3] = 0;
                cpu->x[4] = mbs2_ptr;
                cpu->x[5] = mbs2_len;
                aot_indirect_dispatch(cpu, prof.image_base + prof.rva_chunk_stream_init_for_read);
                *reinterpret_cast<uint64_t*>(stream + 0x20) = reinterpret_cast<uint64_t>(mempool);

                cpu->x[0] = reinterpret_cast<uint64_t>(stream);
                cpu->x[1] = reinterpret_cast<uint64_t>(&parsed_mbs2);
                aot_indirect_dispatch(cpu, prof.image_base + prof.rva_chunk_read_MBS2);
                if (static_cast<int>(cpu->x[0]) == 0) {
                    *mbs2_out = reinterpret_cast<const cmpbe_chunk_MBS2*>(parsed_mbs2);
                }
            }
        }
    }

    return aot_forward_cmpbe_v2_deserialize_MBS2_to_C(
        cpu, ctx_ptr, reinterpret_cast<void*>(out_results), c_str_out);
}

int host_dispatch_compile_and_deserialize(
    AOTCPUState* cpu,
    uint64_t ctx,
    uint64_t opts,
    const void* spv,
    size_t spv_len,
    const char* stage,
    uint64_t* c_str_out,
    const cmpbe_chunk_MBS2** mbs2_out)
{
    const auto& prof = mali_bionic::oracle::get_ddk_profile();
    uint32_t gpu_id = *reinterpret_cast<const uint32_t*>(ctx + prof.ctx_gpu_id_offset);
    if (gpu_id == 0) gpu_id = prof.default_gpu_id;
    return host_dispatch_compile_and_deserialize_ex(
        cpu, ctx, opts, gpu_id, spv, spv_len, stage, "main", c_str_out, mbs2_out);
}

} // extern "C"