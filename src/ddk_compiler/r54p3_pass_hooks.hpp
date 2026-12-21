#pragma once

#include <csetjmp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_set>
#include <vector>
#include "trace/trace_types.hpp"

struct AOTCPUState;
struct cmpbe_chunk_MBS2;

namespace mali_bionic::r54p3 {

/// Detected SPIR-V entry point metadata extracted directly from the binary word stream.
struct SpirvMetadata {
    bool valid = false;
    uint32_t version = 0;
    std::string stage = "compute";
    std::string entry_point = "main";
    bool has_float64_type = false;
    std::vector<uint32_t> capabilities;
};

/// Inspect a raw SPIR-V binary and extract its execution model (stage), entry point name,
/// SPIR-V version, and declared capabilities.
SpirvMetadata inspect_spirv(const uint8_t* data, size_t size);

/// Normalize SPIR-V header version and unsupported/redundant capabilities (such as
/// OpCapability Float64=10, ClipDistance=32, CullDistance=33, FragmentShaderPixelInterlockEXT=5378,
/// DemoteToHelperInvocation=5379, ShaderNonUniform=5301, RuntimeDescriptorArray=5302)
/// so r54p3 libGLES_mali.so accepts real-world Vulkan SPIR-V modules.
/// Returns the number of rewritten words.
size_t normalize_spirv_capabilities(std::vector<uint8_t>& spv_bytes);

/// Configuration controlling pass instrumentation, IR emission, early stop, and pass filtering.
struct PassHookConfig {
    // Emit modes: "isa" (default), "isa-objc", "isa-bin", "lir", "ll", "llvm-ir",
    //             "isa-ir", "bisect", "equiv-bundle", "all".
    std::string emit_mode = "isa";
    std::string filter_pass;
    std::string stop_at_pass;
    std::unordered_set<std::string> disabled_passes;
    std::unordered_set<std::string> enabled_passes;
    bool has_explicit_pass_list = false;
    std::unordered_set<std::string> explicit_passes;
    bool enable_trace = false;
    bool trace_ra = false;          // --trace-ra: log RAGreedy::selectOrSplit / enqueueImpl decisions
    bool trace_ra_verbose = false;  // --trace-ra=verbose: include segment ranges and split details
    std::string trace_ra_out;       // --trace-ra-out <path>: output file (default: stderr)
    bool dump_vrm = false;          // --dump-vrm: dump VirtRegMap after RAGreedy (pre-VirtRegRewriter)
    std::string dump_vrm_out;       // --dump-vrm-out <path>: output file (default: stderr)
    bool trace_split = false;       // --trace-split: log split/evict detail in RAGreedy
    bool trace_sched = false;       // --trace-sched: log PostGenericScheduler::pickNode decisions
    std::string trace_sched_out;    // --trace-sched-out <path>: output file (default: stderr)
    FILE* out_stream = stdout;
};

/// Install guest vtable and LIR pass-descriptor hooks in the mapped libGLES_mali.so image.
/// No-op if the configuration does not require any pass interception.
bool install_pass_hooks(const PassHookConfig& cfg, uint8_t* guest_image_base);

/// Restore any patched guest vtable/descriptor slots to their original guest VAs.
void uninstall_pass_hooks(uint8_t* guest_image_base);

/// Print all hookable r54p3 LIR, NewPM, and Valhall MachineFunction passes.
void list_hookable_passes(FILE* out);

/// Return declarative metadata for all hookable pass slots (used by mali_trace).
std::vector<mali_bionic::trace::PassSlotMeta> get_hooked_pass_catalog();

/// Set the sigjmp_buf target used by --stop-at to unwind cleanly out of guest compilation.
void set_stop_at_jmp_buf(sigjmp_buf* env);

/// Returns true if compilation stopped early due to --stop-at matching a pass.
bool was_stopped_early();

/// Serialize an MBS2 execution context + Valhall ISA disassembly into a valhall2vulkan-compatible
/// JSON equivalence bundle.
std::string build_equiv_bundle_json(const std::string& spv_path,
                                    const std::string& stage,
                                    uint32_t gpu_id,
                                    const cmpbe_chunk_MBS2* mbs2);

} // namespace mali_bionic::r54p3

extern "C" {
/// Synthetic VA dispatcher called from aot_unhandled_plt for pass-hook and raw_ostream thunks.
bool r54p3_try_dispatch_pass_hook(AOTCPUState* cpu, uint64_t target_va);
}
