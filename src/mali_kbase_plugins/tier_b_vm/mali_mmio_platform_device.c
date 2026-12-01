#include "mali_mmio_platform_device.h"

#include <string.h>

void mali_mmio_device_init(MaliMmioDevice *dev, uint32_t gpu_id) {
    if (!dev) return;
    memset(dev, 0, sizeof(*dev));
    dev->gpu_id = gpu_id ? gpu_id : 0x10860000U; /* Valhall Mali-G715 r0p0 */
    dev->l2_features = 0x07130206U;
    dev->tiler_features = 0x00000809U;
    dev->mem_features = 0x00000001U;
    dev->mmu_features = 0x00002830U; /* 48-bit VA / 40-bit PA */
    dev->irq_rawstat = MALI_IRQ_RESET_COMPLETED | MALI_IRQ_POWER_CHANGED_ALL;
    dev->irq_mask = 0xFFFFFFFFU;
    dev->job_irq_mask = 0xFFFFFFFFU;
    dev->gpu_status = 0U;
}

uint32_t mali_mmio_device_read32(const MaliMmioDevice *dev, uint32_t offset) {
    if (!dev) return 0U;
    switch (offset) {
        case MALI_REG_GPU_ID:
            return dev->gpu_id;
        case MALI_REG_L2_FEATURES:
            return dev->l2_features;
        case MALI_REG_TILER_FEATURES:
            return dev->tiler_features;
        case MALI_REG_MEM_FEATURES:
            return dev->mem_features;
        case MALI_REG_MMU_FEATURES:
            return dev->mmu_features;
        case MALI_REG_GPU_IRQ_RAWSTAT:
            return dev->irq_rawstat;
        case MALI_REG_GPU_IRQ_MASK:
            return dev->irq_mask;
        case MALI_REG_GPU_IRQ_STATUS:
            return dev->irq_rawstat & dev->irq_mask;
        case MALI_REG_GPU_STATUS:
            return dev->gpu_status;
        case MALI_REG_JOB_IRQ_RAWSTAT:
            return dev->job_irq_rawstat;
        case MALI_REG_JOB_IRQ_MASK:
            return dev->job_irq_mask;
        case MALI_REG_JOB_IRQ_STATUS:
            return dev->job_irq_rawstat & dev->job_irq_mask;
        default:
            break;
    }

    if (offset >= MALI_REG_MMU_AS_BASE &&
        offset < MALI_REG_MMU_AS_BASE + MALI_REG_MMU_AS_COUNT * MALI_REG_MMU_AS_STRIDE) {
        uint32_t rel = offset - MALI_REG_MMU_AS_BASE;
        uint32_t as_idx = rel / MALI_REG_MMU_AS_STRIDE;
        uint32_t reg_off = rel % MALI_REG_MMU_AS_STRIDE;
        if (reg_off == MALI_AS_STATUS_OFF) {
            return dev->as_status[as_idx];
        }
        if (reg_off == MALI_AS_COMMAND_OFF) {
            return dev->as_last_cmd[as_idx];
        }
    }

    return 0U;
}

void mali_mmio_device_write32(MaliMmioDevice *dev, uint32_t offset, uint32_t value) {
    if (!dev) return;

    if (offset == MALI_REG_GPU_IRQ_CLEAR) {
        dev->irq_rawstat &= ~value;
        dev->irq_clears++;
        return;
    }
    if (offset == MALI_REG_GPU_IRQ_MASK) {
        dev->irq_mask = value;
        return;
    }
    if (offset == MALI_REG_JOB_IRQ_CLEAR) {
        dev->job_irq_rawstat &= ~value;
        dev->irq_clears++;
        return;
    }
    if (offset == MALI_REG_JOB_IRQ_MASK) {
        dev->job_irq_mask = value;
        return;
    }
    if (offset == MALI_REG_GPU_COMMAND) {
        if (value == MALI_GPU_CMD_SOFT_RESET || value == MALI_GPU_CMD_HARD_RESET) {
            dev->irq_rawstat |= MALI_IRQ_RESET_COMPLETED;
            dev->resets_completed++;
        } else if (value == MALI_GPU_CMD_CLEAN_CACHES) {
            dev->irq_rawstat |= MALI_IRQ_CLEAN_CACHES_DONE;
        }
        return;
    }

    if (offset >= MALI_REG_MMU_AS_BASE &&
        offset < MALI_REG_MMU_AS_BASE + MALI_REG_MMU_AS_COUNT * MALI_REG_MMU_AS_STRIDE) {
        uint32_t rel = offset - MALI_REG_MMU_AS_BASE;
        uint32_t as_idx = rel / MALI_REG_MMU_AS_STRIDE;
        uint32_t reg_off = rel % MALI_REG_MMU_AS_STRIDE;
        if (reg_off == MALI_AS_COMMAND_OFF) {
            dev->as_last_cmd[as_idx] = value;
            dev->as_status[as_idx] = 0U; /* Complete immediately (AS_ACTIVE=0) */
            dev->as_commands++;
        }
        return;
    }

    if (offset >= MALI_REG_CSF_DOORBELL_BASE && offset < MALI_REG_CSF_DOORBELL_END) {
        dev->doorbell_rings++;
        dev->last_doorbell_index = (offset - MALI_REG_CSF_DOORBELL_BASE) / 0x10000U;
        dev->job_irq_rawstat |= MALI_JOB_IRQ_GLOBAL_IF;
    }
}
