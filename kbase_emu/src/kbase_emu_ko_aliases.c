/*
 * Thin symbol-alias bridge mapping `lifted_r44p1_<fn>` (expected by
 * `mali_kbase_emu.c`) onto `lifted_mt6878_r44p1_<fn>` (exported by the unified
 * Checkpoint v19 `liblifted_mali_kbase_mt6878_r44p1_ko.a` archive), plus weak
 * Valhall disassembler fallbacks when Mesa's `va_disasm_instr` is not linked.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "lifted_kbase_cpu.h"

#define DEFINE_R44_ALIAS(fn)                                           \
    extern int64_t lifted_mt6878_r44p1_##fn(LiftedKbaseCPU *cpu);      \
    int64_t lifted_r44p1_##fn(LiftedKbaseCPU *cpu) {                   \
        return lifted_mt6878_r44p1_##fn(cpu);                          \
    }

DEFINE_R44_ALIAS(kbase_check_flags)
DEFINE_R44_ALIAS(mali_kbase_supports_cap)
DEFINE_R44_ALIAS(kbase_check_alloc_flags)
DEFINE_R44_ALIAS(kbase_check_alloc_sizes)
DEFINE_R44_ALIAS(kbase_gpuprops_parse_gpu_id)
DEFINE_R44_ALIAS(kbase_gpuprops_populate_user_buffer)
DEFINE_R44_ALIAS(kbase_csf_queue_register)
DEFINE_R44_ALIAS(kbase_csf_alloc_command_stream_user_pages)
DEFINE_R44_ALIAS(kbasep_cs_queue_group_create_1_6)
DEFINE_R44_ALIAS(kbasep_cs_queue_group_create_1_18)
DEFINE_R44_ALIAS(kbase_open)
DEFINE_R44_ALIAS(kbase_release)
DEFINE_R44_ALIAS(kbase_mmap)
DEFINE_R44_ALIAS(kbase_kfile_ioctl)
DEFINE_R44_ALIAS(kbase_ioctl)

__attribute__((weak))
void va_disasm_instr(FILE *fp, uint64_t instr) {
    if (fp) {
        fprintf(fp, "0x%016llx", (unsigned long long)instr);
    }
}

__attribute__((weak))
size_t va_lift_shader_to_spirv_asm(const uint64_t *insns, size_t max_insns,
                                   const char *exec_model,
                                   char *out_buf, size_t out_cap) {
    (void)insns;
    (void)max_insns;
    (void)exec_model;
    if (out_buf && out_cap > 0) {
        out_buf[0] = '\0';
    }
    return 0;
}
