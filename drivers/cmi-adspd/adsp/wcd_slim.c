/*
 * wcd_slim.c: Xiaomi MIX 2S (polaris, SDM845) WCD9340 (Tavil) over SLIMbus NGD (0x171c0000).
 * Brings up SLIMbus via ADSP QMI (0x0301), BAM pipes 3 (RX) & 4 (TX), enumerates
 * WCD9340 PGD/IFD, configures AMIC1 -> ADC1 (+15 dB) -> DEC8 (48 kHz) -> SLIM TX8,
 * and opens SLIMbus data channel 136 for ADSP AFE_PORT_ID_SLIMBUS_0_TX (0x4001).
 */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include "adspd.h"

#define TLMM_NORTH      0x03900000ULL
#define WCD_RST_GPIO    64u

#define SLIM_BASE       0x171c0000ULL
#define SLIM_NGD1       0x171c1000ULL
#define SLIM_BAM        0x17184000ULL

#define NGD_CFG         0x00
#define NGD_STATUS      0x04
#define NGD_RX_MSGQ_CFG 0x08
#define NGD_INT_EN      0x10
#define NGD_INT_STAT    0x14
#define NGD_INT_CLR     0x18

#define BAM_P_CTRL(p)       (SLIM_BAM + 0x13000ULL + 0x1000ULL * (p))
#define BAM_P_RST(p)        (SLIM_BAM + 0x13004ULL + 0x1000ULL * (p))
#define BAM_P_IRQ_CLR(p)    (SLIM_BAM + 0x13014ULL + 0x1000ULL * (p))
#define BAM_P_IRQ_EN(p)     (SLIM_BAM + 0x13018ULL + 0x1000ULL * (p))
#define BAM_P_SW_OFSTS(p)   (SLIM_BAM + 0x13800ULL + 0x1000ULL * (p))
#define BAM_P_EVNT_REG(p)   (SLIM_BAM + 0x13818ULL + 0x1000ULL * (p))
#define BAM_P_DESC_FIFO(p)  (SLIM_BAM + 0x1381CULL + 0x1000ULL * (p))
#define BAM_P_FIFO_SIZES(p) (SLIM_BAM + 0x13820ULL + 0x1000ULL * (p))

#define P_EN         (1u << 1)
#define P_DIRECTION  (1u << 3)
#define P_SYS_MODE   (1u << 5)

#define SLIM_DMA_BASE 0xE1020000ULL
#define RX_RING_PA    (SLIM_DMA_BASE + 0x0000ULL)
#define TX_RING_PA    (SLIM_DMA_BASE + 0x0400ULL)
#define RX_BUF_PA     (SLIM_DMA_BASE + 0x1000ULL)
#define TX_BUF_PA     (SLIM_DMA_BASE + 0x2000ULL)
#define RING_N        32u
#define RING_BYTES    (RING_N * 8u)
#define MSG_STRIDE    64u

struct slim_bam_desc {
	uint32_t addr;
	uint16_t size;
	uint16_t flags;
};

#define SLIM_FIRST_WORD(l, mt, mc, dt, ad) \
	((uint32_t)(l) | ((uint32_t)(mt) << 5) | ((uint32_t)(mc) << 8) | \
	 ((uint32_t)(dt) << 15) | ((uint32_t)(ad) << 16))

static uint32_t s_rx_head, s_rx_tail, s_tx_tail;
static uint8_t  s_tid = 0x10;
static uint8_t  s_page = 0xff;
static uint8_t  s_pgd_la, s_ifd_la;

static void
bam_init_pipe(unsigned p, uint64_t ring_pa, bool is_rx)
{
	wr32(BAM_P_RST(p), 1);
	wr32(BAM_P_RST(p), 0);
	wr32(BAM_P_DESC_FIFO(p), (uint32_t)ring_pa);
	wr32(BAM_P_FIFO_SIZES(p), RING_BYTES);
	wr32(BAM_P_IRQ_CLR(p), 0xffffffffu);
	wr32(BAM_P_IRQ_EN(p), 0);
	wr32(BAM_P_CTRL(p), P_EN | P_SYS_MODE | (is_rx ? P_DIRECTION : 0u));
}

