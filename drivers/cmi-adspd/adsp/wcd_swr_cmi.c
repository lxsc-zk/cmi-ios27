/*
 * wcd_swr_cmi.c: Xiaomi Mi 10 Pro (cmi, SM8250) Bolero TX_MACRO (0x03220000) +
 *                SoundWire TX Master v1.5.1 (0x03230000) + WCD9380 AMIC1/AMIC5(INP5)
 *                -> Bolero DEC0(ADC3=WCD ADC4) & DEC1(ADC0=WCD ADC1)
 *                -> Q6AFE TX_CODEC_DMA_TX_3 (0xB037).
 */
#include "adspd.h"

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>

/* SM8250 LPASS Bolero & SoundWire TX Master physical addresses */
#define LPASS_TX_MACRO_PA           0x03220000ULL
#define LPASS_TX_SWRM_PA            0x03230000ULL
#define LPASS_LPI_TLMM_PA           0x033C0000ULL
#define LPASS_LPI_SLEW_PA           0x0355A000ULL

/* WCD9380 hardware reset: SM8250 TLMM SOUTH GPIO 32 */
#define WCD938X_RST_GPIO            32u

/* Bolero TX_MACRO registers */
#define CDC_TX_CLK_RST_MCLK_CTL     0x0000u
#define CDC_TX_CLK_RST_FS_CNT_CTL   0x0004u
#define CDC_TX_CLK_RST_SWR_CTL      0x0008u
#define CDC_TX_TOP_CSR_TOP_CFG0     0x0080u
#define CDC_TX_TOP_CSR_SWR_CTRL     0x0088u
#define CDC_TX_TOP_CSR_FREQ_MCLK    0x0090u
#define CDC_TX_INP_MUX_ADC0_CFG0    0x0100u
#define CDC_TX_INP_MUX_ADC0_CFG1    0x0104u
#define CDC_TX_INP_MUX_ADC1_CFG0    0x0108u
#define CDC_TX_INP_MUX_ADC1_CFG1    0x010Cu
#define CDC_TXn_TX_PATH_CTL(n)      (0x0400u + 0x80u * (n))
#define CDC_TXn_TX_PATH_CFG0(n)     (0x0404u + 0x80u * (n))
#define CDC_TXn_TX_PATH_CFG1(n)     (0x0408u + 0x80u * (n))
#define CDC_TXn_TX_VOL_CTL(n)       (0x040Cu + 0x80u * (n))
#define CDC_TXn_TX_PATH_SEC2(n)     (0x0418u + 0x80u * (n))

/* SoundWire Master v1.5.1 registers */
#define SWRM_COMP_HW_VERSION        0x0000u
#define SWRM_COMP_CFG_ADDR          0x0004u
#define SWRM_COMP_SW_RESET          0x0008u
#define SWRM_COMP_STATUS            0x0014u
#define SWRM_COMP_PARAMS            0x0100u
#define SWRM_INT_STATUS             0x0200u
#define SWRM_INT_MASK               0x0204u
#define SWRM_INT_CLEAR              0x0208u
#define SWRM_CMD_FIFO_WR_CMD        0x0300u
#define SWRM_CMD_FIFO_RD_CMD        0x0304u
#define SWRM_CMD_FIFO_CMD           0x0308u
#define SWRM_CMD_FIFO_STATUS        0x030Cu
#define SWRM_CMD_FIFO_CFG_ADDR      0x0314u
#define SWRM_CMD_FIFO_RD_FIFO       0x0318u
#define SWRM_ENUMERATOR_CFG_ADDR    0x0500u
#define SWRM_ENUM_SLAVE_DEV_ID_1(m) (0x0530u + 0x8u * (m))
#define SWRM_ENUM_SLAVE_DEV_ID_2(m) (0x0534u + 0x8u * (m))
#define SWRM_MCP_FRAME_CTRL_BANK(m) (0x101Cu + 0x40u * (m))
#define SWRM_MCP_BUS_CTRL           0x1044u
#define SWRM_MCP_CFG_ADDR           0x1048u

#define SWRM_DPn_PORT_CTRL_BANK(n, m)    (0x1124u + 0x100u * ((n) - 1u) + 0x40u * (m))
#define SWRM_DPn_PORT_CTRL_2_BANK(n, m)  (0x1128u + 0x100u * ((n) - 1u) + 0x40u * (m))
#define SWRM_DPn_BLOCK_CTRL_1(n)         (0x112Cu + 0x100u * ((n) - 1u))
#define SWRM_DPn_PORT_HCTRL_BANK(n, m)   (0x1134u + 0x100u * ((n) - 1u) + 0x40u * (m))

