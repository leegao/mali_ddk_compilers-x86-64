// host_dispatcher.cpp — Host-side helper that sets up the AOTCPUState
// ABI and calls the lifted aot_cmpbe_v2_* functions directly.
//
// The compile and deserialize steps MUST be called together: the stream
// produced by cmpbe_v2_compile_multiple_shaders contains guest pointers
// that only cmpbe_v2_deserialize_MBS2_to_C can follow (and only when
// called in the same guest context). Calling them separately from the
// host produces rc=2 because the host can't dereference guest pointers.
//
// So we expose a single combined entry point that does compile + deserialize
// in one shot, entirely in guest context.

#define CMPBE_LAYOUT_R54P3 1
#include "mali_icd_internal.h"
#include "cmpbe_chunks.h"
#include "generated/r54p3_debug_symbols.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>

extern "C" {
    void aot_cmpbe_v2_init_options(AOTCPUState* cpu);
    void aot_cmpbe_v2_set_option_value(AOTCPUState* cpu);
    void aot_cmpbe_v2_compile_multiple_shaders(AOTCPUState* cpu);
    void aot_cmpbe_v2_deserialize_MBS2_to_C(AOTCPUState* cpu);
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
    if (!strcmp(stage, "vertex") || !strcmp(stage, "vert")) return 1;
    if (!strcmp(stage, "tessellation_control") || !strcmp(stage, "tesc") || !strcmp(stage, "tcs")) return 2;
    if (!strcmp(stage, "tessellation_evaluation") || !strcmp(stage, "tese") || !strcmp(stage, "tes")) return 3;
    if (!strcmp(stage, "geometry") || !strcmp(stage, "geom")) return 4;
    if (!strcmp(stage, "compute") || !strcmp(stage, "comp")) return 6;
    return 5;
}

