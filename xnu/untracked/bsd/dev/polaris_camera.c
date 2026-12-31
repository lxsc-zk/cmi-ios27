/*
 * polaris_camera.c (CMI / SM8250 Edition)
 * Xiaomi Mi 10 Pro (cmi / Snapdragon 865 / SM8250) Native Dual-Camera Driver
 *
 * Sensors:
 *   sensor=1 (Rear Main):  Samsung S5KHMX (0x10 on CCI0-M0, ID 0x1ad0, 3-trio C-PHY CSIPHY0, 3008x2256 @ 30fps)
 *                          + AK7377 VCM AF (0x0c on CCI0-M0)
 *   sensor=2 (Front):      Samsung S5K3T2 (0x10 on CCI0-M0, ID 0x3142, 4-lane D-PHY CSIPHY4, 2592x1940 @ 30fps)
 *
 * Sysctl bringup & diagnostics:
 *   hw.polaris_cam_ctl:
 *     1 = read-only hardware state inspection (GCC, CAM_CC, CSID-lite0, IFE-lite0, SPMI APIDs)
 *     2 = Rear S5KHMX power-up + CCI0 probe (ID 0x1ad0) + AK7377 (0x0c) probe + power-down
 *     3 = Front S5K3T2 power-up + CCI0 probe (ID 0x3142) + power-down
 *     4 = SM8250 SMMU + CSID-lite480 TPG + IFE-lite480 BUS VER3 WM0 DMA self-test (0xB4000000)
 *     5 = Front S5K3T2 4-lane D-PHY 2592x1940 single-frame live RAW10 capture test
 *     6 = Rear S5KHMX 3-trio C-PHY 3008x2256 single-frame live RAW10 capture test
 *   hw.polaris_cam_stats: human-readable status string
 */

#include <sys/types.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/proc.h>
#include <sys/redwood_camera.h>
#include <miscfs/devfs/devfs.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/vm_types.h>
#include <mach/mach_time.h>

#include "cmi_sensor_regs.h"
#include "cmi_sensor_regs_ext.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern int sweet_rpmh_vreg_enable(const char *res, unsigned mv);
extern int sweet_rpmh_write(const char *res, unsigned n, const uint32_t *offsets, const uint32_t *values);

/* ---- SM8250 Physical Addresses ---- */
#define GCC_PHYS                  0x00100000UL
#define GCC_SIZE                  0x00020000UL
#define GCC_CAMERA_AHB_CBCR       0x0b008U
#define GCC_CAMERA_HF_AXI_CBCR    0x0b02cU
#define GCC_CAMERA_SF_AXI_CBCR    0x0b030U
#define GCC_CAMERA_XO_CBCR        0x0b040U

#define CAMCC_PHYS                0x0ad00000UL
#define CAMCC_SIZE                0x00010000UL
#define CAMCC_TITAN_TOP_GDSCR     0x0c144U
#define CAMCC_MCLK0_CMD_RCGR      0x05000U
#define CAMCC_MCLK0_CFG_RCGR      0x05004U
#define CAMCC_MCLK0_CBCR          0x05018U
#define CAMCC_MCLK1_CMD_RCGR      0x0501cU
#define CAMCC_MCLK1_CFG_RCGR      0x05020U
#define CAMCC_MCLK1_CBCR          0x05034U
#define CAMCC_MCLK2_CMD_RCGR      0x05038U
#define CAMCC_MCLK2_CFG_RCGR      0x0503cU
#define CAMCC_MCLK2_CBCR          0x05050U
#define CAMCC_MCLK3_CMD_RCGR      0x05054U
#define CAMCC_MCLK3_CFG_RCGR      0x05058U
#define CAMCC_MCLK3_CBCR          0x0506cU
#define CAMCC_MCLK4_CMD_RCGR      0x05070U
#define CAMCC_MCLK4_CFG_RCGR      0x05074U
#define CAMCC_MCLK4_CBCR          0x05088U
#define CAMCC_CSI0PHYTIMER_CMD    0x06000U
#define CAMCC_CSI0PHYTIMER_CFG    0x06004U
#define CAMCC_CSI0PHYTIMER_CBCR   0x06018U
#define CAMCC_CSIPHY0_CBCR        0x0601cU
#define CAMCC_CSI1PHYTIMER_CMD    0x06020U
#define CAMCC_CSI1PHYTIMER_CFG    0x06024U
#define CAMCC_CSI1PHYTIMER_CBCR   0x06038U
#define CAMCC_CSIPHY1_CBCR        0x0603cU
#define CAMCC_CSI2PHYTIMER_CMD    0x06040U
#define CAMCC_CSI2PHYTIMER_CFG    0x06044U
#define CAMCC_CSI2PHYTIMER_CBCR   0x06058U
#define CAMCC_CSIPHY2_CBCR        0x0605cU
#define CAMCC_CSI3PHYTIMER_CMD    0x06060U
#define CAMCC_CSI3PHYTIMER_CFG    0x06064U
#define CAMCC_CSI3PHYTIMER_CBCR   0x06078U
#define CAMCC_CSIPHY3_CBCR        0x0607cU
#define CAMCC_CSI4PHYTIMER_CMD    0x06080U
#define CAMCC_CSI4PHYTIMER_CFG    0x06084U
#define CAMCC_CSI4PHYTIMER_CBCR   0x06098U
#define CAMCC_CSIPHY4_CBCR        0x0609cU
#define CAMCC_SLOW_AHB_CMD        0x07058U
#define CAMCC_SLOW_AHB_CFG        0x0705cU
#define CAMCC_CPHY_RX_CMD         0x0a068U
#define CAMCC_CPHY_RX_CFG         0x0a06cU
#define CAMCC_IFE_LITE_CMD        0x0c000U
#define CAMCC_IFE_LITE_CFG        0x0c004U
#define CAMCC_IFE_LITE_CBCR       0x0c018U
#define CAMCC_IFE_LITE_CSID_CMD   0x0c01cU
#define CAMCC_IFE_LITE_CSID_CFG   0x0c020U
#define CAMCC_IFE_LITE_CSID_CBCR  0x0c034U
#define CAMCC_IFE_LITE_CPHY_CBCR  0x0c03cU
#define CAMCC_IFE_LITE_AHB_CBCR   0x0c040U
#define CAMCC_IFE_LITE_AXI_CBCR   0x0c044U
#define CAMCC_CPAS_AHB_CBCR       0x0c0f4U
#define CAMCC_CAMNOC_AXI_CMD      0x0c0f8U
#define CAMCC_CAMNOC_AXI_CFG      0x0c0fcU
#define CAMCC_CAMNOC_AXI_CBCR     0x0c114U
#define CAMCC_CORE_AHB_CBCR       0x0c150U

/* SM8250 CAMSS Titan 480 */
#define CSIPHY0_PHYS              0x0ac6a000UL
#define CSIPHY1_PHYS              0x0ac6c000UL
#define CSIPHY2_PHYS              0x0ac6e000UL
#define CSIPHY3_PHYS              0x0ac70000UL
#define CSIPHY4_PHYS              0x0ac72000UL
#define CSIPHY_SIZE               0x00002000UL
#define CSID_LITE0_PHYS           0x0acd9200UL
#define CSID_LITE0_SIZE           0x00001000UL
#define IFE_LITE0_PHYS            0x0acd9000UL
#define IFE_LITE0_SIZE            0x00002200UL

/* APPS SMMU (MMU-500) & <4GB DMA buffer (0xB4000000..0xB6000000, 32 MiB completely free) */
#define APPS_SMMU_PHYS            0x15000000UL
#define APPS_SMMU_SIZE            0x00100000UL
#define CAM_DMA_PA                0xB4000000ULL
#define CAM_DMA_SIZE              0x02000000UL /* 2 x 16 MiB ping-pong slots */
#define CAM_SLOT_SIZE             0x01000000UL

/* SM8250 TLMM */
#define TLMM_NORTH_PHYS           0x0f900000UL
#define TLMM_SOUTH_PHYS           0x0f500000UL
#define TLMM_TILE_SIZE            0x00300000UL

/* SM8250 SPMI v5 (Channel stride=0x10000, Observer stride=0x80!) */
#define SPMI_CORE_PHYS            0x0c440000UL
#define SPMI_CNFG_PHYS            0x0c40a000UL
#define SPMI_CHNL_PHYS            0x0c600000UL
#define SPMI_OBS_PHYS             0x0e600000UL

/* PMIC GPIO PPIDs on CMI */
#define PPID_PM8150L_GPIO1_VANA_WIDE  0x04c0U /* camera_wide_vana_ldo (S5KHMX) */
#define PPID_PM8150L_GPIO3_VANA_UW    0x04c2U /* camera_ultra_wide_vana_ldo (IMX350) */
#define PPID_PM8150L_GPIO4_VANA_FRONT 0x04c3U /* camera_tele_vana_ldo (S5K3T2 front & OV08A10) */
#define PPID_PM8150L_GPIO5_VANA_T2X   0x04c4U /* camera_macro_vana_ldo (S5K2L7 2x) */
#define PPID_PM8009_GPIO1_VDIG_T4X    0x0ac0U /* camera_tele_vdig_ldo (OV08A10 4x) */
#define PPID_PM8009_GPIO2_RESET_T4X   0x0ac1U /* cam4_reset (OV08A10 4x) */
#define PPID_PM8009_GPIO3_RESET_T2X   0x0ac2U /* cam3_reset (S5K2L7 2x) */
#define PPID_PM8009_GPIO4_RESET_WIDE  0x0ac3U /* cam0_reset (S5KHMX) */

/* TLMM NORTH GPIOs */
#define GPIO_MCLK0                94U
#define GPIO_MCLK1                95U
#define GPIO_MCLK2                96U
#define GPIO_MCLK3                97U
#define GPIO_MCLK4                98U
#define GPIO_CCI0_SDA             101U
#define GPIO_CCI0_SCL             102U
#define GPIO_CCI0_M1_SDA          103U
#define GPIO_CCI0_M1_SCL          104U
#define GPIO_CCI1_SDA             105U
#define GPIO_CCI1_SCL             106U
#define GPIO_CCI1_M1_SDA          107U
#define GPIO_CCI1_M1_SCL          108U
#define GPIO_RESET_FRONT          109U
/* TLMM SOUTH GPIO */
#define GPIO_RESET_UW             62U

/* CSID-lite480 registers (relative to 0x0acd9200) */
#define CSID_HW_VERSION           0x000U
#define CSID_RST_STROBES          0x010U
#define CSID_CSI2_RX_IRQ_STATUS   0x020U
#define CSID_CSI2_RX_IRQ_MASK     0x024U
#define CSID_CSI2_RX_IRQ_CLEAR    0x028U
#define CSID_RDI0_IRQ_STATUS      0x030U
#define CSID_RDI0_IRQ_MASK        0x034U
#define CSID_RDI0_IRQ_CLEAR       0x038U
#define CSID_TOP_IRQ_STATUS       0x070U
#define CSID_TOP_IRQ_MASK         0x074U
#define CSID_TOP_IRQ_CLEAR        0x078U
#define CSID_IRQ_CMD              0x080U
#define CSID_CSI2_RX_CFG0         0x100U
#define CSID_CSI2_RX_CFG1         0x104U
#define CSID_CSI2_RX_PKTS         0x160U
#define CSID_CSI2_RX_ECC          0x164U
#define CSID_CSI2_RX_CRC          0x168U
#define CSID_RDI0_CFG0            0x200U
#define CSID_RDI0_CFG1            0x204U
#define CSID_RDI0_CTRL            0x208U
#define CSID_RDI0_FRM_DROP_PAT    0x20cU
#define CSID_RDI0_FRM_DROP_PER    0x210U
#define CSID_RDI0_IRQ_SUB_PAT     0x214U
#define CSID_RDI0_IRQ_SUB_PER     0x218U
#define CSID_RDI0_PIX_DROP_PAT    0x224U
#define CSID_RDI0_PIX_DROP_PER    0x228U
#define CSID_RDI0_LINE_DROP_PAT   0x22cU
#define CSID_RDI0_LINE_DROP_PER   0x230U
#define CSID_RDI0_STATUS          0x250U
#define CSID_RDI0_BYTES_PING      0x2e0U
#define CSID_RDI0_BYTES_PONG      0x2e4U
#define CSID_TPG_CTRL             0x600U
#define CSID_TPG_VC_CFG0          0x604U
#define CSID_TPG_VC_CFG1          0x608U
#define CSID_TPG_LFSR_SEED        0x60cU
#define CSID_TPG_DT0_CFG0         0x610U
#define CSID_TPG_DT0_CFG1         0x614U
#define CSID_TPG_DT0_CFG2         0x618U
#define CSID_TPG_COLOR_BARS       0x640U

/* IFE-lite480 (vfe-lite480, BUS VER3) registers (relative to 0x0acd9000) */
#define VFE_HW_VERSION            0x0000U
#define VFE_GLOBAL_RESET_CMD      0x000cU
#define VFE_REG_UPDATE_CMD        0x0020U
#define VFE_TOP_IRQ_CLEAR_CMD     0x0024U
#define VFE_TOP_IRQ_MASK0         0x0028U
#define VFE_TOP_IRQ_MASK1         0x002cU
#define VFE_TOP_IRQ_CLEAR0        0x0034U
#define VFE_TOP_IRQ_CLEAR1        0x0038U
#define VFE_TOP_IRQ_STATUS0       0x0040U
#define VFE_TOP_IRQ_STATUS1       0x0044U
#define VFE_RDI0_MODULE_CFG       0x1260U
#define VFE_BUS_HW_VERSION        0x1a00U
#define VFE_BUS_IRQ_MASK0         0x1a18U
#define VFE_BUS_IRQ_MASK1         0x1a1cU
#define VFE_BUS_IRQ_CLEAR0        0x1a20U
#define VFE_BUS_IRQ_CLEAR1        0x1a24U
#define VFE_BUS_IRQ_STATUS0       0x1a28U
#define VFE_BUS_IRQ_STATUS1       0x1a2cU
#define VFE_BUS_IRQ_GLOBAL_CLEAR  0x1a30U
#define VFE_BUS_WM0_CFG           0x1c00U
#define VFE_BUS_WM0_IMAGE_ADDR    0x1c04U
#define VFE_BUS_WM0_FRAME_INCR    0x1c08U
#define VFE_BUS_WM0_IMAGE_CFG_0   0x1c0cU
#define VFE_BUS_WM0_IMAGE_CFG_1   0x1c10U
#define VFE_BUS_WM0_IMAGE_CFG_2   0x1c14U
#define VFE_BUS_WM0_PACKER_CFG    0x1c18U
#define VFE_BUS_WM0_FRAMEDROP_PER 0x1c38U
#define VFE_BUS_WM0_FRAMEDROP_PAT 0x1c3cU
#define VFE_BUS_WM0_BURST_LIMIT   0x1c64U
#define VFE_BUS_WM0_ADDR_STATUS0  0x1c68U