#define SWRM_REG_VAL_PACK(data, dev, id, reg) \
	(((uint32_t)(reg) & 0xFFFFu) | (((uint32_t)(id) & 0xFu) << 16) | \
	 (((uint32_t)(dev) & 0xFu) << 20) | (((uint32_t)(data) & 0xFFu) << 24))

/* MIPI SoundWire Standard Slave Registers */
#define SDW_SCP_CTRL                0x0044u
#define SWRM_MCP_STATUS             0x104Cu
#define SDW_SCP_FRAMECTRL_B0        0x0060u
#define SDW_SCP_FRAMECTRL_B1        0x0070u
#define SDW_DPn_BLOCKCTRL1(n)       (0x0003u + 0x100u * (n))
#define SDW_DPn_CHANNELEN_B(n, b)   (0x0120u + 0x100u * ((n) - 1u) + 0x10u * (b))
#define SDW_DPn_PORTCTRL(n)         (0x0002u + 0x100u * (n))
#define SDW_DPn_SAMPLECTRL1_B(n, b) (0x0122u + 0x100u * ((n) - 1u) + 0x10u * (b))
#define SDW_DPn_SAMPLECTRL2_B(n, b) (0x0123u + 0x100u * ((n) - 1u) + 0x10u * (b))
#define SDW_DPn_OFFSETCTRL1_B(n, b) (0x0124u + 0x100u * ((n) - 1u) + 0x10u * (b))
#define SDW_DPn_OFFSETCTRL2_B(n, b) (0x0125u + 0x100u * ((n) - 1u) + 0x10u * (b))
#define SDW_DPn_HCTRL_B(n, b)       (0x0126u + 0x100u * ((n) - 1u) + 0x10u * (b))
#define SDW_DPn_LANECTRL_B(n, b)    (0x0128u + 0x100u * ((n) - 1u) + 0x10u * (b))

/* WCD9380 codec registers */
#define WCD938X_ANA_BIAS                    0x3001u
#define WCD938X_ANA_TX_CH1                  0x300Eu
#define WCD938X_ANA_TX_CH2                  0x300Fu
#define WCD938X_ANA_TX_CH3                  0x3010u
#define WCD938X_ANA_TX_CH4                  0x3011u
#define WCD938X_ANA_MICB1                   0x3022u
#define WCD938X_ANA_MICB2                   0x3023u
#define WCD938X_ANA_MICB3                   0x3025u
#define WCD938X_ANA_MICB4                   0x3026u
#define WCD938X_BIAS_VBG_FINE_ADJ           0x3029u
#define WCD938X_MICB1_TEST_CTL_1            0x306Bu
#define WCD938X_MICB2_TEST_CTL_1            0x306Eu
#define WCD938X_MICB3_TEST_CTL_1            0x3071u
#define WCD938X_MICB4_TEST_CTL_1            0x3074u
#define WCD938X_TX_3_4_TEST_BLK_EN2         0x308Fu
#define WCD938X_SLEEP_CTL                   0x3103u
#define WCD938X_TX_NEW_AMIC_MUX_CFG         0x3127u
#define WCD938X_LDORXTX_CONFIG              0x312Au
#define WCD938X_TX_COM_ICTRL_STG2MAIN_ULP   0x31DFu
#define WCD938X_TX_COM_ICTRL_STG2CASC_ULP   0x31E1u
#define WCD938X_DIGITAL_CHIP_ID0            0x3401u
#define WCD938X_DIGITAL_CHIP_ID1            0x3402u
#define WCD938X_DIGITAL_CHIP_ID2            0x3403u
#define WCD938X_DIGITAL_CHIP_ID3            0x3404u
#define WCD938X_DIGITAL_SWR_TX_CLK_RATE     0x3405u
#define WCD938X_DIGITAL_CDC_ANA_CLK_CTL     0x3408u
#define WCD938X_DIGITAL_CDC_DIG_CLK_CTL     0x3409u
#define WCD938X_DIGITAL_CDC_TX_ANA_MODE_0_1 0x3410u
#define WCD938X_DIGITAL_CDC_TX_ANA_MODE_2_3 0x3411u
#define WCD938X_DIGITAL_CDC_REQ_CTL         0x3457u
#define WCD938X_DIGITAL_CDC_AMIC_CTL        0x345Au
#define WCD938X_DIGITAL_TX_REQ_FB_CTL_0     0x34D0u
#define WCD938X_DIGITAL_TX_REQ_FB_CTL_1     0x34D1u
#define WCD938X_DIGITAL_TX_REQ_FB_CTL_2     0x34D2u
#define WCD938X_DIGITAL_TX_REQ_FB_CTL_3     0x34D3u
#define WCD938X_DIGITAL_TX_REQ_FB_CTL_4     0x34D4u

