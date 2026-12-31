/*
 * Xiaomi Mi 10 Pro (cmi / SM8250 / Snapdragon 865)
 * 3-Cluster EPSS Hardware CPUFreq Governor + TSENS 2.4.x / Battery Multi-Tier Thermal Cap.
 *
 * Hardware domains (from SM8250 factory DTS qcom,cpufreq-hw-epss, lut_row_size=4):
 *   Cluster 0: Silver (4x Cortex-A55) @ 0x18591000  (300 - 1804 MHz)
 *   Cluster 1: Gold   (3x Cortex-A77) @ 0x18592000  (710 - 2419 MHz)
 *   Cluster 2: Prime  (1x Cortex-A77) @ 0x18593000  (844 - 2841 MHz)
 *
 * Thermal sensors (SM8250 TSENS 2.4.x TM physical):
 *   tsens0 @ 0x0c263000 (SN_STATUS 0x00a0 + 4*i, i=0..15)
 *   tsens1 @ 0x0c265000 (SN_STATUS 0x00a0 + 4*i, i=0..15)
 *   + Battery temp via polaris_cpufreq_set_temp()
 *
 * 6-Tier Policy (factory-like thermal & interactive DVFS):
 *   0 SLEEP      (screen off):                    691 /  710 /  844 MHz
 *   1 IDLE       (screen on, idle > 3s):         1075 / 1056 / 1171 MHz
 *   2 THERM_HOT  (SoC >= 75C or Bat >= 46C):     1382 / 1478 / 1478 MHz
 *   3 THERM_WARM (SoC >= 65C or Bat >= 43C):     1516 / 1804 / 1804 MHz
 *   4 THERM_MILD (SoC >= 55C or Bat >= 40C):     1708 / 2131 / 2265 MHz
 *   5 ACTIVE_MAX (active, cool):                 1804 / 2419 / 2841 MHz
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);

void polaris_cpufreq_init(void);
void polaris_cpufreq_boost(void);
void polaris_cpufreq_note_swap(void);
void polaris_cpufreq_set_blanked(int blanked);
void polaris_cpufreq_set_temp(int temp_deci_c);
int  polaris_cpufreq_is_blanked(void);

#define EPSS_FREQ_LUT       0x100u
#define EPSS_LUT_STRIDE     4u
#define EPSS_LUT_MAX_ROWS   40u
#define EPSS_PERF_STATE     0x320u
#define EPSS_CLUSTERS       3u

#define TSENS0_TM_PA        0x0c263000u
#define TSENS1_TM_PA        0x0c265000u
#define TSENS_SN_STATUS_OFF 0x00a0u
#define TSENS_NUM_SENSORS   16u
#define TSENS_VALID_BIT     (1u << 21)

#define GOV_TICK_MS         250u
#define BOOT_BOOST_NS       (35ULL * NSEC_PER_SEC)
#define TOUCH_BOOST_NS      (3000ULL * NSEC_PER_MSEC)

enum {
	TIER_SLEEP      = 0,
	TIER_IDLE       = 1,
	TIER_THERM_HOT  = 2,
	TIER_THERM_WARM = 3,
	TIER_THERM_MILD = 4,
	TIER_ACTIVE_MAX = 5,
	TIER_COUNT      = 6,
};

static const char *tier_names[TIER_COUNT] = {
	"SLEEP", "IDLE", "THERM_HOT", "THERM_WARM", "THERM_MILD", "ACTIVE_MAX"
};

static const struct {
	const char *name;
	uint32_t pa;
	unsigned cap_mhz[TIER_COUNT];
} epss_clusters[EPSS_CLUSTERS] = {
	{ "silver(A55x4)", 0x18591000u, { 300u, 1075u, 1382u, 1516u, 1708u, 1804u } },
	{ "gold(A77x3)",   0x18592000u, { 710u, 1056u, 1478u, 1804u, 2131u, 2419u } },
	{ "prime(A77x1)",  0x18593000u, { 844u, 1171u, 1478u, 1804u, 2265u, 2841u } },
};

static vm_offset_t epss_base[EPSS_CLUSTERS];
static vm_offset_t tsens_base[2];
static unsigned epss_tier_idx[EPSS_CLUSTERS][TIER_COUNT];
static unsigned epss_tier_mhz[EPSS_CLUSTERS][TIER_COUNT];
static volatile int gov_cur_tier = -1;
static volatile bool gov_ready = false;
static volatile bool gov_blanked = false;
static volatile int gov_bat_temp_dc = 340;
static volatile int gov_soc_temp_dc = 420;
static volatile int gov_therm_cap = TIER_ACTIVE_MAX;
static uint64_t gov_boot_abs;
static _Atomic uint64_t gov_boost_abs;
static _Atomic uint64_t gov_swaps;
static uint64_t gov_last_swaps;
static uint32_t gov_tick_cnt;
static uint32_t gov_log_cnt;
static thread_call_t gov_call;
static LCK_GRP_DECLARE(gov_lock_grp, "cmi-cpufreq");
static LCK_SPIN_DECLARE(gov_lock, &gov_lock_grp);

static inline uint32_t
mmio_rd32(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static inline void
epss_wr_idx(unsigned c, unsigned idx)
{
	vm_offset_t base = epss_base[c];
	if (!base) {
		return;
	}
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + EPSS_PERF_STATE) = idx;
	__asm__ volatile("dsb sy" ::: "memory");
}

static int
tsens_read_max_dc(void)
{
	int max_dc = -1000;
	for (unsigned t = 0; t < 2u; ++t) {
		if (!tsens_base[t]) {
			continue;
		}
		for (unsigned s = 0; s < TSENS_NUM_SENSORS; ++s) {
			uint32_t v = mmio_rd32(tsens_base[t], TSENS_SN_STATUS_OFF + s * 4u);
			if ((v & TSENS_VALID_BIT) == 0u) {
				continue;
			}
			int32_t dc = ((int32_t)(v << 20)) >> 20;
			if (dc >= 100 && dc <= 1150) {
				if (dc > max_dc) {
					max_dc = dc;
				}
			}
		}
	}
	return (max_dc > -1000) ? max_dc : gov_soc_temp_dc;
}

static void
gov_apply_tier(int tier)
{
	if (!gov_ready || tier < 0 || tier >= TIER_COUNT) {
		return;
	}
	bool changed = false;
	int prev = -1;
	lck_spin_lock(&gov_lock);
	if (tier != gov_cur_tier) {
		prev = gov_cur_tier;
		gov_cur_tier = tier;
		for (unsigned c = 0; c < EPSS_CLUSTERS; ++c) {
			epss_wr_idx(c, epss_tier_idx[c][tier]);
			extern uint32_t g_cmi_epss_mhz[4];
			g_cmi_epss_mhz[c] = epss_tier_mhz[c][tier];
		}
		changed = true;
	}
	lck_spin_unlock(&gov_lock);

	if (changed && gov_log_cnt < 48u) {
		gov_log_cnt++;
		int st = gov_soc_temp_dc, bt = gov_bat_temp_dc;
		printf("CMI_CPUFREQ: %s -> %s (S=%u G=%u P=%u MHz soc=%d.%dC bat=%d.%dC)\n",
		    (prev >= 0 && prev < TIER_COUNT) ? tier_names[prev] : "INIT",
		    tier_names[tier],
		    epss_tier_mhz[0][tier], epss_tier_mhz[1][tier], epss_tier_mhz[2][tier],
		    st / 10, (st < 0 ? -st : st) % 10,
		    bt / 10, (bt < 0 ? -bt : bt) % 10);
	}
}

static void
gov_update_thermal_cap(void)
{
	int soc = gov_soc_temp_dc;
	int bat = gov_bat_temp_dc;
	int cur = gov_therm_cap;
	int next = cur;

	/* SM8250 factory-aligned thermal cap (78/85/92C SoC die, 40/43/46C battery) */
	if (soc >= 920 || bat >= 460) {
		next = TIER_THERM_HOT;
	} else if (soc >= 850 || bat >= 430) {
		if (cur > TIER_THERM_WARM) {
			next = TIER_THERM_WARM;
		} else if (cur == TIER_THERM_HOT && soc <= 880 && bat <= 445) {
			next = TIER_THERM_WARM;
		}
	} else if (soc >= 780 || bat >= 400) {
		if (cur > TIER_THERM_MILD) {
			next = TIER_THERM_MILD;
		} else if (cur == TIER_THERM_HOT && soc <= 880 && bat <= 445) {
			next = TIER_THERM_WARM;
		} else if (cur == TIER_THERM_WARM && soc <= 810 && bat <= 415) {
			next = TIER_THERM_MILD;
		}
	} else {
		if (cur == TIER_THERM_HOT && soc <= 880 && bat <= 445) {
			next = TIER_THERM_WARM;
		} else if (cur == TIER_THERM_WARM && soc <= 810 && bat <= 415) {
			next = TIER_THERM_MILD;
		} else if (cur == TIER_THERM_MILD && soc <= 740 && bat <= 385) {
			next = TIER_ACTIVE_MAX;
		}
	}

	if (next != cur) {
		gov_therm_cap = next;
		printf("CMI_CPUFREQ: thermal cap %s -> %s (soc=%d.%dC bat=%d.%dC)\n",
		    tier_names[cur], tier_names[next],
		    soc / 10, (soc < 0 ? -soc : soc) % 10,
		    bat / 10, (bat < 0 ? -bat : bat) % 10);
		if (gov_ready && gov_cur_tier >= TIER_THERM_HOT) {
			gov_apply_tier(next);
		}
	}
}