#define GDSC_COLLAPSE             (1U << 0)
#define GDSC_PWR_ON               (1U << 31)

/* Sensor geometry constants */
#define S5KHMX_I2C_ADDR           0x3dU   /* Xiaomi Mi 10 Pro HMX hardware strap = 0x7A (7-bit 0x3d) */
#define S5KHMX_W                  3008U
#define S5KHMX_H                  2256U
#define S5KHMX_STRIDE             3760U   /* 3008 * 10 / 8 = 3760 exact RDI packed bytes/line */
#define S5KHMX_VTS                2376U
#define S5KHMX_LINE_NS            14029U  /* ~30 fps: 1e9 / (2376 * 30) */
#define S5KHMX_BAYER              1U      /* GRBG (verified: RGGB gave wb R=0.50 B=0.50, G->magenta, R->green) */

#define S5K3T2_I2C_ADDR           0x10U
#define S5K3T2_W                  2592U
#define S5K3T2_H                  1940U
#define S5K3T2_STRIDE             3248U   /* 2592*10/8=3240, padded to 16B burst alignment by VFE_BUS_WM0 */
#define S5K3T2_VTS                2064U
#define S5K3T2_LINE_NS            16096U  /* ~30.1 fps: 1e9 / (2064 * 30.1) */
#define S5K3T2_BAYER              1U      /* GRBG (verify on live frame) */

#define IMX350_I2C_ADDR           0x1aU
#define IMX350_W                  2592U
#define IMX350_H                  1940U
#define IMX350_STRIDE             3248U   /* 2592*10/8=3240 -> 3248 (16B aligned, FULL 117-deg 2x2 binned!) */
#define IMX350_VTS                2008U
#define IMX350_LINE_NS            16600U
#define IMX350_BAYER              0U      /* RGGB */

#define S5K2L7_I2C_ADDR           0x10U
#define S5K2L7_W                  2016U
#define S5K2L7_H                  1512U
#define S5K2L7_STRIDE             2528U   /* 2016*10/8=2520 -> 2528 (16B aligned, 2x2 binned 3.65 MiB) */
#define S5K2L7_VTS                3148U
#define S5K2L7_LINE_NS            10588U
#define S5K2L7_BAYER              1U      /* GRBG */

#define OV08A10_I2C_ADDR          0x36U
#define OV08A10_W                 3264U
#define OV08A10_H                 2448U
#define OV08A10_STRIDE            4080U   /* 3264*10/8 = 4080 (16B aligned) */
#define OV08A10_VTS               5914U
#define OV08A10_LINE_NS           5636U
#define OV08A10_BAYER             3U      /* BGGR */

#define AK7377_I2C_ADDR           0x0cU

/* ---- State ---- */
static vm_offset_t g_gcc;
static vm_offset_t g_camcc;
static vm_offset_t g_tlmm_n;
static vm_offset_t g_tlmm_s;
static vm_offset_t g_spmi_core;
static vm_offset_t g_spmi_cnfg;
static vm_offset_t g_spmi_obs;
static vm_offset_t g_csid;
static vm_offset_t g_ife;
static vm_offset_t g_csiphy0;
static vm_offset_t g_csiphy1;
static vm_offset_t g_csiphy2;
static vm_offset_t g_csiphy3;
static vm_offset_t g_csiphy4;
static vm_offset_t g_smmu;
static vm_offset_t g_dma;
static vm_offset_t g_spmi_wchnl[512];
static uint32_t g_spmi_nch;
static bool g_mapped;
static bool g_smmu_ife_mapped;
static bool g_camcc_top_up;

static volatile bool g_streaming;
static volatile bool g_stopping;
static uint32_t g_active_sensor = 1U; /* 1=S5KHMX rear, 2=S5K3T2 front */
static uint32_t g_streaming_sensor;
static int g_write_slot;
static int g_ready_slot = -1;
static uint64_t g_seq;
static uint64_t g_last_time;
static uint32_t g_exp_lines = 800U;
static uint32_t g_gain_val  = 256U;
static uint32_t g_focus_pos = 340U;
static uint32_t g_last_frame_bytes;
static uint32_t g_last_scan_addr;
static uint16_t g_last_bad_id;
static uint8_t  g_dyn_addr[6] = { 0, S5KHMX_I2C_ADDR, S5K3T2_I2C_ADDR, IMX350_I2C_ADDR, S5K2L7_I2C_ADDR, OV08A10_I2C_ADDR };
static uint32_t g_saved_mclk0_cfg, g_saved_mclk4_cfg, g_saved_rst_front_cfg;

static char g_stats[1024] = "cmi_cam idle (1=inspect 2=s5khmx 3=s5k3t2 4=tpg 5=cap_3t2 6=cap_hmx)";

