/*
 * SPDX-License-Identifier: MIT
 *
 * cs35l41.c: Dual symmetric Cirrus Logic CS35L41 (REVID 0xB2) stereo amplifier
 * driver for Xiaomi Mi 10 Pro (cmi / SM8250) dual 1217 speakers.
 *
 * Hardware (verified from cmi_miui.dts & cs35l41_probe):
 *   TLMM NORTH (0x0F900000): GPIO 114 (shared RESET), GPIO 119 (SDA), GPIO 120 (SCL)
 *   0x40 = Right / Bottom 1217 speaker (cirrus,right-channel-amp, I2S Slot 1)
 *   0x42 = Left  / Top-RCV 1217 speaker (I2S Slot 0)
 *   Digital audio: Secondary MI2S (MI2S1), Standard I2S Slave, 48 kHz 16-bit stereo
 *                  BCLK = 1.536 MHz (PLL_REFCLK_FREQ = 0x1B, PLL_REFCLK_SEL = SCLK)
 *   Boost: 1000 nH inductor (idx 0), 15 uF cap (idx 0), 4000 mA peak (IPK = 0x40)
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#include "adspd.h"

#define TLMM_NORTH_PA       0x0F900000ULL
#define N_GPIO_CFG(n)       (TLMM_NORTH_PA + ((uint64_t)(n) * 0x1000ULL))
#define N_GPIO_IO(n)        (N_GPIO_CFG(n) + 4ULL)
#define CS_GPIO_RST         114u
#define CS_GPIO_SDA         119u
#define CS_GPIO_SCL         120u
#define CS_CFG_MASK         0x3ffu
#define CS_INPUT_PULL_UP    (3u | (2u << 6))
#define CS_OUTPUT_GPIO      ((2u << 6) | 0x200u)

#define CS35L41_ADDR_RIGHT  0x40u
#define CS35L41_ADDR_LEFT   0x42u

/* CS35L41 register map (32-bit BE addr, 32-bit BE data) */
#define CS35L41_DEVID               0x00000000u
#define CS35L41_REVID               0x00000004u
#define CS35L41_SFT_RESET           0x00000020u
#define CS35L41_TEST_KEY_CTRL       0x00000040u
#define CS35L41_PWR_CTRL1           0x00002014u
#define CS35L41_PWR_CTRL2           0x00002018u
#define CS35L41_PWR_CTRL3           0x0000201Cu
#define CS35L41_PLL_CLK_CTRL        0x00002C04u
#define CS35L41_GLOBAL_CLK_CTRL     0x00002C0Cu
#define CS35L41_BSTCVRT_VCTRL1      0x00003800u
#define CS35L41_BSTCVRT_VCTRL2      0x00003804u
#define CS35L41_BSTCVRT_PEAK_CUR    0x00003808u
#define CS35L41_BSTCVRT_SLOPE_LBST  0x0000380Cu
#define CS35L41_BSTCVRT_COEFF       0x00003810u
#define CS35L41_SP_ENABLES          0x00004800u
#define CS35L41_SP_RATE_CTRL        0x00004804u
#define CS35L41_SP_FORMAT           0x00004808u
#define CS35L41_SP_HIZ_CTRL         0x0000480Cu
#define CS35L41_SP_FRAME_RX_SLOT    0x00004820u
#define CS35L41_SP_RX_WL            0x00004830u
#define CS35L41_DAC_PCM1_SRC        0x00004C00u
#define CS35L41_AMP_DIG_VOL_CTRL    0x00006000u
#define CS35L41_AMP_GAIN_CTRL       0x00006C04u

static bool cs_inited = false;
static bool cs_enabled = false;

static void cs_gpio_out(unsigned pin, bool high)
{
    uint32_t io = rd32(N_GPIO_IO(pin));
    if (high) io |= 2u; else io &= ~2u;
    wr32(N_GPIO_IO(pin), io);
    uint32_t cfg = rd32(N_GPIO_CFG(pin));
    wr32(N_GPIO_CFG(pin), (cfg & ~CS_CFG_MASK) | CS_OUTPUT_GPIO);
}

static void cs_i2c_line(unsigned pin, bool release)
{
    uint32_t old = rd32(N_GPIO_CFG(pin));
    if (!release) {
        wr32(N_GPIO_IO(pin), rd32(N_GPIO_IO(pin)) & ~2u);
    }
    wr32(N_GPIO_CFG(pin), (old & ~CS_CFG_MASK) | (release ? CS_INPUT_PULL_UP : CS_OUTPUT_GPIO));
}

static bool cs_i2c_high(unsigned pin)
{
    return (rd32(N_GPIO_IO(pin)) & 1u) != 0u;
}

