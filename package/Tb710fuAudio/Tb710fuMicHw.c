/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Tb710fuMicHw.h"

#include <stddef.h>

static inline uint32_t mmio_rd(uintptr_t base, uint32_t off)
{
    uint32_t v;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb sy" : "=r"(v) : "r"(base + (off & ~3u)) : "memory");
    return v;
}

static inline void mmio_wr(uintptr_t base, uint32_t off, uint32_t v)
{
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(base + (off & ~3u)) : "memory");
}

static inline void mmio_rmw(uintptr_t base, uint32_t off, uint32_t mask, uint32_t val)
{
    uint32_t cur = mmio_rd(base, off);
    mmio_wr(base, off, (cur & ~mask) | (val & mask));
}

/* SoundWire v2.0.0 registers (from Linux drivers/soundwire/qcom.c) */
#define SWRM_COMP_HW_VERSION         0x0000u
#define SWRM_COMP_CFG_ADDR           0x0004u
#define SWRM_COMP_SW_RESET           0x0008u
#define SWRM_COMP_STATUS             0x0014u
#define SWRM_LINK_MANAGER_EE         0x0018u
#define SWRM_CMD_FIFO_CMD            0x0308u
#define SWRM_CMD_FIFO_CFG_ADDR       0x0314u
#define SWRM_ENUMERATOR_CFG_ADDR     0x0500u
#define SWRM_MCP_FRAME_CTRL_BANK(m)  (0x101Cu + 0x40u * (m))
#define SWRM_MCP_CFG_ADDR            0x1048u
#define SWRM_MCP_STATUS              0x104Cu
#define SWRM_MCP_SLV_STATUS          0x1090u
#define SWRM_DP_PORT_CTRL_BANK(n, m) (0x1124u + 0x100u * ((n) - 1u) + 0x40u * (m))
#define SWRM_DP_PORT_CTRL2_BANK(n,m) (0x1128u + 0x100u * ((n) - 1u) + 0x40u * (m))
#define SWRM_DP_PORT_HCTRL_BANK(n,m) (0x1134u + 0x100u * ((n) - 1u) + 0x40u * (m))
#define SWRM_V2_0_INT_CPU_EN         0x5004u
#define SWRM_V2_0_INT_CLEAR          0x5008u
#define SWRM_V2_0_CMD_FIFO_WR        0x5020u
#define SWRM_V2_0_CMD_FIFO_RD        0x5024u
#define SWRM_V2_0_CMD_FIFO_RD_DATA   0x5040u
#define SWRM_V2_0_CMD_FIFO_STATUS    0x5050u
#define SWRM_V2_0_CLK_CTRL           0x5060u
#define SWRM_V2_0_LINK_STATUS        0x5064u

static uint32_t g_cmd_id = 1u;

static uint32_t next_cmd_id(void)
{
    uint32_t id = g_cmd_id;
    g_cmd_id = (g_cmd_id >= 14u) ? 1u : (g_cmd_id + 1u);
    return id;
}

static int swr_wr(uintptr_t swr2, uint32_t dev, uint16_t reg, uint8_t val,
                  void (*delay_us)(uint32_t), uint32_t forced_id)
{
    uint32_t id = forced_id ? forced_id : next_cmd_id();
    uint32_t packed = (uint32_t)reg | (id << 16) | ((dev & 0xfu) << 20) | ((uint32_t)val << 24);
    mmio_wr(swr2, SWRM_V2_0_CMD_FIFO_WR, packed);
    for (uint32_t i = 0; i < 200u; ++i) {
        uint32_t st = mmio_rd(swr2, SWRM_V2_0_CMD_FIFO_STATUS);
        if (((st >> 8) & 0x1fu) == 0u) return 0;
        delay_us(20u);
    }
    return -1;
}

