/*
 * polaris_ipa.c — Qualcomm SDM845 (Xiaomi MIX 2S) IPA v3.5.1 + GSI v1.3
 *                 + Raw-IP Cellular ifnet (pdp_ip0) XNU Kernel Driver
 *
 * Clean-room XNU implementation targeting SDM845 IPA v3.5.1 (hw_ver 0x0d):
 *   - MMIO: ipa-reg 0x01e40000 (0x7000), ipa-shared 0x01e47000 (0x2000),
 *           gsi 0x01e04000 (0x2c000), imem 0x146bd000 (0x2000)
 *   - SMMU: apps_smmu SID 0x720..0x723 mapped to translation-off CB5 in sweet_usb.c
 *   - DMA:  4 MiB low-4GB physical pool at 0xE4000000 (non-overlapping with
 *           WLAN 0xE0000000 and Camera 0xE2000000)
 *   - Channels (EE=0):
 *       ev=0, ch=4, ep=5  : AP_COMMAND_TX (DMA mode -> ep=9, immediate commands)
 *       ev=1, ch=5, ep=9  : AP_LAN_RX     (exception / status RX)
 *       ev=2, ch=3, ep=2  : AP_MODEM_TX   (QMAP v1 UL -> modem)
 *       ev=3, ch=6, ep=10 : AP_MODEM_RX   (QMAP v1 DL <- modem)
 *   - Network interface: pdp_ip0 (IFT_CELLULAR, Raw IPv4/IPv6, QMAP v1)
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <net/bpf.h>
#include <netinet/in.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <pexpert/pexpert.h>

extern kern_return_t thread_terminate(thread_t thread);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern int sweet_rpmh_write(const char *res, unsigned n, const uint32_t *offsets, const uint32_t *values);

/* ---- SDM845 Physical Addresses -------------------------------------------- */
#define IPA_REG_PA          0x01e40000ULL
#define IPA_REG_SZ          0x00007000ULL
#define IPA_SHM_PA          0x01e47000ULL
#define IPA_SHM_SZ          0x00002000ULL
#define GSI_PA              0x01e04000ULL
#define GSI_SZ              0x0002c000ULL
#define IPA_IMEM_PA         0x146bd000ULL
#define IPA_IMEM_SZ         0x00002000ULL

/* 1 MiB contiguous HLOS DMA pool allocated via kmem_alloc_contig */
#define IPA_DMA_SZ          0x00100000ULL

/* ---- IPA v3.5.1 Register Offsets (relative to 0x01e40000) ----------------- */
#define IPA_REG_COMP_CFG                0x003cU
#define IPA_REG_CLKON_CFG               0x0044U
#define IPA_REG_ROUTE                   0x0048U
#define IPA_REG_SHARED_MEM_SIZE         0x0054U
#define IPA_REG_QSB_MAX_WRITES          0x0074U
#define IPA_REG_QSB_MAX_READS           0x0078U
#define IPA_REG_FILT_ROUT_HASH_EN       0x008cU
#define IPA_REG_FILT_ROUT_HASH_FLUSH    0x0090U
#define IPA_REG_STATE_AGGR_ACTIVE       0x010cU
#define IPA_REG_BCR                     0x01d0U
#define IPA_REG_LOCAL_PKT_PROC_CNTXT    0x01e8U
#define IPA_REG_AGGR_FORCE_CLOSE        0x01ecU
#define IPA_REG_COUNTER_CFG             0x01f0U
#define IPA_REG_TX_CFG                  0x01fcU
#define IPA_REG_FLAVOR_0                0x0210U
#define IPA_REG_IDLE_INDICATION_CFG     0x0220U

#define IPA_REG_SRC_RSRC_GRP_01(t)      (0x0400U + 0x20U * (t))
#define IPA_REG_SRC_RSRC_GRP_23(t)      (0x0404U + 0x20U * (t))
#define IPA_REG_DST_RSRC_GRP_01(t)      (0x0500U + 0x20U * (t))
#define IPA_REG_DST_RSRC_GRP_23(t)      (0x0504U + 0x20U * (t))

#define IPA_REG_ENDP_INIT_CTRL(n)       (0x0800U + 0x70U * (n))
#define IPA_REG_ENDP_INIT_CFG(n)        (0x0808U + 0x70U * (n))
#define IPA_REG_ENDP_INIT_NAT(n)        (0x080cU + 0x70U * (n))
#define IPA_REG_ENDP_INIT_HDR(n)        (0x0810U + 0x70U * (n))
#define IPA_REG_ENDP_INIT_HDR_EXT(n)    (0x0814U + 0x70U * (n))
#define IPA_REG_ENDP_INIT_HDR_MD_MSK(n) (0x0818U + 0x70U * (n))
#define IPA_REG_ENDP_INIT_MODE(n)       (0x0820U + 0x70U * (n))
#define IPA_REG_ENDP_INIT_AGGR(n)       (0x0824U + 0x70U * (n))
#define IPA_REG_ENDP_INIT_HOL_EN(n)     (0x082cU + 0x70U * (n))
#define IPA_REG_ENDP_INIT_HOL_TMR(n)    (0x0830U + 0x70U * (n))
#define IPA_REG_ENDP_INIT_DEAGGR(n)     (0x0834U + 0x70U * (n))
#define IPA_REG_ENDP_INIT_RSRC_GRP(n)   (0x0838U + 0x70U * (n))
#define IPA_REG_ENDP_INIT_SEQ(n)        (0x083cU + 0x70U * (n))
#define IPA_REG_ENDP_STATUS(n)          (0x0840U + 0x70U * (n))
#define IPA_REG_ENDP_HSH_CFG(n)         (0x085cU + 0x70U * (n))

#define IPA_REG_IRQ_STTS                0x3008U
#define IPA_REG_IRQ_EN                  0x300cU
#define IPA_REG_IRQ_CLR                 0x3010U
#define IPA_REG_IRQ_UC                  0x301cU

/* ---- GSI v1.3 Register Offsets (EE=0, relative to 0x01e04000) ------------- */
#define GSI_REG_CH_CNTXT_0(c)           (0x1c000U + 0x80U * (c))
#define GSI_REG_CH_CNTXT_1(c)           (0x1c004U + 0x80U * (c))
#define GSI_REG_CH_CNTXT_2(c)           (0x1c008U + 0x80U * (c))
#define GSI_REG_CH_CNTXT_3(c)           (0x1c00cU + 0x80U * (c))
#define GSI_REG_CH_CNTXT_4(c)           (0x1c010U + 0x80U * (c))
#define GSI_REG_CH_CNTXT_6(c)           (0x1c018U + 0x80U * (c))
#define GSI_REG_CH_QOS(c)               (0x1c05cU + 0x80U * (c))
#define GSI_REG_CH_SCRATCH_0(c)         (0x1c060U + 0x80U * (c))
#define GSI_REG_CH_SCRATCH_1(c)         (0x1c064U + 0x80U * (c))
#define GSI_REG_CH_SCRATCH_2(c)         (0x1c068U + 0x80U * (c))
#define GSI_REG_CH_SCRATCH_3(c)         (0x1c06cU + 0x80U * (c))

#define GSI_REG_EV_CNTXT_0(e)           (0x1d000U + 0x80U * (e))
#define GSI_REG_EV_CNTXT_1(e)           (0x1d004U + 0x80U * (e))
#define GSI_REG_EV_CNTXT_2(e)           (0x1d008U + 0x80U * (e))
#define GSI_REG_EV_CNTXT_3(e)           (0x1d00cU + 0x80U * (e))
#define GSI_REG_EV_CNTXT_4(e)           (0x1d010U + 0x80U * (e))
#define GSI_REG_EV_CNTXT_6(e)           (0x1d018U + 0x80U * (e))
#define GSI_REG_EV_CNTXT_8(e)           (0x1d020U + 0x80U * (e))
#define GSI_REG_EV_CNTXT_9(e)           (0x1d024U + 0x80U * (e))
#define GSI_REG_EV_CNTXT_10(e)          (0x1d028U + 0x80U * (e))
#define GSI_REG_EV_CNTXT_11(e)          (0x1d02cU + 0x80U * (e))
#define GSI_REG_EV_CNTXT_12(e)          (0x1d030U + 0x80U * (e))
#define GSI_REG_EV_CNTXT_13(e)          (0x1d034U + 0x80U * (e))

#define GSI_REG_CH_DOORBELL_0(c)        (0x1e000U + 0x08U * (c))
#define GSI_REG_CH_DOORBELL_1(c)        (0x1e004U + 0x08U * (c))
#define GSI_REG_EV_DOORBELL_0(e)        (0x1e100U + 0x08U * (e))
#define GSI_REG_EV_DOORBELL_1(e)        (0x1e104U + 0x08U * (e))

#define GSI_REG_STATUS                  0x1f000U
#define GSI_REG_CH_CMD                  0x1f008U
#define GSI_REG_EV_CH_CMD               0x1f010U
#define GSI_REG_CNTXT_TYPE_IRQ          0x1f080U
#define GSI_REG_CNTXT_TYPE_IRQ_MSK      0x1f088U
#define GSI_REG_CNTXT_SRC_CH_IRQ        0x1f090U
#define GSI_REG_CNTXT_SRC_EV_CH_IRQ     0x1f094U
#define GSI_REG_CNTXT_SRC_CH_IRQ_MSK    0x1f098U
#define GSI_REG_CNTXT_SRC_EV_CH_IRQ_MSK 0x1f09cU
#define GSI_REG_CNTXT_SRC_CH_IRQ_CLR    0x1f0a0U
#define GSI_REG_CNTXT_SRC_EV_CH_IRQ_CLR 0x1f0a4U
#define GSI_REG_CNTXT_SRC_IEOB_IRQ      0x1f0b0U
#define GSI_REG_CNTXT_SRC_IEOB_IRQ_MSK  0x1f0b8U
#define GSI_REG_CNTXT_SRC_IEOB_IRQ_CLR  0x1f0c0U
#define GSI_REG_CNTXT_GLOB_IRQ_STTS     0x1f100U
#define GSI_REG_CNTXT_GLOB_IRQ_EN       0x1f108U
#define GSI_REG_CNTXT_GLOB_IRQ_CLR      0x1f110U
#define GSI_REG_CNTXT_GSI_IRQ_STTS      0x1f118U
#define GSI_REG_CNTXT_GSI_IRQ_EN        0x1f120U
#define GSI_REG_CNTXT_GSI_IRQ_CLR       0x1f128U
#define GSI_REG_CNTXT_INTSET            0x1f180U
#define GSI_REG_ERROR_LOG               0x1f200U
#define GSI_REG_ERROR_LOG_CLR           0x1f210U

/* GSI opcodes & TRE constants */
#define GSI_CH_CMD_ALLOC                0U
#define GSI_CH_CMD_START                1U
#define GSI_CH_CMD_STOP                 2U
#define GSI_CH_CMD_RESET                9U
#define GSI_CH_CMD_DEALLOC              10U

#define GSI_EV_CMD_ALLOC                0U
#define GSI_EV_CMD_RESET                9U
#define GSI_EV_CMD_DEALLOC              10U

#define GSI_TRE_TYPE_XFER               0x2U
#define GSI_TRE_TYPE_IMMD_CMD           0x3U
#define GSI_TRE_FLAG_CHAIN              (1U << 0)
#define GSI_TRE_FLAG_IEOT               (1U << 9)
#define GSI_TRE_FLAG_BEI                (1U << 10)

/* IPA immediate command opcodes */
#define IPA_CMD_IP_V4_FILTER_INIT       0x03U
#define IPA_CMD_IP_V6_FILTER_INIT       0x04U
#define IPA_CMD_IP_V4_ROUTING_INIT      0x07U
#define IPA_CMD_IP_V6_ROUTING_INIT      0x08U
#define IPA_CMD_HDR_INIT_LOCAL          0x09U
#define IPA_CMD_REGISTER_WRITE          0x0cU
#define IPA_CMD_DMA_SHARED_MEM          0x13U

/* SDM845 IPA v3.5.1 Endpoints & GSI Channels */
#define CH_CMD_TX       4U
#define EP_CMD_TX       5U
#define EV_CMD_TX       0U

#define CH_LAN_RX       5U
#define EP_LAN_RX       9U
#define EV_LAN_RX       1U

#define CH_MODEM_TX     3U
#define EP_MODEM_TX     2U
#define EV_MODEM_TX     2U

#define CH_MODEM_RX     6U
#define EP_MODEM_RX     10U
#define EV_MODEM_RX     3U

#define EP_MODEM_AP_RX  12U

/* Ring sizes (power of 2) */
#define RING_TRE_COUNT  64U
#define RING_EV_COUNT   64U
#define LAN_RX_SLOTS    16U
#define LAN_RX_BUF_SZ   4096U
#define MODEM_TX_SLOTS  32U
#define MODEM_TX_BUF_SZ 2048U
#define MODEM_RX_SLOTS  32U
#define MODEM_RX_BUF_SZ 8192U