static bool cs_i2c_clk_hi(void)
{
    cs_i2c_line(CS_GPIO_SCL, true);
    for (int i = 0; i < 80; ++i) {
        if (cs_i2c_high(CS_GPIO_SCL)) {
            usleep(3);
            return true;
        }
        usleep(3);
    }
    return false;
}

static bool cs_i2c_bus_idle(void)
{
    cs_i2c_line(CS_GPIO_SDA, true);
    cs_i2c_line(CS_GPIO_SCL, true);
    usleep(5);
    for (int i = 0; i < 9; ++i) {
        if (cs_i2c_high(CS_GPIO_SDA) && cs_i2c_high(CS_GPIO_SCL)) return true;
        cs_i2c_line(CS_GPIO_SCL, false);
        usleep(5);
        cs_i2c_line(CS_GPIO_SCL, true);
        usleep(5);
    }
    return cs_i2c_high(CS_GPIO_SDA) && cs_i2c_high(CS_GPIO_SCL);
}

static void cs_i2c_stop(void)
{
    cs_i2c_line(CS_GPIO_SDA, false);
    usleep(3);
    (void)cs_i2c_clk_hi();
    cs_i2c_line(CS_GPIO_SDA, true);
    usleep(5);
}

static bool cs_i2c_start(void)
{
    cs_i2c_line(CS_GPIO_SDA, true);
    usleep(3);
    if (!cs_i2c_clk_hi()) return false;
    if (!cs_i2c_high(CS_GPIO_SDA)) return false;
    cs_i2c_line(CS_GPIO_SDA, false);
    usleep(3);
    cs_i2c_line(CS_GPIO_SCL, false);
    usleep(3);
    return true;
}

static bool cs_i2c_wr_byte(uint8_t b)
{
    for (int bit = 7; bit >= 0; --bit) {
        cs_i2c_line(CS_GPIO_SDA, ((b >> bit) & 1u) != 0u);
        usleep(3);
        if (!cs_i2c_clk_hi()) return false;
        cs_i2c_line(CS_GPIO_SCL, false);
        usleep(3);
    }
    cs_i2c_line(CS_GPIO_SDA, true);
    usleep(3);
    if (!cs_i2c_clk_hi()) return false;
    bool ack = !cs_i2c_high(CS_GPIO_SDA);
    cs_i2c_line(CS_GPIO_SCL, false);
    usleep(3);
    return ack;
}

static bool cs_i2c_rd_byte(uint8_t *out, bool ack)
{
    uint8_t v = 0;
    cs_i2c_line(CS_GPIO_SDA, true);
    for (int bit = 7; bit >= 0; --bit) {
        usleep(3);
        if (!cs_i2c_clk_hi()) return false;
        if (cs_i2c_high(CS_GPIO_SDA)) v |= (uint8_t)(1u << bit);
        cs_i2c_line(CS_GPIO_SCL, false);
        usleep(3);
    }
    cs_i2c_line(CS_GPIO_SDA, !ack);
    usleep(3);
    if (!cs_i2c_clk_hi()) return false;
    cs_i2c_line(CS_GPIO_SCL, false);
    usleep(3);
    cs_i2c_line(CS_GPIO_SDA, true);
    *out = v;
    return true;
}

static bool cs_rd32(uint8_t addr7, uint32_t reg, uint32_t *val)
{
    for (int retry = 0; retry < 3; ++retry) {
        if (!cs_i2c_bus_idle()) continue;
        if (!cs_i2c_start()) { cs_i2c_stop(); continue; }
        if (!cs_i2c_wr_byte((uint8_t)(addr7 << 1))) { cs_i2c_stop(); continue; }
        bool ok = true;
        for (int s = 24; s >= 0 && ok; s -= 8)
            ok = cs_i2c_wr_byte((uint8_t)((reg >> s) & 0xffu));
        if (!ok || !cs_i2c_start() || !cs_i2c_wr_byte((uint8_t)((addr7 << 1) | 1u))) {
            cs_i2c_stop();
            continue;
        }
        uint8_t b[4] = {0};
        for (int i = 0; i < 4 && ok; ++i)
            ok = cs_i2c_rd_byte(&b[i], i < 3);
        cs_i2c_stop();
        if (ok) {
            *val = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
            return true;
        }
    }
    return false;
}

static bool cs_wr32(uint8_t addr7, uint32_t reg, uint32_t val)
{
    for (int retry = 0; retry < 3; ++retry) {
        if (!cs_i2c_bus_idle()) continue;
        if (!cs_i2c_start()) { cs_i2c_stop(); continue; }
        bool ok = cs_i2c_wr_byte((uint8_t)(addr7 << 1));
        for (int s = 24; s >= 0 && ok; s -= 8)
            ok = cs_i2c_wr_byte((uint8_t)((reg >> s) & 0xffu));
        for (int s = 24; s >= 0 && ok; s -= 8)
            ok = cs_i2c_wr_byte((uint8_t)((val >> s) & 0xffu));
        cs_i2c_stop();
        if (ok) return true;
    }
    return false;
}