int
polaris_cpufreq_is_blanked(void)
{
	return gov_blanked ? 1 : 0;
}

void
polaris_cpufreq_boost(void)
{
	if (!gov_ready) {
		return;
	}
	__c11_atomic_store(&gov_boost_abs, mach_absolute_time(), __ATOMIC_RELAXED);
	if (!gov_blanked) {
		int want = gov_therm_cap;
		if (gov_cur_tier != want) {
			gov_apply_tier(want);
		}
	}
}

void
polaris_cpufreq_note_swap(void)
{
	__c11_atomic_fetch_add(&gov_swaps, 1u, __ATOMIC_RELAXED);
	if (gov_ready && !gov_blanked) {
		__c11_atomic_store(&gov_boost_abs, mach_absolute_time(), __ATOMIC_RELAXED);
		int want = gov_therm_cap;
		if (gov_cur_tier < want) {
			gov_apply_tier(want);
		}
	}
}

void
polaris_cpufreq_set_blanked(int blanked)
{
	bool off = (blanked != 0);
	gov_blanked = off;
	if (!gov_ready) {
		return;
	}
	if (off) {
		gov_apply_tier(TIER_SLEEP);
	} else {
		__c11_atomic_store(&gov_boost_abs, mach_absolute_time(), __ATOMIC_RELAXED);
		gov_apply_tier(gov_therm_cap);
	}
}

