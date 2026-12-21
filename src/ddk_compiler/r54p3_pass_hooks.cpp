#include "r54p3_pass_hooks.hpp"
#include "pass_hook_policy.hpp"
#include "ddk_profile.hpp"
#include "lir_guest_inspector.hpp"
#include "compiler_runtime_state.hpp"
#include "mali_aot_runtime.hpp"
#include "guest_heap_allocator.hpp"
#include "aot_so_profiler.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include "trace/trace_recorder.hpp"

#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

namespace mali_bionic::r54p3 {

namespace {

void make_page_rw(void* addr, size_t len) {
    long page_size = ::sysconf(_SC_PAGESIZE);
    uintptr_t p = reinterpret_cast<uintptr_t>(addr);
    uintptr_t start = p & ~static_cast<uintptr_t>(page_size - 1);
    uintptr_t end = (p + len + static_cast<uintptr_t>(page_size) - 1) & ~static_cast<uintptr_t>(page_size - 1);
    ::mprotect(reinterpret_cast<void*>(start), end - start, PROT_READ | PROT_WRITE);
}


void trigger_stop_if_needed(PassHookState& st, const char* pass_name) {
    if (!pass_matches_stop(st.cfg, pass_name)) return;
    st.stopped_early = true;
    FILE* out = st.cfg.out_stream ? st.cfg.out_stream : stdout;
    std::fflush(out);
    if (st.stop_jmp) {
        siglongjmp(*st.stop_jmp, 1);
    }
}

FILE* open_optional_stream(const std::string& path, const char* tag, bool& owns) {
    owns = false;
    if (path.empty()) return stderr;
    FILE* fp = std::fopen(path.c_str(), "w");
    if (fp) {
        owns = true;
        return fp;
    }
    std::fprintf(stderr, "[%s] warning: failed to open %s, falling back to stderr\n",
                 tag, path.c_str());
    return stderr;
}

void close_optional_stream(FILE*& fp, bool& owns) {
    if (owns && fp) {
        std::fflush(fp);
        std::fclose(fp);
    }
    fp = nullptr;
    owns = false;
}

const char* ra_stage_name(uint32_t stage) {
    switch (stage) {
        case 0: return "RS_New";
        case 1: return "RS_Assign";
        case 2: return "RS_Split";
        case 3: return "RS_Split2";
        case 4: return "RS_Spill";
        case 5: return "RS_Done";
        default: return "RS_?";
    }
}

// Reads RAGreedy::ExtraInfo[vreg_idx].Stage (verified in google_r54p3 enqueueImpl 0x027fec20).
int32_t read_ra_stage(const uint8_t* ra_base, uint32_t vreg_idx) {
    if (!ra_base) return -1;
    uint64_t ptr = 0;
    uint32_t sz = 0;
    std::memcpy(&ptr, ra_base + 0x478, sizeof(ptr));
    std::memcpy(&sz, ra_base + 0x480, sizeof(sz));
    if (ptr == 0 || vreg_idx >= sz) return -1;
    uint32_t stage = 0;
    std::memcpy(&stage, reinterpret_cast<const uint8_t*>(ptr) + static_cast<size_t>(vreg_idx) * 8, sizeof(stage));
    return static_cast<int32_t>(stage);
}

// Computes SlotIndex raw integer from a tagged IndexListEntry* pointer (matches 0x0273c450).
uint32_t decode_slot_index(uint64_t tagged_ptr) {
    if (tagged_ptr == 0) return 0;
    const uint8_t* base = reinterpret_cast<const uint8_t*>(tagged_ptr & ~7ULL);
    uint32_t idx = 0;
    std::memcpy(&idx, base + 24, sizeof(idx));
    return idx | static_cast<uint32_t>((tagged_ptr >> 1) & 3ULL);
}

// Pure read-only LiveInterval::getSize() matching google_r54p3 0x0273c450.
uint32_t compute_li_size(const uint8_t* li_ptr) {
    if (!li_ptr) return 0;
    uint64_t segs_ptr = 0;
    uint32_t num_segs = 0;
    std::memcpy(&segs_ptr, li_ptr + 0x0, sizeof(segs_ptr));
    std::memcpy(&num_segs, li_ptr + 0x8, sizeof(num_segs));
    if (segs_ptr == 0 || num_segs == 0 || num_segs > 65536U) return 0;
    uint32_t total = 0;
    const uint8_t* seg = reinterpret_cast<const uint8_t*>(segs_ptr);
    for (uint32_t i = 0; i < num_segs; ++i, seg += 24) {
        uint64_t start_p = 0, end_p = 0;
        std::memcpy(&start_p, seg + 0, sizeof(start_p));
        std::memcpy(&end_p, seg + 8, sizeof(end_p));
        uint32_t s = decode_slot_index(start_p);
        uint32_t e = decode_slot_index(end_p);
        total += (e - s);
    }
    return total;
}

void print_li_segs(FILE* out, const uint8_t* li_ptr, uint32_t max_segs = 8) {
    if (!out || !li_ptr) return;
    uint64_t segs_ptr = 0;
    uint32_t num_segs = 0;
    std::memcpy(&segs_ptr, li_ptr + 0x0, sizeof(segs_ptr));
    std::memcpy(&num_segs, li_ptr + 0x8, sizeof(num_segs));
    std::fprintf(out, " segs(%u)=[", num_segs);
    if (segs_ptr != 0 && num_segs > 0 && num_segs <= 65536U) {
        const uint32_t limit = num_segs < max_segs ? num_segs : max_segs;
        const uint8_t* seg = reinterpret_cast<const uint8_t*>(segs_ptr);
        for (uint32_t i = 0; i < limit; ++i, seg += 24) {
            uint64_t start_p = 0, end_p = 0;
            std::memcpy(&start_p, seg + 0, sizeof(start_p));
            std::memcpy(&end_p, seg + 8, sizeof(end_p));
            if (i > 0) std::fprintf(out, ",");
            std::fprintf(out, "%u..%u", decode_slot_index(start_p), decode_slot_index(end_p));
        }
        if (num_segs > max_segs) std::fprintf(out, ",...");
    }
    std::fprintf(out, "]");
}

// Reads MRI::getSimpleHint(raw_reg) matching google_r54p3 selectOrSplitImpl 0x02804f38..0x02804f68.
uint32_t read_mri_simple_hint(const uint8_t* ra_base, uint32_t vreg_idx, uint32_t& out_hint_type) {
    out_hint_type = 0;
    if (!ra_base) return 0;
    uint64_t mri_ptr = 0;
    std::memcpy(&mri_ptr, ra_base + 0x110, sizeof(mri_ptr));
    if (mri_ptr == 0) return 0;
    const uint8_t* mri = reinterpret_cast<const uint8_t*>(mri_ptr);
    uint32_t num_vregs = 0;
    uint64_t hints_ptr = 0;
    std::memcpy(&num_vregs, mri + 0x20, sizeof(num_vregs));
    std::memcpy(&hints_ptr, mri + 0xD0, sizeof(hints_ptr));
    if (hints_ptr == 0 || vreg_idx >= num_vregs) return 0;
    const uint8_t* entry = reinterpret_cast<const uint8_t*>(hints_ptr) + static_cast<size_t>(vreg_idx) * 0x28;
    uint32_t hint_type = 0, vec_sz = 0;
    uint64_t vec_begin = 0;
    std::memcpy(&hint_type, entry + 0x00, sizeof(hint_type));
    std::memcpy(&vec_begin, entry + 0x08, sizeof(vec_begin));
    std::memcpy(&vec_sz,    entry + 0x10, sizeof(vec_sz));
    out_hint_type = hint_type;
    if (hint_type == 0 && vec_sz > 0 && vec_begin != 0) {
        uint32_t hint_reg = 0;
        std::memcpy(&hint_reg, reinterpret_cast<const uint8_t*>(vec_begin), sizeof(hint_reg));
        return hint_reg;
    }
    return 0;
}

void print_reg_token(FILE* out, uint32_t reg) {
    if (reg == 0U) {
        std::fprintf(out, "none");
    } else if (reg & 0x80000000U) {
        std::fprintf(out, "%%%u", reg & 0x7fffffffU);
    } else {
        std::fprintf(out, "phys=%u", reg);
    }
}

// Scans RAGreedy::Queue (ra_base + 0x450) for the exact 32-bit prio pushed for ~raw_reg.
bool find_enqueued_prio(const uint8_t* ra_base, uint32_t raw_reg, uint32_t& out_prio) {
    out_prio = 0;
    if (!ra_base) return false;
    uint64_t begin_p = 0, end_p = 0;
    std::memcpy(&begin_p, ra_base + 0x450, sizeof(begin_p));
    std::memcpy(&end_p,   ra_base + 0x458, sizeof(end_p));
    if (begin_p == 0 || end_p <= begin_p || ((end_p - begin_p) % 8) != 0) return false;
    const size_t n = (end_p - begin_p) / 8;
    if (n > 262144) return false;
    const uint32_t key = ~raw_reg;
    const uint64_t* elems = reinterpret_cast<const uint64_t*>(begin_p);
    for (size_t i = n; i > 0; --i) {
        uint64_t v = elems[i - 1];
        if (static_cast<uint32_t>(v >> 32) == key) {
            out_prio = static_cast<uint32_t>(v & 0xFFFFFFFFULL);
            return true;
        }
    }
    return false;
}

// Dumps VirtRegMap (Virt2PhysMap) right after RAGreedy::runOnMachineFunction returns.
// Verified offsets in google_r54p3:
//   RAGreedy + 0x110 -> MRI, MRI + 0x20 -> NumVirtRegs
//   RAGreedy + 0x118 -> VRM, VRM + 0x120 -> Virt2PhysMap data pointer
void dump_vrm_state(FILE* out, const uint8_t* ra_this, const char* tag) {
    if (!out || !ra_this) return;
    uint64_t mri_ptr = 0, vrm_ptr = 0;
    std::memcpy(&mri_ptr, ra_this + 0x110, sizeof(mri_ptr));
    std::memcpy(&vrm_ptr, ra_this + 0x118, sizeof(vrm_ptr));
    if (mri_ptr == 0 || vrm_ptr == 0) {
        std::fprintf(out, "[OracleVRM] %s: null MRI/VRM (mri=%p vrm=%p)\n",
                     tag, reinterpret_cast<void*>(mri_ptr), reinterpret_cast<void*>(vrm_ptr));
        std::fflush(out);
        return;
    }
    uint32_t num_vregs = 0;
    uint64_t v2p_ptr = 0;
    std::memcpy(&num_vregs, reinterpret_cast<const uint8_t*>(mri_ptr) + 0x20, sizeof(num_vregs));
    std::memcpy(&v2p_ptr,   reinterpret_cast<const uint8_t*>(vrm_ptr) + 0x120, sizeof(v2p_ptr));
    if (v2p_ptr == 0 || num_vregs > 262144U) {
        std::fprintf(out, "[OracleVRM] %s: invalid Virt2PhysMap (v2p=%p num_vregs=%u)\n",
                     tag, reinterpret_cast<void*>(v2p_ptr), num_vregs);
        std::fflush(out);
        return;
    }
    const uint32_t* v2p = reinterpret_cast<const uint32_t*>(v2p_ptr);
    uint32_t mapped = 0;
    std::fprintf(out, "=== [OracleVRM: %s] num_vregs=%u ===\n", tag, num_vregs);
    for (uint32_t i = 0; i < num_vregs; ++i) {
        uint32_t phys = v2p[i];
        if (phys != 0U) {
            std::fprintf(out, "  %%%u -> phys=%u\n", i, phys);
            ++mapped;
        }
    }
    std::fprintf(out, "=== [OracleVRM: %s] mapped=%u unmapped=%u total=%u ===\n",
                 tag, mapped, num_vregs - mapped, num_vregs);
    std::fflush(out);
}


} // namespace

SpirvMetadata inspect_spirv(const uint8_t* data, size_t size) {
    SpirvMetadata meta;
    if (!data || size < 20 || (size % 4) != 0) return meta;
    const auto* words = reinterpret_cast<const uint32_t*>(data);
    size_t nwords = size / 4;
    if (words[0] != 0x07230203U) return meta;

    meta.valid = true;
    meta.version = words[1];

    size_t idx = 5;
    while (idx < nwords) {
        uint32_t wc = words[idx] >> 16;
        uint32_t op = words[idx] & 0xFFFFU;
        if (wc == 0 || idx + wc > nwords) break;
        if (op == 17 && wc >= 2) {
            meta.capabilities.push_back(words[idx + 1]);
        } else if (op == 15 && wc >= 4) {
            uint32_t exec_model = words[idx + 1];
            switch (exec_model) {
                case 0: meta.stage = "vertex"; break;
                case 1: meta.stage = "tessellation_control"; break;
                case 2: meta.stage = "tessellation_evaluation"; break;
                case 3: meta.stage = "geometry"; break;
                case 4: meta.stage = "fragment"; break;
                case 5: meta.stage = "compute"; break;
                default: meta.stage = "compute"; break;
            }
            const char* name_bytes = reinterpret_cast<const char*>(&words[idx + 3]);
            size_t max_len = (wc - 3) * 4;
            size_t len = 0;
            while (len < max_len && name_bytes[len] != '\0') ++len;
            if (len > 0) meta.entry_point.assign(name_bytes, len);
        } else if (op == 22 && wc >= 3 && words[idx + 2] == 64U) {
            meta.has_float64_type = true;
        }
        idx += wc;
    }
    return meta;
}

size_t normalize_spirv_capabilities(std::vector<uint8_t>& spv_bytes) {
    if (spv_bytes.size() < 20 || (spv_bytes.size() % 4) != 0) return 0;
    const auto* words = reinterpret_cast<const uint32_t*>(spv_bytes.data());
    size_t nwords = spv_bytes.size() / 4;
    if (words[0] != 0x07230203U) return 0;

    std::vector<uint32_t> out;
    out.reserve(nwords);
    for (size_t i = 0; i < 5; ++i) out.push_back(words[i]);

    size_t changes = 0;
    if (out[1] > 0x00010500U) {
        out[1] = 0x00010500U;
        changes++;
    }

    size_t idx = 5;
    while (idx < nwords) {
        uint32_t wc = words[idx] >> 16;
        uint32_t op = words[idx] & 0xFFFFU;
        if (wc == 0 || idx + wc > nwords) {
            for (size_t j = idx; j < nwords; ++j) out.push_back(words[j]);
            break;
        }
        if (op == 10 && wc >= 2) {
            // OpExtension: strip extensions not present in r54p3 libGLES_mali.so
            std::string ext;
            for (uint32_t k = 1; k < wc; ++k) {
                uint32_t w = words[idx + k];
                for (int b = 0; b < 4; ++b) {
                    char ch = static_cast<char>((w >> (8 * b)) & 0xFF);
                    if (ch == '\0') break;
                    ext.push_back(ch);
                }
            }
            if (ext == "SPV_EXT_fragment_shader_interlock" ||
                ext == "SPV_EXT_demote_to_helper_invocation" ||
                ext == "SPV_EXT_descriptor_indexing") {
                changes++;
                idx += wc;
                continue;
            }
        } else if (op == 17 && wc == 2) {
            uint32_t cap = words[idx + 1];
            // Strip capabilities absent from r54p3's 0x40fb44 table (or requiring newer
            // desktop/Vulkan extensions), matching mali_r55p0_pass_runner.
            if (cap == 10U ||   // Float64
                cap == 32U ||   // ClipDistance
                cap == 33U ||   // CullDistance
                cap == 4423U || // StorageBuffer16BitAccess
                cap == 5301U || // ShaderNonUniform
                cap == 5302U || // RuntimeDescriptorArray
                cap == 5303U || // StorageBufferArrayNonUniformIndexing
                cap == 5378U || // FragmentShaderPixelInterlockEXT
                cap == 5379U) { // DemoteToHelperInvocation
                changes++;
                idx += wc;
                continue;
            }
        } else if (op == 268 && wc == 1) {
            // OpDemoteToHelperInvocation -> OpKill (252)
            out.push_back((1U << 16) | 252U);
            changes++;
            idx += wc;
            continue;
        }
        for (uint32_t k = 0; k < wc; ++k) out.push_back(words[idx + k]);
        idx += wc;
    }

    if (changes > 0) {
        spv_bytes.resize(out.size() * sizeof(uint32_t));
        std::memcpy(spv_bytes.data(), out.data(), spv_bytes.size());
    }
    return changes;
}

bool install_pass_hooks(const PassHookConfig& cfg, uint8_t* guest_image_base) {
    auto& st = hook_state();
    st.cfg = cfg;
    st.stopped_early = false;
    st.lir_step = 0;
    st.npm_step = 0;
    st.mir_step = 0;
    st.ra_step = 0;
    st.sched_step = 0;
    close_optional_stream(st.trace_ra_stream, st.owns_trace_ra_stream);
    close_optional_stream(st.dump_vrm_stream, st.owns_dump_vrm_stream);
    close_optional_stream(st.trace_sched_stream, st.owns_trace_sched_stream);

    const bool need_hooks =
        cfg.enable_trace || cfg.trace_ra || cfg.trace_ra_verbose ||
        cfg.dump_vrm || cfg.trace_split || cfg.trace_sched ||
        cfg.emit_mode == "lir" || cfg.emit_mode == "lir-full" || cfg.emit_mode == "ll" || cfg.emit_mode == "llvm-ir" ||
        cfg.emit_mode == "isa-ir" || cfg.emit_mode == "bisect" || cfg.emit_mode == "all" ||
        !cfg.stop_at_pass.empty() || !cfg.disabled_passes.empty() || cfg.has_explicit_pass_list;

    if (!need_hooks || !guest_image_base) {
        st.active = false;
        return false;
    }

    init_default_slots(st.slots);

    const auto& prof = mali_bionic::oracle::get_ddk_profile();
    const bool is_google_r54p3 = (prof.ddk_tag && std::strcmp(prof.ddk_tag, "google_r54p3") == 0);

    // Optional RAGreedy decision tracing (google_r54p3 RegAllocBase secondary vtable slots).
    // Verified RVAs in ddk/libGLES_mali.so:
    //   0x02f8d7c8 -> enqueueImpl thunk (0x027ff0d0: x0=RegAllocBase*, x1=LiveInterval*)
    //   0x02f8d7d8 -> selectOrSplit thunk (0x02806a80: x0=RegAllocBase*, x1=LiveInterval*, x2=SmallVectorImpl<Register>*)
    if (cfg.trace_ra || cfg.trace_ra_verbose || cfg.trace_split) {
        if (is_google_r54p3) {
            st.trace_ra_stream = open_optional_stream(cfg.trace_ra_out, "OracleRA", st.owns_trace_ra_stream);
            st.slots.push_back({"RAGreedy::enqueueImpl",   HookKind::RaEnqueue,       0x02f8d7c8ULL, 0, 0, false});
            st.slots.push_back({"RAGreedy::selectOrSplit", HookKind::RaSelectOrSplit, 0x02f8d7d8ULL, 0, 0, false});
        } else {
            std::fprintf(stderr, "[OracleRA] warning: --trace-ra vtable RVAs are only verified for google_r54p3 (got %s)\n",
                         prof.ddk_tag ? prof.ddk_tag : "<null>");
        }
    }
    if (cfg.dump_vrm) {
        if (is_google_r54p3) {
            st.dump_vrm_stream = open_optional_stream(cfg.dump_vrm_out, "OracleVRM", st.owns_dump_vrm_stream);
        } else {
            std::fprintf(stderr, "[OracleVRM] warning: --dump-vrm offsets are only verified for google_r54p3 (got %s)\n",
                         prof.ddk_tag ? prof.ddk_tag : "<null>");
        }
    }
    // Optional PostMachineScheduler tracing (google_r54p3 PostGenericScheduler::pickNode vtable slot).
    // Verified RVA in ddk/libGLES_mali.so: 0x02f8c570 -> 0x027cfc90 (x0=this, x1=bool* IsTopNode) -> SUnit*.
    if (cfg.trace_sched) {
        if (is_google_r54p3) {
            st.trace_sched_stream = open_optional_stream(cfg.trace_sched_out, "OracleSched", st.owns_trace_sched_stream);
            st.slots.push_back({"PostGenericScheduler::pickNode", HookKind::PostRaPickNode, 0x02f8c570ULL, 0, 0, false});
        } else {
            std::fprintf(stderr, "[OracleSched] warning: --trace-sched vtable RVA is only verified for google_r54p3 (got %s)\n",
                         prof.ddk_tag ? prof.ddk_tag : "<null>");
        }
    }
    for (size_t i = 0; i < st.slots.size(); ++i) {
        auto& slot = st.slots[i];
        uint64_t* guest_slot = reinterpret_cast<uint64_t*>(guest_image_base + slot.patch_rva);
        make_page_rw(guest_slot, sizeof(uint64_t));
        if (slot.kind == HookKind::LirPass) {
            slot.lir_kind = *reinterpret_cast<const uint32_t*>(guest_image_base + slot.patch_rva + 0x18);
        }
        slot.orig_va = *guest_slot;
        *guest_slot = kSynthHookBase + static_cast<uint64_t>(i) * kSynthHookStride;
        slot.patched = true;
    }
    st.active = true;
    return true;
}

void uninstall_pass_hooks(uint8_t* guest_image_base) {
    auto& st = hook_state();
    if (!st.active || !guest_image_base) return;
    for (auto& slot : st.slots) {
        if (slot.patched && slot.orig_va != 0) {
            uint64_t* guest_slot = reinterpret_cast<uint64_t*>(guest_image_base + slot.patch_rva);
            *guest_slot = slot.orig_va;
            slot.patched = false;
        }
    }
    close_optional_stream(st.trace_ra_stream, st.owns_trace_ra_stream);
    close_optional_stream(st.dump_vrm_stream, st.owns_dump_vrm_stream);
    close_optional_stream(st.trace_sched_stream, st.owns_trace_sched_stream);
    st.active = false;
}


void set_stop_at_jmp_buf(sigjmp_buf* env) {
    hook_state().stop_jmp = env;
}

bool was_stopped_early() {
    return hook_state().stopped_early;
}


} // namespace mali_bionic::r54p3