static bool cs_upd32(uint8_t addr7, uint32_t reg, uint32_t mask, uint32_t val)
{
    uint32_t cur = 0;
    if (!cs_rd32(addr7, reg, &cur)) return false;
    uint32_t next = (cur & ~mask) | (val & mask);
    if (next == cur) return true;
    return cs_wr32(addr7, reg, next);
}

static int cs35l41_init_one(uint8_t addr7, bool is_right)
{
    uint32_t devid = 0, revid = 0;
    if (!cs_rd32(addr7, CS35L41_DEVID, &devid) || !cs_rd32(addr7, CS35L41_REVID, &revid)) {
        adsp_log("cs35l41(0x%02x): I2C read DEVID failed", addr7);
        return -1;
    }
    if ((devid & 0xffffffu) != 0x035a40u) {
        adsp_log("cs35l41(0x%02x): unexpected DEVID=0x%08x REVID=0x%08x", addr7, devid, revid);
        return -1;
    }

    /* 1) Boost converter config from cmi_miui.dts: ind=1000nH(0), cap=15uF(0), ipk=4000mA(0x40) */
    cs_upd32(addr7, CS35L41_BSTCVRT_COEFF, 0x0000ffffu, (0x24u << 8) | 0x24u);
    cs_upd32(addr7, CS35L41_BSTCVRT_SLOPE_LBST, 0x000000ffu, 0x75u); /* slope=0x75, lbst=0 */
    cs_upd32(addr7, CS35L41_BSTCVRT_PEAK_CUR, 0x0000007fu, 0x40u);   /* 4000 mA */
    /* Class-H boost headroom: VBST_CTL = 0x20 (~6.0V safe loud stereo), adaptive */
    cs_upd32(addr7, CS35L41_BSTCVRT_VCTRL1, 0x000000ffu, 0x40u);
    cs_upd32(addr7, CS35L41_BSTCVRT_VCTRL2, 0x0000000fu, 0x01u);

    /* 2) Clocking: 48 kHz global FS (0x03), PLL ref = SCLK 1.536 MHz (0x1B << 5) | PLL_CLK_EN(0x10) */
    cs_upd32(addr7, CS35L41_GLOBAL_CLK_CTRL, 0x1fu, 0x03u);
    cs_wr32(addr7, CS35L41_PLL_CLK_CTRL, (0x1bu << 5) | 0x10u);

    /* 3) ASP I2S Slave, 16-bit slot width, 16-bit word length, 48 kHz */
    cs_upd32(addr7, CS35L41_SP_RATE_CTRL, 0x3fu, 0x03u);
    /* SP_FORMAT: ASP_FMT=2 (I2S, bits[10:8]), RX_WIDTH=16 (bits[23:16]), TX_WIDTH=16 (bits[31:24]) */
    cs_wr32(addr7, CS35L41_SP_FORMAT, (16u << 24) | (16u << 16) | (2u << 8));
    cs_upd32(addr7, CS35L41_SP_RX_WL, 0x3fu, 16u);
    cs_upd32(addr7, CS35L41_SP_HIZ_CTRL, 0x03u, 0x01u); /* cirrus,asp-sdout-hiz = 1 */

    /* 4) Symmetric stereo slot mapping: Left (0x42) -> Slot 0, Right (0x40) -> Slot 1 */
    uint32_t rx_slot = is_right ? ((0u << 8) | 1u) : ((1u << 8) | 0u);
    cs_wr32(addr7, CS35L41_SP_FRAME_RX_SLOT, rx_slot);
    cs_wr32(addr7, CS35L41_SP_ENABLES, (1u << 16) | (1u << 17)); /* ASPRX1 | ASPRX2 */

    /* 5) Direct ASP -> DAC routing (0x08 = ASPRX1, bypass DSP1) */
    cs_upd32(addr7, CS35L41_DAC_PCM1_SRC, 0x7fu, 0x08u);

    /* 6) Safe balanced gain: analog gain +14.5 dB (0x0D << 5), digital volume 0 dB (0x000 << 3) */
    cs_upd32(addr7, CS35L41_AMP_GAIN_CTRL, 0x03e0u, (0x0du << 5));
    cs_upd32(addr7, CS35L41_AMP_DIG_VOL_CTRL, 0x3ff8u, 0x0000u);

    /* 7) Power control: AMP_EN=1, BST_EN=2 (active), keep GLOBAL_EN=0 until enable */
    cs_upd32(addr7, CS35L41_PWR_CTRL2, 0x0031u, (2u << 4) | 1u);
    cs_upd32(addr7, CS35L41_PWR_CTRL1, 0x0001u, 0x0000u);

    adsp_log("cs35l41(0x%02x %s): init ok DEVID=0x%08x REVID=0x%02x slot=%u",
        addr7, is_right ? "RIGHT" : "LEFT", devid, revid & 0xffu, is_right ? 1u : 0u);
    return 0;
}