static uint8_t s_wcmd_id = 0;
static uint8_t s_rcmd_id = 0;
static uint8_t s_wcd_dev = 1;

static inline uint32_t txm_rd(uint32_t off) { return rd32(LPASS_TX_MACRO_PA + off); }
static inline void txm_wr(uint32_t off, uint32_t v) { wr32(LPASS_TX_MACRO_PA + off, v); }
static inline uint32_t swr_rd(uint32_t off) { return rd32(LPASS_TX_SWRM_PA + off); }
static inline void swr_wr(uint32_t off, uint32_t v) { wr32(LPASS_TX_SWRM_PA + off, v); }

static void
swrm_wait_wr_empty(void)
{
	for (int i = 0; i < 60; i++) {
		uint32_t st = swr_rd(SWRM_CMD_FIFO_STATUS);
		if (((st >> 8) & 0x1Fu) == 0u) return;
		usleep(200);
	}
}

static int
swrm_wr_reg(uint8_t dev, uint16_t reg, uint8_t data)
{
	uint8_t id;
	if (dev == 0x0Fu) {
		id = 0x0Fu; /* broadcast */
	} else {
		s_wcmd_id = (s_wcmd_id < 14u) ? (uint8_t)(s_wcmd_id + 1u) : 1u;
		id = s_wcmd_id;
	}
	swrm_wait_wr_empty();
	swr_wr(SWRM_CMD_FIFO_WR_CMD, SWRM_REG_VAL_PACK(data, dev, id, reg));
	if (dev == 0x0Fu) {
		swrm_wait_wr_empty();
		usleep(2000);
	} else {
		usleep(120);
	}
	return 0;
}

static int
swrm_rd_reg(uint8_t dev, uint16_t reg, uint8_t *out)
{
	s_rcmd_id = (s_rcmd_id < 14u) ? (uint8_t)(s_rcmd_id + 1u) : 1u;
	uint8_t id = s_rcmd_id;

	swrm_wait_wr_empty();
	usleep(100);
	swr_wr(SWRM_CMD_FIFO_RD_CMD, SWRM_REG_VAL_PACK(1u, dev, id, reg));
	usleep(250);

	for (int i = 0; i < 40; i++) {
		uint32_t st = swr_rd(SWRM_CMD_FIFO_STATUS);
		if (((st >> 16) & 0x1Fu) > 0u) {
			uint32_t d = swr_rd(SWRM_CMD_FIFO_RD_FIFO);
			uint8_t rid = (uint8_t)((d >> 8) & 0xFu);
			if (rid == id) {
				*out = (uint8_t)(d & 0xFFu);
				return 0;
			}
		}
		usleep(250);
	}
	swr_wr(SWRM_CMD_FIFO_CMD, 1u); /* flush */
	return -1;
}

static void
wcd_upd(uint16_t reg, uint8_t mask, uint8_t val)
{
	uint8_t cur = 0;
	if (swrm_rd_reg(s_wcd_dev, reg, &cur) != 0) cur = 0;
	uint8_t nxt = (uint8_t)((cur & ~mask) | (val & mask));
	(void)swrm_wr_reg(s_wcd_dev, reg, nxt);
}

static void
configure_lpi_tx_swr_pins(void)
{
	/* LPI GPIO 0 (tx_swr_clk), 1 (tx_swr_data1), 2 (tx_swr_data2):
	 * func=1 (bits [5:2]), drv=2mA (0 << 6), pull: clk=none(0), data=bus-hold(2) */
	wr32(LPASS_LPI_TLMM_PA + 0x0000u, (1u << 2) | (0u << 6) | 0u);
	wr32(LPASS_LPI_TLMM_PA + 0x1000u, (1u << 2) | (0u << 6) | 2u);
	wr32(LPASS_LPI_TLMM_PA + 0x2000u, (1u << 2) | (0u << 6) | 2u);
	/* Slew rate = 1 for gpio 0 (bits [1:0]), gpio 1 (bits [3:2]), gpio 2 (bits [5:4]) */
	uint32_t slew = rd32(LPASS_LPI_SLEW_PA);
	slew = (slew & ~0x3Fu) | 0x15u;
	wr32(LPASS_LPI_SLEW_PA, slew);
}

