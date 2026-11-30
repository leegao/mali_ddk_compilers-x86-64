/*
 * SPDX-License-Identifier: MIT
 *
 * Canonical AArch64 AOT CPU State ABI (`emulator/aot_cpu_state.h`).
 *
 * Single source of truth for the guest AArch64 architectural register file
 * shared between userspace shared-library lifting (`libGLES_mali.so`) and
 * kernel-module lifting (`LiftedKbaseCPU`, which embeds `struct AOTCPUState`
 * at byte offset 0 followed by its kernel runtime sidecar context).
 *
 * Byte Offsets (16-byte aligned, total size 784 bytes / 0x310):
 *   - x[0..30]   :   0 .. 247 (248 bytes, general-purpose registers X0..X30)
 *   - sp         : 248 .. 255 (  8 bytes, AArch64 stack pointer SP)
 *   - pc         : 256 .. 263 (  8 bytes, guest program counter PC)
 *   - tpidr_el0  : 264 .. 271 (  8 bytes, thread-local pointer TPIDR_EL0)
 *   - v[0..31]   : 272 .. 783 (512 bytes, NEON/FP 128-bit vector registers V0..V31)
 */
#ifndef AOT_CPU_STATE_H
#define AOT_CPU_STATE_H

#include "aarch64_common_cpu_prefix.h"

#define AOT_CPU_X0_OFFSET        0U
#define AOT_CPU_SP_OFFSET        248U
#define AOT_CPU_PC_OFFSET        256U
#define AOT_CPU_TPIDR_EL0_OFFSET 264U
#define AOT_CPU_V0_OFFSET        272U
#define AOT_CPU_STATE_SIZE       784U

#if defined(__cplusplus)
struct alignas(16) AOTCPUState {
    uint64_t    x[31]{};
    uint64_t    sp = 0;
    uint64_t    pc = 0;
    uint64_t    tpidr_el0 = 0;
    __uint128_t v[32]{};
};
#else
typedef struct AOTCPUState {
    uint64_t    x[31];
    uint64_t    sp;
    uint64_t    pc;
    uint64_t    tpidr_el0;
    __uint128_t v[32];
} __attribute__((aligned(16))) AOTCPUState;
#endif

AARCH64_STATIC_ASSERT_CPU_PREFIX(struct AOTCPUState);

#if defined(__cplusplus)
static_assert(offsetof(struct AOTCPUState, pc) == AOT_CPU_PC_OFFSET,
              "AOTCPUState::pc must be at byte offset 256");
static_assert(offsetof(struct AOTCPUState, tpidr_el0) == AOT_CPU_TPIDR_EL0_OFFSET,
              "AOTCPUState::tpidr_el0 must be at byte offset 264");
static_assert(offsetof(struct AOTCPUState, v) == AOT_CPU_V0_OFFSET,
              "AOTCPUState::v must be at byte offset 272");
static_assert(sizeof(struct AOTCPUState) == AOT_CPU_STATE_SIZE,
              "sizeof(AOTCPUState) must be 784 bytes");
#else
_Static_assert(offsetof(struct AOTCPUState, pc) == AOT_CPU_PC_OFFSET,
               "AOTCPUState::pc must be at byte offset 256");
_Static_assert(offsetof(struct AOTCPUState, tpidr_el0) == AOT_CPU_TPIDR_EL0_OFFSET,
               "AOTCPUState::tpidr_el0 must be at byte offset 264");
_Static_assert(offsetof(struct AOTCPUState, v) == AOT_CPU_V0_OFFSET,
               "AOTCPUState::v must be at byte offset 272");
_Static_assert(sizeof(struct AOTCPUState) == AOT_CPU_STATE_SIZE,
               "sizeof(AOTCPUState) must be 784 bytes");
#endif

#endif /* AOT_CPU_STATE_H */