static int swr_rd(uintptr_t swr2, uint32_t dev, uint16_t reg, uint8_t *out,
                  void (*delay_us)(uint32_t))
{
    uint32_t id = next_cmd_id();
    uint32_t packed = (uint32_t)reg | (id << 16) | ((dev & 0xfu) << 20) | (1u << 24);
    mmio_wr(swr2, SWRM_V2_0_CMD_FIFO_RD, packed);
    for (uint32_t i = 0; i < 200u; ++i) {
        uint32_t st = mmio_rd(swr2, SWRM_V2_0_CMD_FIFO_STATUS);
        if (((st >> 16) & 0x1fu) != 0u) {
            uint32_t raw = mmio_rd(swr2, SWRM_V2_0_CMD_FIFO_RD_DATA);
            if (out) *out = (uint8_t)(raw & 0xffu);
            return 0;
        }
        delay_us(20u);
    }
    return -1;
}

static void swr_rmw(uintptr_t swr2, uint32_t dev, uint16_t reg, uint8_t mask, uint8_t val,
                    void (*delay_us)(uint32_t))
{
    uint8_t cur = 0;
    if (swr_rd(swr2, dev, reg, &cur, delay_us) == 0) {
        (void)swr_wr(swr2, dev, reg, (uint8_t)((cur & ~mask) | (val & mask)), delay_us, 0u);
    }
}