extern "C" bool r54p3_try_dispatch_pass_hook(AOTCPUState* cpu, uint64_t target_va) {
    using namespace mali_bionic::r54p3;

    // 1. CustomRawOStream guest vtable thunks
    if (target_va >= kSynthStreamBase && target_va < kSynthStreamBase + 0x40ULL) {
        if (target_va == kStreamNopVA) {
            cpu->x[0] = 0;
            return true;
        }
        if (target_va == kStreamWriteImplVA) {
            auto* self = reinterpret_cast<GuestRawOStream*>(cpu->x[0]);
            const char* ptr = reinterpret_cast<const char*>(cpu->x[1]);
            size_t sz = static_cast<size_t>(cpu->x[2]);
            if (self && self->dest && ptr && sz > 0) {
                self->dest->append(ptr, sz);
            }
            return true;
        }
        if (target_va == kStreamCurPosVA) {
            auto* self = reinterpret_cast<GuestRawOStream*>(cpu->x[0]);
            cpu->x[0] = (self && self->dest) ? self->dest->size() : 0ULL;
            return true;
        }
        if (target_va == kStreamPrefBufVA) {
            cpu->x[0] = 65536ULL;
            return true;
        }
        return false;
    }

    // 2. Pass hooks
    auto& st = hook_state();
    if (!st.active || target_va < kSynthHookBase) return false;
    uint64_t off = target_va - kSynthHookBase;
    if ((off % kSynthHookStride) != 0) return false;
    size_t idx = static_cast<size_t>(off / kSynthHookStride);
    if (idx >= st.slots.size()) return false;

    const PassHookSlot& slot = st.slots[idx];
    FILE* out = st.cfg.out_stream ? st.cfg.out_stream : stdout;
    const std::string& mode = st.cfg.emit_mode;
    const bool want_ll = (mode == "all" || mode == "ll" || mode == "llvm-ir" || mode == "bisect");
    const bool want_mir = (mode == "all" || mode == "isa-ir" || mode == "bisect");

    const bool tracing = mali_bionic::trace::TraceRecorder::instance().is_active();

    if (slot.kind == HookKind::LirPass) {
        const void* ctx = reinterpret_cast<const void*>(cpu->x[0]);
        if (pass_is_disabled(st.cfg, slot.name)) {
            if (tracing) {
                mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::CmpbeLir, 0, 0, true);
                mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::CmpbeLir, 0, 0, true, false);
            }
            cpu->x[0] = 0;
            return true;
        }
        uint32_t bbs_before = 0, nodes_before = 0;
        if (tracing) {
            sample_lir_counts_fast(slot, ctx, bbs_before, nodes_before);
            mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::CmpbeLir, bbs_before, nodes_before, false);
        }
        aot_indirect_dispatch(cpu, slot.orig_va);
        ++st.lir_step;
        emit_lir_stats(st, slot, ctx);
        const bool will_stop = pass_matches_stop(st.cfg, slot.name);
        if (tracing) {
            uint32_t bbs_after = 0, nodes_after = 0;
            sample_lir_counts_fast(slot, ctx, bbs_after, nodes_after);
            mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::CmpbeLir,
                bbs_after, nodes_after, false, will_stop);
        }
        trigger_stop_if_needed(st, slot.name);
        return true;
    }

    if (slot.kind == HookKind::DummyModulePass) {
        const void* mod = reinterpret_cast<const void*>(cpu->x[1]);
        const bool stop_lir2llvm = pass_matches_stop(st.cfg, "lir2llvm");
        uint32_t dummy_bbs_in = 0, dummy_insts_in = 0;
        if (want_ll || mode == "lir" || stop_lir2llvm) {
            std::string ir = dump_guest_module(cpu, mod);
            if (mode == "bisect") {
                int bbs = 0, insts = 0;
                std::string hist;
                summarize_llvm_ir(ir, bbs, insts, hist);
                std::fprintf(out, "[BISECT:LIR2LLVM] step=00 pass=lir2llvm bbs=%d insts=%d hist=%s\n",
                             bbs, insts, hist.c_str());
                std::fflush(out);
            } else if (stop_lir2llvm || st.cfg.filter_pass.empty() ||
                       st.cfg.filter_pass == "lir2llvm" || st.cfg.filter_pass == "DummyModulePass") {
                std::fprintf(out, "=== [STAGE: lir2llvm / DummyModulePass Entry] LLVM Module IR (%zu bytes) ===\n%s\n",
                             ir.size(), ir.c_str());
                std::fflush(out);
            }
            if (stop_lir2llvm) {
                trigger_stop_if_needed(st, "lir2llvm");
            }
        }
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::Lir2Llvm,
                dummy_bbs_in, dummy_insts_in, false);
        }
        aot_indirect_dispatch(cpu, slot.orig_va);
        const bool stop_dummy = pass_matches_stop(st.cfg, "DummyModulePass");
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::Lir2Llvm,
                0, 0, false, stop_dummy);
        }
        if (want_ll || stop_dummy) {
            std::string ir = dump_guest_module(cpu, mod);
            if (mode == "bisect") {
                int bbs = 0, insts = 0;
                std::string hist;
                summarize_llvm_ir(ir, bbs, insts, hist);
                std::fprintf(out, "[BISECT:NEWPM_EXIT] step=%02d pass=DummyModulePassExit bbs=%d insts=%d hist=%s\n",
                             st.npm_step + 1, bbs, insts, hist.c_str());
                std::fflush(out);
            } else if (stop_dummy || st.cfg.filter_pass.empty() || st.cfg.filter_pass == "DummyModulePass") {
                std::fprintf(out, "=== [STAGE: DummyModulePass Exit (Post-NewPM)] LLVM Module IR (%zu bytes) ===\n%s\n",
                             ir.size(), ir.c_str());
                std::fflush(out);
            }
            if (stop_dummy) {
                trigger_stop_if_needed(st, "DummyModulePass");
            }
        }
        return true;
    }

    if (slot.kind == HookKind::NewPmModulePass || slot.kind == HookKind::NewPmFuncPass || slot.kind == HookKind::NewPmLoopPass) {
        // AAPCS64: x8 = sret (PreservedAnalyses*), x0 = self, x1 = ir_unit, x2 = am
        uint64_t sret_ptr = cpu->x[8];
        const void* ir_unit = reinterpret_cast<const void*>(cpu->x[1]);
        if (pass_is_disabled(st.cfg, slot.name)) {
            if (tracing) {
                mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm, 0, 0, true);
                mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm, 0, 0, true, false);
            }
            if (sret_ptr) {
                std::memset(reinterpret_cast<void*>(sret_ptr), 0, 64);
            }
            cpu->x[0] = sret_ptr;
            return true;
        }
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm, 0, 0, false);
        }
        aot_indirect_dispatch(cpu, slot.orig_va);
        const bool force_stop = pass_matches_stop(st.cfg, slot.name);
        uint32_t npm_bbs = 0, npm_insts = 0;
        if (want_ll || force_stop) {
            std::string ir;
            if (slot.kind == HookKind::NewPmModulePass) {
                ir = dump_guest_module(cpu, ir_unit);
            } else if (slot.kind == HookKind::NewPmLoopPass) {
                const void* fn = nullptr;
                if (ir_unit) {
                    const auto* blocks_ptr = *reinterpret_cast<const uint8_t* const*>(
                        static_cast<const uint8_t*>(ir_unit) + 0x20);
                    if (blocks_ptr) {
                        const auto* header_bb = *reinterpret_cast<const uint8_t* const*>(blocks_ptr);
                        if (header_bb) {
                            fn = *reinterpret_cast<const void* const*>(header_bb + 0x38);
                        }
                    }
                }
                if (fn) ir = dump_guest_function(cpu, fn);
            } else {
                ir = dump_guest_function(cpu, ir_unit);
            }
            ++st.npm_step;
            int bbs = 0, insts = 0;
            std::string hist;
            summarize_llvm_ir(ir, bbs, insts, hist);
            npm_bbs = static_cast<uint32_t>(bbs);
            npm_insts = static_cast<uint32_t>(insts);
            if (mode == "bisect") {
                std::fprintf(out, "[BISECT:NEWPM] step=%02d pass=%s bbs=%d insts=%d hist=%s\n",
                             st.npm_step, slot.name, bbs, insts, hist.c_str());
                std::fflush(out);
            } else if (force_stop || st.cfg.filter_pass.empty() || st.cfg.filter_pass == slot.name) {
                std::fprintf(out, "=== [NewPM PASS: %s] LLVM IR (%zu bytes) ===\n%s\n",
                             slot.name, ir.size(), ir.c_str());
                std::fflush(out);
            }
        }
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm,
                npm_bbs, npm_insts, false, force_stop);
        }
        if (force_stop) {
            trigger_stop_if_needed(st, slot.name);
        }
        return true;
    }

    if (slot.kind == HookKind::MachineFuncPass) {
        const void* mf = reinterpret_cast<const void*>(cpu->x[1]);
        if (pass_is_disabled(st.cfg, slot.name)) {
            if (tracing) {
                mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::ValhallMir, 0, 0, true);
                mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::ValhallMir, 0, 0, true, false);
            }
            cpu->x[0] = 0;
            return true;
        }
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::ValhallMir, 0, 0, false);
        }
        const uint8_t* saved_pass_this = reinterpret_cast<const uint8_t*>(cpu->x[0]);
        aot_indirect_dispatch(cpu, slot.orig_va);
        uint64_t changed = cpu->x[0] & 1ULL;
        if (st.cfg.dump_vrm && std::strcmp(slot.name, "RAGreedy") == 0) {
            FILE* vrm_out = st.dump_vrm_stream ? st.dump_vrm_stream : stderr;
            dump_vrm_state(vrm_out, saved_pass_this, "post-RAGreedy");
        }
        const bool force_stop = pass_matches_stop(st.cfg, slot.name);
        uint32_t mir_bbs = 0, mir_insts = 0;
        if (want_mir || force_stop) {
            std::string mir = dump_guest_machine_function(cpu, mf);
            ++st.mir_step;
            int mbbs = 0, mis = 0;
            std::string hist;
            summarize_mir(mir, mbbs, mis, hist);
            mir_bbs = static_cast<uint32_t>(mbbs);
            mir_insts = static_cast<uint32_t>(mis);
            if (mode == "bisect") {
                std::fprintf(out, "[BISECT:MIR] step=%02d pass=%s bbs=%d insts=%d hist=%s\n",
                             st.mir_step, slot.name, mbbs, mis, hist.c_str());
                std::fflush(out);
            } else if (force_stop || st.cfg.filter_pass.empty() || st.cfg.filter_pass == slot.name) {
                std::fprintf(out, "=== [PASS: %s] Valhall MachineFunction MIR (%zu bytes, changed=%llu) ===\n%s\n",
                             slot.name, mir.size(), static_cast<unsigned long long>(changed), mir.c_str());
                std::fflush(out);
            }
        }
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::ValhallMir,
                mir_bbs, mir_insts, false, force_stop);
        }
        if (force_stop) {
            trigger_stop_if_needed(st, slot.name);
        }
        return true;
    }

    if (slot.kind == HookKind::RaEnqueue) {
        // RegAllocBase subobject vtable thunk: x0 = RAGreedy* + 0x100, x1 = LiveInterval*
        const bool has_ra_base = (cpu->x[0] >= 0x100ULL);
        const uint8_t* ra_base = has_ra_base ? reinterpret_cast<const uint8_t*>(cpu->x[0] - 0x100ULL) : nullptr;
        const uint8_t* li_ptr = reinterpret_cast<const uint8_t*>(cpu->x[1]);
        uint32_t raw_reg = 0;
        float weight = 0.0f;
        int32_t mode = -1;
        int32_t stage_before = -1;
        uint32_t li_size = 0;
        uint32_t hint_type = 0;
        uint32_t hint_reg = 0;
        if (li_ptr) {
            std::memcpy(&raw_reg, li_ptr + 0x70, sizeof(raw_reg));
            std::memcpy(&weight, li_ptr + 0x74, sizeof(weight));
            li_size = compute_li_size(li_ptr);
        }
        if (has_ra_base) {
            std::memcpy(&mode, ra_base + 0x1c8, sizeof(mode));
            if (raw_reg & 0x80000000U) {
                uint32_t vidx = raw_reg & 0x7fffffffU;
                stage_before = read_ra_stage(ra_base, vidx);
                hint_reg = read_mri_simple_hint(ra_base, vidx, hint_type);
            }
        }
        aot_indirect_dispatch(cpu, slot.orig_va);
        FILE* ra_out = st.trace_ra_stream ? st.trace_ra_stream : stderr;
        if (li_ptr && ra_out) {
            uint32_t prio = 0;
            bool has_prio = has_ra_base && find_enqueued_prio(ra_base, raw_reg, prio);
            int32_t stage_after = (has_ra_base && (raw_reg & 0x80000000U))
                ? read_ra_stage(ra_base, raw_reg & 0x7fffffffU) : -1;
            std::fprintf(ra_out, "[OracleRA] #%04u enqueue ", ++st.ra_step);
            print_reg_token(ra_out, raw_reg);
            std::fprintf(ra_out, " stage=%s", stage_before >= 0 ? ra_stage_name(static_cast<uint32_t>(stage_before)) : "?");
            if (stage_after >= 0 && stage_after != stage_before) {
                std::fprintf(ra_out, "->%s", ra_stage_name(static_cast<uint32_t>(stage_after)));
            }
            if (has_prio) {
                std::fprintf(ra_out, " prio=0x%08x", prio);
            } else {
                std::fprintf(ra_out, " prio=?");
            }
            std::fprintf(ra_out, " size=%u w=%.6g hint=", li_size, static_cast<double>(weight));
            print_reg_token(ra_out, hint_reg);
            if (hint_type != 0) std::fprintf(ra_out, "(ht=%u)", hint_type);
            std::fprintf(ra_out, " mode=%d", mode);
            if (st.cfg.trace_ra_verbose || st.cfg.trace_split) {
                print_li_segs(ra_out, li_ptr);
            }
            std::fprintf(ra_out, "\n");
            std::fflush(ra_out);
        }
        return true;
    }

    if (slot.kind == HookKind::RaSelectOrSplit) {
        // RegAllocBase subobject vtable thunk: x0 = RAGreedy* + 0x100, x1 = LiveInterval*, x2 = SmallVectorImpl<Register>*
        const bool has_ra_base = (cpu->x[0] >= 0x100ULL);
        const uint8_t* ra_base = has_ra_base ? reinterpret_cast<const uint8_t*>(cpu->x[0] - 0x100ULL) : nullptr;
        const uint8_t* li_ptr = reinterpret_cast<const uint8_t*>(cpu->x[1]);
        const uint8_t* new_vregs_ptr = reinterpret_cast<const uint8_t*>(cpu->x[2]);
        uint32_t raw_reg = 0;
        float weight = 0.0f;
        int32_t mode_before = -1;
        int32_t stage_before = -1;
        uint32_t li_size = 0;
        uint32_t hint_type = 0;
        uint32_t hint_reg = 0;
        if (li_ptr) {
            std::memcpy(&raw_reg, li_ptr + 0x70, sizeof(raw_reg));
            std::memcpy(&weight, li_ptr + 0x74, sizeof(weight));
            li_size = compute_li_size(li_ptr);
        }
        if (has_ra_base) {
            std::memcpy(&mode_before, ra_base + 0x1c8, sizeof(mode_before));
            if (raw_reg & 0x80000000U) {
                uint32_t vidx = raw_reg & 0x7fffffffU;
                stage_before = read_ra_stage(ra_base, vidx);
                hint_reg = read_mri_simple_hint(ra_base, vidx, hint_type);
            }
        }
        aot_indirect_dispatch(cpu, slot.orig_va);
        const uint32_t phys_reg = static_cast<uint32_t>(cpu->x[0]);
        int32_t mode_after = -1;
        int32_t stage_after = -1;
        if (has_ra_base) {
            std::memcpy(&mode_after, ra_base + 0x1c8, sizeof(mode_after));
            if (raw_reg & 0x80000000U) {
                stage_after = read_ra_stage(ra_base, raw_reg & 0x7fffffffU);
            }
        }
        FILE* ra_out = st.trace_ra_stream ? st.trace_ra_stream : stderr;
        if (ra_out) {
            std::fprintf(ra_out, "[OracleRA] #%04u select ", ++st.ra_step);
            print_reg_token(ra_out, raw_reg);
            std::fprintf(ra_out, " stage=%s", stage_before >= 0 ? ra_stage_name(static_cast<uint32_t>(stage_before)) : "?");
            if (stage_after >= 0 && stage_after != stage_before) {
                std::fprintf(ra_out, "->%s", ra_stage_name(static_cast<uint32_t>(stage_after)));
            }
            std::fprintf(ra_out, " size=%u w=%.6g hint=", li_size, static_cast<double>(weight));
            print_reg_token(ra_out, hint_reg);
            if (hint_type != 0) std::fprintf(ra_out, "(ht=%u)", hint_type);
            std::fprintf(ra_out, " mode=%d->%d -> ", mode_before, mode_after);
            if (phys_reg == 0xFFFFFFFFU) {
                std::fprintf(ra_out, "UNALLOCATABLE");
            } else if (phys_reg == 0U) {
                std::fprintf(ra_out, "DEFER/SPLIT");
            } else {
                std::fprintf(ra_out, "phys=%u", phys_reg);
            }
            uint32_t empty_slots = 0;
            const char* list_label = (phys_reg != 0U && phys_reg != 0xFFFFFFFFU) ? "evicted" : "split_children";
            std::fprintf(ra_out, " %s=[", list_label);
            if (new_vregs_ptr) {
                uint64_t begin_x = 0;
                uint32_t sz = 0;
                std::memcpy(&begin_x, new_vregs_ptr + 0x0, sizeof(begin_x));
                std::memcpy(&sz, new_vregs_ptr + 0x8, sizeof(sz));
                if (begin_x != 0 && sz <= 4096U) {
                    const uint32_t* elems = reinterpret_cast<const uint32_t*>(begin_x);
                    bool first = true;
                    for (uint32_t k = 0; k < sz; ++k) {
                        if (elems[k] == 0U) {
                            ++empty_slots;
                            continue;
                        }
                        if (!first) std::fprintf(ra_out, ",");
                        first = false;
                        print_reg_token(ra_out, elems[k]);
                    }
                }
            }
            std::fprintf(ra_out, "]");
            if (empty_slots > 0) {
                std::fprintf(ra_out, " empty=%u", empty_slots);
            }
            if ((st.cfg.trace_ra_verbose || st.cfg.trace_split) && li_ptr) {
                print_li_segs(ra_out, li_ptr);
            }
            std::fprintf(ra_out, "\n");
            std::fflush(ra_out);
        }
        return true;
    }

    if (slot.kind == HookKind::PostRaPickNode) {
        // PostGenericScheduler::pickNode(bool& IsTopNode): x0 = strat*, x1 = bool* IsTopNode -> SUnit*
        const uint8_t* strat = reinterpret_cast<const uint8_t*>(cpu->x[0]);
        const uint8_t* is_top_ptr = reinterpret_cast<const uint8_t*>(cpu->x[1]);
        uint32_t curr_cycle = 0, avail_n = 0, pend_n = 0;
        if (strat) {
            std::memcpy(&curr_cycle, strat + 0x11C, sizeof(curr_cycle));
            uint64_t ab = 0, ae = 0, pb = 0, pe = 0;
            std::memcpy(&ab, strat + 0xC0, sizeof(ab));
            std::memcpy(&ae, strat + 0xC8, sizeof(ae));
            std::memcpy(&pb, strat + 0xF8, sizeof(pb));
            std::memcpy(&pe, strat + 0x100, sizeof(pe));
            if (ae >= ab && ((ae - ab) % 8) == 0 && (ae - ab) < (1ULL << 20)) {
                avail_n = static_cast<uint32_t>((ae - ab) / 8);
            }
            if (pe >= pb && ((pe - pb) % 8) == 0 && (pe - pb) < (1ULL << 20)) {
                pend_n = static_cast<uint32_t>((pe - pb) / 8);
            }
        }
        aot_indirect_dispatch(cpu, slot.orig_va);
        const uint8_t* su = reinterpret_cast<const uint8_t*>(cpu->x[0]);
        FILE* sched_out = st.trace_sched_stream ? st.trace_sched_stream : stderr;
        if (sched_out) {
            const uint8_t is_top = is_top_ptr ? *is_top_ptr : 0;
            if (!su) {
                std::fprintf(sched_out, "[OracleSched] #%04u pick SU=null side=%s cycle=%u avail=%u pend=%u\n",
                             ++st.sched_step, is_top ? "Top" : "Bot", curr_cycle, avail_n, pend_n);
            } else {
                uint64_t mi_ptr = 0;
                uint32_t ready_cycle = 0;
                uint16_t opcode = 0;
                std::memcpy(&mi_ptr, su + 0x18, sizeof(mi_ptr));
                std::memcpy(&ready_cycle, su + 0x110, sizeof(ready_cycle));
                if (mi_ptr != 0) {
                    std::memcpy(&opcode, reinterpret_cast<const uint8_t*>(mi_ptr) + 2, sizeof(opcode));
                }
                std::fprintf(sched_out, "[OracleSched] #%04u pick SU=%p op=%u side=%s cycle=%u ready=%u avail=%u pend=%u\n",
                             ++st.sched_step, static_cast<const void*>(su), opcode,
                             is_top ? "Top" : "Bot", curr_cycle, ready_cycle, avail_n, pend_n);
            }
            std::fflush(sched_out);
        }
        return true;
    }

    if (slot.kind == HookKind::LegacyPass) {
        // LLVM 9 Legacy FunctionPass::runOnFunction / ModulePass::runOnModule:
        // AAPCS64: x0 = this, x1 = Function*/Module*, returns bool in w0.
        if (pass_is_disabled(st.cfg, slot.name)) {
            if (tracing) {
                mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm, 0, 0, true);
                mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                    static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm, 0, 0, true, false);
            }
            cpu->x[0] = 0;
            return true;
        }
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_begin(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm, 0, 0, false);
        }
        aot_indirect_dispatch(cpu, slot.orig_va);
        const bool force_stop = pass_matches_stop(st.cfg, slot.name);
        if (tracing) {
            mali_bionic::trace::TraceRecorder::instance().on_pass_end(
                static_cast<uint32_t>(idx), mali_bionic::trace::CompilerLayer::LlvmNewPm,
                0, 0, false, force_stop);
        }
        if (force_stop) {
            trigger_stop_if_needed(st, slot.name);
        }
        return true;
    }

    return false;
}