extern "C" {

// Guest heap allocator (called from lifted code via the
// BionicToGlibcLibcLoweringPass which emits calls to these names).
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

// Full pipeline: init options, compile SPIR-V, deserialize the stream,
// and return the MBS2 C struct string. All in guest context.
//
// Returns 0 on success. c_str_out receives a guest pointer to the
// MBS2 C struct string (valid until the next call).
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
    if (!spv || spv_len == 0 || !c_str_out) return 1;
    *c_str_out = 0;
    if (mbs2_out) *mbs2_out = nullptr;

    // 1. Init options (x0=opts, x1=gpu_id, x2=0)
    cpu->x[0] = opts;
    cpu->x[1] = 0x1c0000; // gpu_id (Mali-G615)
    cpu->x[2] = 0;
    cpu->x[30] = 0xF000FFF0ULL;
    aot_cmpbe_v2_init_options(cpu);

    // 2. Set option 9 = 1 (matches panthor_r54p3_oracle.cpp)
    cpu->x[0] = opts;
    cpu->x[1] = 9;
    cpu->x[2] = 1;
    cpu->x[30] = 0xF000FFF0ULL;
    aot_cmpbe_v2_set_option_value(cpu);

    // 3. Set option 11 = 1
    cpu->x[0] = opts;
    cpu->x[1] = 11;
    cpu->x[2] = 1;
    cpu->x[30] = 0xF000FFF0ULL;
    aot_cmpbe_v2_set_option_value(cpu);

    // 4. Compile
    const void* src_ptr = spv;
    size_t      src_len = spv_len;
    ShaderDesc  desc = { "main", 0, 0, reinterpret_cast<const void*>(opts), 0 };
    uint32_t    stage_val = stage_to_val(stage);
    uint64_t    out_error_logs = 0;
    uint64_t    out_results = 0;

    cpu->sp -= 0x40;
    *(uint64_t*)(cpu->sp + 0x00) = reinterpret_cast<uint64_t>(&out_error_logs);
    *(uint64_t*)(cpu->sp + 0x08) = 0;
    *(uint64_t*)(cpu->sp + 0x10) = reinterpret_cast<uint64_t>(&out_results);

    cpu->x[0] = ctx;
    cpu->x[1] = 1;
    cpu->x[2] = reinterpret_cast<uint64_t>(&src_ptr);
    cpu->x[3] = reinterpret_cast<uint64_t>(&src_len);
    cpu->x[4] = reinterpret_cast<uint64_t>(&desc);
    cpu->x[5] = reinterpret_cast<uint64_t>(&stage_val);
    cpu->x[6] = 7; // compile_flags_0: 0x1 | 0x2 | 0x4 (full compile, matching libGLES_mali.so callers)
    cpu->x[7] = 0;
    cpu->x[30] = 0xF000FFF0ULL;

    aot_cmpbe_v2_compile_multiple_shaders(cpu);
    if (cpu->x[0] != 0 || !out_results) {
        if (out_results) {
            const char* err_str = *reinterpret_cast<const char* const*>(out_results + 0x08);
            if (err_str && err_str[0]) {
                std::fprintf(stderr, "[cmpbe_v2 error] %s\n", err_str);
            }
        }
        return (int)cpu->x[0] ? (int)cpu->x[0] : 1;
    }

    // 5. Optionally read binary MBS2 stream into a guest cmpbe_chunk_MBS2*
    //    struct (allocated via ctx->alloc_fn on the guest bump heap so it
    //    remains valid for host inspection).
    if (mbs2_out) {
        uint64_t mbs2_ptr = *reinterpret_cast<const uint64_t*>(out_results + 0x10);
        uint32_t mbs2_len = *reinterpret_cast<const uint32_t*>(out_results + 0x18);
        if (mbs2_ptr && mbs2_len) {
            uint64_t alloc_fn = *reinterpret_cast<const uint64_t*>(ctx + 0x78);
            uint64_t free_fn  = *reinterpret_cast<const uint64_t*>(ctx + 0x80);
            alignas(16) uint8_t tracker[24]{};
            alignas(16) uint8_t mempool[24]{};
            alignas(16) uint8_t stream[64]{};
            uint64_t parsed_mbs2 = 0;

            cpu->x[0] = reinterpret_cast<uint64_t>(tracker);
            cpu->x[1] = alloc_fn;
            cpu->x[2] = free_fn;
            cpu->x[30] = 0xF000FFF0ULL;
            aot_indirect_dispatch(cpu, IMAGE_BASE + r54p3_rva_by_name("_essl_mempool_tracker_init"));

            cpu->x[0] = reinterpret_cast<uint64_t>(mempool);
            cpu->x[1] = 0;
            cpu->x[2] = reinterpret_cast<uint64_t>(tracker);
            cpu->x[30] = 0xF000FFF0ULL;
            aot_indirect_dispatch(cpu, IMAGE_BASE + r54p3_rva_by_name("_essl_mempool_init"));

            if (cpu->x[0] == 0) {
                cpu->x[0] = reinterpret_cast<uint64_t>(stream);
                cpu->x[1] = IMAGE_BASE + r54p3_rva_by_name("_essl_mempool_alloc");
                cpu->x[2] = 0;
                cpu->x[3] = 0;
                cpu->x[4] = mbs2_ptr;
                cpu->x[5] = mbs2_len;
                cpu->x[30] = 0xF000FFF0ULL;
                aot_indirect_dispatch(cpu, IMAGE_BASE + r54p3_rva_by_name("cmpbe_chunk_stream_init_for_read"));

                *reinterpret_cast<uint64_t*>(stream + 0x20) = reinterpret_cast<uint64_t>(mempool);
                cpu->x[0] = reinterpret_cast<uint64_t>(stream);
                cpu->x[1] = reinterpret_cast<uint64_t>(&parsed_mbs2);
                cpu->x[30] = 0xF000FFF0ULL;
                aot_indirect_dispatch(cpu, IMAGE_BASE + r54p3_rva_by_name("cmpbe_chunk_read_MBS2"));

                if (cpu->x[0] == 0) {
                    *mbs2_out = reinterpret_cast<const cmpbe_chunk_MBS2*>(parsed_mbs2);
                }
            }
        }
    }

    // 6. Deserialize to C struct text (in the same guest context, so guest
    //    pointers in the stream are dereferenceable)
    cpu->x[0] = ctx;
    cpu->x[1] = out_results;
    cpu->x[2] = reinterpret_cast<uint64_t>(c_str_out);
    cpu->x[30] = 0xF000FFF0ULL;

    aot_cmpbe_v2_deserialize_MBS2_to_C(cpu);
    return (int)cpu->x[0];
}

} // extern "C"