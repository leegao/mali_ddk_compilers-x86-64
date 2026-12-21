#pragma once

#include "r54p3_pass_hooks.hpp"
#include "trace/trace_types.hpp"

#include <csetjmp>
#include <cstdint>
#include <vector>

namespace mali_bionic::r54p3 {

constexpr uint64_t kSynthHookBase   = 0x7FFE0000ULL;
constexpr uint64_t kSynthStreamBase = 0x7FFE1000ULL;
constexpr uint64_t kSynthHookStride = 8ULL;

constexpr uint64_t kStreamNopVA       = kSynthStreamBase + 0x00ULL;
constexpr uint64_t kStreamWriteImplVA = kSynthStreamBase + 0x08ULL;
constexpr uint64_t kStreamCurPosVA    = kSynthStreamBase + 0x10ULL;
constexpr uint64_t kStreamPrefBufVA   = kSynthStreamBase + 0x18ULL;

enum class HookKind : uint8_t {
    LirPass = 0,
    DummyModulePass = 1,
    NewPmModulePass = 2,
    NewPmFuncPass = 3,
    MachineFuncPass = 4,
    LegacyPass = 5,
    NewPmLoopPass = 6,
    RaEnqueue = 7,
    RaSelectOrSplit = 8,
    PostRaPickNode = 9,
};

struct PassHookSlot {
    const char* name;
    HookKind kind;
    uint64_t patch_rva;   // Offset in libGLES_mali.so where the 8-byte guest fn ptr lives
    uint32_t lir_kind;    // For LirPass: 0 = module, 1 = function
    uint64_t orig_va;     // Saved original guest VA before patching
    bool patched;
};

struct PassHookState {
    PassHookConfig cfg;
    bool active = false;
    bool stopped_early = false;
    sigjmp_buf* stop_jmp = nullptr;
    int lir_step = 0;
    int npm_step = 0;
    int mir_step = 0;
    uint32_t ra_step = 0;
    uint32_t sched_step = 0;
    FILE* trace_ra_stream = nullptr;
    bool owns_trace_ra_stream = false;
    FILE* dump_vrm_stream = nullptr;
    bool owns_dump_vrm_stream = false;
    FILE* trace_sched_stream = nullptr;
    bool owns_trace_sched_stream = false;
    std::vector<PassHookSlot> slots;
};


PassHookState& hook_state();
void init_default_slots(std::vector<PassHookSlot>& out);
bool pass_is_disabled(const PassHookConfig& cfg, const char* name);
bool pass_matches_stop(const PassHookConfig& cfg, const char* name);
mali_bionic::trace::CompilerLayer hook_kind_to_layer(HookKind k);

} // namespace mali_bionic::r54p3