static void
rx_post_one(uint32_t idx)
{
	struct slim_bam_desc d = {
		.addr = (uint32_t)(RX_BUF_PA + (idx % RING_N) * MSG_STRIDE),
		.size = 40,
		.flags = 0x8000u,
	};
	uint8_t z[40] = { 0 };
	(void)pm_wr(RX_BUF_PA + (idx % RING_N) * MSG_STRIDE, z, sizeof(z));
	(void)pm_wr(RX_RING_PA + (idx % RING_N) * 8ULL, &d, sizeof(d));
	s_rx_tail = (idx + 1u) % RING_N;
	wr32(BAM_P_EVNT_REG(3), s_rx_tail * 8u);
}

static int
slim_tx_send(const uint32_t *words, uint32_t byte_len)
{
	uint32_t idx = s_tx_tail % RING_N;
	uint32_t pad = (byte_len + 3u) & ~3u;
	struct slim_bam_desc d = {
		.addr = (uint32_t)(TX_BUF_PA + idx * MSG_STRIDE),
		.size = (uint16_t)pad,
		.flags = 0xC000u, /* INT | EOT */
	};
	(void)pm_wr(TX_BUF_PA + idx * MSG_STRIDE, words, pad);
	(void)pm_wr(TX_RING_PA + idx * 8ULL, &d, sizeof(d));
	wr32(SLIM_NGD1 + NGD_INT_CLR, 0xffffffffu);
	s_tx_tail = (s_tx_tail + 1u) % RING_N;
	wr32(BAM_P_EVNT_REG(4), s_tx_tail * 8u);
	for (int t = 0; t < 100; t++) {
		if (((rd32(BAM_P_SW_OFSTS(4)) & 0xffffu) / 8u) == s_tx_tail)
			return 0;
		usleep(1000);
	}
	return -1;
}

static int
slim_rx_poll(uint8_t out[40], unsigned timeout_ms)
{
	for (unsigned t = 0; t < timeout_ms; t++) {
		uint32_t sw = (rd32(BAM_P_SW_OFSTS(3)) & 0xffffu) / 8u;
		if (sw != s_rx_head) {
			(void)pm_rd(RX_BUF_PA + s_rx_head * MSG_STRIDE, out, 40);
			uint32_t fin = s_rx_head;
			s_rx_head = (s_rx_head + 1u) % RING_N;
			rx_post_one(fin);
			return 1;
		}
		usleep(1000);
	}
	return 0;
}

static int
slim_ve_read(uint8_t la, uint16_t addr, uint8_t *val)
{
	uint32_t w[4] = { 0 };
	uint8_t *b = (uint8_t *)w;
	uint8_t tid = s_tid++;
	uint16_t ec = (uint16_t)(0x08u | ((addr & 0xfffu) << 4));
	w[0] = SLIM_FIRST_WORD(6, 0, 0x60, 0, la); /* REQUEST_VALUE */
	b[3] = tid;
	b[4] = (uint8_t)(ec & 0xffu);
	b[5] = (uint8_t)(ec >> 8);
	if (slim_tx_send(w, 8) != 0) return -1;
	uint8_t rx[40];
	for (int tries = 0; tries < 6; tries++) {
		if (slim_rx_poll(rx, 200) <= 0) return -2;
		if (rx[1] == 0x64 && rx[3] == tid) { *val = rx[4]; return 0; }
	}
	return -3;
}

static int
slim_ve_write(uint8_t la, uint16_t addr, uint8_t val)
{
	uint32_t w[4] = { 0 };
	uint8_t *b = (uint8_t *)w;
	uint16_t ec = (uint16_t)(0x08u | ((addr & 0xfffu) << 4));
	w[0] = SLIM_FIRST_WORD(6, 0, 0x68, 0, la); /* CHANGE_VALUE */
	b[3] = (uint8_t)(ec & 0xffu);
	b[4] = (uint8_t)(ec >> 8);
	b[5] = val;
	return slim_tx_send(w, 8);
}

static int
wcd_set_page(uint8_t page)
{
	if (s_page == page) return 0;
	int rc = slim_ve_write(s_pgd_la, 0x800, page);
	if (rc == 0) s_page = page;
	return rc;
}

static int
wcd_rd(uint16_t reg, uint8_t *val)
{
	if (wcd_set_page((uint8_t)(reg >> 8)) != 0) return -1;
	return slim_ve_read(s_pgd_la, (uint16_t)(0x800u + (reg & 0xffu)), val);
}

