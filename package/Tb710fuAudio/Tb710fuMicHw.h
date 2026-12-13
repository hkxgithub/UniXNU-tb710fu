/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB710FU microphone hardware bring-up: WCD9395 (tlmm 107) + SoundWire swr2 (0x06d30000, v2.0.0)
 * + LPASS VA/TX macro (0x06d44000 / 0x06ae0000), routing AMIC1->ADC1->DEC0 and AMIC3->ADC2->DEC1. */
#ifndef TB710FU_MIC_HW_H
#define TB710FU_MIC_HW_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TB710FU_LPASS_TXMACRO_BASE 0x06AE0000ULL
#define TB710FU_LPASS_TXMACRO_SIZE 0x00001000u
#define TB710FU_LPASS_VAMACRO_BASE 0x06D44000ULL
#define TB710FU_LPASS_VAMACRO_SIZE 0x00001000u
#define TB710FU_LPASS_TLMM_BASE    0x06E80000ULL
#define TB710FU_LPASS_TLMM_SIZE    0x00020000u
#define TB710FU_SWR2_BASE          0x06D30000ULL
#define TB710FU_SWR2_SIZE          0x00010000u
#define TB710FU_WCD_RESET_GPIO     107u

typedef struct {
    uint32_t swr_version;
    uint32_t swr_status;
    uint32_t link_status;
    uint32_t mcp_status;
    uint32_t slave_status;
    uint32_t slave_dev;
    uint32_t chip_id;
    uint32_t variant;
    uint32_t stage;
    uint32_t tx_mclk;
    uint32_t tx_swr;
    uint32_t tx_freq;
    uint32_t tx_fs;
    uint32_t va_clk;
    uint32_t va_top;
    uint32_t swr_cfg;
    uint32_t swr_ee;
    uint32_t swr_clk;
    uint32_t swr_int;
    uint32_t swr_link_ee0;
} Tb710fuMicHwStatus;

int tb710fu_mic_hw_init(uintptr_t tlmm_va, uintptr_t lpass_tlmm_va, uintptr_t vamacro_va,
                         uintptr_t txmacro_va, uintptr_t swr2_va,
                         void (*delay_us)(uint32_t), Tb710fuMicHwStatus *out);

#ifdef __cplusplus
}
#endif
#endif