int
wcd_swr_cmi_init(void)
{
	/* 1. Vote LPASS_HW_MACRO (1) and LPASS_HW_DCODEC (2) via Q6AFE */
	int v1 = q6afe_vote_lpass_hw(1u, "LPASS_HW_MACRO");
	int v2 = q6afe_vote_lpass_hw(2u, "LPASS_HW_DCODEC");
	adsp_log("wcd_swr: LPASS HW votes macro=%d dcodec=%d", v1, v2);

	/* 2. Enable TX_CORE_MCLK (0x30c) and TX_CORE_NPL_MCLK (0x30d) @ 19.2 MHz */
	int c1 = q6afe_enable_lpass_clk(0x030Cu, 19200000u);
	int c2 = q6afe_enable_lpass_clk(0x030Du, 19200000u);
	adsp_log("wcd_swr: TX_CORE clocks 0x30c=%d 0x30d=%d", c1, c2);
	usleep(2000);

	/* 3. Configure LPI TLMM GPIO 0/1/2 for TX SoundWire */
	configure_lpi_tx_swr_pins();

	/* 4. Hardware reset WCD9380 via SM8250 TLMM SOUTH GPIO 32 */
	tlmm_gpio_drive(TLMM_SOUTH_PA, WCD938X_RST_GPIO, 0);
	usleep(5000);
	tlmm_gpio_drive(TLMM_SOUTH_PA, WCD938X_RST_GPIO, 1);
	usleep(20000);

	/* 5. Enable Bolero TX_MACRO MCLK, FS_CNT, and SWR clock */
	txm_wr(CDC_TX_TOP_CSR_FREQ_MCLK, txm_rd(CDC_TX_TOP_CSR_FREQ_MCLK) | 0x01u);
	txm_wr(CDC_TX_CLK_RST_MCLK_CTL,  txm_rd(CDC_TX_CLK_RST_MCLK_CTL)  | 0x01u);
	txm_wr(CDC_TX_CLK_RST_FS_CNT_CTL, txm_rd(CDC_TX_CLK_RST_FS_CNT_CTL) | 0x01u);
	txm_wr(CDC_TX_CLK_RST_SWR_CTL,   txm_rd(CDC_TX_CLK_RST_SWR_CTL)   | 0x01u);
	txm_wr(CDC_TX_TOP_CSR_SWR_CTRL,  txm_rd(CDC_TX_TOP_CSR_SWR_CTRL)  | 0x01u);
	usleep(2000);

	/* 6. Init SoundWire TX Master v1.5.1 (0x03230000) */
	uint32_t ver = swr_rd(SWRM_COMP_HW_VERSION);
	adsp_log("wcd_swr: SWRM_TX HW_VERSION=0x%08x", ver);
	if (ver == 0u || ver == 0xFFFFFFFFu) {
		adsp_log("wcd_swr: SWRM_TX not responding");
		return -1;
	}

	/* Frame: 50 rows (idx 1) x 16 cols (idx 7) -> (1 << 3) | 7 = 0x0F */
	swr_wr(SWRM_MCP_FRAME_CTRL_BANK(0), (1u << 3) | 7u);
	swr_wr(SWRM_MCP_FRAME_CTRL_BANK(1), (1u << 3) | 7u);
	swr_wr(SWRM_ENUMERATOR_CFG_ADDR, 1u);
	swr_wr(SWRM_INT_MASK, 0x1FFFFu);
	swr_wr(SWRM_INT_CLEAR, 0xFFFFFFFFu);

	uint32_t mcp_cfg = swr_rd(SWRM_MCP_CFG_ADDR);
	mcp_cfg = (mcp_cfg & ~(0x1Fu << 16)) | (0x1Fu << 16);
	swr_wr(SWRM_MCP_CFG_ADDR, mcp_cfg);

	swr_wr(SWRM_MCP_BUS_CTRL, 0x02u); /* CLK_START */
	swr_wr(SWRM_CMD_FIFO_CFG_ADDR, 0x80000007u); /* retries=7 | CONTINUE_EXEC_ON_CMD_IGNORE */
	swr_wr(SWRM_COMP_CFG_ADDR, 0x03u); /* ENABLE | IRQ_LEVEL */

	bool frm_ok = false;
	for (int i = 0; i < 100; i++) {
		if (swr_rd(SWRM_COMP_STATUS) & 1u) { frm_ok = true; break; }
		usleep(1000);
	}
	usleep(20000);

	uint32_t d1 = 0, d2 = 0;
	s_wcd_dev = 0;
	for (uint32_t m = 1; m <= 11; m++) {
		d1 = swr_rd(SWRM_ENUM_SLAVE_DEV_ID_1(m));
		d2 = swr_rd(SWRM_ENUM_SLAVE_DEV_ID_2(m));
		if (d1 != 0u || d2 != 0u) {
			s_wcd_dev = (uint8_t)m;
			adsp_log("wcd_swr: enumerated slave dev=%u id1=0x%08x id2=0x%08x (frm_ok=%d)",
			    s_wcd_dev, d1, d2, frm_ok ? 1 : 0);
			break;
		}
	}
	if (s_wcd_dev == 0) {
		adsp_log("wcd_swr: no SoundWire slave enumerated (frm_ok=%d status=0x%x int=0x%x)",
		    frm_ok ? 1 : 0, swr_rd(SWRM_COMP_STATUS), swr_rd(SWRM_INT_STATUS));
		return -1;
	}

	/* 7. Read WCD9380 Chip ID */
	uint8_t cid[4] = { 0 };
	for (int i = 0; i < 4; i++) {
		(void)swrm_rd_reg(s_wcd_dev, (uint16_t)(WCD938X_DIGITAL_CHIP_ID0 + i), &cid[i]);
	}
	adsp_log("wcd_swr: WCD9380 CHIP_ID=%02x %02x %02x %02x", cid[0], cid[1], cid[2], cid[3]);

	/* 8. WCD9380 IO init (from mainline wcd938x_io_init) */
	wcd_upd(WCD938X_SLEEP_CTL, 0x0Eu, 0x0Eu);
	wcd_upd(WCD938X_SLEEP_CTL, 0x80u, 0x80u);
	usleep(1500);
	wcd_upd(WCD938X_SLEEP_CTL, 0x40u, 0x40u);
	usleep(1500);
	wcd_upd(WCD938X_LDORXTX_CONFIG, 0x10u, 0x00u);
	wcd_upd(WCD938X_BIAS_VBG_FINE_ADJ, 0xF0u, 0x80u);
	wcd_upd(WCD938X_ANA_BIAS, 0x80u, 0x80u);
	wcd_upd(WCD938X_ANA_BIAS, 0x40u, 0x40u);
	usleep(10500);
	wcd_upd(WCD938X_ANA_BIAS, 0x40u, 0x00u);

	wcd_upd(WCD938X_TX_COM_ICTRL_STG2CASC_ULP, 0xFFu, 0x14u);
	wcd_upd(WCD938X_TX_COM_ICTRL_STG2MAIN_ULP, 0x1Fu, 0x08u);
	(void)swrm_wr_reg(s_wcd_dev, WCD938X_DIGITAL_TX_REQ_FB_CTL_0, 0x55u);
	(void)swrm_wr_reg(s_wcd_dev, WCD938X_DIGITAL_TX_REQ_FB_CTL_1, 0x44u);
	(void)swrm_wr_reg(s_wcd_dev, WCD938X_DIGITAL_TX_REQ_FB_CTL_2, 0x11u);
	(void)swrm_wr_reg(s_wcd_dev, WCD938X_DIGITAL_TX_REQ_FB_CTL_3, 0x00u);
	(void)swrm_wr_reg(s_wcd_dev, WCD938X_DIGITAL_TX_REQ_FB_CTL_4, 0x00u);

	wcd_upd(WCD938X_MICB1_TEST_CTL_1, 0xE0u, 0xE0u);
	wcd_upd(WCD938X_MICB2_TEST_CTL_1, 0xE0u, 0xE0u);
	wcd_upd(WCD938X_MICB3_TEST_CTL_1, 0xE0u, 0xE0u);
	wcd_upd(WCD938X_MICB4_TEST_CTL_1, 0xE0u, 0xE0u);
	wcd_upd(WCD938X_TX_3_4_TEST_BLK_EN2, 0x01u, 0x00u);

	/* 9. Enable MICBIAS 1..4 @ 2.75V (0x40=ENABLE | 0x23=2.75V) */
	(void)swrm_wr_reg(s_wcd_dev, WCD938X_ANA_MICB1, 0x63u);
	(void)swrm_wr_reg(s_wcd_dev, WCD938X_ANA_MICB2, 0x63u);
	(void)swrm_wr_reg(s_wcd_dev, WCD938X_ANA_MICB3, 0x63u);
	(void)swrm_wr_reg(s_wcd_dev, WCD938X_ANA_MICB4, 0x63u);
	usleep(3000);

	/* 10. Enable WCD9380 ADC1 (bottom mic) & ADC4 (INP5, speaker-mic) */
	wcd_upd(WCD938X_DIGITAL_CDC_ANA_CLK_CTL, 0x18u, 0x18u); /* TX_CLK(bit3) + TX_DIV2_CLK(bit4) */
	wcd_upd(WCD938X_DIGITAL_CDC_REQ_CTL, 0x03u, 0x02u);     /* FS_RATE_4P8=1, NO_NOTCH=0 */
	wcd_upd(WCD938X_TX_NEW_AMIC_MUX_CFG, 0x20u, 0x00u);     /* ADC4 MUX = INP5 (bit5=0) */

	/* ADC1 (ch0) & ADC4 (ch3) HPF init -> normal mode -> dig clk -> HPF release */
	wcd_upd(WCD938X_ANA_TX_CH2, 0x40u, 0x40u); /* HPF1_INIT = 1 */
	wcd_upd(WCD938X_ANA_TX_CH4, 0x20u, 0x20u); /* HPF4_INIT = 1 */
	wcd_upd(WCD938X_DIGITAL_CDC_TX_ANA_MODE_0_1, 0x0Fu, 0x03u); /* TXD0 = NORMAL(3) */
	wcd_upd(WCD938X_DIGITAL_CDC_TX_ANA_MODE_2_3, 0xF0u, 0x30u); /* TXD3 = NORMAL(3) */
	wcd_upd(WCD938X_DIGITAL_CDC_DIG_CLK_CTL, 0x90u, 0x90u);     /* TXD0(bit4) + TXD3(bit7) CLK_EN */
	wcd_upd(WCD938X_ANA_TX_CH2, 0x40u, 0x00u); /* HPF1_INIT = 0 */
	wcd_upd(WCD938X_ANA_TX_CH4, 0x20u, 0x00u); /* HPF4_INIT = 0 */

	/* Power up ADC1 & ADC4 analog front-ends with +12 dB gain (0x8C) */
	(void)swrm_wr_reg(s_wcd_dev, WCD938X_ANA_TX_CH1, 0x8Cu);
	(void)swrm_wr_reg(s_wcd_dev, WCD938X_ANA_TX_CH4, 0x8Cu);

	/* 11. Program SoundWire Audio Ports in Bank 1, then Bank Switch 0 -> 1:
	 *   WCD Slave DP1 (ADC1, ch0 mask 0x01) <-> SWRM Master Port 2 (si=1, off1=1, lane=0)
	 *   WCD Slave DP2 (ADC4, ch1 mask 0x02) <-> SWRM Master Port 3 (si=1, off1=0, lane=1)
	 */
	const uint32_t bank = 1u;

	/* Master Port 2 (ADC1) */
	swr_wr(SWRM_DPn_BLOCK_CTRL_1(2u), 0u); /* 1-bit PDM stream */
	swr_wr(SWRM_DPn_PORT_CTRL_2_BANK(2u, bank), 0u); /* lane 0 */
	swr_wr(SWRM_DPn_PORT_HCTRL_BANK(2u, bank), 0xF0u); /* hstart=0, hstop=15 */
	swr_wr(SWRM_DPn_PORT_CTRL_BANK(2u, bank), (0x01u << 24) | (0u << 16) | (1u << 8) | 1u);

	/* Master Port 3 (ADC4) */
	swr_wr(SWRM_DPn_BLOCK_CTRL_1(3u), 0u);
	swr_wr(SWRM_DPn_PORT_CTRL_2_BANK(3u, bank), 1u); /* lane 1 */
	swr_wr(SWRM_DPn_PORT_HCTRL_BANK(3u, bank), 0xF0u);
	swr_wr(SWRM_DPn_PORT_CTRL_BANK(3u, bank), (0x02u << 24) | (0u << 16) | (0u << 8) | 1u);

	/* Slave DP1 (WCD938X_ADC_1_2_PORT, ADC1 = bit 0) */
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_BLOCKCTRL1(1u), 0u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_PORTCTRL(1u), 0u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_SAMPLECTRL1_B(1u, bank), 1u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_SAMPLECTRL2_B(1u, bank), 0u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_OFFSETCTRL1_B(1u, bank), 1u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_OFFSETCTRL2_B(1u, bank), 0u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_HCTRL_B(1u, bank), 0xF0u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_LANECTRL_B(1u, bank), 0u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_CHANNELEN_B(1u, bank), 0x01u);

	/* Slave DP2 (WCD938X_ADC_3_4_PORT, ADC4 = bit 1) */
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_BLOCKCTRL1(2u), 0u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_PORTCTRL(2u), 0u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_SAMPLECTRL1_B(2u, bank), 1u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_SAMPLECTRL2_B(2u, bank), 0u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_OFFSETCTRL1_B(2u, bank), 0u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_OFFSETCTRL2_B(2u, bank), 0u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_HCTRL_B(2u, bank), 0xF0u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_LANECTRL_B(2u, bank), 1u);
	(void)swrm_wr_reg(s_wcd_dev, SDW_DPn_CHANNELEN_B(2u, bank), 0x02u);

	/* FrameCtrl in Bank 1 on Slave + Broadcast Bank Switch (SCP_CTRL bit 0 = 1) */
	(void)swrm_wr_reg(s_wcd_dev, WCD938X_DIGITAL_SWR_TX_CLK_RATE, 0x00u);
	/* MIPI SoundWire Bank Switch 0 -> 1: broadcast write to SDW_SCP_FRAMECTRL_B1 (0x70) */
	(void)swrm_wr_reg(0x0Fu, SDW_SCP_FRAMECTRL_B1, (1u << 3) | 7u);
	usleep(5000);
	adsp_log("wcd_swr: post-bank-switch MCP_STATUS=0x%x (bank=%u)", swr_rd(SWRM_MCP_STATUS), swr_rd(SWRM_MCP_STATUS) & 1u);

	/* 12. Route Bolero TX_MACRO DEC0 <- SWR_MIC ADC3 (WCD ADC4) & DEC1 <- SWR_MIC ADC0 (WCD ADC1) */
	txm_wr(CDC_TX_INP_MUX_ADC0_CFG1, 0x01u); /* DEC0 = SWR_MIC */
	txm_wr(CDC_TX_INP_MUX_ADC0_CFG0, 0x04u); /* SMIC0 = ADC3 (WCD9380 ADC4 / INP5) */
	txm_wr(CDC_TX_INP_MUX_ADC1_CFG1, 0x01u); /* DEC1 = SWR_MIC */
	txm_wr(CDC_TX_INP_MUX_ADC1_CFG0, 0x01u); /* SMIC1 = ADC0 (WCD9380 ADC1 / AMIC1) */

	for (uint32_t d = 0; d < 2u; d++) {
		txm_wr(CDC_TXn_TX_PATH_CFG0(d), 0x00u);  /* AMIC (bit7=0), normal mode */
		txm_wr(CDC_TXn_TX_PATH_CTL(d),  0x34u);  /* CLK_EN(5) | PGA_MUTE(4) | 48kHz(4) */
		txm_wr(CDC_TXn_TX_VOL_CTL(d),   0x0Cu);  /* +12 dB digital gain */
		txm_wr(CDC_TXn_TX_PATH_SEC2(d), 0x02u);  /* HPF_F_CHANGE */
	}
	usleep(25000);
	for (uint32_t d = 0; d < 2u; d++) {
		txm_wr(CDC_TXn_TX_PATH_SEC2(d), 0x01u);  /* HPF_ZERO_GATE release */
		txm_wr(CDC_TXn_TX_PATH_CTL(d),  0x24u);  /* CLK_EN(5) | unmute | 48kHz(4) */
	}

	adsp_log("wcd_swr: Bolero TX_MACRO + WCD9380 ADC1/ADC4 -> TX_CDC_DMA_TX_3 ready!");
	return 0;
}