struct gsi_tre {
	uint64_t addr;
	uint16_t len_opcode;
	uint16_t reserved;
	uint32_t flags;
} __attribute__((packed));

struct gsi_event {
	uint64_t xfer_ptr;
	uint16_t len;
	uint8_t  reserved1;
	uint8_t  code;
	uint16_t reserved2;
	uint8_t  type;
	uint8_t  chid;
} __attribute__((packed));

struct ipa_cmd_dma_mem {
	uint16_t clear_after_read;
	uint16_t size;
	uint16_t local_addr;
	uint16_t flags;
	uint64_t system_addr;
} __attribute__((packed));

struct ipa_cmd_fltrt_init {
	uint64_t hash_rules_addr;
	uint64_t flags;
	uint64_t nhash_rules_addr;
} __attribute__((packed));

struct ipa_cmd_hdr_init_local {
	uint64_t hdr_table_addr;
	uint32_t flags;
	uint32_t reserved;
} __attribute__((packed));

struct ipa_cmd_reg_write {
	uint16_t flags;
	uint16_t offset;
	uint32_t value;
	uint32_t value_mask;
	uint32_t clear_options;
} __attribute__((packed));

struct ipa_chan {
	uint32_t ch_id;
	uint32_t ev_id;
	uint32_t ep_id;
	bool     toward_ipa;
	bool     is_cmd;
	uint32_t tlv_count;
	uint64_t tre_pa;
	struct gsi_tre *tre_va;
	uint32_t tre_wp;
	uint32_t tre_rp;
	uint64_t ev_pa;
	struct gsi_event *ev_va;
	uint32_t ev_rp;
};

struct polaris_ipa_state {
	bool        mapped;
	bool        hw_up;
	bool        wan_up;
	bool        data_ready;
	bool        ifnet_attached;
	bool        poll_running;

	vm_offset_t ipa_reg;
	vm_offset_t ipa_shm;
	vm_offset_t gsi_reg;
	vm_offset_t imem_va;
	vm_offset_t dma_va;
	vm_offset_t dma_kva;
	uint64_t    dma_pa;

	uint32_t    flavor0;
	uint32_t    shm_size;
	uint32_t    shm_baddr;
	uint32_t    gsi_status;
	uint32_t    gsi_status_alt;
	uint32_t    gsi_hw_param2;
	uint32_t    last_err;

	struct ipa_chan ch_cmd;
	struct ipa_chan ch_lan_rx;
	struct ipa_chan ch_modem_tx;
	struct ipa_chan ch_modem_rx;

	uint64_t    cmd_buf_pa;
	uint8_t    *cmd_buf_va;
	uint64_t    zero_buf_pa;
	uint8_t    *zero_buf_va;
	uint64_t    canary_buf_pa;
	uint32_t   *canary_buf_va;
	uint64_t    empty_tbl_pa;
	uint64_t   *empty_tbl_va;

	uint64_t    lan_rx_pa;
	uint8_t    *lan_rx_va;
	uint64_t    tx_buf_pa;
	uint8_t    *tx_buf_va;
	uint32_t    tx_inflight;
	uint32_t    tx_head;
	uint64_t    rx_buf_pa;
	uint8_t    *rx_buf_va;

	ifnet_t     pdp_ifp;
	uint32_t    mux_id;
	uint32_t    mtu;

	uint64_t    tx_pkts;
	uint64_t    tx_bytes;
	uint64_t    tx_drops;
	uint64_t    rx_pkts;
	uint64_t    rx_bytes;
	uint64_t    rx_drops;
	uint64_t    lan_rx_pkts;
	uint64_t    ev_total;
	uint64_t    qmap_ctrl_pkts;

	lck_grp_t  *lck_grp;
	lck_mtx_t  *lock;
};

static struct polaris_ipa_state g_ipa;

