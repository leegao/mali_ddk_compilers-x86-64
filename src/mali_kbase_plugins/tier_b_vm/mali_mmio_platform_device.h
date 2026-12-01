#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mali Valhall CSF register offsets (ARM Architecture Reference / mali_kbase_hwregdefs.h) */
#define MALI_REG_GPU_ID            0x0000U
#define MALI_REG_L2_FEATURES       0x0004U
#define MALI_REG_TILER_FEATURES    0x000CU
#define MALI_REG_MEM_FEATURES      0x0010U
#define MALI_REG_MMU_FEATURES      0x0014U
#define MALI_REG_GPU_IRQ_RAWSTAT   0x0020U
#define MALI_REG_GPU_IRQ_CLEAR     0x0024U
#define MALI_REG_GPU_IRQ_MASK      0x0028U
#define MALI_REG_GPU_IRQ_STATUS    0x002CU
#define MALI_REG_GPU_COMMAND       0x0030U
#define MALI_REG_GPU_STATUS        0x0034U
#define MALI_REG_JOB_IRQ_RAWSTAT   0x1000U
#define MALI_REG_JOB_IRQ_CLEAR     0x1004U
#define MALI_REG_JOB_IRQ_MASK      0x1008U
#define MALI_REG_JOB_IRQ_STATUS    0x100CU
#define MALI_JOB_IRQ_GLOBAL_IF     (1U << 31)

/* MMU Address Space 0..7 register block (stride 0x40 starting at 0x2400) */
#define MALI_REG_MMU_AS_BASE       0x2400U
#define MALI_REG_MMU_AS_STRIDE     0x0040U
#define MALI_REG_MMU_AS_COUNT      8U
#define MALI_AS_COMMAND_OFF        0x0018U
#define MALI_AS_STATUS_OFF         0x0024U

/* CSF Doorbell aperture (stride 0x10000 starting at 0x80000) */
#define MALI_REG_CSF_DOORBELL_BASE 0x80000U
#define MALI_REG_CSF_DOORBELL_END  0x100000U

/* IRQ bits */
#define MALI_IRQ_RESET_COMPLETED   (1U << 8)
#define MALI_IRQ_POWER_CHANGED_ALL (1U << 10)
#define MALI_IRQ_CLEAN_CACHES_DONE (1U << 17)

/* GPU_COMMAND opcodes */
#define MALI_GPU_CMD_SOFT_RESET    0x01U
#define MALI_GPU_CMD_HARD_RESET    0x02U
#define MALI_GPU_CMD_CLEAN_CACHES  0x07U

typedef struct MaliMmioDevice {
    uint32_t gpu_id;
    uint32_t l2_features;
    uint32_t tiler_features;
    uint32_t mem_features;
    uint32_t mmu_features;
    uint32_t irq_rawstat;
    uint32_t irq_mask;
    uint32_t gpu_status;
    uint32_t job_irq_rawstat;
    uint32_t job_irq_mask;
    uint32_t as_last_cmd[MALI_REG_MMU_AS_COUNT];
    uint32_t as_status[MALI_REG_MMU_AS_COUNT];
    uint64_t resets_completed;
    uint64_t irq_clears;
    uint64_t as_commands;
    uint64_t doorbell_rings;
    uint32_t last_doorbell_index;
} MaliMmioDevice;

/** Initializes a Valhall CSF MMIO responder for the requested GPU_ID (e.g. 0x10860000). */
void mali_mmio_device_init(MaliMmioDevice *dev, uint32_t gpu_id);

/** Handles a 32-bit MMIO register read at byte offset `offset`. */
uint32_t mali_mmio_device_read32(const MaliMmioDevice *dev, uint32_t offset);

/** Handles a 32-bit MMIO register write at byte offset `offset`. */
void mali_mmio_device_write32(MaliMmioDevice *dev, uint32_t offset, uint32_t value);

#ifdef __cplusplus
}
#endif