static int
wcd_wr(uint16_t reg, uint8_t val)
{
	if (wcd_set_page((uint8_t)(reg >> 8)) != 0) return -1;
	return slim_ve_write(s_pgd_la, (uint16_t)(0x800u + (reg & 0xffu)), val);
}

static int
wcd_upd(uint16_t reg, uint8_t mask, uint8_t val)
{
	uint8_t v = 0;
	if (wcd_rd(reg, &v) != 0) return -1;
	return wcd_wr(reg, (uint8_t)((v & ~mask) | (val & mask)));
}

static int
slim_usr_cmd(uint8_t mc, const uint8_t *payload, uint8_t plen, uint8_t expect_tid)
{
	uint32_t w[8] = { 0 };
	uint8_t *b = (uint8_t *)w;
	w[0] = SLIM_FIRST_WORD(plen + 3, 2, mc, 0, 0xFF); /* DEST_REFERRED_USER */
	memcpy(b + 3, payload, plen);
	if (slim_tx_send(w, (uint32_t)plen + 4u) != 0) return -1;
	uint8_t rx[40];
	for (int tries = 0; tries < 6; tries++) {
		if (slim_rx_poll(rx, 300) <= 0) return -2;
		if (rx[1] == 0x25 && rx[3] == expect_tid) return 0;
	}
	return -3;
}