int tb710fu_mic_hw_init(uintptr_t tlmm_va, uintptr_t lpass_tlmm_va, uintptr_t vamacro_va,
                         uintptr_t txmacro_va, uintptr_t swr2_va,
                         void (*delay_us)(uint32_t), Tb710fuMicHwStatus *out)
{
    Tb710fuMicHwStatus st = {0};
    if (!tlmm_va || !txmacro_va || !swr2_va || !delay_us) return -1;

    /* 1. Pulse WCD9395 active-low reset on TLMM GPIO 107 (low 2ms -> high 20ms). */
    const uint32_t pin_off = TB710FU_WCD_RESET_GPIO * 0x1000u;
    mmio_wr(tlmm_va, pin_off + 0x4u, 0x0u);          /* GPIO_OUT = 0 (assert reset) */
    mmio_wr(tlmm_va, pin_off + 0x0u, (1u << 9));     /* OE = 1, func = 0, pull = 0 */
    delay_us(2000u);
    mmio_wr(tlmm_va, pin_off + 0x4u, 0x2u);          /* GPIO_OUT = 1 (deassert reset) */
    delay_us(20000u);

    /* 1b. Mux LPASS LPI TLMM tx_swr_active pins: gpio0=swr_tx_clk, gpio1/2=swr_tx_data. */
    if (lpass_tlmm_va) {
        mmio_wr(lpass_tlmm_va, 0u * 0x1000u, (1u << 2) | 0u); /* gpio0: func=1 swr_tx_clk, 2mA, no pull */
        mmio_wr(lpass_tlmm_va, 1u * 0x1000u, (1u << 2) | 2u); /* gpio1: func=1 swr_tx_data, 2mA, bus-hold */
        mmio_wr(lpass_tlmm_va, 2u * 0x1000u, (1u << 2) | 2u); /* gpio2: func=1 swr_tx_data, 2mA, bus-hold */
        mmio_rmw(lpass_tlmm_va, 0xA000u, 0x3Fu, 0x15u);       /* slew-rate=1 for gpio0,1,2 */
    }
    st.stage = 1u;

    /* 2. Enable VA macro fsgen + TX macro MCLK/FS_CNT/SWR clocks (matching Linux lpass-tx-macro.c). */
    if (vamacro_va) {
        mmio_rmw(vamacro_va, 0x0000u, 1u, 1u);
        mmio_rmw(vamacro_va, 0x0004u, 1u, 1u);
        st.va_clk = mmio_rd(vamacro_va, 0x0000u);
    }
    mmio_rmw(txmacro_va, 0x0000u, 3u, 3u);           /* MCLK_EN | MCLK_2X_EN */
    mmio_rmw(txmacro_va, 0x0004u, 1u, 1u);           /* FS_CNT_CONTROL enable */
    mmio_rmw(txmacro_va, 0x0008u, 3u, 2u);           /* SWR_RESET = 1 */
    delay_us(100u);
    mmio_rmw(txmacro_va, 0x0008u, 3u, 1u);           /* SWR_RESET = 0, SWR_CLK_EN = 1 */
    delay_us(2000u);
    st.tx_mclk = mmio_rd(txmacro_va, 0x0000u);
    st.tx_swr  = mmio_rd(txmacro_va, 0x0008u);
    st.tx_freq = mmio_rd(txmacro_va, 0x0090u);
    st.stage = 2u;

    /* 3. Initialize SoundWire master swr2 (v2.0.0) matching Linux qcom_swrm_init() exact order. */
    st.swr_version = mmio_rd(swr2_va, SWRM_COMP_HW_VERSION);
    if (st.swr_version == 0u || st.swr_version == 0xffffffffu) {
        if (out) *out = st;
        return -1;
    }
    mmio_wr(swr2_va, SWRM_COMP_SW_RESET, 1u);
    delay_us(200u);
    mmio_wr(swr2_va, SWRM_MCP_FRAME_CTRL_BANK(0u), 0x0Fu); /* rows=50 (1), cols=16 (7) */
    mmio_wr(swr2_va, SWRM_ENUMERATOR_CFG_ADDR, 1u);
    mmio_rmw(swr2_va, SWRM_MCP_CFG_ADDR, 0x1Fu << 17, 0x1Fu << 17);
    mmio_wr(swr2_va, SWRM_LINK_MANAGER_EE, 1u);
    mmio_wr(swr2_va, SWRM_V2_0_CLK_CTRL, 1u);        /* CLK_START BEFORE COMP_CFG_ADDR */
    mmio_wr(swr2_va, SWRM_CMD_FIFO_CFG_ADDR, 0x80000007u);
    mmio_wr(swr2_va, SWRM_COMP_CFG_ADDR, 1u);        /* COMP ENABLE */
    mmio_wr(swr2_va, SWRM_COMP_CFG_ADDR, 2u);        /* IRQ PULSE */
    mmio_wr(swr2_va, SWRM_V2_0_INT_CLEAR, 0xffffffffu);
    mmio_wr(swr2_va, SWRM_V2_0_INT_CPU_EN, 0x1ffffu);
    mmio_wr(swr2_va, SWRM_COMP_CFG_ADDR, 3u);        /* ENABLE | IRQ PULSE */

    for (uint32_t i = 0; i < 200u; ++i) {
        st.swr_status = mmio_rd(swr2_va, SWRM_COMP_STATUS);
        st.link_status = mmio_rd(swr2_va, SWRM_V2_0_LINK_STATUS);
        if (st.link_status & 1u) break;
        delay_us(500u);
    }
    st.mcp_status = mmio_rd(swr2_va, SWRM_MCP_STATUS);
    st.stage = 3u;

    /* Poll for auto-enumerated WCD9395 TX slave (dev 1..11). */
    for (uint32_t wait = 0; wait < 100u && !st.slave_dev; ++wait) {
        st.slave_status = mmio_rd(swr2_va, SWRM_MCP_SLV_STATUS);
        for (uint32_t d = 1u; d <= 11u; ++d) {
            if (((st.slave_status >> (d * 2u)) & 3u) != 0u) {
                st.slave_dev = d;
                break;
            }
        }
        if (!st.slave_dev) delay_us(1000u);
    }
    if (!st.slave_dev) {
        if (out) *out = st;
        return -1;
    }
    st.stage = 4u;

    /* 4. Configure WCD9395 TX codec over swr2: bias, MICBIAS1/2/3 (1.8V), AMIC1->ADC1, AMIC3->ADC2. */
    const uint32_t dev = st.slave_dev;
    uint8_t id2 = 0, id3 = 0;
    (void)swr_rd(swr2_va, dev, 0x3403u, &id2, delay_us);
    (void)swr_rd(swr2_va, dev, 0x3404u, &id3, delay_us);
    st.chip_id = ((uint32_t)id2 << 8) | id3;

    /* wcd939x_io_init: analog bias + 10ms precharge */
    (void)swr_wr(swr2_va, dev, 0x3001u, 0xC0u, delay_us, 0u);
    delay_us(10000u);
    (void)swr_wr(swr2_va, dev, 0x3001u, 0x80u, delay_us, 0u);

    /* MICB1..4 noise filter + LDO driver bias */
    swr_rmw(swr2_va, dev, 0x306Bu, 0xE0u, 0xE0u, delay_us);
    swr_rmw(swr2_va, dev, 0x306Eu, 0xE0u, 0xE0u, delay_us);
    swr_rmw(swr2_va, dev, 0x3071u, 0xE0u, 0xE0u, delay_us);
    swr_rmw(swr2_va, dev, 0x3074u, 0xE0u, 0xE0u, delay_us);
    swr_rmw(swr2_va, dev, 0x306Cu, 0x07u, 0x01u, delay_us);
    swr_rmw(swr2_va, dev, 0x306Fu, 0x07u, 0x01u, delay_us);
    swr_rmw(swr2_va, dev, 0x3072u, 0x07u, 0x01u, delay_us);
    swr_rmw(swr2_va, dev, 0x3075u, 0x07u, 0x01u, delay_us);

    /* TX digital & analog clocks */
    swr_rmw(swr2_va, dev, 0x3409u, 0xF0u, 0xF0u, delay_us); /* TXD0..3_CLK_EN */
    swr_rmw(swr2_va, dev, 0x3408u, 0x18u, 0x18u, delay_us); /* ANA_TX_CLK_EN | DIV2 */
    swr_rmw(swr2_va, dev, 0x3417u, 0x07u, 0x07u, delay_us); /* TXSCBIAS | TX0_ADC | TX1_ADC */

    /* Enable MICBIAS1/2/3 at 1.8V (ENABLE=0x40 | VOUT=0x10 => 0x50) */
    (void)swr_wr(swr2_va, dev, 0x3022u, 0x50u, delay_us, 0u);
    (void)swr_wr(swr2_va, dev, 0x3023u, 0x50u, delay_us, 0u);
    (void)swr_wr(swr2_va, dev, 0x3025u, 0x50u, delay_us, 0u);
    delay_us(2000u);

    /* Route AMIC1->ADC1 and AMIC3->ADC2, analog mode, 12 dB analog gain */
    (void)swr_wr(swr2_va, dev, 0x345Au, 0x03u, delay_us, 0u); /* AMIC1 & AMIC3 analog */
    (void)swr_wr(swr2_va, dev, 0x3127u, (3u << 3) | 1u, delay_us, 0u); /* CH1=AMIC1, CH2=AMIC3 */
    (void)swr_wr(swr2_va, dev, 0x3457u, 0x02u, delay_us, 0u); /* REQ_CTL: FS_RATE_4P8 */
    (void)swr_wr(swr2_va, dev, 0x300Eu, 0x8Cu, delay_us, 0u); /* TX_CH1 enable + 12 dB */
    (void)swr_wr(swr2_va, dev, 0x300Fu, 0xECu, delay_us, 0u); /* TX_CH2 enable + HPF1/2 init + 12 dB */
    (void)swr_wr(swr2_va, dev, 0x3410u, 0x22u, delay_us, 0u); /* TXD0/TXD1 normal mode */
    (void)swr_wr(swr2_va, dev, 0x3405u, 0x00u, delay_us, 0u); /* SWR TX clk 9.6 MHz */
    (void)swr_wr(swr2_va, dev, 0x300Fu, 0x8Cu, delay_us, 0u); /* clear HPF1/2 init */
    st.stage = 5u;

    /* 5. Configure SoundWire Master Port 2 <-> WCD9395 Slave DP1 (ch0+ch1) and bank-switch. */
    const uint32_t cur_bank = mmio_rd(swr2_va, SWRM_MCP_STATUS) & 1u;
    const uint32_t nxt_bank = cur_bank ^ 1u;
    const uint16_t dp1_bank = nxt_bank ? 0x0130u : 0x0120u;

    mmio_wr(swr2_va, SWRM_MCP_FRAME_CTRL_BANK(nxt_bank), 0x0Fu);
    mmio_wr(swr2_va, SWRM_DP_PORT_CTRL_BANK(2u, nxt_bank), (0x03u << 24) | 0x01u);
    mmio_wr(swr2_va, SWRM_DP_PORT_CTRL2_BANK(2u, nxt_bank), 0x02u);
    mmio_wr(swr2_va, SWRM_DP_PORT_HCTRL_BANK(2u, nxt_bank), 0xF0u);

    (void)swr_wr(swr2_va, dev, (uint16_t)(dp1_bank + 0x0u), 0x03u, delay_us, 0u); /* ChannelEnable */
    (void)swr_wr(swr2_va, dev, (uint16_t)(dp1_bank + 0x2u), 0x01u, delay_us, 0u); /* SampleCtrl1 */
    (void)swr_wr(swr2_va, dev, (uint16_t)(dp1_bank + 0x3u), 0x00u, delay_us, 0u); /* SampleCtrl2 */
    (void)swr_wr(swr2_va, dev, (uint16_t)(dp1_bank + 0x4u), 0x00u, delay_us, 0u); /* OffsetCtrl1 */
    (void)swr_wr(swr2_va, dev, (uint16_t)(dp1_bank + 0x5u), 0x00u, delay_us, 0u); /* OffsetCtrl2 */
    (void)swr_wr(swr2_va, dev, (uint16_t)(dp1_bank + 0x6u), 0xF0u, delay_us, 0u); /* Hctrl */
    (void)swr_wr(swr2_va, dev, (uint16_t)(dp1_bank + 0x8u), 0x02u, delay_us, 0u); /* LaneCtrl */

    /* Broadcast SCP_CTRL bank switch (dev=0xF, cmd_id=0xF, reg=0x0040) */
    (void)swr_wr(swr2_va, 0x0Fu, 0x0040u, (uint8_t)(0x01u | (nxt_bank << 4)), delay_us, 0x0Fu);
    delay_us(5000u);
    st.stage = 6u;

    /* 6. Configure LPASS TX macro DEC0 (SWR_MIC0) and DEC1 (SWR_MIC1) at 48 kHz. */
    mmio_wr(txmacro_va, 0x0104u, 0x01u); /* ADC_MUX0_CFG1 = SWR_MIC */
    mmio_wr(txmacro_va, 0x0100u, 0x01u); /* ADC_MUX0_CFG0 = SWR_MIC0 (ADC1) */
    mmio_wr(txmacro_va, 0x010Cu, 0x01u); /* ADC_MUX1_CFG1 = SWR_MIC */
    mmio_wr(txmacro_va, 0x0108u, 0x02u); /* ADC_MUX1_CFG0 = SWR_MIC1 (ADC2) */
    mmio_wr(txmacro_va, 0x0404u, 0x40u); /* TX0_PATH_CFG0: ADC, HPF 150Hz */
    mmio_wr(txmacro_va, 0x0484u, 0x40u); /* TX1_PATH_CFG0: ADC, HPF 150Hz */
    mmio_wr(txmacro_va, 0x0400u, 0x24u); /* TX0_PATH_CTL: 48kHz, unmuted, clk_en */
    mmio_wr(txmacro_va, 0x0480u, 0x24u); /* TX1_PATH_CTL: 48kHz, unmuted, clk_en */
    mmio_wr(txmacro_va, 0x040Cu, 0x00u); /* TX0_VOL_CTL: 0 dB */
    mmio_wr(txmacro_va, 0x048Cu, 0x00u); /* TX1_VOL_CTL: 0 dB */
    st.stage = 7u;

    if (out) *out = st;
    return 0;
}