static void cs35l41_power_one(uint8_t addr7, bool enable)
{
    if (enable) {
        /* Mute digital volume before enabling amp power stage to prevent wakeup pop */
        cs_upd32(addr7, CS35L41_AMP_DIG_VOL_CTRL, 0x3ff8u, (0x400u << 3));
        /* B2 power-up errata patch */
        cs_wr32(addr7, CS35L41_TEST_KEY_CTRL, 0x55u);
        cs_wr32(addr7, CS35L41_TEST_KEY_CTRL, 0xAAu);
        cs_wr32(addr7, 0x00002084u, 0x002F1AA0u);
        cs_wr32(addr7, CS35L41_TEST_KEY_CTRL, 0xCCu);
        cs_wr32(addr7, CS35L41_TEST_KEY_CTRL, 0x33u);
        /* Force PLL enable + GLOBAL_EN = 1 */
        cs_upd32(addr7, CS35L41_PLL_CLK_CTRL, (1u << 16), (1u << 16));
        cs_upd32(addr7, CS35L41_PWR_CTRL1, 0x0001u, 0x0001u);
        usleep(6000);
        cs_upd32(addr7, CS35L41_AMP_DIG_VOL_CTRL, 0x3ff8u, 0x0000u);
        uint32_t st1 = 0, st2 = 0, pwr1 = 0, pwr2 = 0;
        cs_rd32(addr7, 0x00013004u, &st1);
        cs_rd32(addr7, 0x00013008u, &st2);
        cs_rd32(addr7, CS35L41_PWR_CTRL1, &pwr1);
        cs_rd32(addr7, CS35L41_PWR_CTRL2, &pwr2);
        adsp_log("cs35l41(0x%02x): enabled PWR1=0x%x PWR2=0x%x IRQ1_ST1=0x%08x ST2=0x%08x", addr7, pwr1, pwr2, st1, st2);
    } else {
        cs_upd32(addr7, CS35L41_AMP_DIG_VOL_CTRL, 0x3ff8u, (0x400u << 3));
        usleep(3000);
        cs_upd32(addr7, CS35L41_PLL_CLK_CTRL, (1u << 16), 0u);
        cs_upd32(addr7, CS35L41_PWR_CTRL1, 0x0001u, 0x0000u);
        usleep(2000);
        /* B2 power-down errata patch */
        cs_wr32(addr7, CS35L41_TEST_KEY_CTRL, 0x55u);
        cs_wr32(addr7, CS35L41_TEST_KEY_CTRL, 0xAAu);
        cs_wr32(addr7, 0x00002084u, 0x002F1AA3u);
        cs_wr32(addr7, CS35L41_TEST_KEY_CTRL, 0xCCu);
        cs_wr32(addr7, CS35L41_TEST_KEY_CTRL, 0x33u);
    }
}

/* Drop-in interface matching polaris-adspd */
int max98927_init_stereo(void)
{
    if (!cs_inited) {
        /* Shared hardware reset pulse on TLMM NORTH GPIO 114 */
        cs_gpio_out(CS_GPIO_RST, false);
        usleep(5000);
        cs_gpio_out(CS_GPIO_RST, true);
        usleep(10000);
    }
    int r0 = cs35l41_init_one(CS35L41_ADDR_RIGHT, true);
    int r1 = cs35l41_init_one(CS35L41_ADDR_LEFT, false);
    if (r0 == 0 && r1 == 0) {
        cs_inited = true;
        return 0;
    }
    return -1;
}

int max98927_set_enable(bool enable)
{
    if (!cs_inited && enable) {
        if (max98927_init_stereo() != 0) return -1;
    }
    if (enable == cs_enabled) return 0;
    cs35l41_power_one(CS35L41_ADDR_RIGHT, enable);
    cs35l41_power_one(CS35L41_ADDR_LEFT, enable);
    cs_enabled = enable;
    adsp_log("cs35l41: stereo amps %s (0x40=R, 0x42=L)", enable ? "ENABLED" : "MUTED");
    return 0;
}

int max98927_set_voice_mode(bool voice_call, bool speakerphone)
{
    (void)voice_call;
    (void)speakerphone;
    return max98927_set_enable(true);
}
