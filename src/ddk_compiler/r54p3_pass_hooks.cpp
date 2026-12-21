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
    if (st.owns_trace_ra_stream && st.trace_ra_stream) {
        std::fclose(st.trace_ra_stream);
    }
    st.trace_ra_stream = nullptr;
    st.owns_trace_ra_stream = false;

    const bool need_hooks =
        cfg.enable_trace || cfg.trace_ra ||
        cfg.emit_mode == "lir" || cfg.emit_mode == "lir-full" || cfg.emit_mode == "ll" || cfg.emit_mode == "llvm-ir" ||
        cfg.emit_mode == "isa-ir" || cfg.emit_mode == "bisect" || cfg.emit_mode == "all" ||
        !cfg.stop_at_pass.empty() || !cfg.disabled_passes.empty() || cfg.has_explicit_pass_list;

    if (!need_hooks || !guest_image_base) {
        st.active = false;
        return false;
    }

    init_default_slots(st.slots);

    // Optional RAGreedy decision tracing (google_r54p3 RegAllocBase secondary vtable slots).
    // Verified RVAs in ddk/libGLES_mali.so:
    //   0x02f8d7c8 -> enqueueImpl thunk (0x027ff0d0: x0=RegAllocBase*, x1=LiveInterval*)
    //   0x02f8d7d8 -> selectOrSplit thunk (0x02806a80: x0=RegAllocBase*, x1=LiveInterval*, x2=SmallVectorImpl&lt;Register&gt;*)
    if (cfg.trace_ra) {
        const auto& prof = mali_bionic::oracle::get_ddk_profile();
        if (prof.ddk_tag && std::strcmp(prof.ddk_tag, "google_r54p3") == 0) {
            if (!cfg.trace_ra_out.empty()) {
                FILE* fp = std::fopen(cfg.trace_ra_out.c_str(), "w");
                if (fp) {
                    st.trace_ra_stream = fp;
                    st.owns_trace_ra_stream = true;
                } else {
                    std::fprintf(stderr, "[OracleRA] warning: failed to open %s, falling back to stderr\n",
                                 cfg.trace_ra_out.c_str());
                    st.trace_ra_stream = stderr;
                }
            } else {
                st.trace_ra_stream = stderr;
            }
            st.slots.push_back({"RAGreedy::enqueueImpl",   HookKind::RaEnqueue,       0x02f8d7c8ULL, 0, 0, false});
            st.slots.push_back({"RAGreedy::selectOrSplit", HookKind::RaSelectOrSplit, 0x02f8d7d8ULL, 0, 0, false});
        } else {
            std::fprintf(stderr, "[OracleRA] warning: --trace-ra vtable RVAs are only verified for google_r54p3 (got %s)\n",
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
    if (st.owns_trace_ra_stream && st.trace_ra_stream) {
        std::fflush(st.trace_ra_stream);
        std::fclose(st.trace_ra_stream);
    }
    st.trace_ra_stream = nullptr;
    st.owns_trace_ra_stream = false;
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
        aot_indirect_dispatch(cpu, slot.orig_va);
        uint64_t changed = cpu->x[0] & 1ULL;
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
        const uint8_t* ra_base = reinterpret_cast<const uint8_t*>(cpu->x[0] - 0x100ULL);
        const uint8_t* li_ptr = reinterpret_cast<const uint8_t*>(cpu->x[1]);
        FILE* ra_out = st.trace_ra_stream ? st.trace_ra_stream : stderr;
        if (li_ptr && ra_out) {
            uint32_t raw_reg = 0;
            float weight = 0.0f;
            int32_t mode = -1;
            std::memcpy(&raw_reg, li_ptr + 0x70, sizeof(raw_reg));
            std::memcpy(&weight, li_ptr + 0x74, sizeof(weight));
            if (cpu->x[0] >= 0x100ULL) {
                std::memcpy(&mode, ra_base + 0x1c8, sizeof(mode));
            }
            if (raw_reg & 0x80000000U) {
                std::fprintf(ra_out, "[OracleRA] #%04u enqueue %%%u w=%.6g mode=%d\n",
                             ++st.ra_step, raw_reg & 0x7fffffffU, static_cast<double>(weight), mode);
            } else {
                std::fprintf(ra_out, "[OracleRA] #%04u enqueue phys=%u w=%.6g mode=%d\n",
                             ++st.ra_step, raw_reg, static_cast<double>(weight), mode);
            }
            std::fflush(ra_out);
        }
        aot_indirect_dispatch(cpu, slot.orig_va);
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
        if (li_ptr) {
            std::memcpy(&raw_reg, li_ptr + 0x70, sizeof(raw_reg));
            std::memcpy(&weight, li_ptr + 0x74, sizeof(weight));
        }
        if (has_ra_base) {
            std::memcpy(&mode_before, ra_base + 0x1c8, sizeof(mode_before));
        }
        aot_indirect_dispatch(cpu, slot.orig_va);
        const uint32_t phys_reg = static_cast<uint32_t>(cpu->x[0]);
        int32_t mode_after = -1;
        if (has_ra_base) {
            std::memcpy(&mode_after, ra_base + 0x1c8, sizeof(mode_after));
        }
        FILE* ra_out = st.trace_ra_stream ? st.trace_ra_stream : stderr;
        if (ra_out) {
            if (raw_reg & 0x80000000U) {
                std::fprintf(ra_out, "[OracleRA] #%04u select %%%u w=%.6g mode=%d->%d -> ",
                             ++st.ra_step, raw_reg & 0x7fffffffU, static_cast<double>(weight),
                             mode_before, mode_after);
            } else {
                std::fprintf(ra_out, "[OracleRA] #%04u select phys=%u w=%.6g mode=%d->%d -> ",
                             ++st.ra_step, raw_reg, static_cast<double>(weight),
                             mode_before, mode_after);
            }
            if (phys_reg == 0xFFFFFFFFU) {
                std::fprintf(ra_out, "UNALLOCATABLE");
            } else if (phys_reg == 0U) {
                std::fprintf(ra_out, "DEFER/SPLIT");
            } else {
                std::fprintf(ra_out, "phys=%u", phys_reg);
            }
            std::fprintf(ra_out, " new=[");
            if (new_vregs_ptr) {
                uint64_t begin_x = 0;
                uint32_t sz = 0;
                std::memcpy(&begin_x, new_vregs_ptr + 0x0, sizeof(begin_x));
                std::memcpy(&sz, new_vregs_ptr + 0x8, sizeof(sz));
                if (begin_x != 0 && sz <= 4096U) {
                    const uint32_t* elems = reinterpret_cast<const uint32_t*>(begin_x);
                    for (uint32_t k = 0; k < sz; ++k) {
                        if (k > 0) std::fprintf(ra_out, ",");
                        if (elems[k] & 0x80000000U) {
                            std::fprintf(ra_out, "%%%u", elems[k] & 0x7fffffffU);
                        } else {
                            std::fprintf(ra_out, "phys=%u", elems[k]);
                        }
                    }
                }
            }
            std::fprintf(ra_out, "]\n");
            std::fflush(ra_out);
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