/* ---- MMIO & Cache Helpers ------------------------------------------------- */
static inline uint32_t ipa_rd(uint32_t off) {
	uint32_t v = *(volatile uint32_t *)(g_ipa.ipa_reg + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}
static inline void ipa_wr(uint32_t off, uint32_t v) {
	__asm__ volatile("dsb st" ::: "memory");
	*(volatile uint32_t *)(g_ipa.ipa_reg + off) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}
static inline uint32_t gsi_rd(uint32_t off) {
	uint32_t v = *(volatile uint32_t *)(g_ipa.gsi_reg + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}
static inline void gsi_wr(uint32_t off, uint32_t v) {
	__asm__ volatile("dsb st" ::: "memory");
	*(volatile uint32_t *)(g_ipa.gsi_reg + off) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void ipa_dma_clean(const void *va __unused, size_t len __unused) {
	/* dma_va is mapped via ml_io_map_wcomb (Normal Non-Cacheable): only barrier needed */
	__asm__ volatile("dsb sy" ::: "memory");
}

static void ipa_dma_inv(void *va __unused, size_t len __unused) {
	__asm__ volatile("dsb sy" ::: "memory");
}

/* NEVER call bzero()/memset() on ml_io_map_wcomb memory (ARM64 bzero emits dc zva -> alignment fault!) */
static void ipa_dma_zero(void *va, size_t len) {
	volatile uint8_t *p = (volatile uint8_t *)va;
	for (size_t i = 0; i < len; i++) p[i] = 0;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void ipa_dma_copy(void *dst, const void *src, size_t len) {
	volatile uint8_t *d = (volatile uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;
	for (size_t i = 0; i < len; i++) d[i] = s[i];
	__asm__ volatile("dsb sy" ::: "memory");
}

/* ---- RPMh Clocks ---------------------------------------------------------- */
static void ipa_vote_clocks(void) {
	uint32_t off = 0;
	uint32_t ip0_val = 0x60000001U; /* BCM_TCS_CMD(1, 1, 0, 1) per Linux clk-rpmh.c */
	uint32_t acv_val = 0x60000008U; /* ACV per SDM845 cmd-db / GMU */
	uint32_t bw_val  = (1U << 30) | (1U << 29) | (0x3fffU << 14) | 0x3fffU;
	(void)sweet_rpmh_write("IP0", 1, &off, &ip0_val);
	(void)sweet_rpmh_write("ACV", 1, &off, &acv_val);
	const char *bcms[] = { "CN0", "SH0", "MC0", "SN0", "SN11" };
	for (unsigned i = 0; i < 5; i++) {
		int rc = sweet_rpmh_write(bcms[i], 1, &off, &bw_val);
		printf("polaris_ipa: rpmh bcm %s -> %d\n", bcms[i], rc);
	}
}

/* ---- GSI Channel / Event Ring Operations ---------------------------------- */
static void gsi_ring_ev_db(struct ipa_chan *c) {
	uint32_t last = (c->ev_rp + RING_EV_COUNT - 1U) & (RING_EV_COUNT - 1U);
	uint64_t addr = c->ev_pa + (uint64_t)last * 16ULL;
	gsi_wr(GSI_REG_EV_DOORBELL_1(c->ev_id), (uint32_t)(addr >> 32));
	gsi_wr(GSI_REG_EV_DOORBELL_0(c->ev_id), (uint32_t)addr);
}

static void gsi_ring_ch_db(struct ipa_chan *c) {
	uint64_t addr = c->tre_pa + (uint64_t)c->tre_wp * 16ULL;
	gsi_wr(GSI_REG_CH_DOORBELL_1(c->ch_id), (uint32_t)(addr >> 32));
	gsi_wr(GSI_REG_CH_DOORBELL_0(c->ch_id), (uint32_t)addr);
}

static int gsi_ev_cmd(uint32_t ev_id, uint32_t op, uint32_t want_state) {
	gsi_wr(GSI_REG_CNTXT_SRC_EV_CH_IRQ_CLR, 1U << ev_id);
	gsi_wr(GSI_REG_EV_CH_CMD, (ev_id & 0xffU) | ((op & 0xffU) << 24));
	for (int i = 0; i < 200; i++) {
		uint32_t st = (gsi_rd(GSI_REG_EV_CNTXT_0(ev_id)) >> 20) & 0xfU;
		if (st == want_state) {
			gsi_wr(GSI_REG_CNTXT_SRC_EV_CH_IRQ_CLR, 1U << ev_id);
			return 0;
		}
		delay(500);
	}
	uint32_t st = (gsi_rd(GSI_REG_EV_CNTXT_0(ev_id)) >> 20) & 0xfU;
	printf("polaris_ipa: ev%u op=%u timeout (state=%u want=%u err=%#x)\n",
	    ev_id, op, st, want_state, gsi_rd(GSI_REG_ERROR_LOG));
	return ETIMEDOUT;
}

static int gsi_ch_cmd(uint32_t ch_id, uint32_t op, uint32_t want_state) {
	gsi_wr(GSI_REG_CNTXT_SRC_CH_IRQ_CLR, 1U << ch_id);
	gsi_wr(GSI_REG_CH_CMD, (ch_id & 0xffU) | ((op & 0xffU) << 24));
	for (int i = 0; i < 200; i++) {
		uint32_t st = (gsi_rd(GSI_REG_CH_CNTXT_0(ch_id)) >> 20) & 0xfU;
		if (st == want_state) {
			gsi_wr(GSI_REG_CNTXT_SRC_CH_IRQ_CLR, 1U << ch_id);
			return 0;
		}
		delay(500);
	}
	uint32_t st = (gsi_rd(GSI_REG_CH_CNTXT_0(ch_id)) >> 20) & 0xfU;
	printf("polaris_ipa: ch%u op=%u timeout (state=%u want=%u err=%#x)\n",
	    ch_id, op, st, want_state, gsi_rd(GSI_REG_ERROR_LOG));
	return ETIMEDOUT;
}

static int gsi_setup_chan(struct ipa_chan *c) {
	/* 1. Reset/Dealloc if previously allocated */
	uint32_t ev_st = (gsi_rd(GSI_REG_EV_CNTXT_0(c->ev_id)) >> 20) & 0xfU;
	uint32_t ch_st = (gsi_rd(GSI_REG_CH_CNTXT_0(c->ch_id)) >> 20) & 0xfU;
	if (ch_st == 2U) {
		(void)gsi_ch_cmd(c->ch_id, GSI_CH_CMD_STOP, 3U);
		ch_st = (gsi_rd(GSI_REG_CH_CNTXT_0(c->ch_id)) >> 20) & 0xfU;
	}
	if (ch_st == 3U) {
		(void)gsi_ch_cmd(c->ch_id, GSI_CH_CMD_RESET, 1U);
		ch_st = (gsi_rd(GSI_REG_CH_CNTXT_0(c->ch_id)) >> 20) & 0xfU;
	}
	if (ch_st != 0U) {
		(void)gsi_ch_cmd(c->ch_id, GSI_CH_CMD_DEALLOC, 0U);
	}
	if (ev_st != 0U) {
		(void)gsi_ev_cmd(c->ev_id, GSI_EV_CMD_RESET, 1U);
		(void)gsi_ev_cmd(c->ev_id, GSI_EV_CMD_DEALLOC, 0U);
	}

	ipa_dma_zero(c->ev_va, RING_EV_COUNT * 16U);
	ipa_dma_zero(c->tre_va, RING_TRE_COUNT * 16U);
	c->tre_wp = 0;
	c->tre_rp = 0;
	c->ev_rp = 0;

	/* 2. Allocate Event Ring */
	int rc = gsi_ev_cmd(c->ev_id, GSI_EV_CMD_ALLOC, 1U);
	if (rc != 0) return rc;

	/* Program EV_CH_E_CNTXT_0..13 (GPI=2, INTYPE=1, ELEMENT_SIZE=16) */
	gsi_wr(GSI_REG_EV_CNTXT_0(c->ev_id), 2U | (1U << 16) | (16U << 24));
	gsi_wr(GSI_REG_EV_CNTXT_1(c->ev_id), RING_EV_COUNT * 16U);
	gsi_wr(GSI_REG_EV_CNTXT_2(c->ev_id), (uint32_t)c->ev_pa);
	gsi_wr(GSI_REG_EV_CNTXT_3(c->ev_id), (uint32_t)(c->ev_pa >> 32));
	gsi_wr(GSI_REG_EV_CNTXT_8(c->ev_id), (1U << 16)); /* MODT=0, MODC=1 */
	gsi_wr(GSI_REG_EV_CNTXT_9(c->ev_id), 0U);
	gsi_wr(GSI_REG_EV_CNTXT_10(c->ev_id), 0U);
	gsi_wr(GSI_REG_EV_CNTXT_11(c->ev_id), 0U);
	gsi_wr(GSI_REG_EV_CNTXT_12(c->ev_id), 0U);
	gsi_wr(GSI_REG_EV_CNTXT_13(c->ev_id), 0U);

	/* Arm event ring doorbell at last slot */
	gsi_ring_ev_db(c);

	/* 3. Allocate Channel */
	rc = gsi_ch_cmd(c->ch_id, GSI_CH_CMD_ALLOC, 1U);
	if (rc != 0) return rc;

	/* Program CH_C_CNTXT_0..3, QOS, SCRATCH (GPI=2!) */
	uint32_t c0 = 2U | (c->toward_ipa ? (1U << 3) : 0U) |
	              ((c->ev_id & 0x1fU) << 14) | (16U << 24);
	gsi_wr(GSI_REG_CH_CNTXT_0(c->ch_id), c0);
	gsi_wr(GSI_REG_CH_CNTXT_1(c->ch_id), RING_TRE_COUNT * 16U);
	gsi_wr(GSI_REG_CH_CNTXT_2(c->ch_id), (uint32_t)c->tre_pa);
	gsi_wr(GSI_REG_CH_CNTXT_3(c->ch_id), (uint32_t)(c->tre_pa >> 32));

	/* IPA v3.5.1 requires USE_DB_ENG (bit 9) in CH_C_QOS */
	uint32_t qos = (c->is_cmd ? 15U : 0U) | (1U << 9);
	gsi_wr(GSI_REG_CH_QOS(c->ch_id), qos);

	uint32_t max_out = (c->tlv_count > 1U ? c->tlv_count - 1U : 1U) * 16U;
	uint32_t thresh = 2U * 16U;
	gsi_wr(GSI_REG_CH_SCRATCH_0(c->ch_id), 0U);
	gsi_wr(GSI_REG_CH_SCRATCH_1(c->ch_id), 0U);
	gsi_wr(GSI_REG_CH_SCRATCH_2(c->ch_id), (max_out & 0xffffU) << 16);
	uint32_t s3 = gsi_rd(GSI_REG_CH_SCRATCH_3(c->ch_id));
	gsi_wr(GSI_REG_CH_SCRATCH_3(c->ch_id), ((thresh & 0xffffU) << 16) | (s3 & 0xffffU));

	/* 4. Start Channel */
	rc = gsi_ch_cmd(c->ch_id, GSI_CH_CMD_START, 2U);
	return rc;
}

static int gsi_submit_tre(struct ipa_chan *c, uint64_t pa, uint16_t len_op,
    uint8_t tre_type, uint32_t flags, bool ring_db) {
	uint32_t next_wp = (c->tre_wp + 1U) & (RING_TRE_COUNT - 1U);
	if (next_wp == c->tre_rp) {
		return ENOBUFS;
	}
	struct gsi_tre tmp;
	tmp.addr = pa;
	tmp.len_opcode = len_op;
	tmp.reserved = 0;
	tmp.flags = flags | (((uint32_t)tre_type & 0xffU) << 16);
	ipa_dma_copy(&c->tre_va[c->tre_wp], &tmp, sizeof(tmp));
	c->tre_wp = next_wp;
	if (ring_db) {
		gsi_ring_ch_db(c);
	}
	return 0;
}

/* Poll event ring for one completed event (returns 1 if popped, 0 if empty) */
static int gsi_poll_ev(struct ipa_chan *c, struct gsi_event *out) {
	uint64_t hw_rp = (uint64_t)gsi_rd(GSI_REG_EV_CNTXT_4(c->ev_id)) |
	                 ((uint64_t)gsi_rd(GSI_REG_EV_CNTXT_4(c->ev_id) + 4U) << 32);
	if (hw_rp < c->ev_pa || hw_rp >= c->ev_pa + RING_EV_COUNT * 16ULL) {
		return 0;
	}
	uint32_t hw_idx = (uint32_t)((hw_rp - c->ev_pa) / 16ULL);
	if (hw_idx == c->ev_rp) {
		return 0;
	}
	struct gsi_event *ev = &c->ev_va[c->ev_rp];
	ipa_dma_inv(ev, sizeof(*ev));
	*out = *ev;
	c->ev_rp = (c->ev_rp + 1U) & (RING_EV_COUNT - 1U);
	gsi_ring_ev_db(c);
	g_ipa.ev_total++;
	return 1;
}

/* Synchronous immediate command on ch_cmd (AP_COMMAND_TX, ch=4) */
static int ipa_send_imm_cmd(uint16_t opcode, const void *payload, size_t len) {
	if (len > 64U) return EINVAL;
	ipa_dma_zero(g_ipa.cmd_buf_va, 64U);
	ipa_dma_copy(g_ipa.cmd_buf_va, payload, len);

	int rc = gsi_submit_tre(&g_ipa.ch_cmd, g_ipa.cmd_buf_pa, opcode,
	    GSI_TRE_TYPE_IMMD_CMD, GSI_TRE_FLAG_IEOT, true);
	if (rc != 0) return rc;

	struct gsi_event ev;
	for (int i = 0; i < 400; i++) {
		if (gsi_poll_ev(&g_ipa.ch_cmd, &ev)) {
			g_ipa.ch_cmd.tre_rp = (g_ipa.ch_cmd.tre_rp + 1U) & (RING_TRE_COUNT - 1U);
			return 0;
		}
		delay(250);
	}
	printf("polaris_ipa: imm cmd op=%#x timeout (gsi_err=%#x)\n",
	    opcode, gsi_rd(GSI_REG_ERROR_LOG));
	return ETIMEDOUT;
}

static int ipa_cmd_dma_shm(uint16_t local_off, uint16_t size, uint64_t sys_pa) {
	struct ipa_cmd_dma_mem cmd;
	bzero(&cmd, sizeof(cmd));
	cmd.size = size;
	cmd.local_addr = (uint16_t)(g_ipa.shm_baddr + local_off);
	cmd.flags = 0; /* direction=0 (write to IPA SRAM) */
	cmd.system_addr = sys_pa;
	return ipa_send_imm_cmd(IPA_CMD_DMA_SHARED_MEM, &cmd, sizeof(cmd));
}

static int ipa_cmd_fltrt_init(uint16_t opcode, uint16_t nhash_off, uint16_t nhash_sz,
    uint16_t hash_off, uint16_t hash_sz) {
	struct ipa_cmd_fltrt_init cmd;
	bzero(&cmd, sizeof(cmd));
	bool is_route = (opcode == IPA_CMD_IP_V4_ROUTING_INIT || opcode == IPA_CMD_IP_V6_ROUTING_INIT);
	/* Route table at empty_tbl_pa; Filter table (with bitmap=0x98) at empty_tbl_pa + 0x100 */
	uint64_t tbl_pa = is_route ? g_ipa.empty_tbl_pa : (g_ipa.empty_tbl_pa + 0x100ULL);
	cmd.hash_rules_addr = tbl_pa;
	cmd.nhash_rules_addr = tbl_pa;
	uint64_t f = ((uint64_t)(hash_sz & 0xfffU)) |
	             ((uint64_t)((g_ipa.shm_baddr + hash_off) & 0xffffU) << 12) |
	             ((uint64_t)(nhash_sz & 0xfffU) << 28) |
	             ((uint64_t)((g_ipa.shm_baddr + nhash_off) & 0xffffU) << 40);
	cmd.flags = f;
	return ipa_send_imm_cmd(opcode, &cmd, sizeof(cmd));
}

/* ---- IPA v3.5.1 Endpoint & Global Configuration --------------------------- */
static void ipa_config_rsrc_groups(void) {
	/* From Linux ipa_data-v3.5.1.c */
	/* Source resource groups 0..3 across 5 resource types */
	static const uint8_t s_min[5][4] = {
		{  1,  1,  0,  1 }, /* PKT_CONTEXTS */
		{ 10, 10,  0,  8 }, /* DESCRIPTOR_LISTS */
		{ 12, 14,  0,  8 }, /* DESCRIPTOR_BUFF */
		{  0,  0,  0,  0 }, /* HPS_DMARS */
		{ 14, 20,  0, 14 }, /* ACK_ENTRIES */
	};
	static const uint8_t s_max[5][4] = {
		{ 63, 63,  0, 63 },
		{ 10, 10,  0,  8 },
		{ 12, 14,  0,  8 },
		{ 63, 63, 63, 63 },
		{ 14, 20,  0, 14 },
	};
	for (uint32_t t = 0; t < 5; t++) {
		uint32_t v01 = (s_min[t][0]) | ((uint32_t)s_max[t][0] << 8) |
		               ((uint32_t)s_min[t][1] << 16) | ((uint32_t)s_max[t][1] << 24);
		uint32_t v23 = (s_min[t][2]) | ((uint32_t)s_max[t][2] << 8) |
		               ((uint32_t)s_min[t][3] << 16) | ((uint32_t)s_max[t][3] << 24);
		ipa_wr(IPA_REG_SRC_RSRC_GRP_01(t), v01);
		ipa_wr(IPA_REG_SRC_RSRC_GRP_23(t), v23);
	}

	/* Dest resource groups 0..2 across 2 resource types */
	static const uint8_t d_min[2][4] = {
		{ 4, 4, 3, 0 }, /* DATA_SECTORS */
		{ 2, 1, 1, 0 }, /* DPS_DMARS */
	};
	static const uint8_t d_max[2][4] = {
		{  4,  4, 3, 0 },
		{ 63, 63, 2, 0 },
	};
	for (uint32_t t = 0; t < 2; t++) {
		uint32_t v01 = (d_min[t][0]) | ((uint32_t)d_max[t][0] << 8) |
		               ((uint32_t)d_min[t][1] << 16) | ((uint32_t)d_max[t][1] << 24);
		uint32_t v23 = (d_min[t][2]) | ((uint32_t)d_max[t][2] << 8);
		ipa_wr(IPA_REG_DST_RSRC_GRP_01(t), v01);
		ipa_wr(IPA_REG_DST_RSRC_GRP_23(t), v23);
	}
}

static void ipa_config_endpoints(void) {
	/* 1. EP 5: AP_COMMAND_TX (DMA mode=3 -> EP 9, rsrc_grp=1, seq=IPA_SEQ_DMA=0) */
	ipa_wr(IPA_REG_ENDP_INIT_CTRL(EP_CMD_TX), 0U);
	ipa_wr(IPA_REG_ENDP_INIT_CFG(EP_CMD_TX), 0U);
	ipa_wr(IPA_REG_ENDP_INIT_NAT(EP_CMD_TX), 0U);
	ipa_wr(IPA_REG_ENDP_INIT_HDR(EP_CMD_TX), 0U);
	ipa_wr(IPA_REG_ENDP_INIT_HDR_EXT(EP_CMD_TX), 0U);
	ipa_wr(IPA_REG_ENDP_INIT_MODE(EP_CMD_TX), 3U | (EP_LAN_RX << 4)); /* IPA_DMA=3 */
	ipa_wr(IPA_REG_ENDP_INIT_AGGR(EP_CMD_TX), 0U);
	ipa_wr(IPA_REG_ENDP_INIT_DEAGGR(EP_CMD_TX), 0U);
	ipa_wr(IPA_REG_ENDP_INIT_RSRC_GRP(EP_CMD_TX), 1U);
	ipa_wr(IPA_REG_ENDP_INIT_SEQ(EP_CMD_TX), 0U); /* IPA_SEQ_DMA */
	ipa_wr(IPA_REG_ENDP_STATUS(EP_CMD_TX), 0U);

	/* 2. EP 9: AP_LAN_RX (rsrc_grp=1, status_en=1) */
	ipa_wr(IPA_REG_ENDP_INIT_CTRL(EP_LAN_RX), 0U);
	ipa_wr(IPA_REG_ENDP_INIT_CFG(EP_LAN_RX), 0U);
	ipa_wr(IPA_REG_ENDP_INIT_HDR(EP_LAN_RX), 0U);
	ipa_wr(IPA_REG_ENDP_INIT_HDR_EXT(EP_LAN_RX), 2U << 10); /* 4B pad align */
	ipa_wr(IPA_REG_ENDP_INIT_AGGR(EP_LAN_RX), 0U); /* bypass aggr for simple RX */
	ipa_wr(IPA_REG_ENDP_INIT_RSRC_GRP(EP_LAN_RX), 1U);
	ipa_wr(IPA_REG_ENDP_STATUS(EP_LAN_RX), 1U); /* STATUS_EN=1 */
	ipa_wr(IPA_REG_ENDP_INIT_HOL_EN(EP_LAN_RX), 0U);

	/* 3. EP 2: AP_MODEM_TX (QMAP v1 4-byte hdr, rsrc_grp=1, status -> EP 12) */
	ipa_wr(IPA_REG_ENDP_INIT_CTRL(EP_MODEM_TX), 0U);
	ipa_wr(IPA_REG_ENDP_INIT_CFG(EP_MODEM_TX), 0U); /* software csum (no offload) */
	ipa_wr(IPA_REG_ENDP_INIT_NAT(EP_MODEM_TX), 0U);
	/* For QMAP TX, HDR_LEN=4, HDR_OFST_METADATA_VALID=1 (bit6), HDR_OFST_METADATA=0 (modem assumes 0) */
	ipa_wr(IPA_REG_ENDP_INIT_HDR(EP_MODEM_TX), 4U | (1U << 6));
	/* For QMAP TX, HDR_ENDIANNESS=1 (big-endian) ONLY; RMNet does not pad UL packets */
	ipa_wr(IPA_REG_ENDP_INIT_HDR_EXT(EP_MODEM_TX), 1U);
	ipa_wr(IPA_REG_ENDP_INIT_MODE(EP_MODEM_TX), 0U); /* BASIC routing mode */
	ipa_wr(IPA_REG_ENDP_INIT_AGGR(EP_MODEM_TX), 0U); /* BYPASS on UL */
	ipa_wr(IPA_REG_ENDP_INIT_DEAGGR(EP_MODEM_TX), 0U);
	ipa_wr(IPA_REG_ENDP_INIT_RSRC_GRP(EP_MODEM_TX), 1U);
	/* IPA_SEQ_2_PASS_SKIP_LAST_UC=0x04, IPA_SEQ_REP_DMA_PARSER=0x08 */
	ipa_wr(IPA_REG_ENDP_INIT_SEQ(EP_MODEM_TX), 0x04U | (0x08U << 8));
	ipa_wr(IPA_REG_ENDP_STATUS(EP_MODEM_TX), 1U | (EP_MODEM_AP_RX << 1));
	ipa_wr(IPA_REG_ENDP_HSH_CFG(EP_MODEM_TX), 0U);

	/* 4. EP 10: AP_MODEM_RX (QMAP v1 DL, aggregation enabled, rsrc_grp=1) */
	ipa_wr(IPA_REG_ENDP_INIT_CTRL(EP_MODEM_RX), 0U);
	ipa_wr(IPA_REG_ENDP_INIT_CFG(EP_MODEM_RX), 0U);
	/* HDR_LEN=4, HDR_OFST_METADATA_VALID=1(b6), HDR_OFST_METADATA=1(mux_id @ off 1),
	 * HDR_OFST_PKT_SIZE_VALID=1(b19), HDR_OFST_PKT_SIZE=2(pkt_len @ off 2) */
	ipa_wr(IPA_REG_ENDP_INIT_HDR(EP_MODEM_RX),
	    4U | (1U << 6) | (1U << 7) | (1U << 19) | (2U << 20));
	/* HDR_ENDIANNESS=1(b0), HDR_TOTAL_LEN_OR_PAD_VALID=1(b1), HDR_PAYLOAD_LEN_INC_PADDING=1(b3) */
	ipa_wr(IPA_REG_ENDP_INIT_HDR_EXT(EP_MODEM_RX), 1U | (1U << 1) | (1U << 3));
	/* cpu_to_be32(0x000000ff) = 0xff000000: extract mux_id from modem metadata */
	ipa_wr(IPA_REG_ENDP_INIT_HDR_MD_MSK(EP_MODEM_RX), 0xff000000U);
	/* AGGR_EN=1 (ENABLE), AGGR_TYPE=6 (IPA_QCMAP), BYTE_LIMIT=4 (4KB), TIME_LIMIT=5, SW_EOF_ACTIVE=1 */
	ipa_wr(IPA_REG_ENDP_INIT_AGGR(EP_MODEM_RX),
	    1U | (6U << 2) | (4U << 5) | (5U << 10) | (1U << 21));
	ipa_wr(IPA_REG_ENDP_INIT_RSRC_GRP(EP_MODEM_RX), 1U);
	ipa_wr(IPA_REG_ENDP_STATUS(EP_MODEM_RX), 0U);
	ipa_wr(IPA_REG_ENDP_INIT_HOL_EN(EP_MODEM_RX), 0U);
}

static int ipa_init_sram_and_tables(void) {
	/* Zero SRAM regions and write 0xdeadbeef canaries per ipa_data-v3.5.1.c */
	static const struct { uint16_t off; uint16_t sz; uint8_t canaries; } regs[] = {
		{ 0x0288, 0x0078, 2 }, /* V4_FILTER_HASHED */
		{ 0x0308, 0x0078, 2 }, /* V4_FILTER */
		{ 0x0388, 0x0078, 2 }, /* V6_FILTER_HASHED */
		{ 0x0408, 0x0078, 2 }, /* V6_FILTER */
		{ 0x0488, 0x0078, 2 }, /* V4_ROUTE_HASHED */
		{ 0x0508, 0x0078, 2 }, /* V4_ROUTE */
		{ 0x0588, 0x0078, 2 }, /* V6_ROUTE_HASHED */
		{ 0x0608, 0x0078, 2 }, /* V6_ROUTE */
		{ 0x0688, 0x0140, 2 }, /* MODEM_HEADER */
		{ 0x07d0, 0x0200, 2 }, /* MODEM_PROC_CTX */
		{ 0x09d0, 0x0200, 0 }, /* AP_PROC_CTX */
		/* Do NOT zero MODEM (0x0bd8) via CPU while modem is already running! */
	};
	/* Initialize IPA SRAM canaries and zero regions directly via CPU MMIO (ipa_shm) */
	for (unsigned i = 0; i < sizeof(regs)/sizeof(regs[0]); i++) {
		if (regs[i].canaries) {
			uint16_t off = (uint16_t)(regs[i].off - regs[i].canaries * 4U);
			for (uint8_t c = 0; c < regs[i].canaries; c++) {
				*(volatile uint32_t *)(g_ipa.ipa_shm + off + c * 4U) = 0xdeadbeefU;
			}
		}
		for (uint16_t z = 0; z < regs[i].sz; z += 4U) {
			*(volatile uint32_t *)(g_ipa.ipa_shm + regs[i].off + z) = 0U;
		}
	}
	/* Canary before UC_EVENT_RING (0x1c00) */
	*(volatile uint32_t *)(g_ipa.ipa_shm + 0x1bfcU) = 0xdeadbeefU;
	__asm__ volatile("dsb sy" ::: "memory");
	return 0;
}

static int ipa_init_tables_cmd(void) {
	int rc;
	/* Filter tables: 1 bitmap slot + 3 filtering endpoints (EP 2, 3, 6) = 4 * 8 = 0x20 bytes */
	rc = ipa_cmd_fltrt_init(IPA_CMD_IP_V4_FILTER_INIT, 0x0308, 0x0020, 0x0288, 0x0020);
	if (rc != 0) return rc;
	rc = ipa_cmd_fltrt_init(IPA_CMD_IP_V6_FILTER_INIT, 0x0408, 0x0020, 0x0388, 0x0020);
	if (rc != 0) return rc;
	/* Routing tables: 15 slots * 8 = 0x78 bytes */
	rc = ipa_cmd_fltrt_init(IPA_CMD_IP_V4_ROUTING_INIT, 0x0508, 0x0078, 0x0488, 0x0078);
	if (rc != 0) return rc;
	rc = ipa_cmd_fltrt_init(IPA_CMD_IP_V6_ROUTING_INIT, 0x0608, 0x0078, 0x0588, 0x0078);
	if (rc != 0) return rc;

	/* Initialize local header memory (MODEM_HEADER @ 0x0688, size 0x140) */
	struct ipa_cmd_hdr_init_local hcmd;
	bzero(&hcmd, sizeof(hcmd));
	hcmd.hdr_table_addr = g_ipa.zero_buf_pa;
	hcmd.flags = (0x140U & 0xfffU) | (((g_ipa.shm_baddr + 0x0688U) & 0xffffU) << 12);
	rc = ipa_send_imm_cmd(IPA_CMD_HDR_INIT_LOCAL, &hcmd, sizeof(hcmd));
	if (rc != 0) return rc;

	/* Zero MODEM_PROC_CTX, AP_PROC_CTX, and MODEM SRAM regions via DMA (per Linux ipa_mem_setup) */
	rc = ipa_cmd_dma_shm(0x07d0U, 0x0200U, g_ipa.zero_buf_pa);
	if (rc != 0) return rc;
	rc = ipa_cmd_dma_shm(0x09d0U, 0x0200U, g_ipa.zero_buf_pa);
	if (rc != 0) return rc;
	rc = ipa_cmd_dma_shm(0x0bd8U, 0x1024U, g_ipa.zero_buf_pa);
	if (rc != 0) return rc;

	/* Flush filter & router hash caches */
	struct ipa_cmd_reg_write wcmd;
	bzero(&wcmd, sizeof(wcmd));
	wcmd.offset = IPA_REG_FILT_ROUT_HASH_FLUSH;
	wcmd.value = 0x1111U;
	wcmd.value_mask = 0x1111U;
	rc = ipa_send_imm_cmd(IPA_CMD_REGISTER_WRITE, &wcmd, sizeof(wcmd));
	return rc;
}

/* ---- QMAP v1 RX/TX & pdp_ip0 XNU ifnet ------------------------------------ */
static void ipa_repost_rx_slot(struct ipa_chan *c, uint64_t base_pa, uint32_t slot, uint16_t sz) {
	uint64_t pa = base_pa + (uint64_t)slot * sz;
	(void)gsi_submit_tre(c, pa, sz, GSI_TRE_TYPE_XFER, GSI_TRE_FLAG_IEOT, true);
}

static void ipa_deliver_qmap_rx(const uint8_t *buf, uint32_t total_len) {
	uint32_t off = 0;
	while (off + 4U <= total_len) {
		uint8_t cd_pad = buf[off];
		uint8_t mux_id = buf[off + 1U];
		uint16_t pkt_len = (uint16_t)(((uint16_t)buf[off + 2U] << 8) | (uint16_t)buf[off + 3U]);
		uint32_t frame_len = 4U + (uint32_t)pkt_len;
		if (pkt_len == 0 || off + frame_len > total_len) {
			g_ipa.rx_drops++;
			break;
		}
		if (cd_pad & 0x80U) {
			/* QMAP control command (e.g. flow control) */
			g_ipa.qmap_ctrl_pkts++;
		} else {
			uint8_t pad = cd_pad & 0x3fU;
			if (pad < pkt_len && g_ipa.pdp_ifp != NULL) {
				uint32_t ip_len = (uint32_t)pkt_len - pad;
				const uint8_t *ip = buf + off + 4U;
				uint8_t ver = ip[0] >> 4;
				if ((ver == 4U || ver == 6U) && ip_len >= 20U) {
					mbuf_t m = NULL;
					if (mbuf_allocpacket(MBUF_DONTWAIT, ip_len, NULL, &m) == 0 && m != NULL) {
						if (mbuf_copyback(m, 0, ip_len, ip, MBUF_DONTWAIT) == 0) {
							mbuf_pkthdr_setrcvif(m, g_ipa.pdp_ifp);
							struct ifnet_stat_increment_param st;
							bzero(&st, sizeof(st));
							st.packets_in = 1;
							st.bytes_in = ip_len;
							if (ifnet_input(g_ipa.pdp_ifp, m, &st) == 0) {
								g_ipa.rx_pkts++;
								g_ipa.rx_bytes += ip_len;
							} else {
								g_ipa.rx_drops++;
							}
						} else {
							mbuf_freem(m);
							g_ipa.rx_drops++;
						}
					} else {
						g_ipa.rx_drops++;
					}
				} else {
					g_ipa.rx_drops++;
				}
			}
		}
		(void)mux_id;
		off += frame_len;
	}
}

static void ipa_poll_thread(__unused void *arg, __unused wait_result_t wr) {
	struct gsi_event ev;
	while (g_ipa.poll_running) {
		int work = 0;
		if (g_ipa.hw_up) {
			/* 1. Drain AP_MODEM_RX (ch=6, ep=10) */
			if (g_ipa.wan_up) while (gsi_poll_ev(&g_ipa.ch_modem_rx, &ev)) {
				work++;
				uint32_t tre_idx = g_ipa.ch_modem_rx.tre_rp;
				if (ev.xfer_ptr >= g_ipa.ch_modem_rx.tre_pa &&
				    ev.xfer_ptr < g_ipa.ch_modem_rx.tre_pa + (uint64_t)RING_TRE_COUNT * sizeof(struct gsi_tre)) {
					tre_idx = (uint32_t)((ev.xfer_ptr - g_ipa.ch_modem_rx.tre_pa) / sizeof(struct gsi_tre));
				}
				uint64_t buf_pa = g_ipa.ch_modem_rx.tre_va[tre_idx].addr;
				uint32_t slot = (uint32_t)((buf_pa - g_ipa.rx_buf_pa) / MODEM_RX_BUF_SZ);
				g_ipa.ch_modem_rx.tre_rp = (tre_idx + 1U) & (RING_TRE_COUNT - 1U);
				if (slot < MODEM_RX_SLOTS) {
					uint8_t *va = g_ipa.rx_buf_va + (size_t)slot * MODEM_RX_BUF_SZ;
					if (ev.len > 0 && ev.len <= MODEM_RX_BUF_SZ) {
						ipa_dma_inv(va, ev.len);
						ipa_deliver_qmap_rx(va, ev.len);
					}
					ipa_repost_rx_slot(&g_ipa.ch_modem_rx, g_ipa.rx_buf_pa, slot, MODEM_RX_BUF_SZ);
				}
			}
			/* 2. Drain AP_MODEM_TX completions (ch=3, ep=2) */
			if (g_ipa.wan_up) while (gsi_poll_ev(&g_ipa.ch_modem_tx, &ev)) {
				work++;
				lck_mtx_lock(g_ipa.lock);
				g_ipa.ch_modem_tx.tre_rp = (g_ipa.ch_modem_tx.tre_rp + 1U) & (RING_TRE_COUNT - 1U);
				if (g_ipa.tx_inflight > 0) g_ipa.tx_inflight--;
				lck_mtx_unlock(g_ipa.lock);
			}
			/* 3. Drain AP_LAN_RX (ch=5, ep=9) */
			while (gsi_poll_ev(&g_ipa.ch_lan_rx, &ev)) {
				work++;
				g_ipa.lan_rx_pkts++;
				uint32_t tre_idx = g_ipa.ch_lan_rx.tre_rp;
				if (ev.xfer_ptr >= g_ipa.ch_lan_rx.tre_pa &&
				    ev.xfer_ptr < g_ipa.ch_lan_rx.tre_pa + (uint64_t)RING_TRE_COUNT * sizeof(struct gsi_tre)) {
					tre_idx = (uint32_t)((ev.xfer_ptr - g_ipa.ch_lan_rx.tre_pa) / sizeof(struct gsi_tre));
				}
				uint64_t buf_pa = g_ipa.ch_lan_rx.tre_va[tre_idx].addr;
				uint32_t slot = (uint32_t)((buf_pa - g_ipa.lan_rx_pa) / LAN_RX_BUF_SZ);
				g_ipa.ch_lan_rx.tre_rp = (tre_idx + 1U) & (RING_TRE_COUNT - 1U);
				if (slot < LAN_RX_SLOTS) {
					ipa_repost_rx_slot(&g_ipa.ch_lan_rx, g_ipa.lan_rx_pa, slot, LAN_RX_BUF_SZ);
				}
			}
		}
		if (work == 0) {
			delay_for_interval(2, NSEC_PER_MSEC);   /* true 2ms sleep (0% CPU) */
		} else {
			delay_for_interval(200, NSEC_PER_USEC); /* true 200us sleep during burst */
		}
	}
	thread_terminate(current_thread());
}

/* ---- XNU ifnet Callbacks (pdp_ip0) ---------------------------------------- */
static errno_t ipa_pdp_demux(__unused ifnet_t ifp, mbuf_t data,
    __unused char *hdr, protocol_family_t *proto) {
	while (data != NULL && mbuf_len(data) < 1) data = mbuf_next(data);
	if (data == NULL || proto == NULL) return ENOENT;
	uint8_t ver = (*(const uint8_t *)mbuf_data(data)) >> 4;
	if (ver == 4U) { *proto = PF_INET; return 0; }
	if (ver == 6U) { *proto = PF_INET6; return 0; }
	return ENOENT;
}

static errno_t ipa_pdp_framer(__unused ifnet_t ifp, __unused mbuf_t *pkt,
    __unused const struct sockaddr *dst, __unused IFNET_LLADDR_T ll,
    __unused IFNET_FRAME_TYPE_T ft, u_int32_t *pre, u_int32_t *post) {
	if (pre) *pre = 0;
	if (post) *post = 0;
	return 0;
}

static errno_t ipa_pdp_add_proto(__unused ifnet_t ifp, protocol_family_t proto,
    __unused const struct ifnet_demux_desc *d, __unused u_int32_t c) {
	return (proto == PF_INET || proto == PF_INET6) ? 0 : ENOPROTOOPT;
}

static errno_t ipa_pdp_del_proto(__unused ifnet_t ifp, __unused protocol_family_t proto) {
	return 0;
}

static errno_t ipa_pdp_proto_input(ifnet_t ifp, protocol_family_t proto,
    mbuf_t m, __unused char *hdr) {
	if (proto_input(proto, m) != 0) {
		mbuf_freem(m);
		ifnet_stat_increment_in(ifp, 0, 0, 1);
	}
	return 0;
}

static errno_t ipa_pdp_proto_pre_output(__unused ifnet_t ifp, protocol_family_t proto,
    __unused mbuf_t *pkt, __unused const struct sockaddr *dst,
    __unused void *rt, char *ft, __unused char *ll) {
	if (ft) *(protocol_family_t *)(void *)ft = proto;
	return 0;
}

static errno_t ipa_pdp_attach_proto(ifnet_t ifp, protocol_family_t proto) {
	struct ifnet_attach_proto_param p;
	bzero(&p, sizeof(p));
	p.input = ipa_pdp_proto_input;
	p.pre_output = ipa_pdp_proto_pre_output;
	errno_t rc = ifnet_attach_protocol(ifp, proto, &p);
	return (rc == EEXIST) ? 0 : rc;
}

static errno_t ipa_pdp_output(ifnet_t ifp, mbuf_t packet) {
	if (!g_ipa.hw_up) {
		mbuf_freem(packet);
		g_ipa.tx_drops++;
		return ENETDOWN;
	}
	size_t len = mbuf_pkthdr_len(packet);
	/* RMNet UL does not pad packets (HDR_TOTAL_LEN_OR_PAD_VALID=0 on EP_MODEM_TX) */
	size_t total_len = 4U + len;
	if (len == 0 || total_len > MODEM_TX_BUF_SZ) {
		mbuf_freem(packet);
		g_ipa.tx_drops++;
		return EMSGSIZE;
	}

	lck_mtx_lock(g_ipa.lock);
	if (g_ipa.tx_inflight >= MODEM_TX_SLOTS - 2U) {
		lck_mtx_unlock(g_ipa.lock);
		mbuf_freem(packet);
		g_ipa.tx_drops++;
		return ENOBUFS;
	}
	uint32_t slot = g_ipa.tx_head;
	g_ipa.tx_head = (g_ipa.tx_head + 1U) % MODEM_TX_SLOTS;
	uint8_t *buf = g_ipa.tx_buf_va + (size_t)slot * MODEM_TX_BUF_SZ;
	uint64_t pa = g_ipa.tx_buf_pa + (uint64_t)slot * MODEM_TX_BUF_SZ;

	/* QMAP v1 4-byte header: [0x00][mux_id][len_be16] */
	uint16_t qlen = (uint16_t)len;
	uint8_t tmp[MODEM_TX_BUF_SZ];
	tmp[0] = 0U;
	tmp[1] = (uint8_t)g_ipa.mux_id;
	tmp[2] = (uint8_t)(qlen >> 8);
	tmp[3] = (uint8_t)(qlen & 0xffU);
	mbuf_copydata(packet, 0, len, tmp + 4U);
	ipa_dma_copy(buf, tmp, total_len);

	int rc = gsi_submit_tre(&g_ipa.ch_modem_tx, pa, (uint16_t)total_len,
	    GSI_TRE_TYPE_XFER, GSI_TRE_FLAG_IEOT, true);
	if (rc == 0) {
		g_ipa.tx_inflight++;
		g_ipa.tx_pkts++;
		g_ipa.tx_bytes += len;
		ifnet_stat_increment_out(ifp, 1, (u_int32_t)len, 0);
	} else {
		g_ipa.tx_drops++;
		ifnet_stat_increment_out(ifp, 0, 0, 1);
	}
	lck_mtx_unlock(g_ipa.lock);
	mbuf_freem(packet);
	return rc;
}

static errno_t ipa_pdp_ioctl(ifnet_t ifp, u_long cmd, void *data) {
	switch (cmd) {
	case SIOCSIFMTU:
		if (data) {
			struct ifreq *ifr = (struct ifreq *)data;
			if (ifr->ifr_mtu >= 576 && ifr->ifr_mtu <= 1500) {
				g_ipa.mtu = (uint32_t)ifr->ifr_mtu;
				ifnet_set_mtu(ifp, g_ipa.mtu);
			}
		}
		return 0;
	case SIOCSIFFLAGS:
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

static void ipa_attach_ifnet(void) {
	if (g_ipa.ifnet_attached) return;
	(void)proto_register_plumber(PF_INET, IFNET_FAMILY_CELLULAR, ipa_pdp_attach_proto, NULL);
	(void)proto_register_plumber(PF_INET6, IFNET_FAMILY_CELLULAR, ipa_pdp_attach_proto, NULL);

	struct ifnet_init_eparams init;
	bzero(&init, sizeof(init));
	init.ver = IFNET_INIT_CURRENT_VERSION;
	init.len = sizeof(init);
	init.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
	init.uniqueid = "polaris-pdp0";
	init.uniqueid_len = 12;
	init.name = "pdp_ip";
	init.unit = 0;
	init.family = IFNET_FAMILY_CELLULAR;
	init.type = IFT_CELLULAR;
	init.output = ipa_pdp_output;
	init.demux = ipa_pdp_demux;
	init.add_proto = ipa_pdp_add_proto;
	init.del_proto = ipa_pdp_del_proto;
	init.framer_extended = ipa_pdp_framer;
	init.ioctl = ipa_pdp_ioctl;

	ifnet_t ifp = NULL;
	if (ifnet_allocate_extended(&init, &ifp) != 0 || ifp == NULL) {
		printf("polaris_ipa: ifnet_allocate_extended failed\n");
		return;
	}
	ifnet_set_capabilities_enabled(ifp, 0, -1);
	ifnet_set_addrlen(ifp, 0);
	ifnet_set_hdrlen(ifp, 0);
	ifnet_set_mtu(ifp, g_ipa.mtu);
	ifnet_set_baudrate(ifp, 150U * 1000U * 1000U);
	ifnet_set_flags(ifp, IFF_POINTOPOINT | IFF_MULTICAST | IFF_NOARP | IFF_UP | IFF_RUNNING, 0xFFFFU);
	ifnet_set_offload(ifp, 0);
	if (ifnet_attach(ifp, NULL) != 0) {
		ifnet_release(ifp);
		printf("polaris_ipa: ifnet_attach failed\n");
		return;
	}
	bpfattach(ifp, DLT_RAW, 0);
	g_ipa.pdp_ifp = ifp;
	g_ipa.ifnet_attached = true;
	printf("polaris_ipa: attached pdp_ip0 (mtu=%u mux=%u)\n", g_ipa.mtu, g_ipa.mux_id);
}

static vm_offset_t polaris_ipa_smmu_va(void);

/* ---- Hardware Start / Stop ------------------------------------------------ */
static int polaris_ipa_step_chans(void) {
	/* 1. Vote RPMh BCM clocks */
	ipa_vote_clocks();
	delay(5000);

	/* 2. Map MMIO (Device-nGnRnE) & allocate 1 MiB contiguous HLOS DMA pool */
	if (!g_ipa.mapped) {
		g_ipa.ipa_reg = ml_io_map((vm_offset_t)IPA_REG_PA, (vm_size_t)IPA_REG_SZ);
		g_ipa.ipa_shm = ml_io_map((vm_offset_t)IPA_SHM_PA, (vm_size_t)IPA_SHM_SZ);
		g_ipa.gsi_reg = ml_io_map((vm_offset_t)GSI_PA, (vm_size_t)GSI_SZ);
		g_ipa.imem_va = ml_io_map((vm_offset_t)IPA_IMEM_PA, (vm_size_t)IPA_IMEM_SZ);
		/* Allocate 2 MiB contiguous HLOS RAM via kmem_alloc_contig and map via CB44 */
		vm_offset_t kva = 0;
		kern_return_t kr = kmem_alloc_contig(kernel_map, &kva, 0x200000U, 0x1fffffU, 0, 0x1ffU, KMA_NOPAGEWAIT, VM_KERN_MEMORY_IOKIT);
		if (kr != KERN_SUCCESS || !kva) {
			/* Fallback without 2MB physical alignment: we map two 2MB blocks and offset dma_pa */
			kr = kmem_alloc_contig(kernel_map, &kva, 0x200000U, 0xfffU, 0, 0, KMA_NOPAGEWAIT, VM_KERN_MEMORY_IOKIT);
		}
		if (kr != KERN_SUCCESS || !kva) {
			printf("polaris_ipa: kmem_alloc_contig 2MiB failed (%d)\n", kr);
			return ENOMEM;
		}
		ppnum_t ppn = pmap_find_phys(kernel_pmap, (addr64_t)kva);
		uint64_t real_pa = ((uint64_t)ppn) << 12;
		uint64_t base_2m = real_pa & ~0x1fffffULL;
		g_ipa.dma_kva = kva;
		g_ipa.dma_pa  = 0x40000000ULL + (real_pa - base_2m); /* Exact 32-bit IOVA -> real_pa */
		g_ipa.dma_va  = ml_io_map_wcomb((vm_offset_t)real_pa, 0x200000U);
		if (!g_ipa.ipa_reg || !g_ipa.gsi_reg || !g_ipa.dma_va) {
			printf("polaris_ipa: io_map failed\n");
			return ENOMEM;
		}
		ipa_dma_zero((void *)g_ipa.dma_va, 0x100000U);
		printf("polaris_ipa: DMA pool 2MiB IOVA %#llx -> PA %#llx (base2m=%#llx)\n",
		    (unsigned long long)g_ipa.dma_pa, (unsigned long long)real_pa, (unsigned long long)base_2m);
		/* Update CB44 L1[1] -> L2_40[0..1] = base_2m, base_2m+2MB (2MB blocks) and TLBI */
		{
			vm_offset_t ptv = ml_io_map_wcomb(0xE11F0000ULL, 0x4000U);
			if (ptv) {
				volatile uint64_t *l1 = (volatile uint64_t *)ptv;
				volatile uint64_t *l2_40 = (volatile uint64_t *)(ptv + 0x3000U);
				ipa_dma_zero((void *)(ptv + 0x3000U), 0x1000U);
				l2_40[0] = base_2m | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
				l2_40[1] = (base_2m + 0x200000ULL) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
				l1[1] = 0xE11F3000ULL | 3ULL;
				__asm__ volatile("dsb sy" ::: "memory");
				vm_offset_t as = polaris_ipa_smmu_va();
				if (as) {
					*(volatile uint32_t *)(as + 0x68) = 0u;
					*(volatile uint32_t *)(as + 0x70) = 0u;
					for (int i = 0; i < 1000 && (*(volatile uint32_t *)(as + 0x74) & 1u); i++) delay(1);
				}
			}
		}
		uint64_t off = 0x10000ULL; /* skip 0xE1000000..0xE100FFFF in case of low-page protection */
		struct ipa_chan *chs[4] = { &g_ipa.ch_cmd, &g_ipa.ch_lan_rx, &g_ipa.ch_modem_tx, &g_ipa.ch_modem_rx };
		const uint32_t cids[4] = { CH_CMD_TX, CH_LAN_RX, CH_MODEM_TX, CH_MODEM_RX };
		const uint32_t eids[4] = { EV_CMD_TX, EV_LAN_RX, EV_MODEM_TX, EV_MODEM_RX };
		const uint32_t epids[4] = { EP_CMD_TX, EP_LAN_RX, EP_MODEM_TX, EP_MODEM_RX };
		const bool dirs[4] = { true, false, true, false };
		const uint32_t tlvs[4] = { 20, 8, 16, 8 };
		for (int i = 0; i < 4; i++) {
			chs[i]->ch_id = cids[i];
			chs[i]->ev_id = eids[i];
			chs[i]->ep_id = epids[i];
			chs[i]->toward_ipa = dirs[i];
			chs[i]->is_cmd = (i == 0);
			chs[i]->tlv_count = tlvs[i];
			chs[i]->ev_pa = g_ipa.dma_pa + off;
			chs[i]->ev_va = (struct gsi_event *)(g_ipa.dma_va + off);
			off += 0x1000ULL;
			chs[i]->tre_pa = g_ipa.dma_pa + off;
			chs[i]->tre_va = (struct gsi_tre *)(g_ipa.dma_va + off);
			off += 0x1000ULL;
		}
		g_ipa.cmd_buf_pa = g_ipa.dma_pa + off;
		g_ipa.cmd_buf_va = (uint8_t *)(g_ipa.dma_va + off);
		off += 0x1000ULL;

		g_ipa.zero_buf_pa = g_ipa.dma_pa + off;
		g_ipa.zero_buf_va = (uint8_t *)(g_ipa.dma_va + off);
		ipa_dma_zero(g_ipa.zero_buf_va, 0x2000U);
		off += 0x2000ULL;

		g_ipa.canary_buf_pa = g_ipa.dma_pa + off;
		g_ipa.canary_buf_va = (uint32_t *)(g_ipa.dma_va + off);
		for (int i = 0; i < 16; i++) ((volatile uint32_t *)g_ipa.canary_buf_va)[i] = 0xdeadbeefU;
		ipa_dma_clean(g_ipa.canary_buf_va, 64U);
		off += 0x1000ULL;

		g_ipa.empty_tbl_pa = g_ipa.dma_pa + off;
		g_ipa.empty_tbl_va = (uint64_t *)(g_ipa.dma_va + off);
		ipa_dma_zero(g_ipa.empty_tbl_va, 0x1000U);
		/* Route table slots at +0x000 must point to 64-bit zero rule (zero_buf_pa) */
		for (int i = 0; i < 32; i++) {
			((volatile uint64_t *)g_ipa.empty_tbl_va)[i] = g_ipa.zero_buf_pa;
		}
		/* Filter table at +0x100 (index 32): slot 0 = (filtered << 1) for EP 2, 3, 6 = 0x98,
		 * followed by zero_buf_pa pointers per Linux ipa_table.c! */
		((volatile uint64_t *)g_ipa.empty_tbl_va)[32] = ((1ULL << 2) | (1ULL << 3) | (1ULL << 6)) << 1;
		for (int i = 33; i < 48; i++) {
			((volatile uint64_t *)g_ipa.empty_tbl_va)[i] = g_ipa.zero_buf_pa;
		}
		__asm__ volatile("dsb sy" ::: "memory");
		off += 0x1000ULL;

		g_ipa.lan_rx_pa = g_ipa.dma_pa + off;
		g_ipa.lan_rx_va = (uint8_t *)(g_ipa.dma_va + off);
		off += (uint64_t)LAN_RX_SLOTS * LAN_RX_BUF_SZ;

		g_ipa.tx_buf_pa = g_ipa.dma_pa + off;
		g_ipa.tx_buf_va = (uint8_t *)(g_ipa.dma_va + off);
		off += (uint64_t)MODEM_TX_SLOTS * MODEM_TX_BUF_SZ;

		g_ipa.rx_buf_pa = g_ipa.dma_pa + off;
		g_ipa.rx_buf_va = (uint8_t *)(g_ipa.dma_va + off);
		off += (uint64_t)MODEM_RX_SLOTS * MODEM_RX_BUF_SZ;

		g_ipa.mapped = true;
	}

	/* 3. Probe hardware identity & GSI status */
	g_ipa.flavor0 = ipa_rd(IPA_REG_FLAVOR_0);
	uint32_t shm_reg = ipa_rd(IPA_REG_SHARED_MEM_SIZE);
	g_ipa.shm_size = (shm_reg & 0xffffU) * 8U;
	g_ipa.shm_baddr = ((shm_reg >> 16) & 0xffffU) * 8U;
	g_ipa.gsi_status = gsi_rd(GSI_REG_STATUS);
	g_ipa.gsi_status_alt = gsi_rd(0x1b000U);
	g_ipa.gsi_hw_param2 = gsi_rd(0x1f040U);
	printf("polaris_ipa: flavor0=%#x shm_sz=%#x shm_baddr=%#x gsi_st=%#x alt=%#x hwp2=%#x\n",
	    g_ipa.flavor0, g_ipa.shm_size, g_ipa.shm_baddr,
	    g_ipa.gsi_status, g_ipa.gsi_status_alt, g_ipa.gsi_hw_param2);

	if ((g_ipa.gsi_status & 1U) == 0) {
		g_ipa.last_err = ENODEV;
		return ENODEV;
	}

	/* 4. Configure IPA v3.5.1 global registers matching Linux ipa_main.c */
	ipa_wr(IPA_REG_BCR, 0x3bU); /* BIT(0)|BIT(1)|BIT(3)|BIT(4)|BIT(5) */
	ipa_wr(IPA_REG_QSB_MAX_WRITES, 8U | (4U << 4));
	ipa_wr(IPA_REG_QSB_MAX_READS, 8U | (12U << 4));
	ipa_wr(IPA_REG_COUNTER_CFG, 15U << 4); /* AGGR_GRANULARITY (bits 8:4) = 500us at 32kHz */
	ipa_wr(IPA_REG_ROUTE, ((EP_LAN_RX & 0x1fU) << 1) | ((EP_LAN_RX & 0x1fU) << 17)); /* ROUTE_DIS=0, DEF_PIPE=[5:1], FRAG_DEF_PIPE=[21:17] */
	ipa_wr(IPA_REG_LOCAL_PKT_PROC_CNTXT, g_ipa.shm_baddr + 0x07d0U);
	ipa_wr(IPA_REG_IDLE_INDICATION_CFG, 256U); /* Linux ipa_hardware_dcd_config(256, false) */
	ipa_wr(IPA_REG_IRQ_EN, 0U);
	ipa_wr(IPA_REG_IRQ_CLR, 0xffffffffU);
	ipa_config_rsrc_groups();

	/* 5. Configure GSI global IRQ masks (ALL masked for polled mode) */
	gsi_wr(GSI_REG_CNTXT_INTSET, 1U);
	gsi_wr(GSI_REG_CNTXT_TYPE_IRQ_MSK, 0U);
	gsi_wr(GSI_REG_CNTXT_SRC_CH_IRQ_MSK, 0U);
	gsi_wr(GSI_REG_CNTXT_SRC_EV_CH_IRQ_MSK, 0U);
	gsi_wr(GSI_REG_CNTXT_SRC_IEOB_IRQ_MSK, 0U);
	gsi_wr(GSI_REG_CNTXT_GLOB_IRQ_EN, 0U);
	gsi_wr(GSI_REG_CNTXT_GSI_IRQ_EN, 0U);
	gsi_wr(GSI_REG_CNTXT_SRC_CH_IRQ_CLR, 0xffffffffU);
	gsi_wr(GSI_REG_CNTXT_SRC_EV_CH_IRQ_CLR, 0xffffffffU);
	gsi_wr(GSI_REG_CNTXT_SRC_IEOB_IRQ_CLR, 0xffffffffU);
	gsi_wr(GSI_REG_CNTXT_GLOB_IRQ_CLR, 0xffffffffU);
	gsi_wr(GSI_REG_CNTXT_GSI_IRQ_CLR, 0xffffffffU);
	gsi_wr(GSI_REG_ERROR_LOG, 0U);
	gsi_wr(GSI_REG_ERROR_LOG_CLR, 0xffffffffU);

	/* 6. Configure endpoints */
	ipa_config_endpoints();
	return 0;
}

static int polaris_ipa_step_gsi(void) {
	int rc;
	/* Match Linux ipa_setup(): start AP_COMMAND_TX (ch4) ONLY before ipa_mem_setup! */
	if ((rc = gsi_setup_chan(&g_ipa.ch_cmd)) != 0) {
		g_ipa.last_err = (uint32_t)rc;
		return rc;
	}
	return 0;
}

static int polaris_ipa_step_lan_rx(void) {
	int rc;
	if ((rc = gsi_setup_chan(&g_ipa.ch_lan_rx)) != 0) {
		g_ipa.last_err = (uint32_t)rc;
		return rc;
	}
	return 0;
}

static int polaris_ipa_step_wan(void) {
	int rc;
	if ((rc = gsi_setup_chan(&g_ipa.ch_modem_tx)) != 0 ||
	    (rc = gsi_setup_chan(&g_ipa.ch_modem_rx)) != 0) {
		g_ipa.last_err = (uint32_t)rc;
		return rc;
	}
	for (uint32_t i = 0; i < MODEM_RX_SLOTS; i++) {
		ipa_repost_rx_slot(&g_ipa.ch_modem_rx, g_ipa.rx_buf_pa, i, MODEM_RX_BUF_SZ);
	}
	g_ipa.wan_up = true;
	return 0;
}

static int polaris_ipa_step_finish(void) {
	int rc = ipa_init_sram_and_tables();
	if (rc != 0) {
		g_ipa.last_err = (uint32_t)rc;
		return rc;
	}
	rc = ipa_init_tables_cmd();
	if (rc != 0) {
		g_ipa.last_err = (uint32_t)rc;
		return rc;
	}
	for (uint32_t i = 0; i < LAN_RX_SLOTS; i++) {
		ipa_repost_rx_slot(&g_ipa.ch_lan_rx, g_ipa.lan_rx_pa, i, LAN_RX_BUF_SZ);
	}
	g_ipa.tx_inflight = 0;
	g_ipa.tx_head = 0;
	g_ipa.last_err = 0;
	g_ipa.hw_up = true;
	ipa_attach_ifnet();
	if (!g_ipa.poll_running) {
		g_ipa.poll_running = true;
		thread_t th = THREAD_NULL;
		if (kernel_thread_start(ipa_poll_thread, NULL, &th) == KERN_SUCCESS && th != THREAD_NULL) {
			thread_deallocate(th);
		}
	}
	printf("polaris_ipa: HW_UP OK (pdp_ip0 ready, shm_baddr=%#x)\n", g_ipa.shm_baddr);
	return 0;
}

static int polaris_ipa_hw_start(void) {
	if (g_ipa.hw_up) return 0;
	int rc = polaris_ipa_step_chans();
	if (rc != 0) return rc;
	rc = polaris_ipa_step_gsi();
	if (rc != 0) return rc;
	return polaris_ipa_step_finish();
}

static char g_smmu_buf[1024];
static vm_offset_t g_smmu_va = 0;
static vm_offset_t g_smmu_cbv = 0;

static vm_offset_t polaris_ipa_smmu_va(void) {
	if (!g_smmu_va) g_smmu_va = ml_io_map(0x15000000ULL, 0x80000ULL);
	return g_smmu_va;
}

static void polaris_ipa_smmu_dump(void) {
	vm_offset_t as = polaris_ipa_smmu_va();
	if (!as) { snprintf(g_smmu_buf, sizeof(g_smmu_buf), "map_fail"); return; }
	uint32_t scr0 = *(volatile uint32_t *)(as + 0x00);
	uint32_t idr0 = *(volatile uint32_t *)(as + 0x20);
	uint32_t idr1 = *(volatile uint32_t *)(as + 0x24);
	uint32_t gfsr = *(volatile uint32_t *)(as + 0x48);
	uint64_t gfar = (uint64_t)*(volatile uint32_t *)(as + 0x40) |
	                ((uint64_t)*(volatile uint32_t *)(as + 0x44) << 32);
	uint32_t syn0 = *(volatile uint32_t *)(as + 0x50);
	uint32_t syn1 = *(volatile uint32_t *)(as + 0x54);
	uint32_t syn2 = *(volatile uint32_t *)(as + 0x58);
	int pos = snprintf(g_smmu_buf, sizeof(g_smmu_buf),
	    "sCR0=%#x GFSR=%#x GFAR=%#llx SYN0=%#x SYN1=%#x SYN2=%#x nsmr=%u ncb=%u",
	    scr0, gfsr, (unsigned long long)gfar, syn0, syn1, syn2, idr0 & 0xffu, idr1 & 0xffu);
	uint32_t nsmr = idr0 & 0xffu;
	if (nsmr > 128) nsmr = 128;
	for (uint32_t i = 0; i < nsmr && pos < (int)sizeof(g_smmu_buf) - 48; i++) {
		uint32_t m = *(volatile uint32_t *)(as + 0x800 + 4 * i);
		if (m >> 31) {
			uint32_t s = *(volatile uint32_t *)(as + 0xc00 + 4 * i);
			pos += snprintf(g_smmu_buf + pos, sizeof(g_smmu_buf) - (size_t)pos,
			    " [%u:%#x/%#x->%#x]", i, m & 0x7fffu, (m >> 16) & 0x7fffu, s);
		}
	}
	if (g_smmu_cbv && pos < (int)sizeof(g_smmu_buf) - 96) {
		uint32_t fsr = *(volatile uint32_t *)(g_smmu_cbv + 0x58);
		uint64_t far = (uint64_t)*(volatile uint32_t *)(g_smmu_cbv + 0x60) |
		               ((uint64_t)*(volatile uint32_t *)(g_smmu_cbv + 0x64) << 32);
		uint32_t syn0 = *(volatile uint32_t *)(g_smmu_cbv + 0x68);
		uint32_t syn1 = *(volatile uint32_t *)(g_smmu_cbv + 0x6c);
		pos += snprintf(g_smmu_buf + pos, sizeof(g_smmu_buf) - (size_t)pos,
		    " CB_FSR=%#x CB_FAR=%#llx FSYN0=%#x FSYN1=%#x",
		    fsr, (unsigned long long)far, syn0, syn1);
	}
	printf("polaris_ipa: SMMU %s\n", g_smmu_buf);
}

static void polaris_ipa_smmu_clear_gfsr(void) {
	vm_offset_t as = polaris_ipa_smmu_va();
	if (as) {
		*(volatile uint32_t *)(as + 0x48) = 0xffffffffu;
		__asm__ volatile("dsb sy" ::: "memory");
	}
	if (g_smmu_cbv) {
		*(volatile uint32_t *)(g_smmu_cbv + 0x58) = 0xffffffffu;
		__asm__ volatile("dsb sy" ::: "memory");
	}
	if (g_ipa.mapped) {
		gsi_wr(GSI_REG_CNTXT_GSI_IRQ_CLR, 0xffffffffu);
	}
}

static void polaris_ipa_smmu_map_ipa(uint32_t sid, uint32_t mask, uint32_t req_cb) {
	vm_offset_t as = polaris_ipa_smmu_va();
	if (!as) return;
	uint32_t idr0 = *(volatile uint32_t *)(as + 0x20);
	uint32_t idr1 = *(volatile uint32_t *)(as + 0x24);
	uint32_t pagesz = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	uint32_t numpagendxb = (idr1 >> 28) & 7u;
	uint32_t cbbase = pagesz << (numpagendxb + 1);
	uint32_t nsmr = idr0 & 0xffu;
	uint32_t ncb  = idr1 & 0xffu;
	uint32_t cb = (req_cb == 0xffu) ? (ncb - 1u) : req_cb;

	/* Build real Stage-1 AArch64 LPAE 2MB identity page table (0xE1000000 + 0x14600000) */
	/* Place page tables at 0xE11F0000 (5 pages, below 4GB, WCOMB NC) */
	uint64_t pt_pa = 0xE11F0000ULL;
	uint64_t pt2_lo_pa = 0xE11F1000ULL; /* L1[0] -> 0x00000000..0x3FFFFFFF (IMEM 0x146bd000) */
	uint64_t pt2_hi_pa = 0xE11F2000ULL; /* L1[3] -> 0xC0000000..0xFFFFFFFF (DMA 0xE1000000) */
	uint64_t pt2_smem_pa = 0xE11F4000ULL; /* L1[2] -> 0x80000000..0xBFFFFFFF (SMEM 0x86000000) */
	vm_offset_t ptv = ml_io_map_wcomb((vm_offset_t)pt_pa, 0x5000U);
	if (!ptv) { snprintf(g_smmu_buf, sizeof(g_smmu_buf), "pt_map_fail"); return; }
	ipa_dma_zero((void *)ptv, 0x5000U);
	volatile uint64_t *l1 = (volatile uint64_t *)ptv;
	volatile uint64_t *l2_lo = (volatile uint64_t *)(ptv + 0x1000U);
	volatile uint64_t *l2_hi = (volatile uint64_t *)(ptv + 0x2000U);
	volatile uint64_t *l2_smem = (volatile uint64_t *)(ptv + 0x4000U);
	l1[0] = pt2_lo_pa | 3ULL;
	l1[2] = pt2_smem_pa | 3ULL;
	l1[3] = pt2_hi_pa | 3ULL;
	/* Map VA 0x00000000..0x00200000 -> dummy zeroed PA 0xE1200000 (prevent VA 0 fault) */
	vm_offset_t zv = ml_io_map_wcomb(0xE1200000ULL, 0x4000U);
	if (zv) ipa_dma_zero((void *)zv, 0x4000U);
	l2_lo[0] = 0xE1200000ULL | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
	/* Map 0x14600000..0x14800000 (2MB block, Device/NC) */
	uint64_t imem_blk = 0x14600000ULL;
	l2_lo[(imem_blk >> 21) & 0x1ffU] = imem_blk | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
	/* Map SMEM 0x86000000..0x86400000 (4MB, identity) per Linux ipa_smem_init() */
	l2_smem[(0x86000000ULL >> 21) & 0x1ffU] = 0x86000000ULL | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
	l2_smem[(0x86200000ULL >> 21) & 0x1ffU] = 0x86200000ULL | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
	/* Map 0xE1000000..0xE1200000 (2MB block, Normal NC attr0) */
	uint64_t dma_blk = 0xE1000000ULL;
	l2_hi[(dma_blk >> 21) & 0x1ffU] = dma_blk | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
	__asm__ volatile("dsb sy" ::: "memory");

	vm_offset_t c = ml_io_map(0x15000000ULL + cbbase + (uint64_t)cb * pagesz, pagesz);
	if (!c) { snprintf(g_smmu_buf, sizeof(g_smmu_buf), "cb_map_fail"); return; }
	g_smmu_cbv = c;

	*(volatile uint32_t *)(c + 0x00) = 0u; /* SCTLR off */
	*(volatile uint32_t *)(as + pagesz + 0x800 + 4 * cb) = 1u; /* CBA2R: VA64 */
	*(volatile uint32_t *)(as + pagesz + 4 * cb) = (1u << 16) | (0xfu << 12) | (3u << 8) | (cb + 1u);
	*(volatile uint32_t *)(c + 0x10) = 2u | (7u << 15); /* TCR2: 40-bit PA, SEP=0b111 at bits[17:15] (upstream addr size!) */
	*(volatile uint32_t *)(c + 0x20) = (uint32_t)pt_pa;
	*(volatile uint32_t *)(c + 0x24) = (uint32_t)(pt_pa >> 32);
	*(volatile uint32_t *)(c + 0x30) = 25u | (1u << 23); /* TCR: T0SZ=25 (39b), EPD1=1, NC walk */
	*(volatile uint32_t *)(c + 0x38) = 0x0000ff44u; /* MAIR0: attr0=0x44 Normal NC */
	*(volatile uint32_t *)(c + 0x58) = 0xffffffffu; /* clear FSR */
	*(volatile uint32_t *)(c + 0x00) = 1u | 2u | 4u; /* M=1 TRE=1 AFE=1 (no CFIE/CFRE) */
	__asm__ volatile("dsb sy" ::: "memory");

	/* TLBI + ATS1PR self-test on 0xE1001000 */
	*(volatile uint32_t *)(as + 0x68) = 0u;
	*(volatile uint32_t *)(as + 0x70) = 0u;
	for (int i = 0; i < 1000 && (*(volatile uint32_t *)(as + 0x74) & 1u); i++) delay(1);
	*(volatile uint32_t *)(c + 0x800) = 0xE1001000u;
	*(volatile uint32_t *)(c + 0x804) = 0u;
	__asm__ volatile("dsb sy" ::: "memory");
	for (int i = 0; i < 1000 && (*(volatile uint32_t *)(c + 0x8f0) & 1u); i++) delay(1);
	uint64_t par = (uint64_t)*(volatile uint32_t *)(c + 0x50) |
	               ((uint64_t)*(volatile uint32_t *)(c + 0x54) << 32);
	*(volatile uint32_t *)(c + 0x58) = 0xffffffffu; /* clear any FSR after ATS1PR */
	__asm__ volatile("dsb sy" ::: "memory");

	int slot = -1;
	for (uint32_t i = 0; i < nsmr; i++) {
		uint32_t m = *(volatile uint32_t *)(as + 0x800 + 4 * i);
		if (!(m >> 31)) { slot = (int)i; break; }
		if ((m & 0x7fffu) == sid) { slot = (int)i; break; }
	}
	if (slot < 0) return;
	*(volatile uint32_t *)(as + 0xc00 + 4 * slot) = cb;
	__asm__ volatile("dsb sy" ::: "memory");
	*(volatile uint32_t *)(as + 0x800 + 4 * slot) = (1u << 31) | ((mask & 0x7fffu) << 16) | (sid & 0x7fffu);
	__asm__ volatile("dsb sy" ::: "memory");
	uint32_t mrb = *(volatile uint32_t *)(as + 0x800 + 4 * slot);
	uint32_t srb = *(volatile uint32_t *)(as + 0xc00 + 4 * slot);
	/* Map SID 0x722 (ipa_smmu_uc) to CB5 (translation-off bypass) so uC can access modem/IPA RAM freely */
	uint32_t mrb2 = 0;
	for (uint32_t i = 0; i < nsmr; i++) {
		uint32_t m = *(volatile uint32_t *)(as + 0x800 + 4 * i);
		if (!(m >> 31) || (m & 0x7fffu) == 0x722u) {
			*(volatile uint32_t *)(as + 0xc00 + 4 * i) = 5u; /* CB5 bypass */
			__asm__ volatile("dsb sy" ::: "memory");
			*(volatile uint32_t *)(as + 0x800 + 4 * i) = (1u << 31) | 0x722u;
			__asm__ volatile("dsb sy" ::: "memory");
			mrb2 = *(volatile uint32_t *)(as + 0x800 + 4 * i);
			break;
		}
	}
	uint32_t sctlr = *(volatile uint32_t *)(c + 0x00);
	uint32_t fsr = *(volatile uint32_t *)(c + 0x58);
	snprintf(g_smmu_buf, sizeof(g_smmu_buf),
	    "S1 slot=%d cb=%u smr=%#x smr722=%#x s2cr=%#x sctlr=%#x par=%#llx fsr=%#x",
	    slot, cb, mrb, mrb2, srb, sctlr, (unsigned long long)par, fsr);
	printf("polaris_ipa: SMMU %s\n", g_smmu_buf);
}

/* ---- Sysctl Interface ----------------------------------------------------- */
static int sysctl_polaris_ipa_ctl SYSCTL_HANDLER_ARGS {
	int val = g_ipa.hw_up ? 1 : 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (val == 1) {
		return polaris_ipa_hw_start();
	} else if (val == 2) {
		g_ipa.hw_up = false;
		return 0;
	} else if (val == 3) {
		g_ipa.data_ready = true;
		return 0;
	} else if (val == 4) {
		ipa_vote_clocks();
		delay(5000);
		return 0;
	} else if (val == 5) {
		return polaris_ipa_step_chans();
	} else if (val == 8) {
		return polaris_ipa_step_gsi();
	} else if (val == 6) {
		uint32_t before = *(volatile uint32_t *)(g_ipa.ipa_shm + 0x0288U);
		int rc = ipa_cmd_dma_shm(0x0288U, 8U, g_ipa.canary_buf_pa);
		uint32_t after = *(volatile uint32_t *)(g_ipa.ipa_shm + 0x0288U);
		volatile uint32_t *evw = (volatile uint32_t *)(uintptr_t)g_ipa.ch_cmd.ev_va;
		volatile uint32_t *trw = (volatile uint32_t *)(uintptr_t)g_ipa.ch_cmd.tre_va;
		snprintf(g_smmu_buf, sizeof(g_smmu_buf),
		    "rc=%d shm288=%#x->%#x tre0=[%#x %#x %#x %#x] ev0=[%#x %#x %#x %#x] ieob=%#x ch4=%#x/%#x ev0p=%#x/%#x",
		    rc, before, after, trw[0], trw[1], trw[2], trw[3],
		    evw[0], evw[1], evw[2], evw[3],
		    gsi_rd(GSI_REG_CNTXT_SRC_IEOB_IRQ),
		    gsi_rd(GSI_REG_CH_CNTXT_4(CH_CMD_TX)), gsi_rd(GSI_REG_CH_CNTXT_6(CH_CMD_TX)),
		    gsi_rd(GSI_REG_EV_CNTXT_4(EV_CMD_TX)), gsi_rd(GSI_REG_EV_CNTXT_6(EV_CMD_TX)));
		printf("polaris_ipa: ctl6 %s\n", g_smmu_buf);
		return 0;
	} else if (val == 7) {
		return polaris_ipa_step_finish();
	} else if (val == 9) {
		return polaris_ipa_step_wan();
	} else if (val == 10) {
		polaris_ipa_smmu_dump();
		return 0;
	} else if (val == 11) {
		polaris_ipa_smmu_clear_gfsr();
		return 0;
	} else if (val == 12) {
		polaris_ipa_smmu_map_ipa(0x720u, 0u, 0xffu); /* dedicated CB44 */
		return 0;
	} else if (val == 14) {
		return polaris_ipa_step_lan_rx();
	} else if (val == 15) {
		/* Test GSI_RE_XFER loopback DMA: ch4 (EP5 IPA_DMA) -> ch5 (EP9 AP_LAN_RX) */
		(void)polaris_ipa_step_lan_rx();
		ipa_repost_rx_slot(&g_ipa.ch_lan_rx, g_ipa.lan_rx_pa, 0, 256U);
		int rc = gsi_submit_tre(&g_ipa.ch_cmd, g_ipa.canary_buf_pa, 64U,
		    GSI_TRE_TYPE_XFER, GSI_TRE_FLAG_IEOT, true);
		delay(100000); /* 100ms */
		uint32_t rx0 = *(volatile uint32_t *)g_ipa.lan_rx_va;
		snprintf(g_smmu_buf, sizeof(g_smmu_buf),
		    "loop rc=%d rx0=%#x ch4=%#x/%#x ev0=%#x ch5=%#x/%#x ev1=%#x girq=%#x iirq=%#x",
		    rc, rx0,
		    gsi_rd(GSI_REG_CH_CNTXT_4(CH_CMD_TX)), gsi_rd(GSI_REG_CH_CNTXT_6(CH_CMD_TX)),
		    gsi_rd(GSI_REG_EV_CNTXT_4(EV_CMD_TX)),
		    gsi_rd(GSI_REG_CH_CNTXT_4(CH_LAN_RX)), gsi_rd(GSI_REG_CH_CNTXT_6(CH_LAN_RX)),
		    gsi_rd(GSI_REG_EV_CNTXT_4(EV_LAN_RX)),
		    gsi_rd(GSI_REG_CNTXT_GSI_IRQ_STTS), ipa_rd(IPA_REG_IRQ_STTS));
		return 0;
	} else if (val == 13) {
		uint32_t before = ipa_rd(IPA_REG_IDLE_INDICATION_CFG);
		struct ipa_cmd_reg_write rw;
		bzero(&rw, sizeof(rw));
		rw.flags = 0U;
		rw.clear_options = 0U; /* pipeline_clear_hps */
		rw.offset = (uint16_t)IPA_REG_IDLE_INDICATION_CFG;
		rw.value = 0x10100U;
		rw.value_mask = 0x1ffffU;
		int rc = ipa_send_imm_cmd(IPA_CMD_REGISTER_WRITE, &rw, sizeof(rw));
		uint32_t after = ipa_rd(IPA_REG_IDLE_INDICATION_CFG);
		volatile uint32_t *evw = (volatile uint32_t *)(uintptr_t)g_ipa.ch_cmd.ev_va;
		snprintf(g_smmu_buf, sizeof(g_smmu_buf),
		    "regwr rc=%d idle=%#x->%#x ev0=[%#x %#x %#x %#x] ch4=%#x/%#x ev0p=%#x/%#x iirq=%#x",
		    rc, before, after, evw[0], evw[1], evw[2], evw[3],
		    gsi_rd(GSI_REG_CH_CNTXT_4(CH_CMD_TX)), gsi_rd(GSI_REG_CH_CNTXT_6(CH_CMD_TX)),
		    gsi_rd(GSI_REG_EV_CNTXT_4(EV_CMD_TX)), gsi_rd(GSI_REG_EV_CNTXT_6(EV_CMD_TX)),
		    ipa_rd(IPA_REG_IRQ_STTS));
		printf("polaris_ipa: ctl13 %s\n", g_smmu_buf);
		return 0;
	} else if (val == 16) {
		int rc = ipa_init_tables_cmd();
		snprintf(g_smmu_buf, sizeof(g_smmu_buf),
		    "tbl_init rc=%d ch4=%#x/%#x ev0=%#x/%#x iirq=%#x",
		    rc,
		    gsi_rd(GSI_REG_CH_CNTXT_4(CH_CMD_TX)), gsi_rd(GSI_REG_CH_CNTXT_6(CH_CMD_TX)),
		    gsi_rd(GSI_REG_EV_CNTXT_4(EV_CMD_TX)), gsi_rd(GSI_REG_EV_CNTXT_6(EV_CMD_TX)),
		    ipa_rd(IPA_REG_IRQ_STTS));
		printf("polaris_ipa: ctl16 %s\n", g_smmu_buf);
		return 0;
	} else if (val == 17) {
		/* Dump IPA_MEM_UC_SHARED + V4_FILTER (0x308) + V4_ROUTE (0x508) */
		volatile uint32_t *uc = (volatile uint32_t *)g_ipa.ipa_shm;
		volatile uint64_t *flt = (volatile uint64_t *)(g_ipa.ipa_shm + 0x0308U);
		volatile uint64_t *rt  = (volatile uint64_t *)(g_ipa.ipa_shm + 0x0508U);
		snprintf(g_smmu_buf, sizeof(g_smmu_buf),
		    "uc=[cmd=%#x rsp=%#x hws=%#x] v4flt=[%#llx,%#llx,%#llx,%#llx] v4rt=[%#llx,%#llx,%#llx,%#llx] iirq=%#x",
		    uc[0], uc[3], uc[8],
		    (unsigned long long)flt[0], (unsigned long long)flt[1],
		    (unsigned long long)flt[2], (unsigned long long)flt[3],
		    (unsigned long long)rt[0], (unsigned long long)rt[1],
		    (unsigned long long)rt[2], (unsigned long long)rt[3],
		    ipa_rd(IPA_REG_IRQ_STTS));
		printf("polaris_ipa: ctl17 %s\n", g_smmu_buf);
		return 0;
	}
	return EINVAL;
}

static int sysctl_polaris_ipa_smmu SYSCTL_HANDLER_ARGS {
	return sysctl_io_string(req, g_smmu_buf, sizeof(g_smmu_buf), 0, NULL);
}

static int sysctl_polaris_ipa_mux SYSCTL_HANDLER_ARGS {
	int val = (int)g_ipa.mux_id;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (val >= 1 && val <= 8) g_ipa.mux_id = (uint32_t)val;
	return 0;
}

static int sysctl_polaris_ipa_stats SYSCTL_HANDLER_ARGS {
	char buf[512];
	uint32_t ch4_rp = 0, ch4_wp = 0, ev0_rp = 0, ev0_wp = 0, gerr = 0, glob = 0, girq = 0, iirq = 0;
	if (g_ipa.mapped) {
		ch4_rp = gsi_rd(GSI_REG_CH_CNTXT_4(CH_CMD_TX));
		ch4_wp = gsi_rd(GSI_REG_CH_CNTXT_6(CH_CMD_TX));
		ev0_rp = gsi_rd(GSI_REG_EV_CNTXT_4(EV_CMD_TX));
		ev0_wp = gsi_rd(GSI_REG_EV_CNTXT_6(EV_CMD_TX));
		gerr   = gsi_rd(GSI_REG_ERROR_LOG);
		glob   = gsi_rd(GSI_REG_CNTXT_GLOB_IRQ_STTS);
		girq   = gsi_rd(GSI_REG_CNTXT_GSI_IRQ_STTS);
		iirq   = ipa_rd(IPA_REG_IRQ_STTS);
	}
	snprintf(buf, sizeof(buf),
	    "hw=%d if=%d flavor=%#x shm=%#x@%#x gsi=%#x/%#x hwp2=%#x mux=%u tx=%llu/%lluB(d=%llu) rx=%llu/%lluB(d=%llu) lan=%llu ev=%llu ctrl=%llu err=%u ch4=%#x/%#x ev0=%#x/%#x gerr=%#x glob=%#x girq=%#x iirq=%#x",
	    g_ipa.hw_up ? 1 : 0, g_ipa.ifnet_attached ? 1 : 0,
	    g_ipa.flavor0, g_ipa.shm_size, g_ipa.shm_baddr, g_ipa.gsi_status,
	    g_ipa.gsi_status_alt, g_ipa.gsi_hw_param2,
	    g_ipa.mux_id, g_ipa.tx_pkts, g_ipa.tx_bytes, g_ipa.tx_drops,
	    g_ipa.rx_pkts, g_ipa.rx_bytes, g_ipa.rx_drops,
	    g_ipa.lan_rx_pkts, g_ipa.ev_total, g_ipa.qmap_ctrl_pkts, g_ipa.last_err,
	    ch4_rp, ch4_wp, ev0_rp, ev0_wp, gerr, glob, girq, iirq);
	return sysctl_io_string(req, buf, sizeof(buf), 0, NULL);
}

SYSCTL_PROC(_hw, OID_AUTO, polaris_ipa_ctl,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY, 0, 0,
    sysctl_polaris_ipa_ctl, "I", "Polaris SDM845 IPA v3.5.1 control");

SYSCTL_PROC(_hw, OID_AUTO, polaris_ipa_mux,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY, 0, 0,
    sysctl_polaris_ipa_mux, "I", "Polaris IPA QMAP mux_id");

SYSCTL_PROC(_hw, OID_AUTO, polaris_ipa_stats,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY, 0, 0,
    sysctl_polaris_ipa_stats, "A", "Polaris IPA v3.5.1 stats");

SYSCTL_PROC(_hw, OID_AUTO, polaris_ipa_smmu,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY, 0, 0,
    sysctl_polaris_ipa_smmu, "A", "Polaris IPA apps_smmu state");

void polaris_ipa_init(void);
void polaris_ipa_init(void) {
	bzero(&g_ipa, sizeof(g_ipa));
	g_ipa.mux_id = 1;
	g_ipa.mtu = 1500;
	g_ipa.lck_grp = lck_grp_alloc_init("polaris_ipa", LCK_GRP_ATTR_NULL);
	g_ipa.lock = lck_mtx_alloc_init(g_ipa.lck_grp, LCK_ATTR_NULL);
	printf("polaris_ipa: initialized (SDM845 IPA v3.5.1 ready for hw.polaris_ipa_ctl=1)\n");
}