int
wcd_slim_init(void)
{
	/* 1. Enable WCD9340 19.2 MHz MCLK (PM8998 LN_BB_CLK2 -> RPMh lnbclka2) */
	{
		int pfd = open("/dev/pmem", O_RDWR | O_CLOEXEC);
		if (pfd >= 0) {
			struct { char res[16]; uint32_t n; uint32_t off[4]; uint32_t val[4]; } r;
			memset(&r, 0, sizeof(r));
			strcpy(r.res, "lnbclka2");
			r.n = 1; r.off[0] = 4; r.val[0] = 1;
			int rc = ioctl(pfd, _IOW('P', 5, r), &r);
			adsp_log("wcd_slim: RPMh lnbclka2 enable rc=%d", rc);
			close(pfd);
		}
	}

	/* 2. Reset WCD9340: NORTH GPIO 64 low 2ms -> high 15ms */
	wr32(TLMM_NORTH + WCD_RST_GPIO * 0x1000ULL + 4, 0);
	wr32(TLMM_NORTH + WCD_RST_GPIO * 0x1000ULL, 0x200);
	usleep(2000);
	wr32(TLMM_NORTH + WCD_RST_GPIO * 0x1000ULL + 4, 2);
	usleep(15000);

	/* 2. Wake ADSP SLIMbus Manager via QMI 0x0301 */
	if (adsp_qmi_slimbus_power_up() != 0) {
		adsp_log("wcd_slim: QMI SLIMBUS power_up failed");
		return -1;
	}

	/* 3. Init BAM P3 (RX) & P4 (TX) and NGD1 (NEVER reset BAM if NGD1 already enabled!) */
	uint32_t cfg = rd32(SLIM_NGD1 + NGD_CFG);
	if ((cfg & 0x7u) != 0x7u) {
		static const uint8_t z[4096];
		for (int p = 0; p < 4; p++)
			(void)pm_wr(SLIM_DMA_BASE + (uint64_t)p * 4096ULL, z, sizeof(z));
		bam_init_pipe(3, RX_RING_PA, true);
		bam_init_pipe(4, TX_RING_PA, false);
		s_rx_head = 0; s_rx_tail = 0; s_tx_tail = 0;
		for (uint32_t i = 0; i < RING_N - 1; i++) rx_post_one(i);

		wr32(SLIM_NGD1 + NGD_INT_CLR, 0xffffffffu);
		wr32(SLIM_NGD1 + NGD_INT_EN, 0xff000000u);
		wr32(SLIM_NGD1 + NGD_RX_MSGQ_CFG, rd32(SLIM_NGD1 + NGD_RX_MSGQ_CFG) | 0x10000u);
		wr32(SLIM_NGD1 + NGD_CFG, 0x7u);
		for (int i = 0; i < 200 && !(rd32(SLIM_NGD1 + NGD_STATUS) & 2u); i++)
			usleep(5000);
	} else {
		s_tx_tail = (rd32(BAM_P_SW_OFSTS(4)) & 0xffffu) / 8u;
		s_rx_head = (rd32(BAM_P_SW_OFSTS(3)) & 0xffffu) / 8u;
		s_rx_tail = (rd32(BAM_P_EVNT_REG(3)) & 0xffffu) / 8u;
	}

	/* 4. Drain any pending RX (e.g. MASTER_CAPABILITY) & send REPORT_SATELLITE */
	uint8_t rx[40];
	for (int i = 0; i < 4 && slim_rx_poll(rx, 80) > 0; i++) { }
	{
		uint32_t txw[4] = { 0 };
		uint8_t *b = (uint8_t *)txw;
		txw[0] = SLIM_FIRST_WORD(7, 6, 0x01, 0, 0xFF); /* SRC_REFERRED_USER REPORT_SATELLITE */
		b[3] = 0xD9; b[4] = 0xC5; b[5] = 0x01; b[6] = 0x01;
		(void)slim_tx_send(txw, 8);
		usleep(20000);
	}

	/* 5. Query WCD9340 PGD (00 01 50 02 17 02) & IFD (00 00 50 02 17 02) logical addresses */
	static const uint8_t eas[2][6] = {
		{ 0x00, 0x01, 0x50, 0x02, 0x17, 0x02 },
		{ 0x00, 0x00, 0x50, 0x02, 0x17, 0x02 },
	};
	uint8_t las[2] = { 0, 0 };
	for (int k = 0; k < 2; k++) {
		uint32_t txw[4] = { 0 };
		uint8_t *b = (uint8_t *)txw;
		uint8_t tid = s_tid++;
		txw[0] = SLIM_FIRST_WORD(10, 2, 0x0D, 0, 0xFF); /* ADDR_QUERY */
		b[3] = tid;
		memcpy(b + 4, eas[k], 6);
		if (slim_tx_send(txw, 12) == 0) {
			for (int tries = 0; tries < 6; tries++) {
				if (slim_rx_poll(rx, 300) <= 0) break;
				if (rx[1] == 0x0E && rx[3] == tid) { las[k] = rx[10]; break; }
			}
		}
	}
	s_pgd_la = las[0];
	s_ifd_la = las[1];
	if (!s_pgd_la || !s_ifd_la) {
		adsp_log("wcd_slim: WCD9340 enum failed (PGD=0x%02x IFD=0x%02x)", s_pgd_la, s_ifd_la);
		return -1;
	}

	s_page = 0xff;
	uint8_t id[4] = { 0 };
	for (int i = 0; i < 4; i++) (void)wcd_rd((uint16_t)(0x0021 + i), &id[i]);
	adsp_log("wcd_slim: WCD9340 PGD=0x%02x IFD=0x%02x CHIP_ID=%02x%02x%02x%02x",
		 s_pgd_la, s_ifd_la, id[0], id[1], id[2], id[3]);

	/* 6. WCD9340 MFD bring-up (release codec digital & analog domains from reset!) */
	(void)wcd_wr(0x0009, 0x01); /* CODEC_RPM_RST_CTL */
	(void)wcd_wr(0x071b, 0x19); /* SIDO_NEW_VOUT_A_STARTUP */
	(void)wcd_wr(0x071c, 0x15); /* SIDO_NEW_VOUT_D_STARTUP */
	usleep(2000);
	(void)wcd_wr(0x0011, 0x05); /* CODEC_RPM_PWR_CDC_DIG_HM_CTL */
	(void)wcd_wr(0x0011, 0x07);
	(void)wcd_wr(0x0009, 0x03);
	(void)wcd_wr(0x0009, 0x07);
	(void)wcd_wr(0x0011, 0x03);
	usleep(2000);

	/* 7. Enable WCD9340 Analog Bias + MCLK (19.2 MHz / 2 = 9.6 MHz) + MICBIAS1 (2.7V) */
	(void)wcd_upd(0x0601, 0x80, 0x80);
	(void)wcd_upd(0x0601, 0x40, 0x40);
	usleep(2000);
	(void)wcd_upd(0x0601, 0x60, 0x00);
	(void)wcd_upd(0x0603, 0x80, 0x80); /* ANA_RCO_BG_ENABLE */
	(void)wcd_wr(0x0711, 0x91); /* EXT_BUF_EN | DIV_BY_2 | MCLK_EN */
	(void)wcd_wr(0x0003, 0x01); /* CODEC_RPM_CLK_MCLK_CFG = 9.6 MHz */
	(void)wcd_upd(0x0d42, 0x01, 0x01);
	(void)wcd_upd(0x0d41, 0x01, 0x01);
	(void)wcd_upd(0x0002, 0x03, 0x00);
	usleep(2000);
	(void)wcd_wr(0x0622, 0x62); /* MICBIAS1: EN(0x40) | 2.7V(0x22) */
	usleep(2000);

	/* 8. Route AMIC1 -> ADC1 (+21 dB) -> DEC8 (48 kHz, +14 dB) -> SLIM TX8 -> IFD Port 8 */
	(void)wcd_upd(0x060f, 0x40, 0x40); /* ANA_AMIC2 tx_hold for AMIC1 */
	(void)wcd_wr(0x060e, 0x87);        /* ANA_AMIC1 EN | +21 dB */
	(void)wcd_upd(0x0d1e, 0x30, 0x10); /* ADC_MUX8 = AMIC (ADC_MUX0_CFG1 bits [5:4]) */
	(void)wcd_upd(0x0d20, 0x30, 0x10);
	(void)wcd_wr(0x0d2a, 0x01);        /* AMIC_MUX8 = ADC1 */
	(void)wcd_upd(0x0ab2, 0x80, 0x00); /* TX8_PATH_CFG0: AMIC mode */
	(void)wcd_wr(0x0ab1, 0x24);        /* TX8_PATH_CTL: CLK_EN | 48 kHz */
	(void)wcd_wr(0x0ab4, 0x0e);        /* TX8_VOL_CTL: +14 dB (after CLK_EN) */
	(void)wcd_upd(0x0d3c, 0x03, 0x02); /* CDC_IF_ROUTER_TX_MUX_CFG2: TX8 = DEC8 */

	/* IFD Port 8 uses window_start = 0x800 (page 0) */
	(void)slim_ve_write(s_ifd_la, 0x800, 0x00);
	(void)slim_ve_write(s_ifd_la, 0x800 + 0x100 + 4 * 8, 0x00);
	(void)slim_ve_write(s_ifd_la, 0x800 + 0x101 + 4 * 8, 0x01); /* port 8 */
	(void)slim_ve_write(s_ifd_la, 0x800 + 0x50 + 8, 0x05);      /* watermark 12B | EN */

	/* 9. Open SLIMbus data channel 136 (48 kHz, 16-bit mono, ISO) */
	uint8_t dev_la = s_pgd_la;
	uint8_t t1 = s_tid++;
	uint8_t p_conn[4] = { dev_la, 8, 136, t1 };
	int r1 = slim_usr_cmd(0x2C, p_conn, 4, t1);
	if (r1 != 0) {
		dev_la = s_ifd_la;
		t1 = s_tid++;
		p_conn[0] = dev_la; p_conn[3] = t1;
		r1 = slim_usr_cmd(0x2C, p_conn, 4, t1);
	}
	uint8_t t2 = s_tid++;
	uint8_t p_def[6] = { dev_la, 0x24, 0x20, 0x83, t2, 136 };
	int r2 = slim_usr_cmd(0x21, p_def, 6, t2);
	uint8_t t3 = s_tid++;
	uint8_t p_rec[2] = { t3, dev_la };
	int r3 = slim_usr_cmd(0x24, p_rec, 2, t3);

	adsp_log("wcd_slim: AMIC1->ADC1->DEC8->SLIM TX8 ch=136 la=0x%02x (r=%d,%d,%d)",
		 dev_la, r1, r2, r3);
	{
		FILE *wf = fopen("/tmp/wcd_slim.log", "w");
		if (wf) {
			fprintf(wf, "PGD=0x%02x IFD=0x%02x ID=%02x%02x%02x%02x ch136 la=0x%02x r=%d,%d,%d\n",
				s_pgd_la, s_ifd_la, id[0], id[1], id[2], id[3], dev_la, r1, r2, r3);
			fclose(wf);
		}
	}
	return 0;
}