/* ---- MMIO helpers ---- */
static inline uint32_t
mmio_rd(vm_offset_t addr)
{
	uint32_t v = *(volatile uint32_t *)addr;
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

static inline void
mmio_wr(vm_offset_t addr, uint32_t val)
{
	*(volatile uint32_t *)addr = val;
	__asm__ volatile("dsb st" ::: "memory");
}

static void
cam_ensure_mapped(void)
{
	if (g_mapped)
		return;
	g_gcc       = ml_io_map(GCC_PHYS, GCC_SIZE);
	g_camcc     = ml_io_map(CAMCC_PHYS, CAMCC_SIZE);
	g_tlmm_n    = ml_io_map(TLMM_NORTH_PHYS, TLMM_TILE_SIZE);
	g_tlmm_s    = ml_io_map(TLMM_SOUTH_PHYS, TLMM_TILE_SIZE);
	g_spmi_core = ml_io_map(SPMI_CORE_PHYS, 0x2000UL);
	g_spmi_cnfg = ml_io_map(SPMI_CNFG_PHYS, 0x1000UL);
	g_spmi_obs  = ml_io_map(SPMI_OBS_PHYS, 0x10000UL);
	if (g_spmi_core) {
		uint32_t ver = mmio_rd(g_spmi_core + 0x0U);
		uint32_t nch = mmio_rd(g_spmi_core + 0x4U) & 0x7ffU;
		if (nch == 0 || nch > 512U)
			nch = (ver >= 0x05000000U) ? 512U : 256U;
		g_spmi_nch = nch;
	}
	g_mapped = true;
}

/* ---- TLMM NORTH GPIO helpers ---- */
static inline vm_offset_t
tlmm_n_cfg(uint32_t gpio)
{
	return g_tlmm_n + ((vm_offset_t)gpio * 0x1000UL);
}

static inline vm_offset_t
tlmm_n_io(uint32_t gpio)
{
	return tlmm_n_cfg(gpio) + 4UL;
}

static void
gpio_n_out(uint32_t gpio, int val)
{
	mmio_wr(tlmm_n_io(gpio), val ? 2U : 0U);
	mmio_wr(tlmm_n_cfg(gpio), (1U << 9) | (3U << 6)); /* OE=1, 8mA, func=0 */
}

static void
gpio_s_out(uint32_t gpio, int val)
{
	if (!g_tlmm_s)
		return;
	vm_offset_t cfg = g_tlmm_s + ((vm_offset_t)gpio * 0x1000UL);
	mmio_wr(cfg + 4UL, val ? 2U : 0U);
	mmio_wr(cfg, (1U << 9) | (3U << 6)); /* OE=1, 8mA, func=0 */
}

static void
gpio_n_in_pu(uint32_t gpio)
{
	mmio_wr(tlmm_n_cfg(gpio), (3U << 6) | 3U); /* OE=0, pull-up */
}

static int
gpio_n_read(uint32_t gpio)
{
	return (int)(mmio_rd(tlmm_n_io(gpio)) & 1U);
}

/* ---- SPMI v5 helpers (PPID table @ Core+0x900, Owner @ Cnfg+0x700, Channel stride 0x10000) ---- */
static int
spmi_find_apid(uint16_t ppid)
{
	if (!g_spmi_core || !g_spmi_cnfg)
		return -1;
	int best = -1;
	for (uint32_t i = 0; i < g_spmi_nch; i++) {
		uint32_t m = mmio_rd(g_spmi_core + 0x900UL + i * 4UL);
		if (!m)
			continue;
		uint16_t p = (uint16_t)((m >> 8) & 0xfffU);
		if (p == ppid) {
			uint8_t owner = (uint8_t)(mmio_rd(g_spmi_cnfg + 0x700UL + i * 4UL) & 7U);
			if (owner == 0U)
				return (int)i;
			if (best < 0)
				best = (int)i;
		}
	}
	return best;
}

static int
spmi_write_reg(uint16_t ppid, uint8_t reg, uint8_t val)
{
	int apid = spmi_find_apid(ppid);
	if (apid < 0 || apid >= 512)
		return -1;
	if (!g_spmi_wchnl[apid]) {
		g_spmi_wchnl[apid] = ml_io_map(SPMI_CHNL_PHYS + 0x10000UL * (uint32_t)apid, 0x1000UL);
		if (!g_spmi_wchnl[apid])
			return -2;
	}
	vm_offset_t ch = g_spmi_wchnl[apid];
	mmio_wr(ch + 0x10U, (uint32_t)val);
	mmio_wr(ch + 0x00U, (0U << 27) | ((uint32_t)reg << 4) | 0U); /* EXT_REG_WRITEL, 1 byte */
	for (int t = 0; t < 2000; t++) {
		uint32_t st = mmio_rd(ch + 0x08U);
		if (st & 1U)
			return (st & 0xff00U) ? -3 : 0;
		delay(2);
	}
	return -4;
}

static int
spmi_obs_read(int apid, uint8_t reg, uint8_t *out)
{
	if (!g_spmi_obs || apid < 0 || apid >= 512)
		return -1;
	/* SM8250 SPMI v5 Observer stride is 0x80! */
	vm_offset_t ch = g_spmi_obs + 0x80UL * (uint32_t)apid;
	mmio_wr(ch + 0x00U, (1U << 27) | ((uint32_t)reg << 4) | 0U); /* EXT_REG_READL, 1 byte */
	for (int t = 0; t < 2000; t++) {
		uint32_t st = mmio_rd(ch + 0x08U);
		if (st & 1U) {
			if (st & 0xff00U)
				return -2;
			*out = (uint8_t)(mmio_rd(ch + 0x18U) & 0xffU);
			return 0;
		}
		delay(2);
	}
	return -3;
}

static uint8_t
spmi_get_owner(int apid)
{
	if (!g_spmi_cnfg || apid < 0 || apid >= 512)
		return 0xffU;
	return (uint8_t)(mmio_rd(g_spmi_cnfg + 0x700UL + (uint32_t)apid * 4UL) & 7U);
}

static int
pmic_gpio_set(uint16_t ppid, int high)
{
	int rc = 0;
	/* PM8009 cam_reset uses VIN1 (power-source=<1>, 1.8V); PM8150L VANA uses VIN0 (0) */
	uint8_t vin = ((ppid >> 8) == 0x0aU) ? 0x01U : 0x00U;
	/* PMIC5 LV/MV GPIO: MODE_CTL[1:0]=1 (DIGITAL_OUTPUT), 0x44[7]=OUT_INVERT (high=0x80) */
	rc |= spmi_write_reg(ppid, 0x40U, 0x01U); /* MODE_CTL: LV/MV digital output */
	rc |= spmi_write_reg(ppid, 0x41U, vin);   /* DIG_VIN_CTL */
	rc |= spmi_write_reg(ppid, 0x42U, 0x05U); /* DIG_PULL_CTL: no pull (5 on PMIC5) */
	rc |= spmi_write_reg(ppid, 0x44U, high ? 0x80U : 0x00U); /* LV_MV_DIG_OUT_SOURCE_CTL */
	rc |= spmi_write_reg(ppid, 0x45U, 0x01U); /* DIG_OUT_CTL: CMOS low/med */
	rc |= spmi_write_reg(ppid, 0x46U, 0x80U); /* EN_CTL: enable */
	return rc;
}

/* ---- CCI0-M0 (101/102) & CCI1-M0 (105/106) Bit-banged I2C ---- */
static uint32_t g_i2c_sda = GPIO_CCI0_SDA;
static uint32_t g_i2c_scl = GPIO_CCI0_SCL;

static void
i2c_select_bus(int bus)
{
	if (bus == 1) {
		g_i2c_sda = GPIO_CCI1_SDA;
		g_i2c_scl = GPIO_CCI1_SCL;
	} else if (bus == 2) {
		g_i2c_sda = GPIO_CCI0_M1_SDA;
		g_i2c_scl = GPIO_CCI0_M1_SCL;
	} else if (bus == 3) {
		g_i2c_sda = GPIO_CCI1_M1_SDA;
		g_i2c_scl = GPIO_CCI1_M1_SCL;
	} else {
		g_i2c_sda = GPIO_CCI0_SDA;
		g_i2c_scl = GPIO_CCI0_SCL;
	}
}

static inline void i2c_dly(void) { delay(1); }

static void
i2c_sda_hi(void)
{
	gpio_n_in_pu(g_i2c_sda);
}

static void
i2c_sda_lo(void)
{
	gpio_n_out(g_i2c_sda, 0);
}

static void
i2c_scl_hi(void)
{
	gpio_n_in_pu(g_i2c_scl);
	for (int t = 0; t < 200 && !gpio_n_read(g_i2c_scl); t++)
		delay(1);
}

static void
i2c_scl_lo(void)
{
	gpio_n_out(g_i2c_scl, 0);
}

static void
i2c_bus_init(void)
{
	i2c_sda_hi();
	i2c_scl_hi();
	delay(20);
}

static void
i2c_start(void)
{
	i2c_sda_hi();
	i2c_scl_hi();
	i2c_dly();
	i2c_sda_lo();
	i2c_dly();
	i2c_scl_lo();
	i2c_dly();
}

static void
i2c_stop(void)
{
	i2c_sda_lo();
	i2c_dly();
	i2c_scl_hi();
	i2c_dly();
	i2c_sda_hi();
	i2c_dly();
}

static int
i2c_tx_byte(uint8_t b)
{
	for (int i = 7; i >= 0; i--) {
		if (b & (1U << i))
			i2c_sda_hi();
		else
			i2c_sda_lo();
		i2c_dly();
		i2c_scl_hi();
		i2c_dly();
		i2c_scl_lo();
		i2c_dly();
	}
	i2c_sda_hi();
	i2c_dly();
	i2c_scl_hi();
	i2c_dly();
	int ack = (gpio_n_read(g_i2c_sda) == 0);
	i2c_scl_lo();
	i2c_dly();
	return ack;
}

static uint8_t
i2c_rx_byte(int send_ack)
{
	uint8_t b = 0;
	i2c_sda_hi();
	for (int i = 7; i >= 0; i--) {
		i2c_dly();
		i2c_scl_hi();
		i2c_dly();
		if (gpio_n_read(g_i2c_sda))
			b |= (uint8_t)(1U << i);
		i2c_scl_lo();
	}
	if (send_ack)
		i2c_sda_lo();
	else
		i2c_sda_hi();
	i2c_dly();
	i2c_scl_hi();
	i2c_dly();
	i2c_scl_lo();
	i2c_sda_hi();
	i2c_dly();
	return b;
}

static int
i2c_probe_addr(uint8_t addr7)
{
	i2c_start();
	int ack = i2c_tx_byte((uint8_t)(addr7 << 1));
	i2c_stop();
	return ack;
}

static int
i2c_read16_reg16(uint8_t addr7, uint16_t reg, uint16_t *out)
{
	i2c_start();
	if (!i2c_tx_byte((uint8_t)(addr7 << 1)) ||
	    !i2c_tx_byte((uint8_t)(reg >> 8)) ||
	    !i2c_tx_byte((uint8_t)(reg & 0xffU))) {
		i2c_stop();
		return -1;
	}
	i2c_start();
	if (!i2c_tx_byte((uint8_t)((addr7 << 1) | 1U))) {
		i2c_stop();
		return -2;
	}
	uint8_t hi = i2c_rx_byte(1);
	uint8_t lo = i2c_rx_byte(0);
	i2c_stop();
	*out = (uint16_t)(((uint16_t)hi << 8) | lo);
	return 0;
}

static int
i2c_write_reg16(uint8_t addr7, uint16_t reg, uint16_t val, uint8_t dtype)
{
	i2c_start();
	if (!i2c_tx_byte((uint8_t)(addr7 << 1)) ||
	    !i2c_tx_byte((uint8_t)(reg >> 8)) ||
	    !i2c_tx_byte((uint8_t)(reg & 0xffU))) {
		i2c_stop();
		return -1;
	}
	if (dtype == 1U) {
		if (!i2c_tx_byte((uint8_t)(val & 0xffU))) {
			i2c_stop();
			return -2;
		}
	} else {
		if (!i2c_tx_byte((uint8_t)(val >> 8)) ||
		    !i2c_tx_byte((uint8_t)(val & 0xffU))) {
			i2c_stop();
			return -2;
		}
	}
	i2c_stop();
	return 0;
}

static int
i2c_write_bytes(uint8_t addr7, const uint8_t *buf, size_t len)
{
	i2c_start();
	if (!i2c_tx_byte((uint8_t)(addr7 << 1))) {
		i2c_stop();
		return -1;
	}
	for (size_t i = 0; i < len; i++) {
		if (!i2c_tx_byte(buf[i])) {
			i2c_stop();
			return -2;
		}
	}
	i2c_stop();
	return 0;
}

static int
sensor_write_table(uint8_t addr7, const struct cmi_reg16 *tbl, size_t cnt)
{
	int errs = 0;
	for (size_t i = 0; i < cnt; i++) {
		if (i2c_write_reg16(addr7, tbl[i].addr, tbl[i].val, tbl[i].dtype) != 0)
			errs++;
		if (tbl[i].delay_ms > 0)
			delay((int)tbl[i].delay_ms * 1000);
	}
	return errs;
}

/* AK7377 optical AF (S5KHMX=0x0c on CCI0-M0, S5K2L7=0x0f on CCI0-M1) */
#define AK7377_S5K2L7_ADDR        0x0fU
static int
ak7377_wake_and_move_addr(uint8_t addr, uint32_t pos)
{
	if (pos > 1023U)
		pos = 1023U;
	uint8_t wake[2] = { 0x02U, 0x00U };
	if (i2c_write_bytes(addr, wake, 2) != 0)
		return -1;
	delay(10000);
	uint8_t mv[3] = { 0x00U, (uint8_t)((pos >> 2) & 0xffU), (uint8_t)((pos & 3U) << 6) };
	return i2c_write_bytes(addr, mv, 3);
}

static int
ak7377_move_addr(uint8_t addr, uint32_t pos)
{
	if (pos > 1023U)
		pos = 1023U;
	uint8_t mv[3] = { 0x00U, (uint8_t)((pos >> 2) & 0xffU), (uint8_t)((pos & 3U) << 6) };
	return i2c_write_bytes(addr, mv, 3);
}

static int ak7377_wake_and_move(uint32_t pos) { return ak7377_wake_and_move_addr(AK7377_I2C_ADDR, pos); }
static int ak7377_move(uint32_t pos) { return ak7377_move_addr(AK7377_I2C_ADDR, pos); }

/* ---- Clock & GDSC helpers ---- */
static int
cam_cbcr_on(vm_offset_t base, uint32_t off)
{
	uint32_t v = mmio_rd(base + off);
	mmio_wr(base + off, v | 1U);
	for (int t = 0; t < 200; t++) {
		if (!(mmio_rd(base + off) & (1U << 31)))
			return 0;
		delay(5);
	}
	return -1;
}

static void
cam_rcg_xo(uint32_t cmd_off, uint32_t cfg_off)
{
	mmio_wr(g_camcc + cfg_off, 0U); /* BI_TCXO 19.2 MHz, div=1 */
	mmio_wr(g_camcc + cmd_off, 1U);
	for (int t = 0; t < 200 && (mmio_rd(g_camcc + cmd_off) & 1U); t++)
		delay(2);
}

static void
cam_rcg_set(uint32_t cmd_off, uint32_t cfg_off, uint32_t src, uint32_t hid_div)
{
	mmio_wr(g_camcc + cfg_off, ((src & 7U) << 8) | (hid_div & 0x1fU));
	mmio_wr(g_camcc + cmd_off, 1U);
	for (int t = 0; t < 200 && (mmio_rd(g_camcc + cmd_off) & 1U); t++)
		delay(2);
}

static int
cam_lucid_pll0_on(void)
{
	/* SM8250 CAM_CC_PLL0 @ 0x0000: L=0x3E, alpha=0x8000 -> 1200 MHz, EVEN(div2)=600 MHz */
	vm_offset_t p = g_camcc + 0x0000UL;
	if ((mmio_rd(p + 0x00U) & (1U << 31)) && (mmio_rd(p + 0x00U) & 1U))
		return 1; /* already locked & outputting */
	mmio_wr(p + 0x00U, 0x00000000U); /* MODE: reset & disable */
	mmio_wr(p + 0x38U, 0x00000000U); /* OPMODE: STANDBY */
	mmio_wr(p + 0x04U, 0x0000003eU); /* L_VAL */
	mmio_wr(p + 0x08U, 0x00000044U); /* CAL_L_VAL */
	mmio_wr(p + 0x40U, 0x00008000U); /* ALPHA_VAL */
	mmio_wr(p + 0x18U, 0x20485699U); /* CONFIG_CTL */
	mmio_wr(p + 0x1cU, 0x00002261U); /* CONFIG_CTL_U */
	mmio_wr(p + 0x20U, 0x329a699cU); /* CONFIG_CTL_U1 */
	mmio_wr(p + 0x0cU, 0x00003103U); /* USER_CTL: OUT_MAIN|OUT_EVEN + div2 */
	mmio_wr(p + 0x10U, 0x00000805U); /* USER_CTL_U */
	mmio_wr(p + 0x14U, 0x00000000U); /* USER_CTL_U1 */
	mmio_wr(p + 0x00U, 0x00000004U); /* MODE: RESET_N=1 */
	delay(10);
	mmio_wr(p + 0x38U, 0x00000001U); /* OPMODE: RUN */
	int locked = 0;
	for (int t = 0; t < 200; t++) {
		if (mmio_rd(p + 0x00U) & (1U << 31)) {
			locked = 1;
			break;
		}
		delay(10);
	}
	if (locked)
		mmio_wr(p + 0x00U, mmio_rd(p + 0x00U) | 1U); /* OUTCTRL=1 */
	printf("CMI_CAM: lucid_pll0 locked=%d mode=0x%x\n", locked, mmio_rd(p + 0x00U));
	return locked;
}

static int
cam_top_clocks_on(void)
{
	cam_ensure_mapped();
	/* Vote MMCX ARC rail ON (hlvl=5 NOMINAL) before touching CAM_CC! */
	uint32_t arc_off = 0U, arc_lvl = 5U;
	int mmcx_rc = sweet_rpmh_write("mmcx.lvl", 1U, &arc_off, &arc_lvl);
	printf("CMI_CAM: [1] mmcx.lvl vote(5) rc=%d\n", mmcx_rc);
	delay(5000);

	int g0 = cam_cbcr_on(g_gcc, GCC_CAMERA_AHB_CBCR);
	int g1 = cam_cbcr_on(g_gcc, GCC_CAMERA_XO_CBCR);
	int g2 = cam_cbcr_on(g_gcc, GCC_CAMERA_HF_AXI_CBCR);
	int g3 = cam_cbcr_on(g_gcc, GCC_CAMERA_SF_AXI_CBCR);
	printf("CMI_CAM: [2] gcc cbcr rc=%d,%d,%d,%d\n", g0, g1, g2, g3);

	/* Enable TITAN_TOP_GDSCR once; NEVER collapse in stop() (prevents preemption panic) */
	uint32_t gdsc = mmio_rd(g_camcc + CAMCC_TITAN_TOP_GDSCR);
	if ((gdsc & GDSC_COLLAPSE) || !(gdsc & GDSC_PWR_ON)) {
		mmio_wr(g_camcc + CAMCC_TITAN_TOP_GDSCR, gdsc & ~GDSC_COLLAPSE);
		for (int t = 0; t < 400 && !(mmio_rd(g_camcc + CAMCC_TITAN_TOP_GDSCR) & GDSC_PWR_ON); t++)
			delay(10);
	}
	gdsc = mmio_rd(g_camcc + CAMCC_TITAN_TOP_GDSCR);
	if (!(gdsc & GDSC_PWR_ON))
		return -1;

	int pll0 = cam_lucid_pll0_on();
	cam_rcg_xo(CAMCC_SLOW_AHB_CMD, CAMCC_SLOW_AHB_CFG);
	if (pll0) {
		/* PLL0_OUT_EVEN (src=2) = 600 MHz: div2 (hid=3) -> 300 MHz */
		cam_rcg_set(CAMCC_CPHY_RX_CMD, CAMCC_CPHY_RX_CFG, 2U, 3U);
		cam_rcg_set(CAMCC_IFE_LITE_CMD, CAMCC_IFE_LITE_CFG, 2U, 3U);
		cam_rcg_set(CAMCC_IFE_LITE_CSID_CMD, CAMCC_IFE_LITE_CSID_CFG, 2U, 3U);
		cam_rcg_set(CAMCC_CAMNOC_AXI_CMD, CAMCC_CAMNOC_AXI_CFG, 2U, 3U);
	} else {
		cam_rcg_xo(CAMCC_CPHY_RX_CMD, CAMCC_CPHY_RX_CFG);
		cam_rcg_xo(CAMCC_IFE_LITE_CMD, CAMCC_IFE_LITE_CFG);
		cam_rcg_xo(CAMCC_IFE_LITE_CSID_CMD, CAMCC_IFE_LITE_CSID_CFG);
		cam_rcg_xo(CAMCC_CAMNOC_AXI_CMD, CAMCC_CAMNOC_AXI_CFG);
	}

	int c0 = cam_cbcr_on(g_camcc, CAMCC_CORE_AHB_CBCR);
	int c1 = cam_cbcr_on(g_camcc, CAMCC_CPAS_AHB_CBCR);
	int c2 = cam_cbcr_on(g_camcc, CAMCC_CAMNOC_AXI_CBCR);
	int c3 = cam_cbcr_on(g_camcc, CAMCC_IFE_LITE_AHB_CBCR);
	int c4 = cam_cbcr_on(g_camcc, CAMCC_IFE_LITE_AXI_CBCR);
	int c5 = cam_cbcr_on(g_camcc, CAMCC_IFE_LITE_CBCR);
	int c6 = cam_cbcr_on(g_camcc, CAMCC_IFE_LITE_CSID_CBCR);
	int c7 = cam_cbcr_on(g_camcc, CAMCC_IFE_LITE_CPHY_CBCR);
	printf("CMI_CAM: [6] pll0=%d camcc cbcr=%d,%d,%d,%d,%d,%d,%d,%d\n", pll0, c0, c1, c2, c3, c4, c5, c6, c7);
	if (c0 || c1 || c3 || c5 || c6)
		return -2;

	g_camcc_top_up = true;
	return 0;
}

/* ---- Power sequencing (strictly mutually exclusive on CCI0-M0 0x10!) ---- */
static void
cam_power_down_all(void)
{
	cam_ensure_mapped();
	/* Assert all 5 sensor resets low first */
	(void)pmic_gpio_set(PPID_PM8009_GPIO4_RESET_WIDE, 0);
	(void)pmic_gpio_set(PPID_PM8009_GPIO3_RESET_T2X, 0);
	(void)pmic_gpio_set(PPID_PM8009_GPIO2_RESET_T4X, 0);
	gpio_n_out(GPIO_RESET_FRONT, 0);
	gpio_s_out(GPIO_RESET_UW, 0);
	delay(2000);
	/* Gate MCLK0..MCLK4 */
	if (g_camcc_top_up) {
		mmio_wr(g_camcc + CAMCC_MCLK0_CBCR, mmio_rd(g_camcc + CAMCC_MCLK0_CBCR) & ~1U);
		mmio_wr(g_camcc + CAMCC_MCLK1_CBCR, mmio_rd(g_camcc + CAMCC_MCLK1_CBCR) & ~1U);
		mmio_wr(g_camcc + CAMCC_MCLK2_CBCR, mmio_rd(g_camcc + CAMCC_MCLK2_CBCR) & ~1U);
		mmio_wr(g_camcc + CAMCC_MCLK3_CBCR, mmio_rd(g_camcc + CAMCC_MCLK3_CBCR) & ~1U);
		mmio_wr(g_camcc + CAMCC_MCLK4_CBCR, mmio_rd(g_camcc + CAMCC_MCLK4_CBCR) & ~1U);
	}
	/* Disable VANA & custom VDIG LDO GPIOs */
	(void)pmic_gpio_set(PPID_PM8150L_GPIO1_VANA_WIDE, 0);
	(void)pmic_gpio_set(PPID_PM8150L_GPIO3_VANA_UW, 0);
	(void)pmic_gpio_set(PPID_PM8150L_GPIO4_VANA_FRONT, 0);
	(void)pmic_gpio_set(PPID_PM8150L_GPIO5_VANA_T2X, 0);
	(void)pmic_gpio_set(PPID_PM8009_GPIO1_VDIG_T4X, 0);
	delay(2000);
}

static int
cam_power_up_s5khmx(void)
{
	if (cam_top_clocks_on() != 0)
		return -1;

	/* Hold both sensors in reset first (shared CCI0-M0 0x10!) */
	gpio_n_out(GPIO_RESET_FRONT, 0);
	(void)pmic_gpio_set(PPID_PM8009_GPIO4_RESET_WIDE, 0);
	(void)pmic_gpio_set(PPID_PM8150L_GPIO4_VANA_FRONT, 0);
	delay(2000);

	/* RPMh rails: smpf1 (1.3V parent), VIO (ldof7 1.8V), VDIG (ldof2 1.104V), VAF (ldof5 2.85V) */
	(void)sweet_rpmh_vreg_enable("smpf1", 1300U);
	(void)sweet_rpmh_vreg_enable("ldof7", 1800U);
	(void)sweet_rpmh_vreg_enable("ldof2", 1104U);
	(void)sweet_rpmh_vreg_enable("ldof5", 2850U);
	/* VANA 2.8V via PM8150L GPIO1 */
	(void)pmic_gpio_set(PPID_PM8150L_GPIO1_VANA_WIDE, 1);
	delay(5000);

	/* MCLK0 = 19.2 MHz on TLMM NORTH GPIO 94 (func=1) */
	g_saved_mclk0_cfg = mmio_rd(tlmm_n_cfg(GPIO_MCLK0));
	mmio_wr(tlmm_n_cfg(GPIO_MCLK0), (1U << 2) | (1U << 6)); /* func=1, 4mA */
	cam_rcg_xo(CAMCC_MCLK0_CMD_RCGR, CAMCC_MCLK0_CFG_RCGR);
	(void)cam_cbcr_on(g_camcc, CAMCC_MCLK0_CBCR);
	delay(2000);

	/* Release RESET0 (PM8009 GPIO4) high */
	(void)pmic_gpio_set(PPID_PM8009_GPIO4_RESET_WIDE, 1);
	delay(15000);

	i2c_select_bus(0);
	i2c_bus_init();
	return 0;
}

static int
cam_power_up_s5k3t2(void)
{
	if (cam_top_clocks_on() != 0)
		return -1;

	/* Hold both sensors in reset first (shared CCI0-M0 0x10!) */
	(void)pmic_gpio_set(PPID_PM8009_GPIO4_RESET_WIDE, 0);
	(void)pmic_gpio_set(PPID_PM8150L_GPIO1_VANA_WIDE, 0);
	g_saved_rst_front_cfg = mmio_rd(tlmm_n_cfg(GPIO_RESET_FRONT));
	gpio_n_out(GPIO_RESET_FRONT, 0);
	delay(2000);

	/* RPMh rails: VIO (ldof7 1.8V), VDIG (ldof4 1.104V) */
	(void)sweet_rpmh_vreg_enable("ldof7", 1800U);
	(void)sweet_rpmh_vreg_enable("ldof4", 1104U);
	/* VANA 2.8V via PM8150L GPIO4 */
	(void)pmic_gpio_set(PPID_PM8150L_GPIO4_VANA_FRONT, 1);
	delay(5000);

	/* MCLK4 = 19.2 MHz on TLMM NORTH GPIO 98 (func=1) */
	g_saved_mclk4_cfg = mmio_rd(tlmm_n_cfg(GPIO_MCLK4));
	mmio_wr(tlmm_n_cfg(GPIO_MCLK4), (1U << 2) | (1U << 6)); /* func=1, 4mA */
	cam_rcg_xo(CAMCC_MCLK4_CMD_RCGR, CAMCC_MCLK4_CFG_RCGR);
	(void)cam_cbcr_on(g_camcc, CAMCC_MCLK4_CBCR);
	delay(2000);

	/* Release RESET4 (TLMM NORTH GPIO 109) high */
	gpio_n_out(GPIO_RESET_FRONT, 1);
	delay(15000);

	i2c_select_bus(1);
	i2c_bus_init();
	return 0;
}

static int
cam_power_up_imx350(void)
{
	/* IMX350 (0.6x Ultra-Wide) is cam-sensor@3: CCI1-M1 (107/108), MCLK3 (97), CSIPHY2, PM8009 GPIO3, PM8150L GPIO5, ldof3 */
	if (cam_top_clocks_on() != 0)
		return -1;
	cam_power_down_all();
	(void)sweet_rpmh_vreg_enable("bobc1", 3312U);
	(void)sweet_rpmh_vreg_enable("smpf1", 1300U);
	(void)sweet_rpmh_vreg_enable("ldof7", 1800U);
	(void)sweet_rpmh_vreg_enable("ldof3", 1200U);
	(void)pmic_gpio_set(PPID_PM8150L_GPIO5_VANA_T2X, 1);
	delay(5000);
	mmio_wr(tlmm_n_cfg(GPIO_MCLK3), (1U << 2) | (1U << 6));
	cam_rcg_xo(CAMCC_MCLK3_CMD_RCGR, CAMCC_MCLK3_CFG_RCGR);
	(void)cam_cbcr_on(g_camcc, CAMCC_MCLK3_CBCR);
	delay(2000);
	(void)pmic_gpio_set(PPID_PM8009_GPIO3_RESET_T2X, 1);
	delay(15000);
	i2c_select_bus(3); /* CCI1-M1 GPIO 107/108 */
	i2c_bus_init();
	return 0;
}

static int
cam_power_up_s5k2l7(void)
{
	/* S5K2L7 (2x Portrait Tele) is cam-sensor@1: CCI0-M1 (103/104), MCLK1 (95), CSIPHY3, TLMM SOUTH GPIO62, PM8150L GPIO3, ldof1 */
	if (cam_top_clocks_on() != 0)
		return -1;
	cam_power_down_all();
	(void)sweet_rpmh_vreg_enable("bobc1", 3312U);
	(void)sweet_rpmh_vreg_enable("smpf1", 1300U);
	(void)sweet_rpmh_vreg_enable("ldof7", 1800U);
	(void)sweet_rpmh_vreg_enable("ldof1", 1104U);
	(void)sweet_rpmh_vreg_enable("ldof6", 2850U); /* VAF (pm8009_l6 = 0x398) for S5K2L7 AK7377 @ 0x0f */
	(void)pmic_gpio_set(PPID_PM8150L_GPIO3_VANA_UW, 1);
	delay(5000);
	mmio_wr(tlmm_n_cfg(GPIO_MCLK1), (1U << 2) | (1U << 6));
	cam_rcg_xo(CAMCC_MCLK1_CMD_RCGR, CAMCC_MCLK1_CFG_RCGR);
	(void)cam_cbcr_on(g_camcc, CAMCC_MCLK1_CBCR);
	delay(2000);
	gpio_s_out(GPIO_RESET_UW, 1);
	delay(15000);
	i2c_select_bus(2); /* CCI0-M1 GPIO 103/104 */
	i2c_bus_init();
	return 0;
}

static int
cam_power_up_ov08a10(void)
{
	if (cam_top_clocks_on() != 0)
		return -1;
	cam_power_down_all();
	(void)sweet_rpmh_vreg_enable("bobc1", 3312U);
	(void)sweet_rpmh_vreg_enable("smpf1", 1300U);
	(void)sweet_rpmh_vreg_enable("ldof7", 1800U);
	(void)sweet_rpmh_vreg_enable("ldof6", 2850U);
	(void)pmic_gpio_set(PPID_PM8150L_GPIO4_VANA_FRONT, 1);
	(void)pmic_gpio_set(PPID_PM8009_GPIO1_VDIG_T4X, 1);
	delay(5000);
	mmio_wr(tlmm_n_cfg(GPIO_MCLK2), (1U << 2) | (1U << 6));
	cam_rcg_xo(CAMCC_MCLK2_CMD_RCGR, CAMCC_MCLK2_CFG_RCGR);
	(void)cam_cbcr_on(g_camcc, CAMCC_MCLK2_CBCR);
	delay(2000);
	(void)pmic_gpio_set(PPID_PM8009_GPIO2_RESET_T4X, 1);
	delay(15000);
	i2c_select_bus(1); /* CCI1-M0 GPIO 105/106 */
	i2c_bus_init();
	return 0;
}

/* ---- SM8250 APPS SMMU IFE Bypass Mapping ---- */
static int
cam_smmu_map_ife(void)
{
	if (g_smmu_ife_mapped)
		return 0;
	if (!g_smmu)
		g_smmu = ml_io_map(APPS_SMMU_PHYS, APPS_SMMU_SIZE);
	if (!g_smmu)
		return -1;
	uint32_t idr0 = mmio_rd(g_smmu + 0x20U);
	uint32_t idr1 = mmio_rd(g_smmu + 0x24U);
	unsigned nsmr = idr0 & 0xffU;
	unsigned ncb  = idr1 & 0xffU;
	uint32_t pagesz = (idr1 >> 31) ? 0x10000U : 0x1000U;
	uint32_t cbbase = (1U << (((idr1 >> 28) & 7U) + 1U)) * pagesz;

	uint64_t used[2] = { 0, 0 };
	int shared_cb = -1;
	for (unsigned i = 0; i < nsmr; i++) {
		uint32_t m = mmio_rd(g_smmu + 0x800U + 4U * i);
		uint32_t c = mmio_rd(g_smmu + 0xc00U + 4U * i);
		if (!(m >> 31))
			continue;
		if (((c >> 16) & 3U) == 0U)
			used[(c & 0xffU) / 64U] |= 1ULL << ((c & 0xffU) % 64U);
		uint32_t sid = m & 0x7fffU;
		if (sid == 0x40U || sid == 0x140U || sid == 0x1821U || sid == 0x1c00U)
			shared_cb = (int)(c & 0xffU);
	}
	if (shared_cb < 0) {
		for (unsigned c = 0; c < ncb; c++) {
			if (!(used[c / 64U] & (1ULL << (c % 64U))) &&
			    !(mmio_rd(g_smmu + cbbase + c * pagesz) & 1U) &&
			    mmio_rd(g_smmu + pagesz + 4U * c) == 0U) {
				shared_cb = (int)c;
				vm_offset_t cbv = g_smmu + cbbase + c * pagesz;
				mmio_wr(cbv + 0x00U, 0xe0U);
				mmio_wr(g_smmu + pagesz + 0x800U + 4U * c, 1U);
				mmio_wr(g_smmu + pagesz + 4U * c, 0x1f000U);
				break;
			}
		}
	}
	if (shared_cb < 0)
		return -2;

	/* SM8250 msm_cam_smmu_ife SIDs: 0x800/0x400, 0x801/0x400, 0x840/0x400, 0x841/0x400 */
	const uint32_t sids[4]  = { 0x800U, 0x801U, 0x840U, 0x841U };
	const uint32_t masks[4] = { 0x400U, 0x400U, 0x400U, 0x400U };
	for (int k = 0; k < 4; k++) {
		int found = -1, free_slot = -1;
		for (unsigned i = 0; i < nsmr; i++) {
			uint32_t m = mmio_rd(g_smmu + 0x800U + 4U * i);
			if (!(m >> 31)) {
				if (free_slot < 0)
					free_slot = (int)i;
				continue;
			}
			if (((sids[k] ^ (m & 0x7fffU)) & ~((m >> 16) & 0x7fffU) & 0x7fffU) == 0) {
				found = (int)i;
				break;
			}
		}
		if (found >= 0)
			continue;
		if (free_slot < 0)
			return -3;
		mmio_wr(g_smmu + 0xc00U + 4U * (uint32_t)free_slot, (uint32_t)shared_cb);
		mmio_wr(g_smmu + 0x800U + 4U * (uint32_t)free_slot,
		    (1U << 31) | (masks[k] << 16) | sids[k]);
	}
	g_smmu_ife_mapped = true;
	return shared_cb;
}

/* ---- CSIPHY v1.2.1 programming (2-phase 4-lane D-PHY & 3-phase 3-trio C-PHY) ---- */
static void
csiphy121_reset(vm_offset_t phy)
{
	mmio_wr(phy + 0x0814U, 0x00U); delay(5000);
	mmio_wr(phy + 0x0818U, 0x00U);
	mmio_wr(phy + 0x081cU, 0x00U);
	mmio_wr(phy + 0x0800U, 0x01U); delay(1000);
	mmio_wr(phy + 0x0800U, 0x00U);
}

static void
csiphy121_config_dphy4(vm_offset_t phy, uint32_t settle)
{
	csiphy121_reset(phy);
	/* Common 2-phase: DPHY_LANE_0..3 | DPHY_CLK_LN = BIT(0|2|4|6|7) = 0xd5 */
	mmio_wr(phy + 0x0814U, 0xd5U);
	mmio_wr(phy + 0x0818U, 0x01U);
	mmio_wr(phy + 0x081cU, 0x02U);
	mmio_wr(phy + 0x0800U, 0x03U); delay(1000);
	mmio_wr(phy + 0x0800U, 0x02U);

	/* Lane bases: L0=0x000/0x900, CLK=0x700/0xC80, L1=0x200/0xA00, L2=0x400/0xB00, L3=0x600/0xC00 */
	static const uint16_t d_base[5] = { 0x000, 0x700, 0x200, 0x400, 0x600 };
	static const uint16_t a_base[5] = { 0x900, 0xc80, 0xa00, 0xb00, 0xc00 };
	for (int i = 0; i < 5; i++) {
		uint32_t d = d_base[i], a = a_base[i];
		int is_clk = (i == 1);
		mmio_wr(phy + d + 0x30U, 0x00U);
		mmio_wr(phy + a + 0x00U, 0x05U);
		mmio_wr(phy + a + 0x08U, 0x10U);
		mmio_wr(phy + a + 0x04U, 0x00U);
		mmio_wr(phy + a + 0x04U, 0x07U);
		mmio_wr(phy + d + 0x04U, 0x0cU);
		mmio_wr(phy + d + 0x2cU, 0x01U);
		mmio_wr(phy + d + 0x34U, 0x07U);
		mmio_wr(phy + d + 0x10U, 0x02U);
		mmio_wr(phy + d + 0x1cU, 0x08U);
		mmio_wr(phy + d + 0x3cU, 0xb8U);
		mmio_wr(phy + d + 0x08U, settle & 0xffU);
		mmio_wr(phy + d + 0x00U, is_clk ? 0x80U : 0x8dU);
		if (is_clk)
			mmio_wr(phy + d + 0x0cU, 0xa5U);
		mmio_wr(phy + d + 0x38U, is_clk ? 0x1fU : 0xfeU);
		mmio_wr(phy + d + 0x14U, 0x60U);
		if (is_clk)
			mmio_wr(phy + d + 0x28U, 0x04U);
		mmio_wr(phy + 0x0800U, 0x02U);
		mmio_wr(phy + 0x0884U, 0x01U);
	}
}

static void
csiphy121_config_cphy3(vm_offset_t phy, uint32_t settle)
{
	csiphy121_reset(phy);
	/* Common 3-phase C-PHY: CPHY_LANE_0..2 = BIT(1|3|5) = 0x2a */
	mmio_wr(phy + 0x0814U, 0x2aU);
	mmio_wr(phy + 0x0818U, 0x01U);
	mmio_wr(phy + 0x081cU, 0x52U);
	mmio_wr(phy + 0x0800U, 0x03U); delay(1000);
	mmio_wr(phy + 0x0800U, 0x0eU);

	/* 3 trios: (0x100/0x980), (0x300/0xA80), (0x500/0xB80) */
	static const uint16_t d_base[3] = { 0x100, 0x300, 0x500 };
	static const uint16_t a_base[3] = { 0x980, 0xa80, 0xb80 };
	for (int i = 0; i < 3; i++) {
		uint32_t d = d_base[i], a = a_base[i];
		mmio_wr(phy + a + 0x10U, 0x00U);
		mmio_wr(phy + a + 0x14U, 0x00U);
		mmio_wr(phy + a + 0x18U, 0x00U);
		mmio_wr(phy + a + 0x10U, 0x08U);
		mmio_wr(phy + a + 0x14U, 0x08U);
		mmio_wr(phy + a + 0x18U, 0x1aU);
		mmio_wr(phy + a + 0x0cU, 0xafU); delay(1000);
		mmio_wr(phy + d + 0x5cU, 0x46U);
		mmio_wr(phy + d + 0x68U, 0xa0U);
		mmio_wr(phy + d + 0x04U, 0x06U);
		mmio_wr(phy + d + 0x0cU, settle & 0xffU);
		mmio_wr(phy + d + 0x08U, (settle >> 8) & 0xffU);
		mmio_wr(phy + d + 0x14U, 0x20U);
		mmio_wr(phy + d + 0x50U, 0x00U);
		mmio_wr(phy + d + 0x88U, 0x00U);
		mmio_wr(phy + d + 0x8cU, 0x7fU);
		mmio_wr(phy + d + 0x90U, 0x7fU);
		mmio_wr(phy + d + 0x18U, 0x3eU);
		mmio_wr(phy + d + 0x1cU, 0x41U);
		mmio_wr(phy + d + 0x20U, 0x41U);
		mmio_wr(phy + d + 0x24U, 0x7fU);
		mmio_wr(phy + d + 0x28U, 0x00U);
		mmio_wr(phy + d + 0x2cU, 0x00U);
		mmio_wr(phy + d + 0x60U, 0x02U);
		mmio_wr(phy + d + 0xccU, 0x41U);
		mmio_wr(phy + d + 0xdcU, 0x50U);
		mmio_wr(phy + a + 0x04U, 0x20U);
		mmio_wr(phy + a + 0x08U, 0x05U);
		mmio_wr(phy + a + 0x00U, 0x60U);
		mmio_wr(phy + a + 0x2cU, 0x35U);
		mmio_wr(phy + a + 0x30U, 0x01U);
		mmio_wr(phy + 0x0800U, 0x0eU);
		mmio_wr(phy + 0x0884U, 0x01U);
	}
}

/* ---- CSID-lite480 + IFE-lite480 (BUS VER3) pipeline ---- */
static void
cam_ensure_camss_mapped(void)
{
	cam_ensure_mapped();
	if (!g_csid)
		g_csid = ml_io_map(CSID_LITE0_PHYS, CSID_LITE0_SIZE);
	if (!g_ife)
		g_ife = ml_io_map(IFE_LITE0_PHYS, IFE_LITE0_SIZE);
	if (!g_csiphy0)
		g_csiphy0 = ml_io_map(CSIPHY0_PHYS, CSIPHY_SIZE);
	if (!g_csiphy1)
		g_csiphy1 = ml_io_map(CSIPHY1_PHYS, CSIPHY_SIZE);
	if (!g_csiphy2)
		g_csiphy2 = ml_io_map(CSIPHY2_PHYS, CSIPHY_SIZE);
	if (!g_csiphy3)
		g_csiphy3 = ml_io_map(CSIPHY3_PHYS, CSIPHY_SIZE);
	if (!g_csiphy4)
		g_csiphy4 = ml_io_map(CSIPHY4_PHYS, CSIPHY_SIZE);
	if (!g_dma)
		g_dma = ml_io_map_wcomb(CAM_DMA_PA, CAM_DMA_SIZE);
}

static int
csid_lite480_reset(void)
{
	mmio_wr(g_csid + CSID_CSI2_RX_IRQ_MASK, 0);
	for (unsigned r = 0; r < 4; r++)
		mmio_wr(g_csid + CSID_RDI0_IRQ_MASK + 0x10U * r, 0);
	mmio_wr(g_csid + CSID_TOP_IRQ_CLEAR, 1U);
	mmio_wr(g_csid + CSID_CSI2_RX_IRQ_CLEAR, 0xfffffffU);
	for (unsigned r = 0; r < 4; r++)
		mmio_wr(g_csid + CSID_RDI0_IRQ_CLEAR + 0x10U * r, 0x7fffU);
	mmio_wr(g_csid + CSID_IRQ_CMD, 1U);

	int ok = 1;
	for (unsigned hw = 0; hw < 2; hw++) {
		mmio_wr(g_csid + CSID_TOP_IRQ_CLEAR, 1U);
		mmio_wr(g_csid + CSID_IRQ_CMD, 1U);
		mmio_wr(g_csid + CSID_TOP_IRQ_MASK, 1U);
		mmio_wr(g_csid + CSID_IRQ_CMD, 1U);
		mmio_wr(g_csid + CSID_RST_STROBES, hw ? 0x1eU : 0x1U);
		int done = 0;
		for (int t = 0; t < 500; t++) {
			if (mmio_rd(g_csid + CSID_TOP_IRQ_STATUS) & 1U) {
				done = 1;
				break;
			}
			delay(10);
		}
		mmio_wr(g_csid + CSID_TOP_IRQ_CLEAR, 1U);
		mmio_wr(g_csid + CSID_IRQ_CMD, 1U);
		if (!done)
			ok = 0;
	}
	return ok ? 0 : -1;
}

static void
ife_lite480_setup_wm0(uint64_t dma_pa, uint32_t frame_bytes)
{
	/* Global reset IFE-lite0 */
	mmio_wr(g_ife + VFE_TOP_IRQ_CLEAR0, 0xffffffffU);
	mmio_wr(g_ife + VFE_TOP_IRQ_CLEAR1, 0xffffffffU);
	mmio_wr(g_ife + VFE_TOP_IRQ_CLEAR_CMD, 1U);
	mmio_wr(g_ife + VFE_GLOBAL_RESET_CMD, 0x3fffffU);
	for (int t = 0; t < 200; t++) {
		if (mmio_rd(g_ife + VFE_TOP_IRQ_STATUS0) & (1U << 31))
			break;
		delay(10);
	}
	mmio_wr(g_ife + VFE_TOP_IRQ_CLEAR0, 0xffffffffU);
	mmio_wr(g_ife + VFE_TOP_IRQ_CLEAR1, 0xffffffffU);
	mmio_wr(g_ife + VFE_TOP_IRQ_CLEAR_CMD, 1U);

	/* Clear bus IRQs & unmask WM0 done */
	mmio_wr(g_ife + VFE_BUS_IRQ_CLEAR0, 0xffffffffU);
	mmio_wr(g_ife + VFE_BUS_IRQ_CLEAR1, 0xffffffffU);
	mmio_wr(g_ife + VFE_BUS_IRQ_GLOBAL_CLEAR, 1U);
	mmio_wr(g_ife + VFE_BUS_IRQ_MASK0, 0xffffffffU);
	mmio_wr(g_ife + VFE_BUS_IRQ_MASK1, 0xffffffffU);

	/* Enable CAMIF RDI0 module */
	mmio_wr(g_ife + VFE_RDI0_MODULE_CFG, 1U);

	/* Configure BUS VER3 WM0 for MIPI RAW10 RDI (frame-based mode) */
	mmio_wr(g_ife + VFE_BUS_WM0_BURST_LIMIT, 0xfU);
	mmio_wr(g_ife + VFE_BUS_WM0_IMAGE_ADDR, (uint32_t)(dma_pa & 0xffffffffULL));
	mmio_wr(g_ife + VFE_BUS_WM0_FRAME_INCR, frame_bytes);
	mmio_wr(g_ife + VFE_BUS_WM0_IMAGE_CFG_0, 0x0000ffffU); /* height=0, width=0xffff (RDI default) */
	mmio_wr(g_ife + VFE_BUS_WM0_IMAGE_CFG_1, 0U);
	mmio_wr(g_ife + VFE_BUS_WM0_IMAGE_CFG_2, 0xffffU);     /* stride=0xffff (RDI default) */
	mmio_wr(g_ife + VFE_BUS_WM0_PACKER_CFG, 0U);           /* MIPI RAW10 plain */
	mmio_wr(g_ife + VFE_BUS_WM0_FRAMEDROP_PER, 0U);
	mmio_wr(g_ife + VFE_BUS_WM0_FRAMEDROP_PAT, 1U);
	mmio_wr(g_ife + VFE_BUS_WM0_CFG, (1U << 16) | 1U);     /* frame-based | enable */

	/* Latch via RUP */
	mmio_wr(g_ife + VFE_REG_UPDATE_CMD, 1U);
}

static void
ife_lite480_set_slot_addr(uint64_t dma_pa)
{
	mmio_wr(g_ife + VFE_BUS_WM0_IMAGE_ADDR, (uint32_t)(dma_pa & 0xffffffffULL));
	mmio_wr(g_ife + VFE_REG_UPDATE_CMD, 1U);
}

/* ---- Stage 1..3 Diagnostic Actions ---- */
static void
cam_do_inspect(void)
{
	cam_ensure_camss_mapped();
	int ap_wide  = spmi_find_apid(PPID_PM8150L_GPIO1_VANA_WIDE);
	int ap_front = spmi_find_apid(PPID_PM8150L_GPIO4_VANA_FRONT);
	int ap_rst0  = spmi_find_apid(PPID_PM8009_GPIO4_RESET_WIDE);
	uint32_t ahb = mmio_rd(g_gcc + GCC_CAMERA_AHB_CBCR);
	uint32_t gdsc = 0, csid_v = 0, ife_v = 0, bus_v = 0;
	if (cam_top_clocks_on() == 0) {
		gdsc   = mmio_rd(g_camcc + CAMCC_TITAN_TOP_GDSCR);
		csid_v = mmio_rd(g_csid + CSID_HW_VERSION);
		ife_v  = mmio_rd(g_ife + VFE_HW_VERSION);
		bus_v  = mmio_rd(g_ife + VFE_BUS_HW_VERSION);
	}
	snprintf(g_stats, sizeof(g_stats),
	    "inspect: gcc_ahb=0x%x gdsc=0x%x csid=0x%x ife=0x%x bus=0x%x spmi_apids(vanaW=%d vanaF=%d rstW=%d)",
	    ahb, gdsc, csid_v, ife_v, bus_v, ap_wide, ap_front, ap_rst0);
	printf("CMI_CAM: %s\n", g_stats);
}

static void
cam_do_probe_s5khmx(void)
{
	int prc = cam_power_up_s5khmx();
	char found[96] = "";
	size_t flen = 0;
	for (uint8_t a = 0x08; a <= 0x77; a++) {
		if (i2c_probe_addr(a) && flen + 6 < sizeof(found))
			flen += (size_t)snprintf(found + flen, sizeof(found) - flen, "%02x ", a);
	}
	int ap_w = spmi_find_apid(PPID_PM8150L_GPIO1_VANA_WIDE);
	int ap_r = spmi_find_apid(PPID_PM8009_GPIO4_RESET_WIDE);
	uint8_t st_r = 0xff, md_r = 0xff, vn_r = 0xff, ou_r = 0xff, en_r = 0xff;
	(void)spmi_obs_read(ap_r, 0x05U, &st_r);
	(void)spmi_obs_read(ap_r, 0x40U, &md_r);
	(void)spmi_obs_read(ap_r, 0x41U, &vn_r);
	(void)spmi_obs_read(ap_r, 0x44U, &ou_r);
	(void)spmi_obs_read(ap_r, 0x46U, &en_r);
	uint16_t id = 0, rev = 0, id3d = 0;
	int r0 = i2c_read16_reg16(S5KHMX_I2C_ADDR, 0x0000U, &id);
	int r1 = i2c_read16_reg16(S5KHMX_I2C_ADDR, 0x0002U, &rev);
	int r3d = i2c_read16_reg16(0x3dU, 0x0000U, &id3d);
	int af_ack = i2c_probe_addr(AK7377_I2C_ADDR);
	int af_mv  = af_ack ? ak7377_wake_and_move(320U) : -1;
	cam_power_down_all();
	snprintf(g_stats, sizeof(g_stats),
	    "probe_s5khmx: pwr=%d scan=[%s] r0=%d id=0x%04x r3d=%d id3d=0x%04x ak7377=%d mv=%d rstW(ap=%d st=%#x md=%#x vn=%#x ou=%#x en=%#x) vanaAp=%d",
	    prc, found, r0, id, r3d, id3d, af_ack, af_mv, ap_r, st_r, md_r, vn_r, ou_r, en_r, ap_w);
	printf("CMI_CAM: %s\n", g_stats);
}

static void
cam_do_probe_s5k3t2(void)
{
	int prc = cam_power_up_s5k3t2();
	char found[96] = "";
	size_t flen = 0;
	for (uint8_t a = 0x08; a <= 0x77; a++) {
		if (i2c_probe_addr(a) && flen + 6 < sizeof(found))
			flen += (size_t)snprintf(found + flen, sizeof(found) - flen, "%02x ", a);
	}
	uint16_t id = 0, rev = 0;
	int r0 = i2c_read16_reg16(S5K3T2_I2C_ADDR, 0x0000U, &id);
	int r1 = i2c_read16_reg16(S5K3T2_I2C_ADDR, 0x0002U, &rev);
	cam_power_down_all();
	snprintf(g_stats, sizeof(g_stats),
	    "probe_s5k3t2: pwr=%d scan=[%s] r0=%d id=0x%04x(exp 0x3142) r1=%d rev=0x%04x",
	    prc, found, r0, id, r1, rev);
	printf("CMI_CAM: %s\n", g_stats);
}

static void
cam_do_tpg_dma(void)
{
	cam_ensure_camss_mapped();
	if (cam_top_clocks_on() != 0) {
		snprintf(g_stats, sizeof(g_stats), "tpg_dma: cam_top_clocks_on failed");
		return;
	}
	int cb = cam_smmu_map_ife();
	if (cb < 0) {
		snprintf(g_stats, sizeof(g_stats), "tpg_dma: smmu_map_ife failed rc=%d", cb);
		return;
	}

	const uint32_t w = 640U, h = 480U, stride = 800U, fb = stride * h;
	memset((void *)g_dma, 0xA5, fb);
	__asm__ volatile("dsb sy" ::: "memory");

	int rst_rc = csid_lite480_reset();
	/* Configure CSID RX + TPG (640x480 RAW10 color bars, matching Polaris verified cfg) */
	const uint32_t vc = 0xaU, dt = 0x2bU;
	uint32_t cfg0 = (vc << 22) | (dt << 16) | (0xfU << 12) | (1U << 2) | 3U;
	mmio_wr(g_csid + CSID_CSI2_RX_CFG0, 3U | (0x3210U << 4));
	mmio_wr(g_csid + CSID_CSI2_RX_CFG1, (1U << 6) | 1U);
	mmio_wr(g_csid + CSID_TPG_VC_CFG0, (1U << 10) | vc);
	mmio_wr(g_csid + CSID_TPG_VC_CFG1, (0x3ffU << 12) | 0x740U);
	mmio_wr(g_csid + CSID_TPG_LFSR_SEED, 0x12345678U);
	mmio_wr(g_csid + CSID_TPG_DT0_CFG0, (w << 16) | h);
	mmio_wr(g_csid + CSID_TPG_DT0_CFG1, dt);
	mmio_wr(g_csid + CSID_TPG_DT0_CFG2, ((3U - 1U) << 16) | 0x8U);
	mmio_wr(g_csid + CSID_TPG_COLOR_BARS, 1U << 5);
	mmio_wr(g_csid + 0x648U, 0U); /* CSID_TPG_COMMON_GEN_CFG */

	mmio_wr(g_csid + CSID_RDI0_CFG0, cfg0);
	mmio_wr(g_csid + CSID_RDI0_CFG1, 2U); /* byte_cntr_en */
	mmio_wr(g_csid + CSID_RDI0_FRM_DROP_PER, 1U);
	mmio_wr(g_csid + CSID_RDI0_FRM_DROP_PAT, 0U);
	mmio_wr(g_csid + CSID_RDI0_IRQ_SUB_PER, 1U);
	mmio_wr(g_csid + CSID_RDI0_IRQ_SUB_PAT, 0U);
	mmio_wr(g_csid + CSID_RDI0_PIX_DROP_PAT, 0U);
	mmio_wr(g_csid + CSID_RDI0_PIX_DROP_PER, 1U);
	mmio_wr(g_csid + CSID_RDI0_LINE_DROP_PAT, 0U);
	mmio_wr(g_csid + CSID_RDI0_LINE_DROP_PER, 1U);
	mmio_wr(g_csid + CSID_RDI0_CTRL, 0U);
	mmio_wr(g_csid + CSID_RDI0_CFG0, cfg0 | (1U << 31));
	mmio_wr(g_csid + CSID_RDI0_CTRL, 1U);
	mmio_wr(g_csid + CSID_RDI0_IRQ_MASK, 0x7eU);

	ife_lite480_setup_wm0(CAM_DMA_PA, fb);

	/* Start TPG */
	mmio_wr(g_csid + CSID_TPG_CTRL, (4U << 20) | (0x80U << 8) | (3U << 4) | 7U);

	delay(150000);
	uint32_t pkts  = mmio_rd(g_csid + CSID_CSI2_RX_PKTS);
	uint32_t rdi_s = mmio_rd(g_csid + CSID_RDI0_IRQ_STATUS);
	uint32_t bp    = mmio_rd(g_csid + CSID_RDI0_BYTES_PING);
	uint32_t bq    = mmio_rd(g_csid + CSID_RDI0_BYTES_PONG);
	uint32_t bus_s0 = mmio_rd(g_ife + VFE_BUS_IRQ_STATUS0);
	uint32_t bus_s1 = mmio_rd(g_ife + VFE_BUS_IRQ_STATUS1);
	uint32_t addr_s = mmio_rd(g_ife + VFE_BUS_WM0_ADDR_STATUS0);
	mmio_wr(g_csid + CSID_TPG_CTRL, 0U);
	mmio_wr(g_csid + CSID_RDI0_CTRL, 0U);
	mmio_wr(g_ife + VFE_BUS_WM0_CFG, 0U);

	const volatile uint8_t *buf = (const volatile uint8_t *)g_dma;
	uint32_t non_a5 = 0;
	for (uint32_t i = 0; i < 4096; i++)
		if (buf[i] != 0xA5U)
			non_a5++;

	snprintf(g_stats, sizeof(g_stats),
	    "tpg_dma: cb=%d rst=%d pkts=%u rdi_irq=0x%x bp=%u bq=%u bus=0x%x/0x%x wm_addr=0x%x nonA5=%u/4096 b0..3=%02x%02x%02x%02x",
	    cb, rst_rc, pkts, rdi_s, bp, bq, bus_s0, bus_s1, addr_s, non_a5,
	    buf[0], buf[1], buf[2], buf[3]);
	printf("CMI_CAM: %s\n", g_stats);
}

/* ---- Live hardware stream start/stop (for both sysctl test and /dev/redwood-camera) ---- */
static inline uint32_t cam_cur_w(uint32_t s) {
	switch (s) {
	case 1U: return S5KHMX_W;
	case 2U: return S5K3T2_W;
	case 3U: return IMX350_W;
	case 4U: return S5K2L7_W;
	case 5U: return OV08A10_W;
	default: return S5KHMX_W;
	}
}
static inline uint32_t cam_cur_h(uint32_t s) {
	switch (s) {
	case 1U: return S5KHMX_H;
	case 2U: return S5K3T2_H;
	case 3U: return IMX350_H;
	case 4U: return S5K2L7_H;
	case 5U: return OV08A10_H;
	default: return S5KHMX_H;
	}
}
static inline uint32_t cam_cur_stride(uint32_t s) {
	switch (s) {
	case 1U: return S5KHMX_STRIDE;
	case 2U: return S5K3T2_STRIDE;
	case 3U: return IMX350_STRIDE;
	case 4U: return S5K2L7_STRIDE;
	case 5U: return OV08A10_STRIDE;
	default: return S5KHMX_STRIDE;
	}
}
static inline uint32_t cam_cur_vts(uint32_t s) {
	switch (s) {
	case 1U: return S5KHMX_VTS;
	case 2U: return S5K3T2_VTS;
	case 3U: return IMX350_VTS;
	case 4U: return S5K2L7_VTS;
	case 5U: return OV08A10_VTS;
	default: return S5KHMX_VTS;
	}
}
static inline uint32_t cam_cur_line_ns(uint32_t s) {
	switch (s) {
	case 1U: return S5KHMX_LINE_NS;
	case 2U: return S5K3T2_LINE_NS;
	case 3U: return IMX350_LINE_NS;
	case 4U: return S5K2L7_LINE_NS;
	case 5U: return OV08A10_LINE_NS;
	default: return S5KHMX_LINE_NS;
	}
}
static inline uint32_t cam_cur_bayer(uint32_t s) {
	switch (s) {
	case 1U: return S5KHMX_BAYER;
	case 2U: return S5K3T2_BAYER;
	case 3U: return IMX350_BAYER;
	case 4U: return S5K2L7_BAYER;
	case 5U: return OV08A10_BAYER;
	default: return S5KHMX_BAYER;
	}
}
static inline int cam_cur_bus(uint32_t s) {
	switch (s) {
	case 1U: return 0; /* CCI0-M0: S5KHMX */
	case 2U: return 1; /* CCI1-M0: S5K3T2 */
	case 3U: return 3; /* CCI1-M1: IMX350 (cam-sensor@3) */
	case 4U: return 2; /* CCI0-M1: S5K2L7 (cam-sensor@1) */
	case 5U: return 1; /* CCI1-M0: OV08A10 (cam-sensor@4) */
	default: return 0;
	}
}
static inline uint8_t cam_cur_addr(uint32_t s) {
	return (s >= 1U && s <= 5U) ? g_dyn_addr[s] : S5KHMX_I2C_ADDR;
}

static int
cam_hw_start(uint32_t sensor)
{
	cam_ensure_camss_mapped();
	if (cam_smmu_map_ife() < 0)
		return -1;

	int prc = -1;
	switch (sensor) {
	case 1U: prc = cam_power_up_s5khmx(); break;
	case 2U: prc = cam_power_up_s5k3t2(); break;
	case 3U: prc = cam_power_up_imx350(); break;
	case 4U: prc = cam_power_up_s5k2l7(); break;
	case 5U: prc = cam_power_up_ov08a10(); break;
	default: return -2;
	}
	if (prc != 0)
		return -2;

	/* Enable CSIPHY clocks at 200 MHz (PLL0_OUT_EVEN=600MHz, div3 -> hid=5) to match settle=19 */
	uint32_t phy_sel = 0;
	vm_offset_t phy_va = g_csiphy0;
	switch (sensor) {
	case 1U:
		cam_rcg_set(CAMCC_CSI0PHYTIMER_CMD, CAMCC_CSI0PHYTIMER_CFG, 2U, 5U);
		(void)cam_cbcr_on(g_camcc, CAMCC_CSI0PHYTIMER_CBCR);
		(void)cam_cbcr_on(g_camcc, CAMCC_CSIPHY0_CBCR);
		phy_sel = 0; phy_va = g_csiphy0;
		break;
	case 2U:
		cam_rcg_set(CAMCC_CSI4PHYTIMER_CMD, CAMCC_CSI4PHYTIMER_CFG, 2U, 5U);
		(void)cam_cbcr_on(g_camcc, CAMCC_CSI4PHYTIMER_CBCR);
		(void)cam_cbcr_on(g_camcc, CAMCC_CSIPHY4_CBCR);
		phy_sel = 4; phy_va = g_csiphy4;
		break;
	case 3U: /* IMX350 = cam-sensor@3 -> CSIPHY2 */
		cam_rcg_set(CAMCC_CSI2PHYTIMER_CMD, CAMCC_CSI2PHYTIMER_CFG, 2U, 5U);
		(void)cam_cbcr_on(g_camcc, CAMCC_CSI2PHYTIMER_CBCR);
		(void)cam_cbcr_on(g_camcc, CAMCC_CSIPHY2_CBCR);
		phy_sel = 2; phy_va = g_csiphy2;
		break;
	case 4U: /* S5K2L7 = cam-sensor@1 -> CSIPHY3 */
		cam_rcg_set(CAMCC_CSI3PHYTIMER_CMD, CAMCC_CSI3PHYTIMER_CFG, 2U, 5U);
		(void)cam_cbcr_on(g_camcc, CAMCC_CSI3PHYTIMER_CBCR);
		(void)cam_cbcr_on(g_camcc, CAMCC_CSIPHY3_CBCR);
		phy_sel = 3; phy_va = g_csiphy3;
		break;
	case 5U:
		cam_rcg_set(CAMCC_CSI1PHYTIMER_CMD, CAMCC_CSI1PHYTIMER_CFG, 2U, 5U);
		(void)cam_cbcr_on(g_camcc, CAMCC_CSI1PHYTIMER_CBCR);
		(void)cam_cbcr_on(g_camcc, CAMCC_CSIPHY1_CBCR);
		phy_sel = 1; phy_va = g_csiphy1;
		break;
	}

	/* Verify Chip ID before programming (auto-scan I2C bus for sensor 3..5 if default addr misses) */
	uint8_t s_addr = cam_cur_addr(sensor);
	uint16_t id_reg = (sensor == 3U) ? 0x0016U : ((sensor == 5U) ? 0x300bU : 0x0000U);
	uint16_t exp_id = (sensor == 1U) ? 0x1ad0U : (sensor == 2U) ? 0x3142U :
	                  (sensor == 3U) ? 0x0350U : (sensor == 4U) ? 0x20c7U : 0x0841U;
	uint16_t id = 0;
	g_last_scan_addr = 0;
	g_last_bad_id = 0;
	int rrc = i2c_read16_reg16(s_addr, id_reg, &id);
	if ((rrc != 0 || id != exp_id) && sensor >= 3U && sensor <= 5U) {
		for (uint8_t a = 0x08U; a <= 0x77U; a++) {
			if (!i2c_probe_addr(a))
				continue;
			if (!g_last_scan_addr)
				g_last_scan_addr = a;
			uint16_t tid = 0;
			if (i2c_read16_reg16(a, id_reg, &tid) == 0 && tid == exp_id) {
				s_addr = a;
				g_dyn_addr[sensor] = a;
				id = tid;
				rrc = 0;
				printf("CMI_CAM: auto-discovered sensor=%u at 7b=0x%02x id=0x%04x\n", sensor, a, id);
				break;
			}
		}
	}
	if (rrc != 0) {
		printf("CMI_CAM: hw_start sensor=%u i2c read id_reg=0x%04x failed (addr=0x%02x scan=0x%02x)\n",
		    sensor, id_reg, s_addr, g_last_scan_addr);
		return -3;
	}
	if (id != exp_id) {
		g_last_bad_id = id;
		printf("CMI_CAM: sensor=%u bad id=0x%04x (exp 0x%04x) at 0x%02x\n", sensor, id, exp_id, s_addr);
		return -(3 + (int)sensor);
	}

	/* Configure CSIPHY v1.2.1 */
	if (sensor == 1U)
		csiphy121_config_cphy3(phy_va, 19U);
	else
		csiphy121_config_dphy4(phy_va, 19U);

	/* Configure CSID-lite480 */
	(void)csid_lite480_reset();
	uint32_t rx_cfg0;
	if (sensor == 1U) {
		/* 3-trio C-PHY on CSIPHY0: lane_num-1=2, lane_cfg=0x3210, phy_sel=0<<20, cphy=1<<24 */
		rx_cfg0 = 2U | (0x3210U << 4) | (phy_sel << 20) | (1U << 24);
	} else {
		/* 4-lane D-PHY: lane_num-1=3, lane_cfg=0x3210, phy_sel<<20, dphy=0<<24 */
		rx_cfg0 = 3U | (0x3210U << 4) | (phy_sel << 20) | (0U << 24);
	}
	mmio_wr(g_csid + CSID_CSI2_RX_CFG0, rx_cfg0);
	mmio_wr(g_csid + CSID_CSI2_RX_CFG1, (1U << 6) | 1U);

	/* RDI0: VC=0, DT=0x2b (RAW10), decode_fmt=0xf (no decode/plain MIPI), byte_cntr_en=2 */
	uint32_t rdi_cfg0 = (0U << 22) | (0x2bU << 16) | (0xfU << 12) | (1U << 2) | 3U;
	mmio_wr(g_csid + CSID_RDI0_CFG0, rdi_cfg0);
	mmio_wr(g_csid + CSID_RDI0_CFG1, 2U);
	mmio_wr(g_csid + CSID_RDI0_FRM_DROP_PER, 1U);
	mmio_wr(g_csid + CSID_RDI0_FRM_DROP_PAT, 0U);
	mmio_wr(g_csid + CSID_RDI0_IRQ_SUB_PER, 1U);
	mmio_wr(g_csid + CSID_RDI0_IRQ_SUB_PAT, 0U);
	mmio_wr(g_csid + CSID_RDI0_PIX_DROP_PAT, 0U);
	mmio_wr(g_csid + CSID_RDI0_PIX_DROP_PER, 1U);
	mmio_wr(g_csid + CSID_RDI0_LINE_DROP_PAT, 0U);
	mmio_wr(g_csid + CSID_RDI0_LINE_DROP_PER, 1U);
	mmio_wr(g_csid + CSID_RDI0_CTRL, 0U);
	mmio_wr(g_csid + CSID_RDI0_CFG0, rdi_cfg0 | (1U << 31));
	mmio_wr(g_csid + CSID_RDI0_IRQ_MASK, 0x7eU);

	uint32_t fb = cam_cur_stride(sensor) * cam_cur_h(sensor);
	g_write_slot = 0;
	g_ready_slot = -1;
	g_seq = 0;
	g_last_frame_bytes = fb;
	ife_lite480_setup_wm0(CAM_DMA_PA, fb);
	mmio_wr(g_csid + CSID_RDI0_CTRL, 1U);

	/* Program sensor init + mode + stream ON */
	int i2c_errs = 0;
	if (sensor == 1U) {
		i2c_errs += sensor_write_table(S5KHMX_I2C_ADDR, s5khmx_init_regs,
		    sizeof(s5khmx_init_regs) / sizeof(s5khmx_init_regs[0]));
		i2c_errs += sensor_write_table(S5KHMX_I2C_ADDR, s5khmx_3008x2256_regs,
		    sizeof(s5khmx_3008x2256_regs) / sizeof(s5khmx_3008x2256_regs[0]));
		(void)ak7377_wake_and_move(g_focus_pos);
		(void)i2c_write_reg16(S5KHMX_I2C_ADDR, 0x0100U, 0x0100U, 2U);
	} else if (sensor == 2U) {
		i2c_errs += sensor_write_table(S5K3T2_I2C_ADDR, s5k3t2_init_regs,
		    sizeof(s5k3t2_init_regs) / sizeof(s5k3t2_init_regs[0]));
		i2c_errs += sensor_write_table(S5K3T2_I2C_ADDR, s5k3t2_2592x1940_regs,
		    sizeof(s5k3t2_2592x1940_regs) / sizeof(s5k3t2_2592x1940_regs[0]));
		(void)i2c_write_reg16(S5K3T2_I2C_ADDR, 0x0100U, 0x0100U, 2U);
	} else if (sensor == 3U) {
		i2c_errs += sensor_write_table(s_addr, imx350_init_regs,
		    sizeof(imx350_init_regs) / sizeof(imx350_init_regs[0]));
		i2c_errs += sensor_write_table(s_addr, imx350_mode_regs,
		    sizeof(imx350_mode_regs) / sizeof(imx350_mode_regs[0]));
		(void)i2c_write_reg16(s_addr, 0x0100U, 0x01U, 1U);
	} else if (sensor == 4U) {
		i2c_errs += sensor_write_table(s_addr, s5k2l7_init_regs,
		    sizeof(s5k2l7_init_regs) / sizeof(s5k2l7_init_regs[0]));
		i2c_errs += sensor_write_table(s_addr, s5k2l7_mode_regs,
		    sizeof(s5k2l7_mode_regs) / sizeof(s5k2l7_mode_regs[0]));
		/* Wake S5K2L7 AK7377 AF actuator (0x0f = 0x1e>>1 on CCI0-M1) */
		if (ak7377_wake_and_move_addr(AK7377_S5K2L7_ADDR, g_focus_pos) != 0)
			(void)ak7377_wake_and_move_addr(AK7377_I2C_ADDR, g_focus_pos);
		(void)i2c_write_reg16(s_addr, 0x0100U, 0x0100U, 2U);
	} else if (sensor == 5U) {
		i2c_errs += sensor_write_table(s_addr, ov08a10_init_regs,
		    sizeof(ov08a10_init_regs) / sizeof(ov08a10_init_regs[0]));
		i2c_errs += sensor_write_table(s_addr, ov08a10_mode_regs,
		    sizeof(ov08a10_mode_regs) / sizeof(ov08a10_mode_regs[0]));
		(void)i2c_write_reg16(s_addr, 0x0100U, 0x01U, 1U);
	}
	printf("CMI_CAM: hw_start sensor=%u id=0x%04x i2c_errs=%d fb=%u\n", sensor, id, i2c_errs, fb);

	g_streaming_sensor = sensor;
	g_streaming = true;
	return 0;
}

static void
cam_hw_stop(void)
{
	if (!g_streaming)
		return;
	g_stopping = true;
	g_streaming = false;
	uint8_t s_addr = cam_cur_addr(g_streaming_sensor);
	i2c_select_bus(cam_cur_bus(g_streaming_sensor));
	uint8_t st_dt = (g_streaming_sensor == 3U || g_streaming_sensor == 5U) ? 1U : 2U;
	(void)i2c_write_reg16(s_addr, 0x0100U, 0x0000U, st_dt);
	delay(5000);
	if (g_csid)
		mmio_wr(g_csid + CSID_RDI0_CTRL, 0U);
	if (g_ife)
		mmio_wr(g_ife + VFE_BUS_WM0_CFG, 0U);
	if (g_streaming_sensor == 1U && g_csiphy0) csiphy121_reset(g_csiphy0);
	else if (g_streaming_sensor == 2U && g_csiphy4) csiphy121_reset(g_csiphy4);
	else if (g_streaming_sensor == 3U && g_csiphy2) csiphy121_reset(g_csiphy2);
	else if (g_streaming_sensor == 4U && g_csiphy3) csiphy121_reset(g_csiphy3);
	else if (g_streaming_sensor == 5U && g_csiphy1) csiphy121_reset(g_csiphy1);
	/* NEVER collapse CAMCC_TITAN_TOP_GDSCR! */
	cam_power_down_all();
	g_streaming_sensor = 0;
	g_ready_slot = -1;
	g_stopping = false;
}

static int
cam_capture_one_frame(uint32_t timeout_ms)
{
	if (!g_streaming)
		return -1;
	uint32_t slot = (uint32_t)g_write_slot;

	/* Poll strictly for VFE BUS VER3 WM0 BUF_DONE (BUS_IRQ_STATUS1 bit 0).
	 * WM0 was already armed for `slot` in cam_hw_start() or at the end of the
	 * previous frame, so hardware DMA overlaps userland ISP! */
	for (uint32_t t = 0; t < timeout_ms * 10U; t++) {
		if (!g_streaming || g_stopping)
			return -2;
		uint32_t bus_st1 = mmio_rd(g_ife + VFE_BUS_IRQ_STATUS1);
		if (bus_st1 & 1U) {
			__asm__ volatile("dsb sy" ::: "memory");
			g_ready_slot = (int)slot;
			uint32_t next_slot = (g_last_frame_bytes > CAM_SLOT_SIZE) ? 0U : (slot ^ 1U);
			g_write_slot = (int)next_slot;
			g_seq++;
			g_last_time = mach_absolute_time();

			/* Immediately clear IRQ and pre-arm WM0 for next_slot so DMA
			 * overlaps copyout + userland ISP. */
			mmio_wr(g_csid + CSID_RDI0_IRQ_CLEAR, 0x7fffU);
			mmio_wr(g_csid + CSID_IRQ_CMD, 1U);
			mmio_wr(g_ife + VFE_BUS_IRQ_CLEAR0, 0xffffffffU);
			mmio_wr(g_ife + VFE_BUS_IRQ_CLEAR1, 0xffffffffU);
			mmio_wr(g_ife + VFE_BUS_IRQ_GLOBAL_CLEAR, 1U);
			ife_lite480_set_slot_addr(CAM_DMA_PA + (uint64_t)next_slot * CAM_SLOT_SIZE);
			return 0;
		}
		delay(100);
	}
	return -3;
}

static void
cam_do_capture_test(uint32_t sensor)
{
	cam_hw_stop();
	uint32_t fb = cam_cur_stride(sensor) * cam_cur_h(sensor);
	cam_ensure_camss_mapped();
	memset((void *)g_dma, 0xA5, 65536);
	__asm__ volatile("dsb sy" ::: "memory");

	int src = cam_hw_start(sensor);
	int crc = -99;
	uint32_t pkts = 0, ecc = 0, crc_e = 0, rdi_s = 0, bp = 0, bq = 0, bus0 = 0, bus1 = 0;
	if (src == 0) {
		crc = cam_capture_one_frame(600);
		pkts  = mmio_rd(g_csid + CSID_CSI2_RX_PKTS);
		ecc   = mmio_rd(g_csid + CSID_CSI2_RX_ECC);
		crc_e = mmio_rd(g_csid + CSID_CSI2_RX_CRC);
		rdi_s = mmio_rd(g_csid + CSID_RDI0_IRQ_STATUS);
		bp    = mmio_rd(g_csid + CSID_RDI0_BYTES_PING);
		bq    = mmio_rd(g_csid + CSID_RDI0_BYTES_PONG);
		bus0  = mmio_rd(g_ife + VFE_BUS_IRQ_STATUS0);
		bus1  = mmio_rd(g_ife + VFE_BUS_IRQ_STATUS1);
	}
	cam_hw_stop();

	const volatile uint8_t *buf = (const volatile uint8_t *)g_dma;
	uint32_t non_a5 = 0;
	uint64_t sum = 0;
	for (uint32_t i = 0; i < 4096; i++) {
		uint8_t b = buf[i];
		if (b != 0xA5U)
			non_a5++;
		sum += b;
	}
	snprintf(g_stats, sizeof(g_stats),
	    "cap_s%u: start=%d cap=%d pkts=%u ecc=%u crc=%u rdi=0x%x bp=%u bq=%u bus=0x%x/0x%x nonA5=%u/4096 avg=%u fb=%u b0..3=%02x%02x%02x%02x",
	    sensor, src, crc, pkts, ecc, crc_e, rdi_s, bp, bq, bus0, bus1, non_a5,
	    (uint32_t)(sum / 4096U), fb, buf[0], buf[1], buf[2], buf[3]);
	printf("CMI_CAM: %s\n", g_stats);
}

/* ---- /dev/redwood-camera Character Device ---- */
static int g_dev_open_cnt;

static void
cam_fill_frame_hdr(struct redwood_camera_frame *hdr, uint32_t sensor)
{
	bzero(hdr, sizeof(*hdr));
	memcpy(hdr->magic, REDWOOD_CAMERA_MAGIC, 8);
	hdr->header_bytes    = (uint32_t)sizeof(*hdr);
	hdr->width           = cam_cur_w(sensor);
	hdr->height          = cam_cur_h(sensor);
	hdr->stride          = cam_cur_stride(sensor);
	hdr->format          = 1U; /* MIPI RAW10 */
	hdr->bayer           = cam_cur_bayer(sensor);
	hdr->black           = 64U;
	hdr->sequence        = g_seq;
	hdr->time            = g_last_time ? g_last_time : mach_absolute_time();
	hdr->exposure_lines  = g_exp_lines;
	hdr->line_ns         = cam_cur_line_ns(sensor);
	hdr->gain            = g_gain_val;
	hdr->gain_unity      = 256U;
	hdr->gain_max        = 4096U; /* 16x analog gain */
	hdr->frame_lines     = cam_cur_vts(sensor);
	hdr->frame_lines_min = cam_cur_vts(sensor);
	hdr->frame_lines_max = 65534U;
	hdr->margin          = 16U;
	hdr->sensor          = sensor;
	hdr->focus           = (sensor == 1U || sensor == 4U) ? g_focus_pos : REDWOOD_CAMERA_NO_FOCUS;
}

static int
rwcam_open(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p __unused)
{
	g_dev_open_cnt++;
	return 0;
}

static int
rwcam_close(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p __unused)
{
	if (g_dev_open_cnt > 0)
		g_dev_open_cnt--;
	if (g_dev_open_cnt == 0)
		cam_hw_stop();
	return 0;
}

static int
rwcam_read(dev_t dev __unused, struct uio *uio, int ioflag __unused)
{
	user_ssize_t resid = uio_resid(uio);
	uint32_t s = g_active_sensor;
	struct redwood_camera_frame hdr;

	if (resid < (user_ssize_t)sizeof(hdr))
		return EINVAL;
	if (resid == (user_ssize_t)sizeof(hdr)) {
		cam_fill_frame_hdr(&hdr, s);
		return uiomove((caddr_t)&hdr, (int)sizeof(hdr), uio);
	}
	if (!g_streaming || g_streaming_sensor != s) {
		cam_hw_stop();
		if (cam_hw_start(s) != 0)
			return EIO;
	}
	if (g_ready_slot < 0) {
		if (cam_capture_one_frame(500) != 0)
			return ETIMEDOUT;
	}
	int slot = g_ready_slot;
	g_ready_slot = -1;
	cam_fill_frame_hdr(&hdr, s);
	int err = uiomove((caddr_t)&hdr, (int)sizeof(hdr), uio);
	if (err)
		return err;
	uint32_t fb = hdr.stride * hdr.height;
	if ((user_ssize_t)fb > uio_resid(uio))
		fb = (uint32_t)uio_resid(uio);
	return uiomove((caddr_t)(g_dma + (vm_offset_t)slot * CAM_SLOT_SIZE), (int)fb, uio);
}

static int
rwcam_write(dev_t dev __unused, struct uio *uio, int ioflag __unused)
{
	struct redwood_camera_command cmd;
	if (uio_resid(uio) < (user_ssize_t)sizeof(cmd))
		return EINVAL;
	int err = uiomove((caddr_t)&cmd, (int)sizeof(cmd), uio);
	if (err)
		return err;
	switch (cmd.command) {
	case REDWOOD_CAMERA_SENSOR:
		if (cmd.a >= 1U && cmd.a <= 5U) {
			if (g_active_sensor != cmd.a) {
				cam_hw_stop();
				g_active_sensor = cmd.a;
			}
			return 0;
		}
		return ENODEV;
	case REDWOOD_CAMERA_EXPOSURE:
		g_exp_lines = cmd.a ? cmd.a : 100U;
		g_gain_val  = cmd.b ? cmd.b : 256U;
		if (g_streaming) {
			uint32_t vts = cmd.c ? cmd.c : cam_cur_vts(g_streaming_sensor);
			if (vts < g_exp_lines + 16U)
				vts = g_exp_lines + 16U;
			uint8_t s_addr = cam_cur_addr(g_streaming_sensor);
			i2c_select_bus(cam_cur_bus(g_streaming_sensor));
			if (g_streaming_sensor == 3U) {
				/* Sony IMX350: group hold 0x0104, VTS 0x0340, exp 0x0202, again 0x0204 = 1024 - 1024*256/gain */
				uint32_t g = g_gain_val < 256U ? 256U : g_gain_val;
				uint32_t imx_g = 1024U - (1024U * 256U) / g;
				if (imx_g > 978U) imx_g = 978U;
				(void)i2c_write_reg16(s_addr, 0x0104U, 0x01U, 1U);
				(void)i2c_write_reg16(s_addr, 0x0340U, (uint16_t)vts, 2U);
				(void)i2c_write_reg16(s_addr, 0x0202U, (uint16_t)g_exp_lines, 2U);
				(void)i2c_write_reg16(s_addr, 0x0204U, (uint16_t)imx_g, 2U);
				(void)i2c_write_reg16(s_addr, 0x0104U, 0x00U, 1U);
			} else if (g_streaming_sensor == 5U) {
				/* OmniVision OV08A10: VTS 0x380e, exp 0x3501..0x3502, gain 0x3508..0x3509 (0x80 = 1x) */
				uint32_t ov_g = (g_gain_val * 128U) / 256U;
				if (ov_g < 0x80U) ov_g = 0x80U;
				if (ov_g > 0x7c0U) ov_g = 0x7c0U;
				(void)i2c_write_reg16(s_addr, 0x380eU, (uint16_t)vts, 2U);
				(void)i2c_write_reg16(s_addr, 0x3501U, (uint16_t)(g_exp_lines & 0xffffU), 2U);
				(void)i2c_write_reg16(s_addr, 0x3508U, (uint16_t)ov_g, 2U);
			} else {
				/* Samsung S5K (S5KHMX / S5K3T2 / S5K2L7): 0x0020 = 1x */
				uint16_t s5k_gain = (uint16_t)((g_gain_val * 32U) / 256U);
				if (s5k_gain < 32U)
					s5k_gain = 32U;
				(void)i2c_write_reg16(s_addr, 0x0104U, 0x01U, 1U);
				(void)i2c_write_reg16(s_addr, 0x0340U, (uint16_t)vts, 2U);
				(void)i2c_write_reg16(s_addr, 0x0202U, (uint16_t)g_exp_lines, 2U);
				(void)i2c_write_reg16(s_addr, 0x0204U, s5k_gain, 2U);
				(void)i2c_write_reg16(s_addr, 0x0104U, 0x00U, 1U);
			}
		}
		return 0;
	case REDWOOD_CAMERA_FOCUS:
		if (g_active_sensor != 1U && g_active_sensor != 4U)
			return ENOTSUP;
		g_focus_pos = cmd.a > 1023U ? 1023U : cmd.a;
		if (g_streaming && (g_streaming_sensor == 1U || g_streaming_sensor == 4U)) {
			i2c_select_bus(cam_cur_bus(g_streaming_sensor));
			uint8_t af_addr = (g_streaming_sensor == 4U) ? AK7377_S5K2L7_ADDR : AK7377_I2C_ADDR;
			(void)ak7377_move_addr(af_addr, g_focus_pos);
		}
		return 0;
	default:
		return 0;
	}
}

static uint32_t g_sec_diag_s3, g_sec_diag_s4, g_sec_diag_s5;
static bool g_sec_diag_done;

static uint32_t
cam_diag_scan4(void)
{
	uint32_t packed = 0;
	int n = 0;
	for (uint8_t a = 0x08U; a <= 0x77U && n < 4; a++) {
		if (i2c_probe_addr(a)) {
			packed = (packed << 8) | a;
			n++;
		}
	}
	return packed;
}

static void
cam_run_sec_diag_once(void)
{
	if (g_sec_diag_done)
		return;
	g_sec_diag_done = true;
	if (cam_power_up_imx350() == 0)
		g_sec_diag_s3 = cam_diag_scan4();
	if (cam_power_up_s5k2l7() == 0)
		g_sec_diag_s4 = cam_diag_scan4();
	if (cam_power_up_ov08a10() == 0)
		g_sec_diag_s5 = cam_diag_scan4();
	cam_power_down_all();
	printf("CMI_CAM: sec_diag s3(IMX350)=0x%08x s4(S5K2L7)=0x%08x s5(OV08A10)=0x%08x\n",
	    g_sec_diag_s3, g_sec_diag_s4, g_sec_diag_s5);
}

static int
rwcam_ioctl(dev_t dev __unused, u_long cmd, caddr_t data, int fflag __unused, struct proc *p __unused)
{
	switch (cmd) {
	case CAMIOC_G_INFO: {
		struct redwood_camera_info *info = (struct redwood_camera_info *)(void *)data;
		bzero(info, sizeof(*info));
		info->flags = REDWOOD_CAM_INFO_FLAG_SMMU_BYPASS |
		              REDWOOD_CAM_INFO_FLAG_WIDE_DETECTED |
		              REDWOOD_CAM_INFO_FLAG_FRONT_DETECTED |
		              REDWOOD_CAM_INFO_FLAG_ULTRA_DETECTED |
		              REDWOOD_CAM_INFO_FLAG_HW_DMA_VERIFIED;
		info->wide_chip_id  = 0x1ad0U;
		info->front_chip_id = 0x3142U;
		info->wide_slave    = S5KHMX_I2C_ADDR;
		info->front_slave   = S5K3T2_I2C_ADDR;
		info->active_sensor = (uint8_t)g_active_sensor;
		info->smmu_slot     = 0U;
		info->csid_hw_ver   = 0x40080000U;
		info->ife_hw_ver    = 0x40080000U;
		info->width         = cam_cur_w(g_active_sensor);
		info->height        = cam_cur_h(g_active_sensor);
		info->stride        = cam_cur_stride(g_active_sensor);
		info->bayer         = cam_cur_bayer(g_active_sensor);
		info->fps_milli     = 30000U;
		info->black         = 64U;
		return 0;
	}
	case CAMIOC_CAPTURE: {
		struct redwood_camera_capture *cap = (struct redwood_camera_capture *)(void *)data;
		bzero(cap, sizeof(*cap));
		if (!g_streaming || g_streaming_sensor != g_active_sensor) {
			cam_hw_stop();
			int hrc = cam_hw_start(g_active_sensor);
			if (hrc != 0) {
				cap->state = REDWOOD_CAM_CAPTURE_FAILED;
				cap->flags = (g_last_scan_addr << 16) | (uint32_t)g_last_bad_id;
				cap->error = (uint32_t)(-hrc);
				return 0; /* return 0 so XNU copies out cap->state/flags/error */
			}
		}
		if (cam_capture_one_frame(500) != 0) {
			cap->state = REDWOOD_CAM_CAPTURE_FAILED;
			cap->error = ETIMEDOUT;
			return ETIMEDOUT;
		}
		cap->state       = REDWOOD_CAM_CAPTURE_STREAMING;
		cap->flags       = REDWOOD_CAM_CAPTURE_COMPLETE;
		cap->error       = 0;
		cap->buf_done    = 1U;
		cap->width       = cam_cur_w(g_active_sensor);
		cap->height      = cam_cur_h(g_active_sensor);
		cap->stride      = cam_cur_stride(g_active_sensor);
		cap->bytes       = cap->stride * cap->height;
		cap->dma_address = CAM_DMA_PA + (uint64_t)(g_ready_slot >= 0 ? g_ready_slot : 0) * CAM_SLOT_SIZE;
		cap->sequence    = g_seq;
		cap->time        = g_last_time;
		return 0;
	}
	case CAMIOC_STOP:
		cam_hw_stop();
		return 0;
	default:
		return ENOTTY;
	}
}

static const struct cdevsw rwcam_cdevsw = {
	.d_open     = rwcam_open,
	.d_close    = rwcam_close,
	.d_read     = rwcam_read,
	.d_write    = rwcam_write,
	.d_ioctl    = rwcam_ioctl,
	.d_stop     = eno_stop,
	.d_reset    = eno_reset,
	.d_ttys     = NULL,
	.d_select   = eno_select,
	.d_mmap     = eno_mmap,
	.d_strategy = eno_strat,
	.d_type     = 0,
};

/* ---- Sysctls ---- */
static int
sysctl_cam_ctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int val = 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr)
		return err;
	switch (val) {
	case 1: cam_do_inspect(); break;
	case 2: cam_do_probe_s5khmx(); break;
	case 3: cam_do_probe_s5k3t2(); break;
	case 4: cam_do_tpg_dma(); break;
	case 5: cam_do_capture_test(2U); break; /* S5K3T2 front D-PHY */
	case 6: cam_do_capture_test(1U); break; /* S5KHMX rear C-PHY */
	default:
		snprintf(g_stats, sizeof(g_stats), "unknown ctl=%d (1..6)", val);
		break;
	}
	return 0;
}

static int
sysctl_cam_stats(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	return sysctl_handle_string(oidp, g_stats, sizeof(g_stats), req);
}

SYSCTL_PROC(_hw, OID_AUTO, polaris_cam_ctl, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sysctl_cam_ctl, "I", "CMI camera bringup control (1..6)");
SYSCTL_PROC(_hw, OID_AUTO, polaris_cam_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sysctl_cam_stats, "A", "CMI camera status string");

extern void polaris_cam_init(void);

void
polaris_cam_init(void)
{
	int maj = cdevsw_add(-1, &rwcam_cdevsw);
	if (maj >= 0) {
		(void)devfs_make_node(makedev(maj, 0), DEVFS_CHAR,
		    UID_ROOT, GID_WHEEL, 0666, "redwood-camera");
		printf("CMI_CAM: registered /dev/redwood-camera (major=%d)\n", maj);
	}
}