void
polaris_cpufreq_set_temp(int temp_deci_c)
{
	if (temp_deci_c >= 0 && temp_deci_c <= 900) {
		gov_bat_temp_dc = temp_deci_c;
		gov_update_thermal_cap();
	}
}

static void
gov_tick(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	gov_tick_cnt++;
	/* Sample SM8250 TSENS0/1 every 1.0s (4 ticks) */
	if ((gov_tick_cnt & 3u) == 0u) {
		gov_soc_temp_dc = tsens_read_max_dc();
		gov_update_thermal_cap();
	}

	uint64_t now = mach_absolute_time();
	uint64_t boot_ns = 0, touch_ns = UINT64_MAX;
	if (now >= gov_boot_abs) {
		absolutetime_to_nanoseconds(now - gov_boot_abs, &boot_ns);
	}
	uint64_t boost = __c11_atomic_load(&gov_boost_abs, __ATOMIC_RELAXED);
	if (boost != 0 && now >= boost) {
		absolutetime_to_nanoseconds(now - boost, &touch_ns);
	}
	uint64_t swaps = __c11_atomic_load(&gov_swaps, __ATOMIC_RELAXED);
	uint64_t delta_swaps = swaps - gov_last_swaps;
	gov_last_swaps = swaps;

	int want;
	if (gov_blanked) {
		want = TIER_SLEEP;
	} else if (boot_ns < BOOT_BOOST_NS || touch_ns < TOUCH_BOOST_NS || delta_swaps >= 3u) {
		want = gov_therm_cap;
	} else {
		want = TIER_IDLE;
	}
	gov_apply_tier(want);

	uint64_t deadline = 0;
	clock_interval_to_deadline(GOV_TICK_MS, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(gov_call, deadline);
}

static int
sysctl_cmi_cpufreq(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char buf[192];
	int t = gov_cur_tier;
	int cap = gov_therm_cap;
	int soc = gov_soc_temp_dc;
	int bat = gov_bat_temp_dc;
	unsigned s_mhz = (t >= 0 && t < TIER_COUNT) ? epss_tier_mhz[0][t] : 0u;
	unsigned g_mhz = (t >= 0 && t < TIER_COUNT) ? epss_tier_mhz[1][t] : 0u;
	unsigned p_mhz = (t >= 0 && t < TIER_COUNT) ? epss_tier_mhz[2][t] : 0u;
	unsigned hw[3] = { 0, 0, 0 };
	for (unsigned c = 0; c < EPSS_CLUSTERS; ++c) {
		if (epss_base[c]) {
			uint32_t lv = mmio_rd32(epss_base[c], 0x020u) & 0xffu;
			hw[c] = (lv * 192u + 5u) / 10u;
		}
	}
	snprintf(buf, sizeof(buf),
	    "ready=%d tier=%s cap=%s blank=%d req=%u/%u/%u hw=%u/%u/%u soc=%d.%dC bat=%d.%dC",
	    gov_ready ? 1 : 0,
	    (t >= 0 && t < TIER_COUNT) ? tier_names[t] : "NONE",
	    (cap >= 0 && cap < TIER_COUNT) ? tier_names[cap] : "NONE",
	    gov_blanked ? 1 : 0,
	    s_mhz, g_mhz, p_mhz, hw[0], hw[1], hw[2],
	    soc / 10, (soc < 0 ? -soc : soc) % 10,
	    bat / 10, (bat < 0 ? -bat : bat) % 10);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

SYSCTL_PROC(_hw, OID_AUTO, cmi_cpufreq, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_cmi_cpufreq, "A", "SM8250 EPSS CPUFreq & TSENS thermal state");

void
polaris_cpufreq_init(void)
{
	if (gov_ready) {
		return;
	}
	unsigned enable = 1u;
	(void)PE_parse_boot_argn("polaris-cpufreq", &enable, sizeof(enable));
	if (!enable) {
		printf("CMI_CPUFREQ: disabled by boot-arg\n");
		return;
	}

	gov_boot_abs = mach_absolute_time();

	/* Map TSENS0 & TSENS1 TM blocks for live SoC die temperature */
	tsens_base[0] = ml_io_map(TSENS0_TM_PA, 0x1000u);
	tsens_base[1] = ml_io_map(TSENS1_TM_PA, 0x1000u);
	gov_soc_temp_dc = tsens_read_max_dc();
	printf("CMI_CPUFREQ: TSENS mapped (%d/%d) initial soc_max=%d.%dC\n",
	    tsens_base[0] ? 1 : 0, tsens_base[1] ? 1 : 0,
	    gov_soc_temp_dc / 10, (gov_soc_temp_dc < 0 ? -gov_soc_temp_dc : gov_soc_temp_dc) % 10);

	unsigned mapped = 0;
	for (unsigned c = 0; c < EPSS_CLUSTERS; ++c) {
		vm_offset_t base = ml_io_map(epss_clusters[c].pa, 0x1000u);
		if (!base) {
			printf("CMI_CPUFREQ: %s map failed\n", epss_clusters[c].name);
			continue;
		}
		/* SM8250 EPSS has qcom,skip-enable-check: validate LUT directly */
		uint32_t cur = mmio_rd32(base, EPSS_PERF_STATE) & 0x3fu;
		unsigned t_idx[TIER_COUNT];
		unsigned t_mhz[TIER_COUNT];
		for (unsigned t = 0; t < TIER_COUNT; ++t) {
			t_idx[t] = cur;
			t_mhz[t] = 0u;
		}
		uint32_t prev_lval = 0xffffffffu;
		unsigned min_idx = 0u, min_mhz = 99999u, rows = 0u;
		for (unsigned i = 0; i < EPSS_LUT_MAX_ROWS; ++i) {
			uint32_t v = mmio_rd32(base, EPSS_FREQ_LUT + i * EPSS_LUT_STRIDE);
			uint32_t lval = v & 0xffu;
			if (lval == 0u || lval == prev_lval || lval > 200u) {
				break;
			}
			prev_lval = lval;
			unsigned mhz = (lval * 192u + 5u) / 10u;
			if (mhz < 200u || mhz > 3200u) {
				break;
			}
			rows++;
			if (mhz < min_mhz) {
				min_mhz = mhz;
				min_idx = i;
			}
			for (unsigned t = 0; t < TIER_COUNT; ++t) {
				if (mhz <= epss_clusters[c].cap_mhz[t] && mhz >= t_mhz[t]) {
					t_mhz[t] = mhz;
					t_idx[t] = i;
				}
			}
		}
		if (rows == 0u) {
			printf("CMI_CPUFREQ: %s empty LUT (skipping)\n", epss_clusters[c].name);
			continue;
		}
		epss_base[c] = base;
		for (unsigned t = 0; t < TIER_COUNT; ++t) {
			epss_tier_idx[c][t] = t_mhz[t] ? t_idx[t] : min_idx;
			epss_tier_mhz[c][t] = t_mhz[t] ? t_mhz[t] : min_mhz;
		}
		printf("CMI_CPUFREQ: %s rows=%u cur=%u sleep=%u idle=%u hot=%u warm=%u mild=%u max=%u MHz\n",
		    epss_clusters[c].name, rows, cur,
		    epss_tier_mhz[c][TIER_SLEEP], epss_tier_mhz[c][TIER_IDLE],
		    epss_tier_mhz[c][TIER_THERM_HOT], epss_tier_mhz[c][TIER_THERM_WARM],
		    epss_tier_mhz[c][TIER_THERM_MILD], epss_tier_mhz[c][TIER_ACTIVE_MAX]);
		mapped++;
	}

	if (mapped == EPSS_CLUSTERS) {
		gov_call = thread_call_allocate(gov_tick, NULL);
		if (gov_call != NULL) {
			gov_ready = true;
			gov_update_thermal_cap();
			gov_apply_tier(gov_therm_cap);
			uint64_t deadline = 0;
			clock_interval_to_deadline(GOV_TICK_MS, NSEC_PER_MSEC, &deadline);
			thread_call_enter_delayed(gov_call, deadline);
			printf("CMI_CPUFREQ: SM8250 3-cluster EPSS governor started (tick=%ums)\n", GOV_TICK_MS);
		}
	}
}
