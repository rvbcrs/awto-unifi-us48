// SPDX-License-Identifier: GPL-2.0
/*
 * HR2 init phases written from the OpenBCM 6.5.16 SDK (src/soc/esw/hurricane2.c), not replayed from the stock trace (#233):
 * A5 soc_hu2_init_port_mapping, A7/A8 soc_hurricane2_misc_init, A9 _soc_hu2_tdm_init + mmu_init head, A10 soc_hurricane2_mmu_init,
 * A11/B2/B3/B5 port/VLAN/STG/stat defaults (bcm/esw port.c, vlan.c, stg.c; values from the stock trace where the SDK constant is not located),
 * B1 port MAC init (soc/common unimac.c, macutil.c), B4 cosq init (bcm/esw/hurricane/cosq.c).
 * Map and deviations from the stock trace: docs/sdk-init-map.md.
 * Shared by awto-uboot and the Linux module; verified offline by scripts/init_oracle.py.
 */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/printk.h>
#ifdef __UBOOT__
#include <linux/bitops.h>
#include <time.h>
typedef unsigned long ktime_t;		/* elapsed time on a poll expiry: U-Boot's microsecond timer */
#define ktime_get()		timer_get_us()
#define ktime_us_delta(a, b)	((long long)((a) - (b)))
#else
#include <linux/bits.h>
#include <linux/ktime.h>
#endif
#include "bcm_cmic.h"
#include "bcm_cmic_hr2_sdk_data.h"

#define BLK_XLPORT0	5	/* S-channel block numbers (regdb/hr2_blocks.tsv) */
#define BLK_IPIPE	10
#define BLK_EPIPE	11
#define BLK_MMU		12
#define BLK_TOP		16

/* Per-port MMU registers: port in the low byte, cos x 0x100 (regdb NUMELS = 8); gen arrays (E2EFC): index x 0x100. */
#define PORT_COS(reg, cos, port)	(HR2_##reg##_OFFS + ((cos) << 8) + (port))
#define PORT_REG(reg, port)		(HR2_##reg##_OFFS + (port))
#define GEN_IDX(reg, idx)		(HR2_##reg##_OFFS + ((idx) << 8))

/* hurricane2.c:2019-2060 */
#define HU2_MMU_BUFFER_SIZE		(3 * 512 * 1024)	/* 1.5 MiB */
#define HU2_MMU_TOTAL_PORTS		29
#define HU2_MMU_NUM_COS			8
#define HU2_MMU_CELL_SIZE		128
#define HU2_MMU_TOTAL_CELLS		(HU2_MMU_BUFFER_SIZE / HU2_MMU_CELL_SIZE)
#define HU2_MMU_IN_COS_MIN_CELLS	12
#define HU2_MMU_IN_COS_MIN_XQS		8
#define HU2_MMU_IN_PORT_STATIC_CELLS	(HU2_MMU_IN_COS_MIN_XQS * HU2_MMU_IN_COS_MIN_CELLS)
#define HU2_MMU_TOTAL_STATIC_CELLS	(HU2_MMU_TOTAL_PORTS * HU2_MMU_IN_PORT_STATIC_CELLS)
#define HU2_MMU_TOTAL_DYNAMIC_CELLS	(HU2_MMU_TOTAL_CELLS - HU2_MMU_TOTAL_STATIC_CELLS)
#define HU2_MMU_IN_PORT_TOTAL_XQS	1536
#define HU2_MMU_IN_PORT_STATIC_XQS	(HU2_MMU_NUM_COS * HU2_MMU_IN_COS_MIN_XQS)
#define HU2_MMU_IN_PORT_DYNAMIC_XQS	(HU2_MMU_IN_PORT_TOTAL_XQS - HU2_MMU_IN_PORT_STATIC_XQS)
#define HU2_MMU_MAX_PKT_SIZE		9728
#define HU2_MMU_XOFF_CELL_LIMIT		((HU2_MMU_MAX_PKT_SIZE / HU2_MMU_CELL_SIZE) + 4)
#define HU2_MMU_MAX_CELL_LIMIT_PRI_0	5704
#define HU2_MMU_MAX_CELL_LIMIT_PRI_1_7	48
#define HU2_MMU_DYN_CELL_LIMIT		(HU2_MMU_MAX_CELL_LIMIT_PRI_0 + (HU2_MMU_NUM_COS - 1) * HU2_MMU_MAX_CELL_LIMIT_PRI_1_7)

#define HU2_SKID_EXTRA		4	/* "skid mark + 4 XQs" per inactive COSQ (mmu_init:3496) */
#define HU2_RESERVED_XQS	9	/* "9 (reserved xqs)" (mmu_init:3509) */
#define HU2_HOL_RESET_GAP	4	/* HOLCOSPKTRESETLIMIT = set - 4 */
#define HU2_CELLMAX_RESUME_GAP	12	/* CELLMAXRESUMELIMIT = max - 12 */
#define HU2_DYNCELL_RESET_GAP	24	/* DYNCELLRESETLIMIT / TOTALDYNCELLRESETLIMIT = set - 24 */
#define HU2_TSC_FIRST_LPORT	26	/* E2EFC_HG_*_TX_TIMER index = port - 26 (mmu_init:3668) */
#define HU2_TM_CAM		0x10	/* "Apply TM=0x10 setting for all CAMs" (mmu_init:3832) */

/* Not in SDK 6.5.16 mmu_init for this chip: taken from the stock trace (docs/sdk-init-map.md A10). */
#define E2EFC_RESET_PKT		9
#define E2EFC_RESET_CELL	60
#define E2EFC_HG_MIN_TIMER	20

const struct bcm_hr2_cfg bcm_hr2_u0_cfg = {
	.p2l = (const s8[])BCM_HR2_U0_P2L,
	.nphys = BCM_HR2_U0_P2L_N,
	.hg_pbmp = BCM_HR2_U0_HG_PBMP,
	.xl_1g_pbmp = BCM_HR2_U0_XL_1G_PBMP,
	.ge = (const struct bcm_hr2_gport[])BCM_HR2_U0_GE,
	.nge = BCM_HR2_U0_GE_N,
	.xl_phys0 = BCM_HR2_U0_XL_PHYS0,
	.nxl = BCM_HR2_U0_XL_NBLK,
	.tsc_gt1g = BCM_HR2_U0_TSC_GT1G,
	.config_id = 1,			/* 1 and 10 take the same paths here (cascade TDM, DUAL XLPORT except port 26) */
	.blks = BIT(2),			/* GPORT0 only: the replay kept no GPORT1/2 or XLPORT writes (dropped-write groups) */
};

/* Unit 1 = BCM53346: same port map and HiGig ports as unit 0 (ports.toml); XLPORT0 holds xe49/xe50. */
const struct bcm_hr2_cfg bcm_hr2_u1_cfg = {
	.p2l = (const s8[])BCM_HR2_U1_P2L,
	.nphys = BCM_HR2_U1_P2L_N,
	.hg_pbmp = BCM_HR2_U1_HG_PBMP,
	.xl_1g_pbmp = BCM_HR2_U1_XL_1G_PBMP,
	.ge = (const struct bcm_hr2_gport[])BCM_HR2_U1_GE,
	.nge = BCM_HR2_U1_GE_N,
	.xl_phys0 = BCM_HR2_U1_XL_PHYS0,
	.nxl = BCM_HR2_U1_XL_NBLK,
	.tsc_gt1g = BCM_HR2_U1_TSC_GT1G,
	.config_id = 1,
	.blks = BIT(2) | BIT(5),	/* GPORT0 + XLPORT0; GPORT1/2 and XLPORT1 stay with port open / dropped */
	.mib_blks = BIT(5) | BIT(6),	/* XLPORT0 + the HiGig XLPORT1 */
};

unsigned int bcm_hr2_sdk_ops;

struct sdk {
	struct bcm_cmic_unit *u;
	int bad;
};

static void put(struct sdk *s, u32 op, u32 blk, u32 addr, u32 val)
{
	bcm_hr2_sdk_ops++;
	if (bcm_cmic_schan_op(s->u, op, blk, addr, &val, 1, NULL))
		s->bad++;
}

static void wreg(struct sdk *s, u32 blk, u32 addr, u32 val) { put(s, BCM_SCHAN_WRITE_REG, blk, addr, val); }

static u32 rreg(struct sdk *s, u32 blk, u32 addr)
{
	u32 val = 0;

	if (bcm_cmic_reg_read(s->u, blk, addr, &val, 1, NULL))
		s->bad++;
	return val;
}

/* PBMP_ALL: CPU plus every logical port the p2l map holds. */
static u32 pbmp_all(const struct bcm_hr2_cfg *cfg)
{
	u32 pbm = 1;
	unsigned int phys;

	for (phys = 0; phys < cfg->nphys; phys++)
		if (cfg->p2l[phys] >= 0)
			pbm |= 1U << cfg->p2l[phys];
	return pbm;
}

static int pbmp_count(u32 pbm)
{
	int n = 0;

	for (; pbm; pbm &= pbm - 1)
		n++;
	return n;
}

#define NUM_PORT	(HR2_MEM_PORT_TAB_INDEX_MAX + 1)	/* soc_mem_index_count(PORT_TABm) */
#define NUM_PHYS	(HR2_MEM_ING_PHYSICAL_TO_LOGICAL_PORT_NUMBER_MAPPING_TABLE_INDEX_MAX + 1)

/* A5: XLPORT_MIB_RESET pulse (hurricane2.c:1958) on cfg->mib_blks, then soc_hu2_init_port_mapping (:2065). */
int bcm_hr2_port_maps(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	s8 l2p[NUM_PORT];
	unsigned int phys, port;

	if (cfg->nphys != NUM_PHYS)
		return 1;
	for (phys = 0; phys < cfg->nxl; phys++) {
		if (!(cfg->mib_blks & BIT(BLK_XLPORT0 + phys)))
			continue;
		wreg(&s, BLK_XLPORT0 + phys, HR2_XLPORT_MIB_RESET_OFFS, HR2_XLPORT_MIB_RESET_CLR_CNT_MASK);
		wreg(&s, BLK_XLPORT0 + phys, HR2_XLPORT_MIB_RESET_OFFS, 0);
	}
	for (port = 0; port < NUM_PORT; port++)
		l2p[port] = -1;
	for (phys = 0; phys < NUM_PHYS; phys++)		/* drv.c:7324 port_l2p_mapping; p2m == p2l, so m2p == l2p */
		if (cfg->p2l[phys] >= 0 && cfg->p2l[phys] < NUM_PORT)
			l2p[cfg->p2l[phys]] = phys;
	for (phys = 0; phys < NUM_PHYS; phys++)		/* ING: logical, 0x1f = none */
		put(&s, BCM_SCHAN_WRITE_MEM, BLK_IPIPE, HR2_MEM_ING_PHYSICAL_TO_LOGICAL_PORT_NUMBER_MAPPING_TABLE_BASE + phys,
		    cfg->p2l[phys] == -1 ? 0x1f : cfg->p2l[phys]);
	for (port = 0; port < NUM_PORT; port++)		/* EGR: physical, 0x3f = none */
		wreg(&s, BLK_EPIPE, PORT_REG(EGR_LOGICAL_TO_PHYSICAL_PORT_NUMBER_MAPPING, port),
		     FIELD_PREP(HR2_EGR_LOGICAL_TO_PHYSICAL_PORT_NUMBER_MAPPING_PHYSICAL_PORT_NUMBER_MASK,
				l2p[port] == -1 ? 0x3f : l2p[port]));
	for (port = 0; port < NUM_PORT; port++)		/* MMU: only mapped ports */
		if (l2p[port] != -1)
			wreg(&s, BLK_MMU, PORT_REG(LOG_TO_PHY_PORT_MAPPING, port),
			     FIELD_PREP(HR2_LOG_TO_PHY_PORT_MAPPING_PHY_PORT_MASK, l2p[port]));
	return s.bad;
}

/* mmu_init:3753-3828: per-cos aging from the property; no property = aging off. */
static void mmu_pkt_aging(struct sdk *s, const struct bcm_hr2_cfg *cfg)
{
	int age[HU2_MMU_NUM_COS], max_age = 0, min_age = 7162, age_enable = 0, disabled_age = 0, cos;
	u32 regval = 0, timerval;

	for (cos = 0; cos < HU2_MMU_NUM_COS; cos++) {
		age[cos] = cfg->xq_aging_ms[cos];
		if (age[cos] > 0) {
			age_enable = 1;
			if (age[cos] > 7162)	/* longest age allowed by HW, 7.162 s */
				age[cos] = 7162;
			if (age[cos] < min_age)
				min_age = age[cos];
		} else {
			disabled_age = 1;
			age[cos] = 0;
		}
		if (age[cos] > max_age)
			max_age = age[cos];
	}
	if (!age_enable) {
		wreg(s, BLK_MMU, HR2_PKTAGINGTIMER_OFFS, 0);
		wreg(s, BLK_MMU, HR2_PKTAGINGLIMIT_OFFS, 0);
		return;
	}
	if ((((max_age * 2) + 6) / 7) > min_age)	/* 7:2 ratio between longest and shortest age */
		min_age = ((max_age * 2) + 6) / 7;
	if (disabled_age)
		max_age = min_age * 7 / 2;
	timerval = ((8 * max_age) + 6) / 7;		/* one timer cycle = 1/7 of the longest age, 125 us units */
	wreg(s, BLK_MMU, HR2_PKTAGINGTIMER_OFFS, timerval);
	for (cos = 0; cos < HU2_MMU_NUM_COS; cos++) {
		if (!age[cos])
			age[cos] = -1;			/* cannot disable one cos once aging runs: max it out */
		else if (age[cos] < min_age)
			age[cos] = min_age;
		age[cos] = age[cos] > 0 ? ((8 * age[cos]) + timerval - 1) / timerval : 7;
		regval |= (7 - age[cos]) << (cos * 3);
	}
	wreg(s, BLK_MMU, HR2_PKTAGINGLIMIT_OFFS, regval);
}

/* E2EFC limits: pkt in bits 27:14, cell in 13:0 (same layout for set/reset/disc). */
static u32 e2efc_limit(u32 pkt, u32 cell)
{
	return FIELD_PREP(HR2_E2EFC_CNT_SET_LIMIT_PKT_SET_LIMIT_MASK, pkt) | FIELD_PREP(HR2_E2EFC_CNT_SET_LIMIT_CELL_SET_LIMIT_MASK, cell);
}

/*
 * A10: soc_hurricane2_mmu_init (hurricane2.c:3461) from the CFAPCONFIG/TDM part onward is A9 and earlier;
 * this is the dev_id != BCM56147 branch (:3515-3590, :3592-3640, :3719-3727), then aging, CAM TM, port enable.
 */
int bcm_hr2_mmu_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg), skid_mark, dyn_xq_per_port, xq_limit, port, val;
	int cos;

	if (pbmp_count(pbm) != HU2_MMU_TOTAL_PORTS) {
		pr_err("bcm-cmic: mmu_init: %d ports, SDK constants assume %d\n", pbmp_count(pbm), HU2_MMU_TOTAL_PORTS);
		return 1;
	}
	skid_mark = FIELD_GET(HR2_MISCCONFIG_SKIDMARKER_MASK, rreg(&s, BLK_MMU, HR2_MISCCONFIG_OFFS)) + HU2_SKID_EXTRA;
	dyn_xq_per_port = HU2_MMU_IN_PORT_DYNAMIC_XQS - skid_mark - HU2_RESERVED_XQS;
	xq_limit = dyn_xq_per_port + HU2_MMU_IN_COS_MIN_XQS;	/* "includes the static minimum" */

	for (port = 0; port < NUM_PORT; port++) {
		if (!(pbm & BIT(port)))
			continue;
		for (cos = 0; cos < HU2_MMU_NUM_COS; cos++) {
			u32 cell_max = cos ? HU2_MMU_MAX_CELL_LIMIT_PRI_1_7 : HU2_MMU_MAX_CELL_LIMIT_PRI_0;

			wreg(&s, BLK_MMU, PORT_COS(HOLCOSPKTSETLIMIT, cos, port),
			     FIELD_PREP(HR2_HOLCOSPKTSETLIMIT_PKTSETLIMIT_MASK, xq_limit));
			wreg(&s, BLK_MMU, PORT_COS(HOLCOSPKTRESETLIMIT, cos, port),
			     FIELD_PREP(HR2_HOLCOSPKTRESETLIMIT_PKTRESETLIMIT_MASK, xq_limit - HU2_HOL_RESET_GAP));
			wreg(&s, BLK_MMU, PORT_COS(HOLCOSMINXQCNT, cos, port),
			     FIELD_PREP(HR2_HOLCOSMINXQCNT_HOLCOSMINXQCNT_MASK, HU2_MMU_IN_COS_MIN_XQS));
			wreg(&s, BLK_MMU, PORT_COS(LWMCOSCELLSETLIMIT, cos, port),
			     FIELD_PREP(HR2_LWMCOSCELLSETLIMIT_CELLSETLIMIT_MASK, HU2_MMU_IN_COS_MIN_CELLS) |
			     FIELD_PREP(HR2_LWMCOSCELLSETLIMIT_CELLRESETLIMIT_MASK, HU2_MMU_IN_COS_MIN_CELLS));
			wreg(&s, BLK_MMU, PORT_COS(HOLCOSCELLMAXLIMIT, cos, port),
			     FIELD_PREP(HR2_HOLCOSCELLMAXLIMIT_CELLMAXLIMIT_MASK, cell_max) |
			     FIELD_PREP(HR2_HOLCOSCELLMAXLIMIT_CELLMAXRESUMELIMIT_MASK, cell_max - HU2_CELLMAX_RESUME_GAP));
		}
		wreg(&s, BLK_MMU, PORT_REG(DYNXQCNTPORT, port), FIELD_PREP(HR2_DYNXQCNTPORT_DYNXQCNTPORT_MASK, dyn_xq_per_port));
		wreg(&s, BLK_MMU, PORT_REG(DYNRESETLIMPORT, port),
		     FIELD_PREP(HR2_DYNRESETLIMPORT_DYNRESETLIMPORT_MASK, dyn_xq_per_port - HU2_HOL_RESET_GAP));
		wreg(&s, BLK_MMU, PORT_REG(IBPDISCARDSETLIMIT, port),
		     FIELD_PREP(HR2_IBPDISCARDSETLIMIT_DISCARDSETLIMIT_MASK, HU2_MMU_TOTAL_CELLS - 1));
		wreg(&s, BLK_MMU, PORT_REG(DYNCELLLIMIT, port),
		     FIELD_PREP(HR2_DYNCELLLIMIT_DYNCELLSETLIMIT_MASK, HU2_MMU_DYN_CELL_LIMIT) |
		     FIELD_PREP(HR2_DYNCELLLIMIT_DYNCELLRESETLIMIT_MASK, HU2_MMU_DYN_CELL_LIMIT - HU2_DYNCELL_RESET_GAP));
		wreg(&s, BLK_MMU, PORT_REG(IBPPKTSETLIMIT, port),
		     FIELD_PREP(HR2_IBPPKTSETLIMIT_PKTSETLIMIT_MASK, HU2_MMU_IN_COS_MIN_CELLS));
		wreg(&s, BLK_MMU, PORT_REG(IBPCELLSETLIMIT, port),
		     FIELD_PREP(HR2_IBPCELLSETLIMIT_CELLSETLIMIT_MASK, HU2_MMU_XOFF_CELL_LIMIT));
		/* E2EFC: HG ports use the full dynamic pools (the 56147 branch's HG numbers), others the IBP pair */
		if (cfg->hg_pbmp & BIT(port)) {
			wreg(&s, BLK_IPIPE, PORT_REG(IE2E_CONTROL, port),
			     rreg(&s, BLK_IPIPE, PORT_REG(IE2E_CONTROL, port)) | HR2_IE2E_CONTROL_IBP_ENABLE_MASK);
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_HG_MIN_TX_TIMER, port - HU2_TSC_FIRST_LPORT),
			     FIELD_PREP(HR2_E2EFC_HG_MIN_TX_TIMER_TIMER_MASK, E2EFC_HG_MIN_TIMER));
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_HG_MAX_TX_TIMER, port - HU2_TSC_FIRST_LPORT),
			     HR2_E2EFC_HG_MAX_TX_TIMER_LG_MASK | FIELD_PREP(HR2_E2EFC_HG_MAX_TX_TIMER_TIMER_MASK, 640));
			val = e2efc_limit(dyn_xq_per_port, HU2_MMU_TOTAL_DYNAMIC_CELLS);
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_SET_LIMIT, port), val);
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_RESET_LIMIT, port), val);
		} else {
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_SET_LIMIT, port),
			     e2efc_limit(HU2_MMU_IN_COS_MIN_CELLS, HU2_MMU_XOFF_CELL_LIMIT));
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_RESET_LIMIT, port), e2efc_limit(E2EFC_RESET_PKT, E2EFC_RESET_CELL));
		}
		wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_DISC_LIMIT, port), e2efc_limit(dyn_xq_per_port, HU2_MMU_TOTAL_DYNAMIC_CELLS));
	}
	wreg(&s, BLK_MMU, HR2_TOTALDYNCELLSETLIMIT_OFFS,
	     FIELD_PREP(HR2_TOTALDYNCELLSETLIMIT_TOTALDYNCELLSETLIMIT_MASK, HU2_MMU_TOTAL_DYNAMIC_CELLS));
	wreg(&s, BLK_MMU, HR2_TOTALDYNCELLRESETLIMIT_OFFS,
	     FIELD_PREP(HR2_TOTALDYNCELLRESETLIMIT_TOTALDYNCELLRESETLIMIT_MASK, HU2_MMU_TOTAL_DYNAMIC_CELLS - HU2_DYNCELL_RESET_GAP));
	mmu_pkt_aging(&s, cfg);
	wreg(&s, BLK_IPIPE, HR2_SW2_RAM_CONTROL_4_OFFS, FIELD_PREP(HR2_SW2_RAM_CONTROL_4_CPU_COS_MAP_TCAM_TM_MASK, HU2_TM_CAM));
	wreg(&s, BLK_IPIPE, HR2_L2_USER_ENTRY_CAM_DBGCTRL_OFFS, FIELD_PREP(HR2_L2_USER_ENTRY_CAM_DBGCTRL_TM_MASK, HU2_TM_CAM));
	val = rreg(&s, BLK_IPIPE, HR2_VLAN_SUBNET_CAM_DBGCTRL_OFFS) & ~HR2_VLAN_SUBNET_CAM_DBGCTRL_TM_MASK;
	wreg(&s, BLK_IPIPE, HR2_VLAN_SUBNET_CAM_DBGCTRL_OFFS, val | FIELD_PREP(HR2_VLAN_SUBNET_CAM_DBGCTRL_TM_MASK, HU2_TM_CAM));
	wreg(&s, BLK_MMU, HR2_MMUPORTENABLE_OFFS, FIELD_PREP(HR2_MMUPORTENABLE_MMUPORTENABLE_MASK, pbm));
	return s.bad;
}

/* ---- A7 / A8: soc_hurricane2_misc_init (hurricane2.c:3990), BCM53344 ---- */

static bool blk_on(const struct bcm_hr2_cfg *cfg, u32 blk) { return cfg->blks & BIT(blk); }

/* Physical port of a logical port: inverse of p2l (drv.c:7324). */
static int l2p(const struct bcm_hr2_cfg *cfg, u32 port)
{
	unsigned int phys;

	for (phys = 0; phys < cfg->nphys; phys++)
		if (cfg->p2l[phys] == (s8)port)
			return phys;
	return -1;
}

static void rmw(struct sdk *s, u32 blk, u32 addr, u32 clr, u32 set)
{
	wreg(s, blk, addr, (rreg(s, blk, addr) & ~clr) | set);
}

static void rmw_chg(struct sdk *s, u32 blk, u32 addr, u32 clr, u32 set)
{
	u32 old = rreg(s, blk, addr), val = (old & ~clr) | set;

	if (val != old)
		wreg(s, blk, addr, val);
}

#define RMW_F(s, blk, reg, addr, fld, v) \
	rmw(s, blk, addr, HR2_##reg##_##fld##_MASK, FIELD_PREP(HR2_##reg##_##fld##_MASK, v))

#define SDK_EEE_REF_COUNT	0x1f4	/* :4162-4175 HR2 WAR SDK-60041 */
#define SDK_EEE_PULSE_84M	0x53	/* :4083 time pulse for 1 us */
#define SDK_EEE_PULSE_135M	0x86	/* :4110 */
#define SDK_CORE_MDIV_135M	25	/* :4101 */
#define SDK_MCAST_RANGE		4096	/* SOC_HBX_MULTICAST_RANGE_DEFAULT (bradley.c:918); stock MC_CONTROL values equal */
#define SDK_HASH_CRC32_LOWER	2	/* FB_HASH_CRC32_LOWER, taken from the stock L2/L3_AUX_HASH_CONTROL value */
#define SDK_XL_MODE_QUAD	0	/* SOC_HU2_PORT_MODE_*: values taken from the stock XLPORT_MODE_REG writes */
#define SDK_XL_MODE_DUAL	3

/* A7: core PLL, GPORT EEE timers, METERING_CLK_EN, EEE reference counts (:4060-4175). */
int bcm_hr2_core_misc(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	static const u32 ge_eee[8] = {
		HR2_GE0_EEE_CONFIG_OFFS, HR2_GE1_EEE_CONFIG_OFFS, HR2_GE2_EEE_CONFIG_OFFS, HR2_GE3_EEE_CONFIG_OFFS,
		HR2_GE4_EEE_CONFIG_OFFS, HR2_GE5_EEE_CONFIG_OFFS, HR2_GE6_EEE_CONFIG_OFFS, HR2_GE7_EEE_CONFIG_OFFS,
	};
	struct sdk s = { u };
	u32 pulse = SDK_EEE_PULSE_84M, blk, rval;
	unsigned int i, k;

	/* TOP_MISC_CONTROL_1.CMIC_TO_CORE_PLL_LOAD: hook A7a, which precedes this one in the list. */
	if (cfg->tsc_gt1g) {
		RMW_F(&s, BLK_TOP, TOP_CORE_PLL_CTRL4, HR2_TOP_CORE_PLL_CTRL4_OFFS, MSTR_CH0_MDIV, SDK_CORE_MDIV_135M);
		rmw(&s, BLK_TOP, HR2_TOP_CORE_PLL_CTRL2_OFFS, 0,
		    HR2_TOP_CORE_PLL_CTRL2_LOAD_EN_CH0_MASK | HR2_TOP_CORE_PLL_CTRL2_LOAD_EN_CH1_MASK);
		pulse = SDK_EEE_PULSE_135M;
	}
	for (blk = 0; blk < 32; blk++) {		/* SOC_BLOCK_ITER GPORT, ports of the block ascending */
		if (!blk_on(cfg, blk))
			continue;
		for (i = 0; i < cfg->nge; i++) {
			if (cfg->ge[i].blk != blk)
				continue;
			rval = (rreg(&s, blk, ge_eee[0]) & ~HR2_GE0_EEE_CONFIG_EEE_DURATION_TIMER_PULSE_MASK) |
			       FIELD_PREP(HR2_GE0_EEE_CONFIG_EEE_DURATION_TIMER_PULSE_MASK, pulse);
			for (k = 0; k < 8; k++)
				wreg(&s, blk, ge_eee[k], rval);
		}
	}
	RMW_F(&s, BLK_MMU, MISCCONFIG, HR2_MISCCONFIG_OFFS, METERING_CLK_EN, 1);
	for (i = 0; i < cfg->nge; i++) {		/* PBMP_E_ITER GE ports */
		u32 b = cfg->ge[i].blk, lane = cfg->ge[i].lane;

		if (!blk_on(cfg, b))
			continue;
		RMW_F(&s, b, UMAC_EEE_REF_COUNT, HR2_UMAC_EEE_REF_COUNT_OFFS + lane, EEE_REF_COUNT, SDK_EEE_REF_COUNT);
		wreg(&s, b, HR2_MII_EEE_WAKE_TIMER_OFFS + lane, 0x1e);
		wreg(&s, b, HR2_GMII_EEE_WAKE_TIMER_OFFS + lane, 0x11);
		wreg(&s, b, HR2_MII_EEE_DELAY_ENTRY_TIMER_OFFS + lane, 0x3c);
		wreg(&s, b, HR2_GMII_EEE_DELAY_ENTRY_TIMER_OFFS + lane, 0x22);
	}
	return s.bad;
}

/* XLPORT block of a logical port and its lane = physical offset in the block. */
static bool xl_pos(const struct bcm_hr2_cfg *cfg, u32 port, u32 *blk, u32 *lane)
{
	int phys = l2p(cfg, port);

	if (phys < (int)cfg->xl_phys0)
		return false;
	*blk = BLK_XLPORT0 + (phys - cfg->xl_phys0) / 4;
	*lane = (phys - cfg->xl_phys0) % 4;
	return true;
}

static void gport_config_all(struct sdk *s, const struct bcm_hr2_cfg *cfg, u32 val, bool per_port)
{
	unsigned int i;
	u32 prev = 0;

	for (i = 0; i < cfg->nge; i++) {
		u32 b = cfg->ge[i].blk;

		if (!blk_on(cfg, b) || (!per_port && b == prev))	/* block-wide register: once per block run */
			continue;
		wreg(s, b, HR2_GPORT_CONFIG_OFFS, val);
		prev = b;
	}
}

/* A8: aux hash, EGR_ENABLE, GPORT/XLPORT enable and mode, ING/EGR config, per-port EP defaults (:4177-4465). */
int bcm_hr2_port_enable(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg), port, blk, lane, i, w[2] = { 0, 0 };
	u64 v;

	for (i = 0; i < 2; i++) {			/* dual hash on L2 and L3 */
		u32 reg = i ? HR2_L3_AUX_HASH_CONTROL_OFFS : HR2_L2_AUX_HASH_CONTROL_OFFS;

		rmw(&s, BLK_IPIPE, reg, HR2_L2_AUX_HASH_CONTROL_ENABLE_MASK | HR2_L2_AUX_HASH_CONTROL_HASH_SELECT_MASK |
		    HR2_L2_AUX_HASH_CONTROL_INSERT_LEAST_FULL_HALF_MASK,
		    HR2_L2_AUX_HASH_CONTROL_ENABLE_MASK | FIELD_PREP(HR2_L2_AUX_HASH_CONTROL_HASH_SELECT_MASK, SDK_HASH_CRC32_LOWER) |
		    HR2_L2_AUX_HASH_CONTROL_INSERT_LEAST_FULL_HALF_MASK);
	}
	for (port = 0; port < NUM_PORT; port++)		/* PBMP_ALL: EGR_ENABLE[l2p[port]] */
		if (pbm & BIT(port))
			put(&s, BCM_SCHAN_WRITE_MEM, BLK_EPIPE, HR2_MEM_EGR_ENABLE_BASE + l2p(cfg, port),
			    FIELD_PREP(GENMASK(HR2_MEM_EGR_ENABLE_PRT_ENABLE_BP + HR2_MEM_EGR_ENABLE_PRT_ENABLE_LEN - 1,
					       HR2_MEM_EGR_ENABLE_PRT_ENABLE_BP), 1));
	if (cfg->epc_link)				/* CMIC bit; the driver sets its own bits, so the replay dropped this */
		wreg(&s, BLK_IPIPE, HR2_EPC_LINK_BMAP_64_OFFS, FIELD_PREP(HR2_EPC_LINK_BMAP_64_PORT_BITMAP_LO_MASK, 1));
	gport_config_all(&s, cfg, HR2_GPORT_CONFIG_CLR_CNT_MASK, false);
	gport_config_all(&s, cfg, 0, false);
	for (port = 0; port < NUM_PORT; port++) {	/* PBMP_PORT_ITER HiGig ports: XLPORT_CONFIG.HIGIG_MODE */
		if (!(cfg->hg_pbmp & BIT(port)) || !xl_pos(cfg, port, &blk, &lane) || !blk_on(cfg, blk))
			continue;
		RMW_F(&s, blk, XLPORT_CONFIG, HR2_XLPORT_CONFIG_OFFS + lane, HIGIG_MODE, 1);
	}
	for (i = 0; i < cfg->nxl; i++) {		/* SOC_BLOCK_ITER XLPORT: soft reset, mode, enable */
		u32 bits = 0, mode = SDK_XL_MODE_QUAD, first = 0, b;
		int base = -1;

		blk = BLK_XLPORT0 + i;
		for (port = 0; port < NUM_PORT && base < 0; port++)	/* SOC_BLOCK_PORT: first port of the block */
			if (pbm & BIT(port) && xl_pos(cfg, port, &b, &lane) && b == blk) {
				base = l2p(cfg, port);
				first = port;
			}
		if (base < 0 || !blk_on(cfg, blk))
			continue;
		for (lane = 0; lane < 4; lane++)
			if (base + lane < cfg->nphys && cfg->p2l[base + lane] != -1)
				bits |= BIT(lane);	/* XLPORT_SOFT_RESET / XLPORT_ENABLE_REG PORT<lane> */
		wreg(&s, blk, HR2_XLPORT_SOFT_RESET_OFFS, bits);
		if (first != 26 && (cfg->config_id == 1 || cfg->config_id == 10))	/* :4287-4332, BCM53344 */
			mode = SDK_XL_MODE_DUAL;
		else if (first == 26 && cfg->config_id == 11)
			mode = SDK_XL_MODE_DUAL;
		wreg(&s, blk, HR2_XLPORT_MODE_REG_OFFS, FIELD_PREP(HR2_XLPORT_MODE_REG_XPORT0_CORE_PORT_MODE_MASK, mode) |
		     FIELD_PREP(HR2_XLPORT_MODE_REG_XPORT0_PHY_PORT_MODE_MASK, mode));
		wreg(&s, blk, HR2_XLPORT_SOFT_RESET_OFFS, 0);
		wreg(&s, blk, HR2_XLPORT_ENABLE_REG_OFFS, bits);
	}
	if (bcm_cmic_reg_read(u, BLK_IPIPE, HR2_ING_CONFIG_64_OFFS, w, 2, NULL))	/* 64-bit register */
		s.bad++;
	v = w[0] | (u64)w[1] << 32;
	v |= HR2_ING_CONFIG_64_L3SRC_HIT_ENABLE_MASK | HR2_ING_CONFIG_64_L2DST_HIT_ENABLE_MASK |
	     HR2_ING_CONFIG_64_APPLY_EGR_MASK_ON_L2_MASK | HR2_ING_CONFIG_64_APPLY_EGR_MASK_ON_L3_MASK |
	     HR2_ING_CONFIG_64_ARP_VALIDATION_EN_MASK | HR2_ING_CONFIG_64_IGNORE_HG_HDR_LAG_FAILOVER_MASK;
	v = (v & ~HR2_ING_CONFIG_64_ARP_RARP_TO_FP_MASK) | FIELD_PREP(HR2_ING_CONFIG_64_ARP_RARP_TO_FP_MASK, 3ULL);
	w[0] = (u32)v;
	w[1] = (u32)(v >> 32);
	bcm_hr2_sdk_ops++;
	if (bcm_cmic_schan_op(u, BCM_SCHAN_WRITE_REG, BLK_IPIPE, HR2_ING_CONFIG_64_OFFS, w, 2, NULL))
		s.bad++;
	RMW_F(&s, BLK_EPIPE, EGR_CONFIG_1, HR2_EGR_CONFIG_1_OFFS, RING_MODE, 1);
	/* CMIC_RATE_ADJUST / _INT_MDIO (:4383-4398) are CMIC MMIO, not S-channel: bcm_hr2_cmic_setup() */
	gport_config_all(&s, cfg, HR2_GPORT_CONFIG_CLR_CNT_MASK | HR2_GPORT_CONFIG_GPORT_EN_MASK, true);
	gport_config_all(&s, cfg, HR2_GPORT_CONFIG_GPORT_EN_MASK, true);
	for (port = 0; port < NUM_PORT; port++)		/* PBMP_ALL: VT_MISS_UNTAG 0, REMARK_OUTER_DOT1P 1 */
		if (pbm & BIT(port))
			wreg(&s, BLK_EPIPE, HR2_EGR_VLAN_CONTROL_1_OFFS + port, HR2_EGR_VLAN_CONTROL_1_REMARK_OUTER_DOT1P_MASK);
	/* soc_hbx_higig2_mcast_sizes_set (bradley.c:3149) with the default ranges */
	wreg(&s, BLK_IPIPE, HR2_MC_CONTROL_1_OFFS, FIELD_PREP(HR2_MC_CONTROL_1_HIGIG2_BC_SIZE_MASK, SDK_MCAST_RANGE));
	wreg(&s, BLK_IPIPE, HR2_MC_CONTROL_2_OFFS, FIELD_PREP(HR2_MC_CONTROL_2_HIGIG2_L2MC_BASE_OFFSET_MASK, SDK_MCAST_RANGE) |
	     FIELD_PREP(HR2_MC_CONTROL_2_HIGIG2_L2MC_SIZE_MASK, SDK_MCAST_RANGE));
	wreg(&s, BLK_IPIPE, HR2_MC_CONTROL_3_OFFS, FIELD_PREP(HR2_MC_CONTROL_3_HIGIG2_IPMC_BASE_OFFSET_MASK, 2 * SDK_MCAST_RANGE) |
	     FIELD_PREP(HR2_MC_CONTROL_3_HIGIG2_IPMC_SIZE_MASK, SDK_MCAST_RANGE));
	wreg(&s, BLK_IPIPE, HR2_MC_CONTROL_4_OFFS, 0);
	wreg(&s, BLK_EPIPE, HR2_EGR_MC_CONTROL_1_OFFS, FIELD_PREP(HR2_EGR_MC_CONTROL_1_HIGIG2_L2MC_BASE_OFFSET_MASK, SDK_MCAST_RANGE));
	wreg(&s, BLK_EPIPE, HR2_EGR_MC_CONTROL_2_OFFS, FIELD_PREP(HR2_EGR_MC_CONTROL_2_HIGIG2_IPMC_BASE_OFFSET_MASK, 2 * SDK_MCAST_RANGE));
	rmw(&s, BLK_IPIPE, HR2_SW2_FP_DST_ACTION_CONTROL_OFFS, 0,
	    HR2_SW2_FP_DST_ACTION_CONTROL_HGTRUNK_RES_EN_MASK | HR2_SW2_FP_DST_ACTION_CONTROL_LAG_RES_EN_MASK);
	for (port = 1; port < NUM_PORT; port++) {	/* PBMP_PORT_ITER: directed mirroring, EGR_PORT then IEGR_PORT */
		if (!(pbm & BIT(port)))
			continue;
		RMW_F(&s, BLK_EPIPE, EGR_PORT, HR2_EGR_PORT_OFFS + port, EM_SRCMOD_CHANGE, 1);
		RMW_F(&s, BLK_EPIPE, IEGR_PORT, HR2_IEGR_PORT_OFFS + port, EM_SRCMOD_CHANGE, 1);
	}
	/* _hurricane2_ledup_init: the CMIC LEDUP registers are MMIO; XLPORT_LED_CHAIN_CONFIG is a raw S-channel write (:3909) */
	for (i = 0; i < cfg->nxl; i++)
		if (blk_on(cfg, BLK_XLPORT0 + i))
			wreg(&s, BLK_XLPORT0 + i, HR2_XLPORT_LED_CHAIN_CONFIG_OFFS, 6);
	/* _soc_hu2_power_Optimize (:3950) */
	RMW_F(&s, BLK_TOP, TOP_CLOCKING_ENFORCE_PSG, HR2_TOP_CLOCKING_ENFORCE_PSG_OFFS, CLK_ENFORCE_XLPORT, 0);
	for (i = 0; i < cfg->nxl; i++) {		/* unused XLPORT block: power down */
		blk = BLK_XLPORT0 + i;
		if (!blk_on(cfg, blk) || rreg(&s, blk, HR2_XLPORT_ENABLE_REG_OFFS))
			continue;
		wreg(&s, blk, HR2_XLPORT_POWER_SAVE_OFFS, HR2_XLPORT_POWER_SAVE_XPORT_CORE0_MASK);
		rmw(&s, blk, HR2_XLPORT_XGXS0_CTRL_REG_OFFS, HR2_XLPORT_XGXS0_CTRL_REG_TSCCLK_EN_MASK,
		    HR2_XLPORT_XGXS0_CTRL_REG_PWRDWN_MASK | HR2_XLPORT_XGXS0_CTRL_REG_IDDQ_MASK);
	}
	return s.bad;
}

/* ---- A9: _soc_hu2_tdm_init (:3200) + the head of soc_hurricane2_mmu_init (:3478-3501) ---- */

/* hu2_tdm_cascade[75] (:3253-3270): physical ports; BCM53344 with config 1/10/11 (:3363-3369); 63 = idle slot */
static const u8 hu2_tdm_cascade[] = {
	2, 14, 26, 28, 30, 32,
	3, 15, 26, 28, 30, 32,
	4, 16, 26, 28, 30, 32,
	5, 17, 26, 28, 30, 32,
	0,
	6, 18, 26, 28, 30, 32,
	7, 19, 26, 28, 30, 32,
	8, 20, 26, 28, 30, 32,
	9, 21, 26, 28, 30, 32,
	63,
	10, 22, 26, 28, 30, 32,
	11, 23, 26, 28, 30, 32,
	12, 24, 26, 28, 30, 32,
	13, 25, 26, 28, 30, 32,
	63,
};

#define TDM_IDLE		63
#define TDM_WRAP_PTR_LOAD	83	/* :3326 pointer while the table is rewritten, table disabled */
#define MEM_FIELD(m, f)	GENMASK(HR2_MEM_##m##_##f##_BP + HR2_MEM_##m##_##f##_LEN - 1, HR2_MEM_##m##_##f##_BP)
#define SDK_CMICM_CREDITS	32	/* :3499 */

int bcm_hr2_tdm_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	const unsigned int n = ARRAY_SIZE(hu2_tdm_cascade);
	unsigned int i;
	u32 val;

	if (cfg->config_id != 1 && cfg->config_id != 10 && cfg->config_id != 11)
		return 1;
	rmw(&s, BLK_IPIPE, HR2_IARB_TDM_CONTROL_OFFS, HR2_IARB_TDM_CONTROL_DISABLE_MASK | HR2_IARB_TDM_CONTROL_TDM_WRAP_PTR_MASK,
	    HR2_IARB_TDM_CONTROL_DISABLE_MASK | FIELD_PREP(HR2_IARB_TDM_CONTROL_TDM_WRAP_PTR_MASK, TDM_WRAP_PTR_LOAD));
	for (i = 0; i < n; i++) {
		u32 phys = hu2_tdm_cascade[i];
		int port = phys != TDM_IDLE && phys < cfg->nphys ? cfg->p2l[phys] : TDM_IDLE;

		put(&s, BCM_SCHAN_WRITE_MEM, BLK_IPIPE, HR2_MEM_IARB_TDM_TABLE_BASE + i,
		    FIELD_PREP(MEM_FIELD(IARB_TDM_TABLE, PORT_NUM), phys));
		put(&s, BCM_SCHAN_WRITE_MEM, BLK_MMU, HR2_MEM_MMU_ARB_TDM_TABLE_BASE + i,
		    FIELD_PREP(MEM_FIELD(MMU_ARB_TDM_TABLE, PORT_NUM), port != -1 ? port : TDM_IDLE) |
		    (i == n - 1 ? FIELD_PREP(MEM_FIELD(MMU_ARB_TDM_TABLE, WRAP_EN), 1) : 0));
	}
	wreg(&s, BLK_IPIPE, HR2_IARB_TDM_CONTROL_OFFS, FIELD_PREP(HR2_IARB_TDM_CONTROL_TDM_WRAP_PTR_MASK, n - 1));
	/* CFAPCONFIG.CFAPPOOLSIZE = last MMU_CFAP index, written only when it differs (:3480-3488) */
	val = rreg(&s, BLK_MMU, HR2_CFAPCONFIG_OFFS);
	if (FIELD_GET(HR2_CFAPCONFIG_CFAPPOOLSIZE_MASK, val) != HR2_MEM_MMU_CFAP_INDEX_MAX)
		wreg(&s, BLK_MMU, HR2_CFAPCONFIG_OFFS, (val & ~HR2_CFAPCONFIG_CFAPPOOLSIZE_MASK) |
		     FIELD_PREP(HR2_CFAPCONFIG_CFAPPOOLSIZE_MASK, HR2_MEM_MMU_CFAP_INDEX_MAX));
	RMW_F(&s, BLK_MMU, MISCCONFIG, HR2_MISCCONFIG_OFFS, SKIDMARKER, 3);
	wreg(&s, BLK_IPIPE, HR2_IP_TO_CMICM_CREDIT_TRANSFER_OFFS,
	     HR2_IP_TO_CMICM_CREDIT_TRANSFER_TRANSFER_ENABLE_MASK |
	     FIELD_PREP(HR2_IP_TO_CMICM_CREDIT_TRANSFER_NUM_OF_CREDITS_MASK, SDK_CMICM_CREDITS));
	return s.bad;
}

/* ---- A11 / B2 / B3 / B5: port tables, TPIDs, VLAN/STG defaults, counters (bcm_esw_port_init, bcm_esw_vlan_init, bcm_stat_init) ---- */

#define MEM_BASE(m)		HR2_MEM_##m##_BASE
#define MEM_WORDS(m)		((HR2_MEM_##m##_BYTES + 3) / 4)
#define MAX_ENTRY_WORDS		8
#define FSET(w, m, f, v)	fset(w, HR2_MEM_##m##_##f##_BP, HR2_MEM_##m##_##f##_LEN, v)

#define SDK_DEFAULT_VLAN	1
#define SDK_TPID_ENABLE		BIT(0)		/* outer TPID index 0 = 0x8100 (_bcm_tr2_system_tpid_init) */
#define SDK_INNER_TPID		0x8100
#define SDK_CML_SWITCH		0x8		/* PVP_CML_SWITCH: hw learn and forward (firebolt/port.c:896) */
#define SDK_PRI_MAPPING		0xfac688	/* identity pri/cfi re-mapping (firebolt/port.c:880) */
#define SDK_VT_KEY_OVID		4		/* VLXLT_HASH_KEY_TYPE_OVID / _IVID: enum not fetched, stock value */
#define SDK_VT_KEY_IVID		5
#define SDK_ACT_ADD		1		/* bcmVlanAction*: none 0, add 1, replace 2, delete 3 (stock values) */
#define SDK_ACT_REPLACE		2
#define SDK_ACT_DELETE		3
#define SDK_STP_FORWARD		3
#define SDK_SYS_MAC_LIMIT	0x3fff
#define SDK_CNT_MAX_SIZE	0x5ee		/* 1518 */
#define SDK_STG_DEFAULT		1

static void fset(u32 *w, unsigned int bp, unsigned int len, u64 val)
{
	unsigned int i, bit;

	for (i = 0; i < len; i++) {
		bit = bp + i;
		if ((val >> i) & 1)
			w[bit / 32] |= BIT(bit % 32);
		else
			w[bit / 32] &= ~BIT(bit % 32);
	}
}

static void wclr(u32 *w) { unsigned int i; for (i = 0; i < MAX_ENTRY_WORDS; i++) w[i] = 0; }

static void mput(struct sdk *s, u32 blk, u32 addr, u32 *w, unsigned int n)
{
	bcm_hr2_sdk_ops++;
	if (bcm_cmic_schan_op(s->u, BCM_SCHAN_WRITE_MEM, blk, addr, w, n, NULL))
		s->bad++;
}

static void mget(struct sdk *s, u32 blk, u32 addr, u32 *w, unsigned int n)
{
	if (bcm_cmic_mem_read(s->u, blk, addr, w, n, NULL))
		s->bad++;
}

/* PORT_TAB image of _bcm_fb_port_cfg_init (firebolt/port.c:701-1060) for VLAN 1; ptype 1 = HiGig/stack. */
static void port_tab_entry(u32 *w, u32 ptype)
{
	wclr(w);
	FSET(w, PORT_TAB, PORT_VID, SDK_DEFAULT_VLAN);
	FSET(w, PORT_TAB, MAC_BASED_VID_ENABLE, 1);
	FSET(w, PORT_TAB, SUBNET_BASED_VID_ENABLE, 1);
	FSET(w, PORT_TAB, PORT_TYPE, ptype);
	FSET(w, PORT_TAB, TRUST_INCOMING_VID, 1);
	FSET(w, PORT_TAB, PRI_MAPPING, SDK_PRI_MAPPING);
	FSET(w, PORT_TAB, CFI_0_MAPPING, 0);
	FSET(w, PORT_TAB, CFI_1_MAPPING, 1);
	FSET(w, PORT_TAB, CML_FLAGS_NEW, SDK_CML_SWITCH);
	FSET(w, PORT_TAB, CML_FLAGS_MOVE, SDK_CML_SWITCH);
	FSET(w, PORT_TAB, VT_KEY_TYPE, SDK_VT_KEY_OVID);
	FSET(w, PORT_TAB, VT_KEY_TYPE_USE_GLP, 1);
	FSET(w, PORT_TAB, VT_KEY_TYPE_2, SDK_VT_KEY_IVID);
	FSET(w, PORT_TAB, VT_KEY_TYPE_2_USE_GLP, 1);
	FSET(w, PORT_TAB, TRUST_OUTER_DOT1P, 1);
}

/* A11: port_software_init priority maps, VLAN action profiles, per-port EGR_PORT/PORT_TAB (port.c:12400, :13185-13590). */
int bcm_hr2_port_defaults(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	static const u8 color_enc[3] = { 0, 3, 1 };	/* green, yellow, red (_BCM_COLOR_ENCODING) */
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg), port, pri, c, i, w[MAX_ENTRY_WORDS];
	const u32 ptf = HR2_EGR_PORT_PORT_TYPE_MASK | HR2_EGR_PORT_EN_EFILTER_MASK | HR2_EGR_PORT_VT_PORT_GROUP_ID_MASK;

	wclr(w);					/* LPORT_TAB[0]: the table default entry, SDK function not located (stock value) */
	FSET(w, LPORT_TAB, FILTER_ENABLE, 1);
	FSET(w, LPORT_TAB, OAM_ENABLE, 1);
	mput(&s, BLK_IPIPE, MEM_BASE(LPORT_TAB), w, MEM_WORDS(LPORT_TAB));
	for (port = 0; port < NUM_PORT; port++) {	/* _bcm_fb2_priority_map_init (vlan.c:419): pri -> same pri, cfi 1 for red */
		if (!(pbm & BIT(port)))
			continue;
		for (c = 0; c < 3; c++)
			for (pri = 0; pri < 8; pri++) {
				wclr(w);
				FSET(w, EGR_PRI_CNG_MAP, PRI, pri);
				FSET(w, EGR_PRI_CNG_MAP, CFI, c == 2);
				if (w[0])		/* zero entries: the pipe reset (A3) already cleared them */
					mput(&s, BLK_EPIPE, MEM_BASE(EGR_PRI_CNG_MAP) + (port << 6 | pri << 2 | color_enc[c]), w,
					     MEM_WORDS(EGR_PRI_CNG_MAP));
			}
	}
	wclr(w);					/* _bcm_trx_vlan_action_profile_init: default ingress profile, stock values */
	FSET(w, ING_VLAN_TAG_ACTION_PROFILE, UT_OTAG_ACTION, SDK_ACT_ADD);
	FSET(w, ING_VLAN_TAG_ACTION_PROFILE, SIT_OTAG_ACTION, SDK_ACT_ADD);
	FSET(w, ING_VLAN_TAG_ACTION_PROFILE, DT_POTAG_ACTION, SDK_ACT_REPLACE);
	FSET(w, ING_VLAN_TAG_ACTION_PROFILE, SOT_POTAG_ACTION, SDK_ACT_REPLACE);
	mput(&s, BLK_IPIPE, MEM_BASE(ING_VLAN_TAG_ACTION_PROFILE), w, MEM_WORDS(ING_VLAN_TAG_ACTION_PROFILE));
	wclr(w);
	mput(&s, BLK_EPIPE, MEM_BASE(EGR_VLAN_TAG_ACTION_PROFILE), w, MEM_WORDS(EGR_VLAN_TAG_ACTION_PROFILE));
	wclr(w);					/* ING_VLAN_RANGE[0]: min 1, max 0 (range off), stock value */
	for (i = 0; i < 8; i++)
		fset(w, HR2_MEM_ING_VLAN_RANGE_VLAN_MIN_0_BP + 24 * i, HR2_MEM_ING_VLAN_RANGE_VLAN_MIN_0_LEN, 1);
	mput(&s, BLK_IPIPE, MEM_BASE(ING_VLAN_RANGE), w, MEM_WORDS(ING_VLAN_RANGE));
	wclr(w);					/* HiGig default egress action: outer tag deleted (port.c:13378-13388) */
	FSET(w, EGR_VLAN_TAG_ACTION_PROFILE, DT_OTAG_ACTION, SDK_ACT_DELETE);
	FSET(w, EGR_VLAN_TAG_ACTION_PROFILE, SOT_OTAG_ACTION, SDK_ACT_DELETE);
	mput(&s, BLK_EPIPE, MEM_BASE(EGR_VLAN_TAG_ACTION_PROFILE) + 1, w, MEM_WORDS(EGR_VLAN_TAG_ACTION_PROFILE));
	for (port = 0; port < NUM_PORT; port++) {
		if (!(cfg->hg_pbmp & BIT(port)))
			continue;
		wreg(&s, BLK_EPIPE, PORT_REG(EGR_VLAN_CONTROL_2, port), 0);
		wreg(&s, BLK_EPIPE, PORT_REG(EGR_VLAN_CONTROL_3, port), FIELD_PREP(HR2_EGR_VLAN_CONTROL_3_TAG_ACTION_PROFILE_PTR_MASK, 1));
	}
	for (port = 0; port < NUM_PORT; port++) {	/* mbcm_port_cfg_init per PBMP_ALL port (firebolt/port.c:701) */
		u32 hg = !!(cfg->hg_pbmp & BIT(port));

		if (!(pbm & BIT(port)))
			continue;
		rmw(&s, BLK_EPIPE, PORT_REG(EGR_PORT, port), ptf, FIELD_PREP(HR2_EGR_PORT_PORT_TYPE_MASK, hg) |
		    HR2_EGR_PORT_EN_EFILTER_MASK | FIELD_PREP(HR2_EGR_PORT_VT_PORT_GROUP_ID_MASK, port));
		port_tab_entry(w, hg);
		mput(&s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
		if (port == 0) {			/* CPU: copy to IPORT_TABLE (same format) and IEGR_PORT, port type 1 */
			FSET(w, PORT_TAB, PORT_TYPE, 1);
			mput(&s, BLK_IPIPE, MEM_BASE(IPORT_TABLE) + port, w, MEM_WORDS(IPORT_TABLE));
			rmw(&s, BLK_EPIPE, PORT_REG(IEGR_PORT, port), ptf, FIELD_PREP(HR2_IEGR_PORT_PORT_TYPE_MASK, 1) |
			    HR2_IEGR_PORT_EN_EFILTER_MASK | FIELD_PREP(HR2_IEGR_PORT_VT_PORT_GROUP_ID_MASK, port));
		}
	}
	return s.bad;
}

/* Outer TPID index 0 for the port: EGR_VLAN_CONTROL_1, then PORT_TAB OUTER_TPID_ENABLE (_bcm_fb2_port_tpid_set). */
static void tpid_outer(struct sdk *s, u32 port)
{
	u32 w[MAX_ENTRY_WORDS];

	RMW_F(s, BLK_EPIPE, EGR_VLAN_CONTROL_1, PORT_REG(EGR_VLAN_CONTROL_1, port), OUTER_TPID_INDEX, 0);
	mget(s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
	FSET(w, PORT_TAB, OUTER_TPID_ENABLE, SDK_TPID_ENABLE);
	mput(s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
}

/* B2: per port outer then inner TPID (_bcm_fb2_port_tpid_set firebolt/port.c:3763, inner TPID set), protocol indices, TPID pass. */
int bcm_hr2_port_tpid(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg), port, idx = 0, mod, p, w[MAX_ENTRY_WORDS], sct;

	for (port = 0; port < NUM_PORT; port++) {
		if (!(pbm & BIT(port)))
			continue;
		if (port)		/* CPU: done in the B1 tail */
			tpid_outer(&s, port);
		sct = FIELD_PREP(GENMASK(HR2_MEM_SYSTEM_CONFIG_TABLE_OUTER_TPID_ENABLE_BP + HR2_MEM_SYSTEM_CONFIG_TABLE_OUTER_TPID_ENABLE_LEN - 1,
					 HR2_MEM_SYSTEM_CONFIG_TABLE_OUTER_TPID_ENABLE_BP), SDK_TPID_ENABLE);
		mput(&s, BLK_IPIPE, MEM_BASE(SYSTEM_CONFIG_TABLE) + port, &sct, MEM_WORDS(SYSTEM_CONFIG_TABLE));
		mget(&s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
		FSET(w, PORT_TAB, INNER_TPID_ENABLE, 1);
		mput(&s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
		sct |= BIT(HR2_MEM_SYSTEM_CONFIG_TABLE_INNER_TPID_ENABLE_BP);
		mput(&s, BLK_IPIPE, MEM_BASE(SYSTEM_CONFIG_TABLE) + port, &sct, MEM_WORDS(SYSTEM_CONFIG_TABLE));
		RMW_F(&s, BLK_EPIPE, EGR_VLAN_CONTROL_1, PORT_REG(EGR_VLAN_CONTROL_1, port), INNER_TPID_ENABLE, 1);
		RMW_F(&s, BLK_IPIPE, VLAN_CTRL, HR2_VLAN_CTRL_OFFS, INNER_TPID, SDK_INNER_TPID);
	}
	for (port = 0; port < NUM_PORT; port++) {	/* vlan_prot_ptr allocation order (CPU 0) and protocol packet index = port; CPU untouched */
		if (!(pbm & BIT(port)))
			continue;
		idx++;
		if (!port)
			continue;
		mget(&s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
		FSET(w, PORT_TAB, VLAN_PROTOCOL_DATA_INDEX, idx - 1);
		mput(&s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
		FSET(w, PORT_TAB, PROTOCOL_PKT_INDEX, port);
		mput(&s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
	}
	/* _bcm_tr2_system_tpid_init (port.c:12633): every (module, port) gets the default outer TPID; entries are 64 modules x 64 ports,
	 * the inner bit stays on the entries of the module-0 ports set above (the SDK reads them back, the value is known here). */
	for (mod = 0; mod < (HR2_MEM_SYSTEM_CONFIG_TABLE_INDEX_MAX + 1) / 64; mod++)
		for (p = 0; p < 64; p++) {
			sct = SDK_TPID_ENABLE | (!mod && p < NUM_PORT && (pbm & BIT(p)) ? BIT(HR2_MEM_SYSTEM_CONFIG_TABLE_INNER_TPID_ENABLE_BP) : 0);
			mput(&s, BLK_IPIPE, MEM_BASE(SYSTEM_CONFIG_TABLE) + mod * 64 + p, &sct, MEM_WORDS(SYSTEM_CONFIG_TABLE));
		}
	return s.bad;
}

static void stg_entry(const struct bcm_hr2_cfg *cfg, u32 *w)
{
	u32 port;

	wclr(w);
	for (port = 0; port < NUM_PORT; port++)
		if (cfg->hg_pbmp & BIT(port))
			fset(w, HR2_MEM_STG_TAB_SP_TREE_PORT0_BP + 2 * port, HR2_MEM_STG_TAB_SP_TREE_PORT0_LEN, SDK_STP_FORWARD);
}

/* B3: default VLAN, default STG, MAC limit, age timer (bcm_esw_stg_init, bcm_esw_vlan_init, init.c:919-935). Trunk tables stay zero. */
int bcm_hr2_vlan_stg(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg), stg, w[MAX_ENTRY_WORDS];

	wclr(w);
	mput(&s, BLK_IPIPE, MEM_BASE(ING_1588_INGRESS_CTRL), w, MEM_WORDS(ING_1588_INGRESS_CTRL));	/* stock value, source not located */
	wreg(&s, BLK_IPIPE, HR2_L2_AGE_TIMER_OFFS, 0);		/* aging off until the application sets it */
	wreg(&s, BLK_IPIPE, HR2_SYS_MAC_LIMIT_CONTROL_OFFS, FIELD_PREP(HR2_SYS_MAC_LIMIT_CONTROL_SYS_LIMIT_MASK, SDK_SYS_MAC_LIMIT));
	for (stg = 0; stg <= SDK_STG_DEFAULT; stg++) {		/* STG 0 and 1: HiGig ports forwarding, the rest disabled (stock) */
		stg_entry(cfg, w);
		mput(&s, BLK_IPIPE, MEM_BASE(STG_TAB) + stg, w, MEM_WORDS(STG_TAB));
		mput(&s, BLK_EPIPE, MEM_BASE(EGR_VLAN_STG) + stg, w, MEM_WORDS(EGR_VLAN_STG));
	}
	wclr(w);						/* egress VLAN 1: untagged on every non-CPU port, member = HiGig ports */
	FSET(w, EGR_VLAN, UT_BITMAP, pbm & ~1U);
	FSET(w, EGR_VLAN, PORT_BITMAP, cfg->hg_pbmp);
	FSET(w, EGR_VLAN, STG, SDK_STG_DEFAULT);
	FSET(w, EGR_VLAN, VALID, 1);
	mput(&s, BLK_EPIPE, MEM_BASE(EGR_VLAN) + SDK_DEFAULT_VLAN, w, MEM_WORDS(EGR_VLAN));
	wclr(w);						/* VLAN_PROFILE_TAB[0]: L2/L3/IPMC on, unknown mcast flood PFM 1 (stock) */
	FSET(w, VLAN_PROFILE_TAB, IPMCV4_ENABLE, 1);
	FSET(w, VLAN_PROFILE_TAB, IPMCV4_L2_ENABLE, 1);
	FSET(w, VLAN_PROFILE_TAB, IPMCV6_ENABLE, 1);
	FSET(w, VLAN_PROFILE_TAB, IPMCV6_L2_ENABLE, 1);
	FSET(w, VLAN_PROFILE_TAB, IPV4L3_ENABLE, 1);
	FSET(w, VLAN_PROFILE_TAB, IPV6L3_ENABLE, 1);
	FSET(w, VLAN_PROFILE_TAB, L2_PFM, 1);
	FSET(w, VLAN_PROFILE_TAB, L3_IPV4_PFM, 1);
	FSET(w, VLAN_PROFILE_TAB, L3_IPV6_PFM, 1);
	mput(&s, BLK_IPIPE, MEM_BASE(VLAN_PROFILE_TAB), w, MEM_WORDS(VLAN_PROFILE_TAB));
	wclr(w);
	mput(&s, BLK_IPIPE, MEM_BASE(VLAN_PROFILE_2), w, MEM_WORDS(VLAN_PROFILE_2));
	wclr(w);						/* ingress VLAN 1 */
	FSET(w, VLAN_TAB, PORT_BITMAP, cfg->hg_pbmp);
	FSET(w, VLAN_TAB, VALID, 1);
	FSET(w, VLAN_TAB, STG, SDK_STG_DEFAULT);
	FSET(w, VLAN_TAB, L3_IIF, SDK_DEFAULT_VLAN);
	mput(&s, BLK_IPIPE, MEM_BASE(VLAN_TAB) + SDK_DEFAULT_VLAN, w, MEM_WORDS(VLAN_TAB));
	return s.bad;
}

/* B5: CPU COS map defaults, debug counter selects, counter clear, port table rewrite. */
static const struct { u8 key, mask, cos; } cpu_cos_map[] = {	/* CPU_COS_MAP[119..127], stock values (cosq init, source not located) */
	{ 0, 0, 0 }, { 1, 1, 1 }, { 2, 2, 2 }, { 3, 3, 3 }, { 4, 4, 4 }, { 5, 5, 5 }, { 6, 6, 6 }, { 7, 7, 7 }, { 8, 15, 7 },
};
static const u32 rdbgc_select[] = { 0x0400a911, 0x1000, 0x4000 };		/* stock values, source not located */
static const u32 tdbgc_select[] = { 0x50, 0xa0, 0x40, 0x16c00, 0x11, 0x88 };

/* First clear pass of a HiGig port: cos 0 of EGR_PERQ_XMT_COUNTERS holds stock's two images (zero entries = pipe reset, not written). */
#define SDK_PERQ_HG_BYTES	76	/* stock value, source not located */

static void perq_hg_first(struct sdk *s, u32 port)
{
	u32 w[MAX_ENTRY_WORDS];

	wclr(w);
	FSET(w, EGR_PERQ_XMT_COUNTERS, BYTE_COUNTER, SDK_PERQ_HG_BYTES);
	mput(s, BLK_EPIPE, MEM_BASE(EGR_PERQ_XMT_COUNTERS) + port * HU2_MMU_NUM_COS, w, MEM_WORDS(EGR_PERQ_XMT_COUNTERS));
	wclr(w);
	FSET(w, EGR_PERQ_XMT_COUNTERS, EVEN_PARITY, 1);
	mput(s, BLK_EPIPE, MEM_BASE(EGR_PERQ_XMT_COUNTERS) + port * HU2_MMU_NUM_COS, w, MEM_WORDS(EGR_PERQ_XMT_COUNTERS));
}

static void clear_counters(struct sdk *s, const struct bcm_hr2_cfg *cfg, u32 port, bool hg_first)
{
	const struct bcm_hr2_gport *ge = NULL;
	u32 k;
	unsigned int i;

	for (i = 0; i < cfg->nge; i++)
		if (cfg->ge[i].logical == port)
			ge = &cfg->ge[i];
	for (k = 0; k < BCM_HR2_CTR_IPIPE_N; k++)	/* HiGig/xe/CPU ports have six more IPIPE counters */
		if (!ge || k < BCM_HR2_CTR_XE_FIRST || k >= BCM_HR2_CTR_XE_FIRST + BCM_HR2_CTR_XE_N)
			wreg(s, BLK_IPIPE, HR2_RDISC_OFFS + (k << 8) + port, 0);
	for (k = 0; k < BCM_HR2_CTR_EPIPE_N; k++)
		wreg(s, BLK_EPIPE, HR2_TDBGC0_OFFS + (k << 8) + port, 0);
	if (ge && blk_on(cfg, ge->blk))			/* GE MAC counters, lane address */
		for (k = 0; k < BCM_HR2_CTR_GPORT_N; k++)
			wreg(s, ge->blk, HR2_GRFCS_OFFS + (k << 8) + ge->lane, 0);
	if (hg_first)
		perq_hg_first(s, port);
	for (k = 0; k < HR2_EGRDROPPKTCOUNT_COS_NUMELS; k++)
		wreg(s, BLK_MMU, HR2_EGRDROPPKTCOUNT_COS_OFFS + (k << 8) + port, 0);
	wreg(s, BLK_MMU, HR2_CNGDROPCOUNT1_OFFS + port, 0);
	wreg(s, BLK_MMU, HR2_CNGDROPCOUNT0_OFFS + port, 0);
}

int bcm_hr2_stat_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg), port, w[MAX_ENTRY_WORDS];
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cpu_cos_map); i++) {
		wclr(w);
		FSET(w, CPU_COS_MAP, VALID, 1);
		FSET(w, CPU_COS_MAP, INT_PRI_KEY, cpu_cos_map[i].key);
		FSET(w, CPU_COS_MAP, INT_PRI_MASK, cpu_cos_map[i].mask);
		FSET(w, CPU_COS_MAP, MIRR_PKT_MASK, 1);
		FSET(w, CPU_COS_MAP, SW_PKT_TYPE_MASK, 3);
		FSET(w, CPU_COS_MAP, REASONS_MASK_LOW, 0xffffffff);
		FSET(w, CPU_COS_MAP, REASONS_MASK_HIGH, 0xfffff);
		fset(w, HR2_MEM_CPU_COS_MAP_REASONS_MASK_HIGH_BP + HR2_MEM_CPU_COS_MAP_REASONS_MASK_HIGH_LEN,
		     HR2_MEM_CPU_COS_MAP_MASK_BP + HR2_MEM_CPU_COS_MAP_MASK_LEN - HR2_MEM_CPU_COS_MAP_REASONS_MASK_HIGH_BP -
		     HR2_MEM_CPU_COS_MAP_REASONS_MASK_HIGH_LEN, ~0ULL);	/* MASK bits above the named sub-fields: all ones */
		FSET(w, CPU_COS_MAP, COS, cpu_cos_map[i].cos);
		mput(&s, BLK_IPIPE, MEM_BASE(CPU_COS_MAP) + HR2_MEM_CPU_COS_MAP_INDEX_MAX - ARRAY_SIZE(cpu_cos_map) + 1 + i, w,
		     MEM_WORDS(CPU_COS_MAP));
	}
	for (port = 1; port < NUM_PORT; port++) {	/* _soc_linkscan_fault_status_set (link.c:1071); stock sets REMOTE_FAULT only */
		u32 blk, lane;

		if ((pbm & BIT(port)) && xl_pos(cfg, port, &blk, &lane) && blk_on(cfg, blk))
			wreg(&s, blk, HR2_XLPORT_FAULT_LINK_STATUS_OFFS + lane,
			     HR2_XLPORT_FAULT_LINK_STATUS_REMOTE_FAULT_MASK);
	}
	for (i = 0; i < ARRAY_SIZE(rdbgc_select); i++)
		wreg(&s, BLK_IPIPE, HR2_RDBGC0_SELECT_OFFS + i * (HR2_RDBGC1_SELECT_OFFS - HR2_RDBGC0_SELECT_OFFS), rdbgc_select[i]);
	for (i = 0; i < ARRAY_SIZE(tdbgc_select); i++)
		wreg(&s, BLK_EPIPE, HR2_TDBGC0_SELECT_OFFS + i * (HR2_TDBGC1_SELECT_OFFS - HR2_TDBGC0_SELECT_OFFS), tdbgc_select[i]);
	for (i = 0; i < cfg->nge; i++)			/* GE ports: counted frame size limit (block register, written per port) */
		if (blk_on(cfg, cfg->ge[i].blk))
			wreg(&s, cfg->ge[i].blk, HR2_GPORT_CNTMAXSIZE_OFFS, SDK_CNT_MAX_SIZE);
	for (port = 0; port < NUM_PORT; port++)
		if (pbm & BIT(port))
			clear_counters(&s, cfg, port, false);
	/* Rewrite of every PORT_TAB entry (ports 1.. then the CPU), IPORT_TABLE[0] and STG 1 unchanged; SDK function not located. */
	for (i = 1; i <= NUM_PORT; i++) {
		port = i % NUM_PORT;
		if (!(pbm & BIT(port)))
			continue;
		mget(&s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
		mput(&s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
	}
	mget(&s, BLK_IPIPE, MEM_BASE(IPORT_TABLE), w, MEM_WORDS(IPORT_TABLE));
	mput(&s, BLK_IPIPE, MEM_BASE(IPORT_TABLE), w, MEM_WORDS(IPORT_TABLE));
	mget(&s, BLK_IPIPE, MEM_BASE(STG_TAB) + SDK_STG_DEFAULT, w, MEM_WORDS(STG_TAB));
	mput(&s, BLK_IPIPE, MEM_BASE(STG_TAB) + SDK_STG_DEFAULT, w, MEM_WORDS(STG_TAB));
	mget(&s, BLK_EPIPE, MEM_BASE(EGR_VLAN_STG) + SDK_STG_DEFAULT, w, MEM_WORDS(EGR_VLAN_STG));
	mput(&s, BLK_EPIPE, MEM_BASE(EGR_VLAN_STG) + SDK_STG_DEFAULT, w, MEM_WORDS(EGR_VLAN_STG));
	return s.bad;
}

/* ---- B4: bcm_hu_cosq_init (hurricane_cosq.c:398) ---- */

/* hurricane_cosq.c:54-66 */
#define SDK_MMU_CELL_SIZE	128
#define SDK_MMU_STATIC_BYTES	1536		/* static cells = 12 */
#define SDK_MMU_RESET_BYTES	3072
#define SDK_MMU_RED_DROP_PCT	60
#define SDK_MMU_YELLOW_DROP_PCT	80
#define SDK_CNG_PKT_GRANULARITY	4		/* BCM_HU_CNG_PKT_LIMIT_GRANULARITY */
#define SDK_DYNCELL_LIMIT	6040		/* non-56147 */
#define SDK_DYNCELL_RESET	6016
#define SDK_IBP_CELL_LIMIT	80		/* 9728 / 128 + 4 */
#define SDK_IBP_PKT_LIMIT	12
#define SDK_NUM_COS		8		/* bcm_num_cos default BCM_COS_COUNT (cosq.c:150) */
#define SDK_COSARB_WRR		2		/* bcm_hu_cosq_port_sched_set: WEIGHTED_ROUND_ROBIN mbits */

/* Bandwidth clear, scheduler reset and MMU static/dynamic limits per port x cos (_bcm_hu_cosq_config_set :2666). */
int bcm_hr2_cosq_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg), port, cos, i, val, hol;
	u32 ncells = HR2_MEM_MMU_CBPDATA0_INDEX_MAX + 1, nports = pbmp_count(pbm) + 1;	/* NUM_ALL_PORT + CMIC port */
	u32 scells = (SDK_MMU_STATIC_BYTES + SDK_MMU_CELL_SIZE - 1) / SDK_MMU_CELL_SIZE, sreset = scells;
	u32 dyn = ncells - scells * SDK_NUM_COS * nports, dyn_reset = dyn - (SDK_MMU_RESET_BYTES + SDK_MMU_CELL_SIZE - 1) / SDK_MMU_CELL_SIZE;

	/* trunk init, HiGig trunk tables: stock values, SDK function not located */
	wreg(&s, BLK_IPIPE, HR2_HIGIG_TRUNK_CONTROL_OFFS, FIELD_PREP(HR2_HIGIG_TRUNK_CONTROL_ACTIVE_PORT_BITMAP_MASK, 0xf));
	for (i = 0; i < HR2_HG_TRUNK_GROUP_NUMELS; i++) {
		wreg(&s, BLK_IPIPE, GEN_IDX(HG_TRUNK_BITMAP, i), 0);
		wreg(&s, BLK_IPIPE, GEN_IDX(HG_TRUNK_GROUP, i), 0);
	}
	for (port = 1; port < NUM_PORT; port++) {	/* bcm_hu_cosq_detach: bandwidth_set(0) for every non-CPU port and cos (:713) */
		if (!(pbm & BIT(port)))
			continue;
		for (cos = 0; cos < SDK_NUM_COS; cos++) {
			rmw(&s, BLK_MMU, PORT_COS(MAXBUCKETCONFIG, cos, port),
			    HR2_MAXBUCKETCONFIG_MAX_REFRESH_MASK | HR2_MAXBUCKETCONFIG_MAX_THD_SEL_MASK, 0);
			rmw(&s, BLK_MMU, PORT_COS(MINBUCKETCONFIG, cos, port),
			    HR2_MINBUCKETCONFIG_MIN_REFRESH_MASK | HR2_MINBUCKETCONFIG_MIN_THD_SEL_MASK, 0);
			wreg(&s, BLK_MMU, PORT_COS(MAXBUCKET, cos, port), 0);
			wreg(&s, BLK_MMU, PORT_COS(MINBUCKET, cos, port), 0);
			wreg(&s, BLK_MMU, PORT_COS(MINBUCKETCONFIG, cos, port), 0);	/* 0 kbit/s encodes to refresh 0, bucket 0 */
			wreg(&s, BLK_MMU, PORT_COS(MAXBUCKETCONFIG, cos, port), 0);
		}
	}
	for (port = 0; port < NUM_PORT; port++)		/* bcm_hu_cosq_port_sched_set(PBMP_ALL, WRR, weights 0) (:522) */
		if (pbm & BIT(port))
			wreg(&s, BLK_MMU, PORT_REG(XQCOSARBSEL, port), FIELD_PREP(HR2_XQCOSARBSEL_COSARB_MASK, SDK_COSARB_WRR));
	for (port = 0; port < NUM_PORT; port++)		/* stock walks all 8 cos; the SDK loop runs to _hu_num_cosq (0 before config_set) */
		if (pbm & BIT(port))
			for (cos = 0; cos < SDK_NUM_COS; cos++)
				rmw(&s, BLK_MMU, PORT_COS(WRRWEIGHT_COS, cos, port), HR2_WRRWEIGHT_COS_WEIGHT_MASK, 0);
	/* bcm_hu_cosq_config_set(numq 8) -> _bcm_hu_cosq_config_set: static cells from MMU_STATIC_BYTES, rest dynamic */
	rmw(&s, BLK_MMU, HR2_TOTALDYNCELLSETLIMIT_OFFS, HR2_TOTALDYNCELLSETLIMIT_TOTALDYNCELLSETLIMIT_MASK,
	    FIELD_PREP(HR2_TOTALDYNCELLSETLIMIT_TOTALDYNCELLSETLIMIT_MASK, dyn));
	rmw(&s, BLK_MMU, HR2_TOTALDYNCELLRESETLIMIT_OFFS, HR2_TOTALDYNCELLRESETLIMIT_TOTALDYNCELLRESETLIMIT_MASK,
	    FIELD_PREP(HR2_TOTALDYNCELLRESETLIMIT_TOTALDYNCELLRESETLIMIT_MASK, dyn_reset));
	for (port = 0; port < NUM_PORT; port++) {
		if (!(pbm & BIT(port)))
			continue;
		rmw(&s, BLK_MMU, PORT_REG(DYNCELLLIMIT, port), HR2_DYNCELLLIMIT_DYNCELLSETLIMIT_MASK | HR2_DYNCELLLIMIT_DYNCELLRESETLIMIT_MASK,
		    FIELD_PREP(HR2_DYNCELLLIMIT_DYNCELLSETLIMIT_MASK, SDK_DYNCELL_LIMIT) |
		    FIELD_PREP(HR2_DYNCELLLIMIT_DYNCELLRESETLIMIT_MASK, SDK_DYNCELL_RESET));
		for (cos = 0; cos < SDK_NUM_COS; cos++) {
			rmw(&s, BLK_MMU, PORT_COS(LWMCOSCELLSETLIMIT, cos, port),
			    HR2_LWMCOSCELLSETLIMIT_CELLSETLIMIT_MASK | HR2_LWMCOSCELLSETLIMIT_CELLRESETLIMIT_MASK,
			    FIELD_PREP(HR2_LWMCOSCELLSETLIMIT_CELLSETLIMIT_MASK, scells) |
			    FIELD_PREP(HR2_LWMCOSCELLSETLIMIT_CELLRESETLIMIT_MASK, sreset));
			hol = FIELD_GET(HR2_HOLCOSPKTSETLIMIT_PKTSETLIMIT_MASK, rreg(&s, BLK_MMU, PORT_COS(HOLCOSPKTSETLIMIT, cos, port)));
			wreg(&s, BLK_MMU, PORT_COS(CNGCOSPKTLIMIT0, cos, port),
			     FIELD_PREP(HR2_CNGCOSPKTLIMIT0_CNGPKTSETLIMIT0_MASK, hol * SDK_MMU_RED_DROP_PCT / 100 / SDK_CNG_PKT_GRANULARITY));
			wreg(&s, BLK_MMU, PORT_COS(CNGCOSPKTLIMIT1, cos, port),
			     FIELD_PREP(HR2_CNGCOSPKTLIMIT1_CNGPKTSETLIMIT1_MASK, hol * SDK_MMU_YELLOW_DROP_PCT / 100 / SDK_CNG_PKT_GRANULARITY));
		}
		rmw(&s, BLK_MMU, PORT_REG(IBPCELLSETLIMIT, port), HR2_IBPCELLSETLIMIT_CELLSETLIMIT_MASK,
		    FIELD_PREP(HR2_IBPCELLSETLIMIT_CELLSETLIMIT_MASK, SDK_IBP_CELL_LIMIT));
		rmw(&s, BLK_MMU, PORT_REG(IBPPKTSETLIMIT, port), HR2_IBPPKTSETLIMIT_PKTSETLIMIT_MASK | HR2_IBPPKTSETLIMIT_RESETLIMITSEL_MASK,
		    FIELD_PREP(HR2_IBPPKTSETLIMIT_PKTSETLIMIT_MASK, SDK_IBP_PKT_LIMIT));
		rmw(&s, BLK_MMU, PORT_REG(IBPDISCARDSETLIMIT, port), HR2_IBPDISCARDSETLIMIT_DISCARDSETLIMIT_MASK,
		    FIELD_PREP(HR2_IBPDISCARDSETLIMIT_DISCARDSETLIMIT_MASK, ncells - 1));
	}
	val = rreg(&s, BLK_MMU, HR2_MISCCONFIG_OFFS) & ~HR2_MISCCONFIG_SKIDMARKER_MASK;
	wreg(&s, BLK_MMU, HR2_MISCCONFIG_OFFS, val | HR2_MISCCONFIG_DYNAMIC_MEMORY_EN_MASK | HR2_MISCCONFIG_HOL_CELL_SOP_DROP_EN_MASK |
	     FIELD_PREP(HR2_MISCCONFIG_SKIDMARKER_MASK, 3));
	return s.bad;
}

/* ---- B1: port MAC init, bcm_esw_port_init -> bcm_esw_port_probe + per-port settings (port.c:13618, :13650-13760) ---- */

#define SDK_GE_FRAME_MAX	1518		/* mac_uni_init: IS_ST_PORT ? JUMBO : 1518 (unimac.c:240) */
#define SDK_PAUSE_VALUE		0xc000		/* soc_feature_pause_control_update */
#define SDK_PAUSE_QUANT		0xffff
#define SDK_TX_IPG		12
#define SDK_RSV_MASK		0x70		/* spn_GPORT_RSV_MASK default */
#define SDK_DRAIN_TIMEOUT_US	10000		/* 1 jumbo (9728 B) at 10 Mbit/s = 7.8 ms, x1.25; idle port at init */

struct mac {
	struct sdk *s;
	const struct bcm_hr2_cfg *cfg;
	u32 blk, lane, port;
	bool on;			/* GPORT block written (cfg->blks); off = only the MMU/EPIPE steps run, CC from the shadow */
	u32 cc;
};

struct macs {
	u32 mask2;			/* soc_link_mask2: linkscan mask, every port set at attach */
	bool epc_done;
};

static u32 cc_get(struct mac *m)
{
	if (m->on)
		m->cc = rreg(m->s, m->blk, HR2_COMMAND_CONFIG_OFFS + m->lane);
	return m->cc;
}

static void cc_put(struct mac *m, u32 v)
{
	m->cc = v;
	if (m->on)
		wreg(m->s, m->blk, HR2_COMMAND_CONFIG_OFFS + m->lane, v);
}

/* _mac_uni_sw_reset (unimac.c:1797): the 2 us between the steps is the SDK's 5 clocks at 2.5 MHz, rounded up */
static void uni_sw_reset(struct mac *m, bool assert)
{
	u32 cc = cc_get(m);

	cc_put(m, assert ? cc | HR2_COMMAND_CONFIG_SW_RESET_MASK : cc & ~HR2_COMMAND_CONFIG_SW_RESET_MASK);
	udelay(2);
}

/* mac_uni_pause_set (:1079): SW_RESET pulse around the write, nothing if unchanged */
static void uni_pause_set(struct mac *m, bool tx, bool rx)
{
	u32 cc = cc_get(m), n = cc;

	n = (n & ~HR2_COMMAND_CONFIG_PAUSE_IGNORE_MASK) | (rx ? 0 : HR2_COMMAND_CONFIG_PAUSE_IGNORE_MASK);
	n = (n & ~HR2_COMMAND_CONFIG_IGNORE_TX_PAUSE_MASK) | (tx ? 0 : HR2_COMMAND_CONFIG_IGNORE_TX_PAUSE_MASK);
	if (n == cc)
		return;
	uni_sw_reset(m, true);
	cc_put(m, n | HR2_COMMAND_CONFIG_SW_RESET_MASK);
	udelay(2);
	uni_sw_reset(m, false);
}

/* soc_mmu_flush_enable (macutil.c:2605), BCM56150 group: one bit per logical port */
static void mmu_flush(struct mac *m, bool on)
{
	u32 v = rreg(m->s, BLK_MMU, HR2_MMUFLUSHCONTROL_OFFS) & ~BIT(m->port);

	wreg(m->s, BLK_MMU, HR2_MMUFLUSHCONTROL_OFFS, v | (on ? BIT(m->port) : 0));
}

/*
 * soc_egress_drain_cells (macutil.c:2928): freeze egress metering (stock writes EGRMETERINGCONFIG only, not the SDK 6.5.16
 * MAXBUCKETCONFIG loop), wait for the port's COSLCCOUNT to reach 0, thaw. Expiry: log + failed op.
 */
static void egress_drain(struct sdk *s, u32 port)
{
	u32 meter = rreg(s, BLK_MMU, PORT_REG(EGRMETERINGCONFIG, port)), cells, cos, us;

	wreg(s, BLK_MMU, PORT_REG(EGRMETERINGCONFIG, port), 0);
	for (us = 0;; us += 10) {
		for (cells = 0, cos = 0; cos < SDK_NUM_COS; cos++)
			cells += FIELD_GET(HR2_COSLCCOUNT_LCCOUNT_MASK, rreg(s, BLK_MMU, PORT_COS(COSLCCOUNT, cos, port)));
		if (!cells)
			break;
		if (us >= SDK_DRAIN_TIMEOUT_US) {
			pr_err("bcm-cmic: port %u egress drain: %u cells left after %u us\n", port, cells, us);
			s->bad++;
			break;
		}
		udelay(10);
	}
	wreg(s, BLK_MMU, PORT_REG(EGRMETERINGCONFIG, port), meter);
}

/* soc_link_mask2_set (link.c:405): EPC_LINK = link_fwd (0 at init) & mask2; first update only, the driver owns the bits later */
static void link_mask2(struct sdk *s, const struct bcm_hr2_cfg *cfg, u32 port, struct macs *st, bool add)
{
	if (add)
		st->mask2 |= BIT(port);
	else
		st->mask2 &= ~BIT(port);
	if (cfg->epc_link && !st->epc_done)
		wreg(s, BLK_IPIPE, HR2_EPC_LINK_BMAP_64_OFFS, 0);
	st->epc_done = true;
}

/* _mac_uni_drain_cells (:72) */
static void uni_drain(struct mac *m)
{
	u32 fc = 0;
	u32 cc = cc_get(m);
	bool tx = !(cc & HR2_COMMAND_CONFIG_IGNORE_TX_PAUSE_MASK), rx = !(cc & HR2_COMMAND_CONFIG_PAUSE_IGNORE_MASK);

	mmu_flush(m, true);
	uni_pause_set(m, false, false);
	if (m->on) {
		fc = rreg(m->s, m->blk, HR2_FLUSH_CONTROL_OFFS + m->lane);
		wreg(m->s, m->blk, HR2_FLUSH_CONTROL_OFFS + m->lane, fc | HR2_FLUSH_CONTROL_FLUSH_MASK);
	}
	egress_drain(m->s, m->port);
	if (m->on)
		wreg(m->s, m->blk, HR2_FLUSH_CONTROL_OFFS + m->lane, fc & ~HR2_FLUSH_CONTROL_FLUSH_MASK);
	uni_pause_set(m, tx, rx);
	mmu_flush(m, false);
}

/* mac_uni_enable_set (:386); no-op if already in the requested state (TX, RX and the mask2 membership) */
static void uni_enable(struct mac *m, struct macs *st, bool enable)
{
	u32 cc = cc_get(m), txrx = HR2_COMMAND_CONFIG_TX_ENA_MASK | HR2_COMMAND_CONFIG_RX_ENA_MASK;
	bool member = st->mask2 & BIT(m->port);

	if (!!(cc & HR2_COMMAND_CONFIG_TX_ENA_MASK) == enable && !!(cc & HR2_COMMAND_CONFIG_RX_ENA_MASK) == enable && member == enable)
		return;
	uni_sw_reset(m, true);
	cc_put(m, (cc | HR2_COMMAND_CONFIG_SW_RESET_MASK) & ~txrx);
	udelay(2);
	uni_sw_reset(m, false);
	if (!enable) {
		link_mask2(m->s, m->cfg, m->port, st, false);
		uni_drain(m);
		uni_sw_reset(m, true);
	} else {
		cc_put(m, (cc & ~HR2_COMMAND_CONFIG_SW_RESET_MASK) | txrx);
		udelay(2);
		link_mask2(m->s, m->cfg, m->port, st, true);
		uni_sw_reset(m, true);
		uni_sw_reset(m, false);
	}
}

/* mac_uni_init (:222): frame size, command config, RSV masks, pause, IPG; GE port = 1000M, not ST/HiGig, no SGMII autoneg */
static void uni_init(struct mac *m)
{
	u32 cc, n;

	if (m->on)
		wreg(m->s, m->blk, HR2_FRM_LENGTH_OFFS + m->lane, SDK_GE_FRAME_MAX);	/* RX is off in the reset state */
	uni_sw_reset(m, true);
	cc = n = cc_get(m);
	n &= ~(HR2_COMMAND_CONFIG_TX_ENA_MASK | HR2_COMMAND_CONFIG_RX_ENA_MASK | HR2_COMMAND_CONFIG_ETH_SPEED_MASK |
	       HR2_COMMAND_CONFIG_PAD_EN_MASK | HR2_COMMAND_CONFIG_PAUSE_FWD_MASK | HR2_COMMAND_CONFIG_PAUSE_IGNORE_MASK |
	       HR2_COMMAND_CONFIG_IGNORE_TX_PAUSE_MASK | HR2_COMMAND_CONFIG_TX_ADDR_INS_MASK | HR2_COMMAND_CONFIG_HD_ENA_MASK |
	       HR2_COMMAND_CONFIG_LOOP_ENA_MASK | HR2_COMMAND_CONFIG_LINE_LOOPBACK_MASK | HR2_COMMAND_CONFIG_RX_ERR_DISC_MASK |
	       HR2_COMMAND_CONFIG_ENA_EXT_CONFIG_MASK);
	n |= FIELD_PREP(HR2_COMMAND_CONFIG_ETH_SPEED_MASK, 2) | HR2_COMMAND_CONFIG_PROMIS_EN_MASK | HR2_COMMAND_CONFIG_CRC_FWD_MASK |
	     HR2_COMMAND_CONFIG_NO_LGTH_CHECK_MASK | HR2_COMMAND_CONFIG_CNTL_FRM_ENA_MASK;
	if (n != cc)
		cc_put(m, n);
	if (m->on) {					/* soc_packet_purge_control_init (macutil.c:3832) */
		wreg(m->s, m->blk, HR2_GPORT_RSV_MASK_OFFS, SDK_RSV_MASK);
		wreg(m->s, m->blk, HR2_GPORT_STAT_UPDATE_MASK_OFFS, SDK_RSV_MASK);
	}
	uni_sw_reset(m, false);
	if (!m->on)
		return;
	wreg(m->s, m->blk, HR2_PAUSE_CONTROL_OFFS + m->lane,
	     HR2_PAUSE_CONTROL_ENABLE_MASK | FIELD_PREP(HR2_PAUSE_CONTROL_VALUE_MASK, SDK_PAUSE_VALUE));
	wreg(m->s, m->blk, HR2_PAUSE_QUANT_OFFS + m->lane, SDK_PAUSE_QUANT);
	wreg(m->s, m->blk, HR2_TX_IPG_LENGTH_OFFS + m->lane, SDK_TX_IPG);
}

static void egr_credit(struct sdk *s, u32 phys, u32 val)
{
	u32 w = FIELD_PREP(GENMASK(HR2_MEM_EGR_PORT_CREDIT_RESET_VALUE_BP + HR2_MEM_EGR_PORT_CREDIT_RESET_VALUE_LEN - 1,
				   HR2_MEM_EGR_PORT_CREDIT_RESET_VALUE_BP), val);

	mput(s, BLK_EPIPE, MEM_BASE(EGR_PORT_CREDIT_RESET) + phys, &w, MEM_WORDS(EGR_PORT_CREDIT_RESET));
}

/*
 * XLMAC (TSC) ports: mac_xl_init, mac_xl_enable_set, _mac_xl_drain_cells (xlmac.c), soc_port_credit_reset (macutil.c:3277).
 * Stock runs an older xlmac.c than 6.5.16: TX/RX_CTRL before pause, CRC_MODE 2 and runt 64 for every encap (stock values).
 */
#define SDK_XL_CRC_MODE		2
#define SDK_XL_RUNT		0x40	/* XLMAC_RUNT_THRESHOLD_IEEE (xlmac.c:36) */
#define SDK_XL_IPG_XE		96	/* fd_xe / fd_hg in bit times; stock AVERAGE_IPG 12 / 8 */
#define SDK_XL_IPG_HG		64
#define SDK_XL_MAX_SIZE		0x3fe8	/* JUMBO_MAXSZ (xlmac.c:44) = max_mtu */
#define SDK_XL_SPEED_1G		2	/* SOC_XLMAC_SPEED_1000 (xlmac.c:55) */
#define SDK_XL_SPEED_10G	4	/* SOC_XLMAC_SPEED_10000: port_speed_max default branch */
#define SDK_XL_HDR_HG		1	/* HIGIG2_HDR_MODE property unset: HiGig+ (C1 switches the stack ports to HiGig2) */
#define SDK_XL_RSV_LEN_CHECK	BIT(5)	/* port.c:13756: frame length check off */
#define SDK_CREDIT_RESET_US	900	/* sal_usleep(1000) (macutil.c:3365), -10 % */
#define SDK_XL_DISABLE_US	900	/* mac_xl_enable_set: sal_udelay(1000) after the EPC_LINK removal, -10 % */
#define XMAC_RESET_US		9	/* sal_udelay(10) (hurricane2.c:3190), -10 % */

struct xl {
	struct sdk *s;
	u32 blk, lane, port, phys;
	bool hg;			/* IS_HG_PORT = IS_ST_PORT: HiGig header, no pause */
	bool g1;			/* port_speed_max 1000: no strict preamble, XLMAC speed 1G */
};

#define XLMAC(x, reg)	(HR2_XLMAC_##reg##_OFFS + (x)->lane)
#define XLM(reg, fld)	HR2_XLMAC_##reg##_##fld##_MASK

static u64 r64(struct xl *x, u32 addr)
{
	u32 v[2] = {};

	if (bcm_cmic_reg_read(x->s->u, x->blk, addr, v, 2, NULL))
		x->s->bad++;
	return v[0] | (u64)v[1] << 32;
}

static void w64(struct xl *x, u32 addr, u64 val)
{
	u32 v[2] = { (u32)val, (u32)(val >> 32) };

	bcm_hr2_sdk_ops++;
	if (bcm_cmic_schan_op(x->s->u, BCM_SCHAN_WRITE_REG, x->blk, addr, v, 2, NULL))
		x->s->bad++;
}

/* always: READ + WRITE; else soc_reg_field(s)32_modify, which writes only a changed value */
static void mod64(struct xl *x, u32 addr, u64 clr, u64 set, bool always)
{
	u64 v = r64(x, addr), n = (v & ~clr) | set;

	if (always || n != v)
		w64(x, addr, n);
}

static void xl_credit(struct xl *x)
{
	u32 en = HR2_XLPORT_ENABLE_REG_PORT0_MASK << x->lane, fifo = HR2_XLPORT_TXFIFO_CTRL_MAC_CLR_COUNT_MASK |
		 HR2_XLPORT_TXFIFO_CTRL_CORE_CLR_COUNT_MASK, a = HR2_XLPORT_TXFIFO_CTRL_OFFS + x->lane;

	rmw_chg(x->s, x->blk, HR2_XLPORT_ENABLE_REG_OFFS, en, 0);
	egr_credit(x->s, x->phys, 1);
	wreg(x->s, x->blk, a, rreg(x->s, x->blk, a) | fifo);
	udelay(SDK_CREDIT_RESET_US);
	egr_credit(x->s, x->phys, 0);
	wreg(x->s, x->blk, a, rreg(x->s, x->blk, a) & ~fifo);
	rmw_chg(x->s, x->blk, HR2_XLPORT_ENABLE_REG_OFFS, 0, en);
}

static void xl_pause(struct xl *x, bool tx, bool rx)
{
	mod64(x, XLMAC(x, PAUSE_CTRL), XLM(PAUSE_CTRL, TX_PAUSE_EN) | XLM(PAUSE_CTRL, RX_PAUSE_EN),
	      (tx ? XLM(PAUSE_CTRL, TX_PAUSE_EN) : 0) | (rx ? XLM(PAUSE_CTRL, RX_PAUSE_EN) : 0), false);
}

static void xl_init(struct xl *x)
{
	u64 c = r64(x, XLMAC(x, CTRL));
	u64 lss = XLM(RX_LSS_CTRL, DROP_TX_DATA_ON_LOCAL_FAULT) | XLM(RX_LSS_CTRL, DROP_TX_DATA_ON_REMOTE_FAULT) |
		  XLM(RX_LSS_CTRL, DROP_TX_DATA_ON_LINK_INTERRUPT);

	if (c & XLM(CTRL, SOFT_RESET))
		xl_credit(x);
	c &= ~(XLM(CTRL, SOFT_RESET) | XLM(CTRL, RX_EN) | XLM(CTRL, TX_EN) | XLM(CTRL, XGMII_IPG_CHECK_DISABLE));
	w64(x, XLMAC(x, CTRL), c | (x->hg ? XLM(CTRL, XGMII_IPG_CHECK_DISABLE) : 0));
	mod64(x, XLMAC(x, RX_CTRL), XLM(RX_CTRL, STRIP_CRC) | XLM(RX_CTRL, STRICT_PREAMBLE) | XLM(RX_CTRL, RUNT_THRESHOLD),
	      (x->hg || x->g1 ? 0 : XLM(RX_CTRL, STRICT_PREAMBLE)) | FIELD_PREP(XLM(RX_CTRL, RUNT_THRESHOLD), SDK_XL_RUNT), true);
	mod64(x, XLMAC(x, TX_CTRL), XLM(TX_CTRL, AVERAGE_IPG) | XLM(TX_CTRL, CRC_MODE),
	      FIELD_PREP(XLM(TX_CTRL, AVERAGE_IPG), (x->hg ? SDK_XL_IPG_HG : SDK_XL_IPG_XE) / 8) |
	      FIELD_PREP(XLM(TX_CTRL, CRC_MODE), SDK_XL_CRC_MODE), true);
	xl_pause(x, !x->hg, !x->hg);
	mod64(x, XLMAC(x, PFC_CTRL), 0, XLM(PFC_CTRL, PFC_REFRESH_EN), false);
	w64(x, XLMAC(x, RX_MAX_SIZE), FIELD_PREP(XLM(RX_MAX_SIZE, RX_MAX_SIZE), SDK_XL_MAX_SIZE));
	w64(x, XLMAC(x, MODE), FIELD_PREP(XLM(MODE, HDR_MODE), x->hg ? SDK_XL_HDR_HG : 0) |
	    FIELD_PREP(XLM(MODE, SPEED_MODE), x->g1 ? SDK_XL_SPEED_1G : SDK_XL_SPEED_10G));
	mod64(x, XLMAC(x, RX_LSS_CTRL), lss, lss, true);
	mod64(x, XLMAC(x, MACSEC_CTRL), 0, XLM(MACSEC_CTRL, MACSEC_TX_CRC_CORRUPT_EN), false);
	mod64(x, XLMAC(x, CTRL), XLM(CTRL, LOCAL_LPBK), XLM(CTRL, RX_EN) | XLM(CTRL, TX_EN), true);
}

/* Expiry of the TX FIFO wait: log + failed op (same bound as the MMU drain; idle port at init) */
static void xl_drain(struct xl *x)
{
	u64 p = r64(x, XLMAC(x, PAUSE_CTRL)), disc = XLM(TX_CTRL, DISCARD) | XLM(TX_CTRL, EP_DISCARD);
	u64 pfc = r64(x, XLMAC(x, PFC_CTRL)) & XLM(PFC_CTRL, RX_PFC_EN), llfc, c;
	u32 cells, us;

	xl_pause(x, p & XLM(PAUSE_CTRL, TX_PAUSE_EN), false);
	mod64(x, XLMAC(x, PFC_CTRL), XLM(PFC_CTRL, RX_PFC_EN), 0, false);
	llfc = r64(x, XLMAC(x, LLFC_CTRL)) & XLM(LLFC_CTRL, RX_LLFC_EN);
	mod64(x, XLMAC(x, LLFC_CTRL), XLM(LLFC_CTRL, RX_LLFC_EN), 0, false);
	c = r64(x, XLMAC(x, CTRL)) | XLM(CTRL, SOFT_RESET);
	w64(x, XLMAC(x, CTRL), c);
	mod64(x, XLMAC(x, TX_CTRL), disc, disc, false);
	w64(x, XLMAC(x, CTRL), c & ~XLM(CTRL, SOFT_RESET));
	egress_drain(x->s, x->port);
	for (us = 0;; us += 10) {
		cells = FIELD_GET(XLM(TXFIFO_CELL_CNT, CELL_CNT), r64(x, XLMAC(x, TXFIFO_CELL_CNT)));
		if (!cells)
			break;
		if (us >= SDK_DRAIN_TIMEOUT_US) {
			pr_err("bcm-cmic: port %u TX FIFO drain: %u cells left after %u us\n", x->port, cells, us);
			x->s->bad++;
			break;
		}
		udelay(10);
	}
	mod64(x, XLMAC(x, TX_CTRL), disc, 0, false);
	xl_pause(x, p & XLM(PAUSE_CTRL, TX_PAUSE_EN), p & XLM(PAUSE_CTRL, RX_PAUSE_EN));
	mod64(x, XLMAC(x, PFC_CTRL), XLM(PFC_CTRL, RX_PFC_EN), pfc, false);
	mod64(x, XLMAC(x, LLFC_CTRL), XLM(LLFC_CTRL, RX_LLFC_EN), llfc, false);
}

static void xl_enable(struct xl *x, const struct bcm_hr2_cfg *cfg, struct macs *st, bool enable)
{
	u64 o = r64(x, XLMAC(x, CTRL)), c = o | XLM(CTRL, TX_EN);

	c = enable ? c | XLM(CTRL, RX_EN) : c & ~XLM(CTRL, RX_EN);
	if (c == o && (enable || (c & XLM(CTRL, SOFT_RESET))))
		return;
	if (enable) {
		xl_credit(x);
		w64(x, XLMAC(x, CTRL), c & ~XLM(CTRL, SOFT_RESET));
		link_mask2(x->s, cfg, x->port, st, true);
		return;
	}
	w64(x, XLMAC(x, CTRL), c);
	link_mask2(x->s, cfg, x->port, st, false);
	udelay(SDK_XL_DISABLE_US);
	xl_drain(x);
	w64(x, XLMAC(x, CTRL), c | XLM(CTRL, SOFT_RESET));
}

int bcm_hr2_port_mac(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	struct macs st = { .mask2 = pbmp_all(cfg) & ~1U };
	struct mac m;
	struct xl x;
	unsigned int pass, i, phys;
	u32 v;

	for (i = 0; i < cfg->nxl; i++) {		/* XMAC0_RESET pulse per XLPORT block (stock, after the PHY probe; caller not located) */
		if (!blk_on(cfg, BLK_XLPORT0 + i))
			continue;
		v = rreg(&s, BLK_XLPORT0 + i, HR2_XLPORT_MAC_CONTROL_OFFS);
		wreg(&s, BLK_XLPORT0 + i, HR2_XLPORT_MAC_CONTROL_OFFS, v | HR2_XLPORT_MAC_CONTROL_XMAC0_RESET_MASK);
		udelay(XMAC_RESET_US);
		wreg(&s, BLK_XLPORT0 + i, HR2_XLPORT_MAC_CONTROL_OFFS, v & ~HR2_XLPORT_MAC_CONTROL_XMAC0_RESET_MASK);
	}
	for (pass = 0; pass < 2; pass++) {
		/* pass 0 = bcm_esw_port_probe (_bcm_port_mac_init: mac init, then disable), pass 1 = per-port settings loop
		 * (_bcm_port_mode_setup enable, bcm_esw_port_enable_set(FALSE): PHY-disable reset pulse, MAC disable) */
		for (i = 0; i < cfg->nge; i++) {
			m = (struct mac){ .s = &s, .cfg = cfg, .blk = cfg->ge[i].blk, .lane = cfg->ge[i].lane, .port = cfg->ge[i].logical,
					  .on = blk_on(cfg, cfg->ge[i].blk), .cc = 0x010000d8 };	/* COMMAND_CONFIG reset value */
			if (!pass) {
				uni_init(&m);
				uni_enable(&m, &st, false);
				continue;
			}
			uni_enable(&m, &st, true);
			link_mask2(&s, cfg, m.port, &st, false);
			uni_sw_reset(&m, true);		/* MAC_CONTROL_SET(DISABLE_PHY): same SW_RESET pulse */
			uni_sw_reset(&m, false);
			uni_enable(&m, &st, false);
		}
		for (phys = cfg->xl_phys0; phys < cfg->nphys; phys++) {	/* TSC (XLMAC) ports */
			if (cfg->p2l[phys] < 0)
				continue;
			x = (struct xl){ .s = &s, .port = cfg->p2l[phys], .phys = phys, .hg = cfg->hg_pbmp & BIT(cfg->p2l[phys]),
					 .g1 = cfg->xl_1g_pbmp & BIT(cfg->p2l[phys]) };
			xl_pos(cfg, x.port, &x.blk, &x.lane);
			if (!blk_on(cfg, x.blk)) {	/* block not written: only the credit reset and drain reach EPIPE/MMU */
				egr_credit(&s, phys, 1);
				egr_credit(&s, phys, 0);
				egress_drain(&s, x.port);
				continue;
			}
			if (!pass) {
				xl_init(&x);
				xl_enable(&x, cfg, &st, false);
				continue;
			}
			xl_enable(&x, cfg, &st, true);
			v = rreg(&s, x.blk, HR2_XLPORT_MAC_RSV_MASK_OFFS + x.lane);
			wreg(&s, x.blk, HR2_XLPORT_MAC_RSV_MASK_OFFS + x.lane, v & ~SDK_XL_RSV_LEN_CHECK);
			link_mask2(&s, cfg, x.port, &st, false);	/* bcm_esw_port_enable_set(FALSE): EPC_LINK, RX_SET 0, MAC disable */
			mod64(&x, XLMAC(&x, CTRL), XLM(CTRL, RX_EN), 0, false);
			xl_enable(&x, cfg, &st, false);
		}
	}
	tpid_outer(&s, 0);				/* CPU port: _bcm_fb2_port_tpid_set, outer step */
	return s.bad;
}

/* ---- A4 / B6: IPMC tables, storm meters, FP helper tables (soc_mem_clear, bcm_esw_ipmc_init, _bcm_esw_rate_init) ---- */

#define SDK_IPMC_WAR_TRIES	10	/* soc_mem_write SDK-50996 retry limit (soc/common/mem.c:15800) */
#define SDK_STORM_PKT_QUANTUM	0x100	/* rate.c:1262 */
#define SDK_RATE_BCAST_INDEX	0	/* _BCM_TRX_RATE_*_INDEX, rate.c:33-36 */
#define SDK_RATE_MCAST_INDEX	1
#define SDK_RATE_UMC_INDEX	2
#define SDK_RATE_DLF_INDEX	3

/* ---- A1: TOP PLLs + soft reset ---- */

#define TOP_STEP_MS	9	/* to_usec 10 ms (drv.c:14468) -10 %; the oracle does not model waits */

/* 25 MHz internal reference rows of ts_pll[] / bs_pll[] (drv.c:14439-14459) */
#define TS_VCO_DIV2	1
#define TS_KA		2
#define TS_KI		4
#define TS_KP		9
#define TS_NDIV_INT	160
#define TS_PDIV		1
#define TS_MDIV		8
#define BS_KA		2
#define BS_KI		4
#define BS_KP		9
#define BS_PDIV		1
#define BS_NDIV_INT	140
#define BS_MDIV		175

#define RMW_M(s, blk, addr, mask, v)	rmw(s, blk, addr, mask, FIELD_PREP(mask, v))
#define SRR	HR2_TOP_SOFT_RESET_REG_OFFS
#define SRR2	HR2_TOP_SOFT_RESET_REG_2_OFFS

/* TS PLL (:14500-14551); stock has no CMIC_TO_TS_PLL_LOAD write and no LOAD_EN_CH0 strobe. */
static void top_ts_pll(struct sdk *s)
{
	RMW_M(s, BLK_TOP, HR2_TOP_TS_PLL_CTRL_0_OFFS, HR2_TOP_TS_PLL_CTRL_0_VCO_DIV2_MASK, TS_VCO_DIV2);
	rmw(s, BLK_TOP, HR2_TOP_TS_PLL_CTRL_4_OFFS, HR2_TOP_TS_PLL_CTRL_4_KA_MASK | HR2_TOP_TS_PLL_CTRL_4_KI_MASK | HR2_TOP_TS_PLL_CTRL_4_KP_MASK,
	    FIELD_PREP(HR2_TOP_TS_PLL_CTRL_4_KA_MASK, TS_KA) | FIELD_PREP(HR2_TOP_TS_PLL_CTRL_4_KI_MASK, TS_KI) |
	    FIELD_PREP(HR2_TOP_TS_PLL_CTRL_4_KP_MASK, TS_KP));
	rmw(s, BLK_TOP, HR2_TOP_TS_PLL_CTRL_3_OFFS, HR2_TOP_TS_PLL_CTRL_3_NDIV_INT_MASK | HR2_TOP_TS_PLL_CTRL_3_NDIV_FRAC_MASK,
	    FIELD_PREP(HR2_TOP_TS_PLL_CTRL_3_NDIV_INT_MASK, TS_NDIV_INT));
	rmw(s, BLK_TOP, HR2_TOP_TS_PLL_CTRL_2_OFFS, HR2_TOP_TS_PLL_CTRL_2_PDIV_MASK | HR2_TOP_TS_PLL_CTRL_2_CH0_MDIV_MASK,
	    FIELD_PREP(HR2_TOP_TS_PLL_CTRL_2_PDIV_MASK, TS_PDIV) | FIELD_PREP(HR2_TOP_TS_PLL_CTRL_2_CH0_MDIV_MASK, TS_MDIV));
}

/* BS PLL 0/1 have one field layout (regdb), BS_PLL0 masks serve both. */
static void bs_pll_pair(struct sdk *s, u32 reg0, u32 reg1, u32 clr, u32 set)
{
	rmw(s, BLK_TOP, reg0, clr, set);
	rmw(s, BLK_TOP, reg1, clr, set);
}

/* BS PLLs (:14688-14798). */
static void top_bs_pll(struct sdk *s)
{
	u32 ctrl1_m = HR2_TOP_BS_PLL0_CTRL_1_KA_MASK | HR2_TOP_BS_PLL0_CTRL_1_KI_MASK | HR2_TOP_BS_PLL0_CTRL_1_KP_MASK | HR2_TOP_BS_PLL0_CTRL_1_PDIV_MASK;
	u32 ctrl1_v = FIELD_PREP(HR2_TOP_BS_PLL0_CTRL_1_KA_MASK, BS_KA) | FIELD_PREP(HR2_TOP_BS_PLL0_CTRL_1_KI_MASK, BS_KI) |
		      FIELD_PREP(HR2_TOP_BS_PLL0_CTRL_1_KP_MASK, BS_KP) | FIELD_PREP(HR2_TOP_BS_PLL0_CTRL_1_PDIV_MASK, BS_PDIV);

	bs_pll_pair(s, HR2_TOP_BS_PLL0_CTRL_3_OFFS, HR2_TOP_BS_PLL1_CTRL_3_OFFS, HR2_TOP_BS_PLL0_CTRL_3_VCODIV2_MASK, 0);
	bs_pll_pair(s, HR2_TOP_BS_PLL0_CTRL_1_OFFS, HR2_TOP_BS_PLL1_CTRL_1_OFFS, ctrl1_m, ctrl1_v);
	RMW_M(s, BLK_TOP, HR2_TOP_BROAD_SYNC0_LCPLL_FBDIV_CTRL_1_OFFS, HR2_TOP_BROAD_SYNC0_LCPLL_FBDIV_CTRL_1_BROAD_SYNC0_LCPLL_FBDIV_1_MASK, BS_NDIV_INT << 8);
	RMW_M(s, BLK_TOP, HR2_TOP_BROAD_SYNC0_LCPLL_FBDIV_CTRL_0_OFFS, HR2_TOP_BROAD_SYNC0_LCPLL_FBDIV_CTRL_0_BROAD_SYNC0_LCPLL_FBDIV_0_MASK, 0);
	RMW_M(s, BLK_TOP, HR2_TOP_BROAD_SYNC1_LCPLL_FBDIV_CTRL_1_OFFS, HR2_TOP_BROAD_SYNC1_LCPLL_FBDIV_CTRL_1_BROAD_SYNC1_LCPLL_FBDIV_1_MASK, BS_NDIV_INT << 8);
	RMW_M(s, BLK_TOP, HR2_TOP_BROAD_SYNC1_LCPLL_FBDIV_CTRL_0_OFFS, HR2_TOP_BROAD_SYNC1_LCPLL_FBDIV_CTRL_0_BROAD_SYNC1_LCPLL_FBDIV_0_MASK, 0);
	bs_pll_pair(s, HR2_TOP_BS_PLL0_CTRL_0_OFFS, HR2_TOP_BS_PLL1_CTRL_0_OFFS, HR2_TOP_BS_PLL0_CTRL_0_CH0_MDIV_MASK,
		    FIELD_PREP(HR2_TOP_BS_PLL0_CTRL_0_CH0_MDIV_MASK, BS_MDIV));
	RMW_M(s, BLK_TOP, HR2_TOP_BS_PLL0_CTRL_1_OFFS, HR2_TOP_BS_PLL0_CTRL_1_LOAD_EN_CH_MASK, 0);	/* strobe load enable per PLL */
	RMW_M(s, BLK_TOP, HR2_TOP_BS_PLL0_CTRL_1_OFFS, HR2_TOP_BS_PLL0_CTRL_1_LOAD_EN_CH_MASK, 1);
	RMW_M(s, BLK_TOP, HR2_TOP_BS_PLL1_CTRL_1_OFFS, HR2_TOP_BS_PLL0_CTRL_1_LOAD_EN_CH_MASK, 0);
	RMW_M(s, BLK_TOP, HR2_TOP_BS_PLL1_CTRL_1_OFFS, HR2_TOP_BS_PLL0_CTRL_1_LOAD_EN_CH_MASK, 1);
}

/* A1: soc_reset_bcm56150_a0 (drv.c:14431-14982) for BCM53344; first sleep (:14468) and LC refclk/CML_BYP writes are not in stock. */
int bcm_hr2_top_reset(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 bs_rst = HR2_TOP_SOFT_RESET_REG_2_TOP_BS_PLL0_RST_L_MASK | HR2_TOP_SOFT_RESET_REG_2_TOP_BS_PLL1_RST_L_MASK;
	u32 bs_post = HR2_TOP_SOFT_RESET_REG_2_TOP_BS_PLL0_POST_RST_L_MASK | HR2_TOP_SOFT_RESET_REG_2_TOP_BS_PLL1_POST_RST_L_MASK;

	RMW_M(&s, BLK_TOP, HR2_TOP_PLL_BYP_AND_REFCLK_CONTROL_OFFS, HR2_TOP_PLL_BYP_AND_REFCLK_CONTROL_TS_PLL_REFCLK_SEL_MASK, 0);	/* internal ref */
	top_ts_pll(&s);
	rmw(&s, BLK_TOP, SRR2, bs_rst | bs_post, 0);
	rmw(&s, BLK_TOP, HR2_TOP_PLL_BYP_AND_REFCLK_CONTROL_OFFS, HR2_TOP_PLL_BYP_AND_REFCLK_CONTROL_BS_PLL0_REFCLK_SEL_MASK |
	    HR2_TOP_PLL_BYP_AND_REFCLK_CONTROL_BS_PLL1_REFCLK_SEL_MASK, 0);
	top_bs_pll(&s);
	rmw(&s, BLK_TOP, SRR2, 0, bs_rst);
	rmw(&s, BLK_TOP, SRR2, 0, bs_post);
	/* port blocks out of reset */
	rmw(&s, BLK_TOP, SRR, 0, HR2_TOP_SOFT_RESET_REG_TOP_XLP0_RST_L_MASK | HR2_TOP_SOFT_RESET_REG_TOP_XLP1_RST_L_MASK |
	    HR2_TOP_SOFT_RESET_REG_TOP_QSGMII2X2_RST_L_MASK | HR2_TOP_SOFT_RESET_REG_TOP_QSGMII2X1_RST_L_MASK |
	    HR2_TOP_SOFT_RESET_REG_TOP_QSGMII2X0_RST_L_MASK | HR2_TOP_SOFT_RESET_REG_TOP_QSGMII2X2_FIFO_RST_L_MASK |
	    HR2_TOP_SOFT_RESET_REG_TOP_QSGMII2X1_FIFO_RST_L_MASK | HR2_TOP_SOFT_RESET_REG_TOP_QSGMII2X0_FIFO_RST_L_MASK |
	    HR2_TOP_SOFT_RESET_REG_TOP_GP2_RST_L_MASK | HR2_TOP_SOFT_RESET_REG_TOP_GP1_RST_L_MASK | HR2_TOP_SOFT_RESET_REG_TOP_GP0_RST_L_MASK |
	    HR2_TOP_SOFT_RESET_REG_TOP_QGPHY_RST_L_MASK);
	mdelay(TOP_STEP_MS);
	rmw(&s, BLK_TOP, SRR, 0, HR2_TOP_SOFT_RESET_REG_TOP_TS_RST_L_MASK | HR2_TOP_SOFT_RESET_REG_TOP_SPARE_RST_L_MASK);
	rmw(&s, BLK_TOP, SRR2, 0, HR2_TOP_SOFT_RESET_REG_2_TOP_TS_PLL_RST_L_MASK);
	rmw(&s, BLK_TOP, SRR2, 0, HR2_TOP_SOFT_RESET_REG_2_TOP_TS_PLL_POST_RST_L_MASK);
	mdelay(TOP_STEP_MS);
	rmw(&s, BLK_TOP, SRR, 0, HR2_TOP_SOFT_RESET_REG_TOP_EP_RST_L_MASK | HR2_TOP_SOFT_RESET_REG_TOP_IP_RST_L_MASK | HR2_TOP_SOFT_RESET_REG_TOP_MMU_RST_L_MASK);
	mdelay(TOP_STEP_MS);
	/* PVTMON reset (:14914-14933) */
	rmw(&s, BLK_TOP, HR2_TOP_PVTMON_CTRL_0_OFFS, HR2_TOP_PVTMON_CTRL_0_FUNC_MODE_SEL_MASK | HR2_TOP_PVTMON_CTRL_0_MEASUREMENT_CALLIBRATION_MASK |
	    HR2_TOP_PVTMON_CTRL_0_BG_ADJ_MASK, FIELD_PREP(HR2_TOP_PVTMON_CTRL_0_MEASUREMENT_CALLIBRATION_MASK, 5) |
	    FIELD_PREP(HR2_TOP_PVTMON_CTRL_0_BG_ADJ_MASK, 3));
	rmw(&s, BLK_TOP, SRR2, HR2_TOP_SOFT_RESET_REG_2_TOP_TEMP_MON_PEAK_RST_L_MASK, 0);
	rmw(&s, BLK_TOP, SRR2, 0, HR2_TOP_SOFT_RESET_REG_2_TOP_TEMP_MON_PEAK_RST_L_MASK);
	rmw(&s, BLK_TOP, HR2_TOP_PVTMON_CTRL_1_OFFS, HR2_TOP_PVTMON_CTRL_1_PVTMON_SELECT_MASK | HR2_TOP_PVTMON_CTRL_1_PVTMON_RESET_N_MASK, 0);
	rmw(&s, BLK_TOP, HR2_TOP_PVTMON_CTRL_1_OFFS, 0, HR2_TOP_PVTMON_CTRL_1_PVTMON_RESET_N_MASK);
	/* LCPLL CML optimisation, dev_id 53344 (:14936-14960); XG/BS PLL CTRL_3 share one field layout */
	rmw(&s, BLK_TOP, HR2_TOP_XG_PLL0_CTRL_3_OFFS, HR2_TOP_XG_PLL0_CTRL_3_CML_2ED_OUT_EN_MASK, 0);
	rmw(&s, BLK_TOP, HR2_TOP_XG_PLL1_CTRL_3_OFFS, HR2_TOP_XG_PLL0_CTRL_3_CML_2ED_OUT_EN_MASK, 0);
	bs_pll_pair(&s, HR2_TOP_BS_PLL0_CTRL_3_OFFS, HR2_TOP_BS_PLL1_CTRL_3_OFFS, HR2_TOP_BS_PLL0_CTRL_3_CML_2ED_OUT_EN_MASK, 0);
	rmw(&s, BLK_TOP, HR2_TOP_MISC_CONTROL_1_OFFS, 0, HR2_TOP_MISC_CONTROL_1_CMIC_TO_XG_PLL0_SW_OVWR_MASK |
	    HR2_TOP_MISC_CONTROL_1_CMIC_TO_XG_PLL1_SW_OVWR_MASK | HR2_TOP_MISC_CONTROL_1_CMIC_TO_BS_PLL0_SW_OVWR_MASK |
	    HR2_TOP_MISC_CONTROL_1_CMIC_TO_BS_PLL1_SW_OVWR_MASK);
	return s.bad;
}

/* ---- A2: XLPORT XGXS + MAC reset ---- */

#define XGXS_STEP_US	990	/* sleep_usec 1100 (drv_common.c:4047) -10 %; the oracle does not model waits */
#define XGXS_RESET_US	9990	/* (sleep_usec + 10000) = 11.1 ms after RSTB_HW low (:4130), -10 % */

/* _soc_xgxs_reset_single_tsc (soc/common/drv.c:4044-4155), lcpll default 1; HR2 has no iddq_new_default. */
static void xgxs_reset(struct sdk *s, u32 blk)
{
	u32 v = rreg(s, blk, HR2_XLPORT_XGXS0_CTRL_REG_OFFS);

	v |= HR2_XLPORT_XGXS0_CTRL_REG_REFIN_EN_MASK;
	wreg(s, blk, HR2_XLPORT_XGXS0_CTRL_REG_OFFS, v);
	v &= ~HR2_XLPORT_XGXS0_CTRL_REG_PWRDWN_MASK;
	wreg(s, blk, HR2_XLPORT_XGXS0_CTRL_REG_OFFS, v);
	udelay(XGXS_STEP_US);
	v &= ~HR2_XLPORT_XGXS0_CTRL_REG_RSTB_HW_MASK;
	wreg(s, blk, HR2_XLPORT_XGXS0_CTRL_REG_OFFS, v);
	mdelay(XGXS_RESET_US / 1000);
	udelay(XGXS_RESET_US % 1000);	/* udelay() caps at 2 ms */
	v |= HR2_XLPORT_XGXS0_CTRL_REG_RSTB_HW_MASK;
	wreg(s, blk, HR2_XLPORT_XGXS0_CTRL_REG_OFFS, v);
	udelay(XGXS_STEP_US);
	v |= HR2_XLPORT_XGXS0_CTRL_REG_RSTB_REFCLK_MASK;
	wreg(s, blk, HR2_XLPORT_XGXS0_CTRL_REG_OFFS, v);
	v |= HR2_XLPORT_XGXS0_CTRL_REG_RSTB_PLL_MASK;
	wreg(s, blk, HR2_XLPORT_XGXS0_CTRL_REG_OFFS, v);
}

/* A2: soc_hurricane2_tsc_reset (hurricane2.c:3175): XGXS reset of every XLPORT block, then the XMAC0_RESET pulse. Production: no XLPORT blocks in cfg->blks. */
int bcm_hr2_tsc_reset(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 i, v;

	for (i = 0; i < cfg->nxl; i++)
		if (blk_on(cfg, BLK_XLPORT0 + i))
			xgxs_reset(&s, BLK_XLPORT0 + i);
	for (i = 0; i < cfg->nxl; i++) {
		if (!blk_on(cfg, BLK_XLPORT0 + i))
			continue;
		v = rreg(&s, BLK_XLPORT0 + i, HR2_XLPORT_MAC_CONTROL_OFFS) | HR2_XLPORT_MAC_CONTROL_XMAC0_RESET_MASK;
		wreg(&s, BLK_XLPORT0 + i, HR2_XLPORT_MAC_CONTROL_OFFS, v);
		udelay(XMAC_RESET_US);
		wreg(&s, BLK_XLPORT0 + i, HR2_XLPORT_MAC_CONTROL_OFFS, v & ~HR2_XLPORT_MAC_CONTROL_XMAC0_RESET_MASK);
	}
	return s.bad;
}

/* ---- A3: IPIPE/EPIPE table reset ---- */

#define HW_RESET_POLL_US	10	/* DONE poll interval; the oracle does not model waits */
/* Ceiling, the poll returns on DONE. IPIPE RESET_ALL took 228 us on a US-48-500W (#233); a US-24-250W was not done after 395 us. */
#define HW_RESET_LIMIT_US	2000
#define HU2_L3_DEFIP_ENTRIES	64	/* SOC_MEM_INFO index count on HR2; regdb shows the superset 512 */

/* DONE poll of an ING/EGR_HW_RESET_CONTROL register; expiry = logged, counted as a failed op (SDK warns and goes on). */
static void hw_reset_wait(struct sdk *s, u32 blk, u32 addr, u32 done, const char *what)
{
	ktime_t t0 = ktime_get();
	u32 us;

	for (us = 0; us <= HW_RESET_LIMIT_US; us += HW_RESET_POLL_US) {
		if (rreg(s, blk, addr) & done)
			return;
		udelay(HW_RESET_POLL_US);
	}
	pr_err("bcm-cmic: %s DONE not set within %u us (elapsed %lld us)\n", what, HW_RESET_LIMIT_US,
	       ktime_us_delta(ktime_get(), t0));
	s->bad++;
}

/* soc_mem_clear hardware path (soc/common/mem.c:9722-9830): the register value is the memory base (stage, number, offset). */
static void pipe_hw_clear(struct sdk *s, u32 blk, u32 base, u32 count)
{
	if (blk == BLK_IPIPE) {
		wreg(s, blk, HR2_ING_HW_RESET_CONTROL_1_OFFS, base);
		wreg(s, blk, HR2_ING_HW_RESET_CONTROL_2_OFFS, FIELD_PREP(HR2_ING_HW_RESET_CONTROL_2_COUNT_MASK, count) |
		     HR2_ING_HW_RESET_CONTROL_2_VALID_MASK);
		hw_reset_wait(s, blk, HR2_ING_HW_RESET_CONTROL_2_OFFS, HR2_ING_HW_RESET_CONTROL_2_DONE_MASK, "ING_HW_RESET_CONTROL_2");
		wreg(s, blk, HR2_ING_HW_RESET_CONTROL_2_OFFS, 0);
		wreg(s, blk, HR2_ING_HW_RESET_CONTROL_1_OFFS, 0);
	} else {
		wreg(s, blk, HR2_EGR_HW_RESET_CONTROL_0_OFFS, base);
		wreg(s, blk, HR2_EGR_HW_RESET_CONTROL_1_OFFS, FIELD_PREP(HR2_EGR_HW_RESET_CONTROL_1_COUNT_MASK, count) |
		     HR2_EGR_HW_RESET_CONTROL_1_VALID_MASK);
		hw_reset_wait(s, blk, HR2_EGR_HW_RESET_CONTROL_1_OFFS, HR2_EGR_HW_RESET_CONTROL_1_DONE_MASK, "EGR_HW_RESET_CONTROL_1");
		wreg(s, blk, HR2_EGR_HW_RESET_CONTROL_1_OFFS, 0);
		wreg(s, blk, HR2_EGR_HW_RESET_CONTROL_0_OFFS, 0);
	}
}

#define CAM_CLEAR(s, blk, m, n)	pipe_hw_clear(s, blk, MEM_BASE(m), n)

/* A3: soc_hurricane2_pipe_mem_clear (hurricane2.c:1840): RESET_ALL of both pipes, then the CAM list (:1848-1861, :1926-1939). */
int bcm_hr2_pipe_reset(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };

	wreg(&s, BLK_IPIPE, HR2_ING_HW_RESET_CONTROL_1_OFFS, 0);
	wreg(&s, BLK_IPIPE, HR2_ING_HW_RESET_CONTROL_2_OFFS, HR2_ING_HW_RESET_CONTROL_2_RESET_ALL_MASK |
	     HR2_ING_HW_RESET_CONTROL_2_VALID_MASK | FIELD_PREP(HR2_ING_HW_RESET_CONTROL_2_COUNT_MASK, 0x8000));	/* largest IPIPE table, :1870 */
	wreg(&s, BLK_EPIPE, HR2_EGR_HW_RESET_CONTROL_0_OFFS, 0);
	wreg(&s, BLK_EPIPE, HR2_EGR_HW_RESET_CONTROL_1_OFFS, HR2_EGR_HW_RESET_CONTROL_1_RESET_ALL_MASK |
	     HR2_EGR_HW_RESET_CONTROL_1_VALID_MASK | FIELD_PREP(HR2_EGR_HW_RESET_CONTROL_1_COUNT_MASK, 0x4000));	/* largest EPIPE table, :1878 */
	hw_reset_wait(&s, BLK_IPIPE, HR2_ING_HW_RESET_CONTROL_2_OFFS, HR2_ING_HW_RESET_CONTROL_2_DONE_MASK, "ING_HW_RESET_CONTROL_2");
	hw_reset_wait(&s, BLK_EPIPE, HR2_EGR_HW_RESET_CONTROL_1_OFFS, HR2_EGR_HW_RESET_CONTROL_1_DONE_MASK, "EGR_HW_RESET_CONTROL_1");
	wreg(&s, BLK_IPIPE, HR2_ING_HW_RESET_CONTROL_2_OFFS, 0);
	wreg(&s, BLK_EPIPE, HR2_EGR_HW_RESET_CONTROL_1_OFFS, 0);
	/* VLAN_SUBNET*: mem.c:9633 returns unavailable on HR2 */
	CAM_CLEAR(&s, BLK_IPIPE, VFP_TCAM, HR2_MEM_VFP_TCAM_INDEX_MAX + 1);
	CAM_CLEAR(&s, BLK_IPIPE, L2_USER_ENTRY, HR2_MEM_L2_USER_ENTRY_INDEX_MAX + 1);
	CAM_CLEAR(&s, BLK_IPIPE, L2_USER_ENTRY_ONLY, HR2_MEM_L2_USER_ENTRY_ONLY_INDEX_MAX + 1);
	CAM_CLEAR(&s, BLK_IPIPE, L3_DEFIP, HU2_L3_DEFIP_ENTRIES);
	CAM_CLEAR(&s, BLK_IPIPE, L3_DEFIP_ONLY, HU2_L3_DEFIP_ENTRIES);
	CAM_CLEAR(&s, BLK_IPIPE, FP_TCAM, HR2_MEM_FP_TCAM_INDEX_MAX + 1);
	CAM_CLEAR(&s, BLK_IPIPE, FP_GLOBAL_MASK_TCAM, HR2_MEM_FP_GLOBAL_MASK_TCAM_INDEX_MAX + 1);
	CAM_CLEAR(&s, BLK_IPIPE, CPU_COS_MAP, HR2_MEM_CPU_COS_MAP_INDEX_MAX + 1);
	CAM_CLEAR(&s, BLK_IPIPE, CPU_COS_MAP_ONLY, HR2_MEM_CPU_COS_MAP_ONLY_INDEX_MAX + 1);
	CAM_CLEAR(&s, BLK_EPIPE, EFP_TCAM, HR2_MEM_EFP_TCAM_INDEX_MAX + 1);
	return s.bad;
}

/* soc_mem_write of a MMU_IPMC_VLAN_TBL entry on HR2 with the SDK-50996 read-back check (soc/common/mem.c:15771-15850). */
static void ipmc_vlan_write(struct sdk *s, u32 index, u32 *w)
{
	u32 xp[MAX_ENTRY_WORDS], gp[MAX_ENTRY_WORDS], n = MEM_WORDS(MMU_IPMC_VLAN_TBL), addr = MEM_BASE(MMU_IPMC_VLAN_TBL) + index, v, k, try;
	bool same;

	for (try = 0; try < SDK_IPMC_WAR_TRIES; try++) {
		mput(s, BLK_MMU, addr, w, n);
		v = rreg(s, BLK_MMU, HR2_MISCCONFIG_OFFS);	/* force the read on XPORT's IPMC_VLAN */
		wreg(s, BLK_MMU, HR2_MISCCONFIG_OFFS, v | HR2_MISCCONFIG_IPMC_VLAN_TBL_RD_SEL_MASK);
		mget(s, BLK_MMU, addr, xp, n);
		v = rreg(s, BLK_MMU, HR2_MISCCONFIG_OFFS);	/* then on GPORT's */
		wreg(s, BLK_MMU, HR2_MISCCONFIG_OFFS, v & ~HR2_MISCCONFIG_IPMC_VLAN_TBL_RD_SEL_MASK);
		mget(s, BLK_MMU, addr, gp, n);
		for (same = true, k = 0; k < n; k++)
			same &= xp[k] == w[k] && gp[k] == w[k];
		if (same)
			return;
	}
	pr_err("bcm-cmic: MMU_IPMC_VLAN_TBL[%u] read-back differs after %d writes\n", index, SDK_IPMC_WAR_TRIES);
	s->bad++;
}

/* soc_mem_clear PIO path (soc/common/mem.c:16830): the null entry (zero) to every index. */
static void ipmc_clear(struct sdk *s, u32 base, u32 count, u32 words)
{
	u32 w[MAX_ENTRY_WORDS], i;

	wclr(w);
	for (i = 0; i < count; i++)
		mput(s, BLK_MMU, base + i, w, words);
}

static void ipmc_vlan_clear(struct sdk *s)
{
	u32 w[MAX_ENTRY_WORDS], i;

	wclr(w);
	for (i = 0; i <= HR2_MEM_MMU_IPMC_VLAN_TBL_INDEX_MAX; i++)
		ipmc_vlan_write(s, i, w);
}

#define IPMC_GROUP_CLEAR(s, n) \
	ipmc_clear(s, MEM_BASE(MMU_IPMC_GROUP_TBL##n), HR2_MEM_MMU_IPMC_GROUP_TBL##n##_INDEX_MAX + 1, MEM_WORDS(MMU_IPMC_GROUP_TBL##n))

/* A4: soc_hurricane2_pipe_mem_clear (hurricane2.c:1941-1949): IPMC VLAN table, group tables 0 and 1. */
int bcm_hr2_ipmc_mem_clear(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };

	ipmc_vlan_clear(&s);
	IPMC_GROUP_CLEAR(&s, 0);
	IPMC_GROUP_CLEAR(&s, 1);
	return s.bad;
}

/* B6c: bcm_fb_ipmc_repl_init (firebolt/ipmc.c:3041-3071): group tables 0-5 (HURRICANEX: no 6/7), then the VLAN table. */
int bcm_hr2_ipmc_repl_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };

	IPMC_GROUP_CLEAR(&s, 0);
	IPMC_GROUP_CLEAR(&s, 1);
	IPMC_GROUP_CLEAR(&s, 2);
	IPMC_GROUP_CLEAR(&s, 3);
	IPMC_GROUP_CLEAR(&s, 4);
	IPMC_GROUP_CLEAR(&s, 5);
	ipmc_vlan_clear(&s);
	return s.bad;
}

/* B6d: bcm_esw_ipmc_egress_port_init (ipmc.c:2079): EGR_IPMC_CFG2 of every non-HiGig port, UNTAG 0, VID 0 (triumph/ipmc.c:2334). */
int bcm_hr2_ipmc_egress_port_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg) & ~1U & ~cfg->hg_pbmp, port;

	for (port = 1; port < NUM_PORT; port++)
		if (pbm & BIT(port))
			rmw(&s, BLK_EPIPE, PORT_REG(EGR_IPMC_CFG2, port), HR2_EGR_IPMC_CFG2_UNTAG_MASK | HR2_EGR_IPMC_CFG2_VID_MASK, 0);
	return s.bad;
}

/* B6a: _bcm_esw_rate_init -> _bcm_esw_rate_hw_clear (rate.c:1226-1329): STORM_CONTROL_METER_CONFIG per port, meter mapping. */
int bcm_hr2_rate_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg) & ~1U, port, old, map;

	for (port = 1; port < NUM_PORT; port++) {
		if (!(pbm & BIT(port)))
			continue;
		wreg(&s, BLK_IPIPE, PORT_REG(STORM_CONTROL_METER_CONFIG, port), 0);
		rmw(&s, BLK_IPIPE, PORT_REG(STORM_CONTROL_METER_CONFIG, port),
		    HR2_STORM_CONTROL_METER_CONFIG_PACKET_QUANTUM_MASK | HR2_STORM_CONTROL_METER_CONFIG_BYTE_MODE_MASK,
		    FIELD_PREP(HR2_STORM_CONTROL_METER_CONFIG_PACKET_QUANTUM_MASK, SDK_STORM_PKT_QUANTUM) |
		    FIELD_PREP(HR2_STORM_CONTROL_METER_CONFIG_BYTE_MODE_MASK, 1));
	}
	old = map = rreg(&s, BLK_IPIPE, HR2_STORM_CONTROL_METER_MAPPING_OFFS);
	map &= ~(HR2_STORM_CONTROL_METER_MAPPING_BCAST_METER_INDEX_MASK | HR2_STORM_CONTROL_METER_MAPPING_KNOWN_L2MC_METER_INDEX_MASK |
		 HR2_STORM_CONTROL_METER_MAPPING_UNKNOWN_L2MC_METER_INDEX_MASK | HR2_STORM_CONTROL_METER_MAPPING_KNOWN_IPMC_METER_INDEX_MASK |
		 HR2_STORM_CONTROL_METER_MAPPING_UNKNOWN_IPMC_METER_INDEX_MASK | HR2_STORM_CONTROL_METER_MAPPING_DLFBC_METER_INDEX_MASK);
	map |= FIELD_PREP(HR2_STORM_CONTROL_METER_MAPPING_BCAST_METER_INDEX_MASK, SDK_RATE_BCAST_INDEX) |
	       FIELD_PREP(HR2_STORM_CONTROL_METER_MAPPING_KNOWN_L2MC_METER_INDEX_MASK, SDK_RATE_MCAST_INDEX) |
	       FIELD_PREP(HR2_STORM_CONTROL_METER_MAPPING_UNKNOWN_L2MC_METER_INDEX_MASK, SDK_RATE_UMC_INDEX) |
	       FIELD_PREP(HR2_STORM_CONTROL_METER_MAPPING_KNOWN_IPMC_METER_INDEX_MASK, SDK_RATE_MCAST_INDEX) |
	       FIELD_PREP(HR2_STORM_CONTROL_METER_MAPPING_UNKNOWN_IPMC_METER_INDEX_MASK, SDK_RATE_UMC_INDEX) |
	       FIELD_PREP(HR2_STORM_CONTROL_METER_MAPPING_DLFBC_METER_INDEX_MASK, SDK_RATE_DLF_INDEX);
	if (old != map)
		wreg(&s, BLK_IPIPE, HR2_STORM_CONTROL_METER_MAPPING_OFFS, map);
	return s.bad;
}

/* B6b: _bcm_field_trx_tcp_ttl_tos_init (trx/field.c:2585): FN0 = FN1 = index. TTL/TOS entry 0 is zero: the A3 reset state, not written. */
int bcm_hr2_field_fn_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 w[MAX_ENTRY_WORDS], i;

	for (i = 0; i <= HR2_MEM_TCP_FN_INDEX_MAX; i++) {
		wclr(w);
		FSET(w, TCP_FN, FN0, i);
		FSET(w, TCP_FN, FN1, i);
		mput(&s, BLK_IPIPE, MEM_BASE(TCP_FN) + i, w, MEM_WORDS(TCP_FN));
	}
	for (i = 1; i <= HR2_MEM_TTL_FN_INDEX_MAX; i++) {
		wclr(w);
		FSET(w, TTL_FN, FN0, i);
		FSET(w, TTL_FN, FN1, i);
		mput(&s, BLK_IPIPE, MEM_BASE(TTL_FN) + i, w, MEM_WORDS(TTL_FN));
	}
	for (i = 1; i <= HR2_MEM_TOS_FN_INDEX_MAX; i++) {
		wclr(w);
		FSET(w, TOS_FN, FN0, i);
		FSET(w, TOS_FN, FN1, i);
		mput(&s, BLK_IPIPE, MEM_BASE(TOS_FN) + i, w, MEM_WORDS(TOS_FN));
	}
	return s.bad;
}

/* ---- B6: field processor port enables, L3/IPMC port enables ---- */

static u32 fget(const u32 *w, unsigned int bp, unsigned int len)
{
	u64 v = 0;
	unsigned int i;

	for (i = 0; i < len; i++)
		v |= (u64)((w[(bp + i) / 32] >> ((bp + i) % 32)) & 1) << i;
	return v;
}

/* PORT_TAB field write (_bcm_esw_port_tab_multi_set, port.c:7566): read, write only when the value changes. */
static void port_tab_set(struct sdk *s, u32 port, unsigned int bp, unsigned int len, u32 val)
{
	u32 w[MAX_ENTRY_WORDS];

	mget(s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
	if (fget(w, bp, len) == val)
		return;
	fset(w, bp, len, val);
	mput(s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
}

#define PORT_TAB_SET(s, port, f, v)	port_tab_set(s, port, HR2_MEM_PORT_TAB_##f##_BP, HR2_MEM_PORT_TAB_##f##_LEN, v)

/*
 * B6e: _bcm_field_hu_init tail (hurricane/field.c:1303-1312): _field_port_filter_enable_set (field_common.c:14517) = lookup (VFP_ENABLE) and
 * ingress (FILTER_ENABLE) over the non-CPU ports, egress (EGR_PORT.EFP_FILTER_ENABLE) over all; _field_meter_refresh_enable_set (:14872).
 */
int bcm_hr2_field_enable(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg), port;

	for (port = 1; port < NUM_PORT; port++)
		if (pbm & BIT(port))
			PORT_TAB_SET(&s, port, VFP_ENABLE, 1);
	for (port = 1; port < NUM_PORT; port++)
		if (pbm & BIT(port))
			PORT_TAB_SET(&s, port, FILTER_ENABLE, 1);
	for (port = 0; port < NUM_PORT; port++)
		if (pbm & BIT(port))
			RMW_F(&s, BLK_EPIPE, EGR_PORT, PORT_REG(EGR_PORT, port), EFP_FILTER_ENABLE, 1);
	RMW_F(&s, BLK_EPIPE, EFP_METER_CONTROL, HR2_EFP_METER_CONTROL_OFFS, EFP_REFRESH_ENABLE, 1);
	RMW_F(&s, BLK_IPIPE, AUX_ARB_CONTROL_2, HR2_AUX_ARB_CONTROL_2_OFFS, FP_REFRESH_ENABLE, 1);
	return s.bad;
}

/*
 * B6f: L3 and IPMC port enables: V4L3/V6L3 on the Ethernet ports (bcmPortControlIP4/IP6, port.c:38146), then _tr_ipmc_enable
 * (triumph/ipmc.c:634) V4IPMC, V6IPMC, IPMC_DO_VLAN on every non-CPU port. Stock writes the three IPMC fields one by one (SDK 6.5.16: one write).
 */
int bcm_hr2_l3_port_enable(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg) & ~1U, port;

	for (port = 1; port < NUM_PORT; port++) {
		if (!(pbm & BIT(port)) || (cfg->hg_pbmp & BIT(port)))
			continue;
		PORT_TAB_SET(&s, port, V4L3_ENABLE, 1);
		PORT_TAB_SET(&s, port, V6L3_ENABLE, 1);
	}
	for (port = 1; port < NUM_PORT; port++) {
		if (!(pbm & BIT(port)))
			continue;
		PORT_TAB_SET(&s, port, V4IPMC_ENABLE, 1);
		PORT_TAB_SET(&s, port, V6IPMC_ENABLE, 1);
		PORT_TAB_SET(&s, port, IPMC_DO_VLAN, 1);
	}
	return s.bad;
}

/* ---- B6g: MMU limits by port class (the application's MMU settings after bcm_hu_cosq_init) ---- */

/* Per-class stock values, SDK function not located: one set per class (CPU, Ethernet, HiGig). Reset limits are 75 % (floor) of the set limits. */
struct mmu_class {
	u16 ibp_cell, ibp_pkt;
	u16 hol[8];		/* HOLCOSPKTSETLIMIT per cos */
	u16 lwm[8];		/* LWMCOSCELLSETLIMIT set per cos */
	u16 cellmax, dyn;	/* HOLCOSCELLMAXLIMIT, DYNCELLLIMIT set (same for every cos) */
	bool e2e_ibp;		/* E2EFC set/reset = the IBP limits (plus PARITY bit on HiGig), else 0x3fff/0x2fff */
};

#define MMU_RESET(x)	((x) * 3 / 4)
#define MMU_E2E_DISC	12286		/* stock: HU2_MMU_TOTAL_CELLS - 2, cells and packets */

static const struct mmu_class mmu_cpu = {
	.ibp_cell = 0x3fff, .ibp_pkt = 0x3fff, .hol = { 103, 103, 103, 103, 103, 103, 64, 64 },
	.lwm = { 12, 12, 12, 12, 24, 24, 24, 24 }, .cellmax = 129, .dyn = 129,
};
static const struct mmu_class mmu_eth = {
	.ibp_cell = 344, .ibp_pkt = 276, .hol = { [0 ... 7] = 1382 }, .lwm = { [0 ... 7] = 12 }, .cellmax = 1722, .dyn = 1914, .e2e_ibp = true,
};
static const struct mmu_class mmu_hg = {
	.ibp_cell = 1638, .ibp_pkt = 1638, .hol = { [0 ... 7] = 1382 }, .lwm = { [0 ... 7] = 24 }, .cellmax = 3828, .dyn = 3828, .e2e_ibp = true,
};

static u32 e2e_val(u32 pkt, u32 cell, bool parity)
{
	return e2efc_limit(pkt, cell) | (parity ? HR2_E2EFC_CNT_SET_LIMIT_PARITY_MASK : 0);
}

int bcm_hr2_mmu_classes(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg), port, cos, lwm_sum = 0, tot, val;
	const struct mmu_class *c;
	bool hg;

	for (port = 0; port < NUM_PORT; port++)
		if (pbm & BIT(port)) {
			c = !port ? &mmu_cpu : (cfg->hg_pbmp & BIT(port)) ? &mmu_hg : &mmu_eth;
			for (cos = 0; cos < HU2_MMU_NUM_COS; cos++)
				lwm_sum += c->lwm[cos];
		}
	tot = HU2_MMU_TOTAL_CELLS - 1 - lwm_sum;	/* stock: every static cell taken off, one cell kept back */
	wreg(&s, BLK_MMU, HR2_TOTALDYNCELLSETLIMIT_OFFS, FIELD_PREP(HR2_TOTALDYNCELLSETLIMIT_TOTALDYNCELLSETLIMIT_MASK, tot));
	wreg(&s, BLK_MMU, HR2_TOTALDYNCELLRESETLIMIT_OFFS, FIELD_PREP(HR2_TOTALDYNCELLRESETLIMIT_TOTALDYNCELLRESETLIMIT_MASK, MMU_RESET(tot)));
	for (port = 0; port < NUM_PORT; port++) {
		if (!(pbm & BIT(port)))
			continue;
		hg = cfg->hg_pbmp & BIT(port);
		c = !port ? &mmu_cpu : hg ? &mmu_hg : &mmu_eth;
		wreg(&s, BLK_MMU, PORT_REG(IBPCELLSETLIMIT, port), FIELD_PREP(HR2_IBPCELLSETLIMIT_CELLSETLIMIT_MASK, c->ibp_cell));
		wreg(&s, BLK_MMU, PORT_REG(IBPPKTSETLIMIT, port), FIELD_PREP(HR2_IBPPKTSETLIMIT_PKTSETLIMIT_MASK, c->ibp_pkt));
		wreg(&s, BLK_MMU, PORT_REG(IBPDISCARDSETLIMIT, port), FIELD_PREP(HR2_IBPDISCARDSETLIMIT_DISCARDSETLIMIT_MASK, MMU_E2E_DISC));
		if (c->e2e_ibp) {
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_SET_LIMIT, port), e2e_val(c->ibp_pkt, c->ibp_cell, hg));
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_RESET_LIMIT, port), e2e_val(MMU_RESET(c->ibp_pkt), MMU_RESET(c->ibp_cell), hg));
		} else {
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_SET_LIMIT, port), e2e_val(0x3fff, 0x3fff, false));
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_RESET_LIMIT, port), e2e_val(0x2fff, 0x2fff, false));
		}
		wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_DISC_LIMIT, port), e2e_val(MMU_E2E_DISC, MMU_E2E_DISC, true));
		for (cos = 0; cos < HU2_MMU_NUM_COS; cos++) {
			wreg(&s, BLK_MMU, PORT_COS(HOLCOSPKTSETLIMIT, cos, port), FIELD_PREP(HR2_HOLCOSPKTSETLIMIT_PKTSETLIMIT_MASK, c->hol[cos]));
			wreg(&s, BLK_MMU, PORT_COS(HOLCOSPKTRESETLIMIT, cos, port),
			     FIELD_PREP(HR2_HOLCOSPKTRESETLIMIT_PKTRESETLIMIT_MASK, MMU_RESET(c->hol[cos])));
			wreg(&s, BLK_MMU, PORT_COS(LWMCOSCELLSETLIMIT, cos, port),
			     FIELD_PREP(HR2_LWMCOSCELLSETLIMIT_CELLSETLIMIT_MASK, c->lwm[cos]) |
			     FIELD_PREP(HR2_LWMCOSCELLSETLIMIT_CELLRESETLIMIT_MASK, MMU_RESET(c->lwm[cos])));
			wreg(&s, BLK_MMU, PORT_COS(HOLCOSCELLMAXLIMIT, cos, port),
			     FIELD_PREP(HR2_HOLCOSCELLMAXLIMIT_CELLMAXLIMIT_MASK, c->cellmax) |
			     FIELD_PREP(HR2_HOLCOSCELLMAXLIMIT_CELLMAXRESUMELIMIT_MASK, MMU_RESET(c->cellmax)));
		}
		wreg(&s, BLK_MMU, PORT_REG(DYNCELLLIMIT, port),
		     FIELD_PREP(HR2_DYNCELLLIMIT_DYNCELLSETLIMIT_MASK, c->dyn) | FIELD_PREP(HR2_DYNCELLLIMIT_DYNCELLRESETLIMIT_MASK, MMU_RESET(c->dyn)));
	}
	val = rreg(&s, BLK_MMU, HR2_MISCCONFIG_OFFS) & ~HR2_MISCCONFIG_SKIDMARKER_MASK;	/* tail of _bcm_hu_cosq_config_set (:2810) */
	wreg(&s, BLK_MMU, HR2_MISCCONFIG_OFFS, val | HR2_MISCCONFIG_DYNAMIC_MEMORY_EN_MASK | HR2_MISCCONFIG_HOL_CELL_SOP_DROP_EN_MASK |
	     FIELD_PREP(HR2_MISCCONFIG_SKIDMARKER_MASK, 3));
	return s.bad;
}

/* ---- B6h: per-port statistics clear, in the application's port order (Ethernet ports, then the HiGig ports) ---- */

/* The EGR_PERQ_XMT_COUNTERS clear (zero, pipe-reset state) is not written. The first pass over the two HiGig ports stays in the replay: its first entry carries live counter values. */
int bcm_hr2_stat_clear_ports(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg) & ~1U, port;

	for (port = 1; port < NUM_PORT; port++)
		if ((pbm & BIT(port)) && !(cfg->hg_pbmp & BIT(port)))
			clear_counters(&s, cfg, port, false);
	for (port = 1; port < NUM_PORT; port++)
		if (pbm & cfg->hg_pbmp & BIT(port))
			clear_counters(&s, cfg, port, false);
	return s.bad;
}

/* ---- B6i..B6n: HiGig opcode map, mirror, L3 defaults, OAM, HiGig port up ---- */

#define SDK_CPU_HG_BITMAP	0x10	/* ICONTROL_OPCODE_BITMAP: CPU bit in HiGig format; soc_xgs3_port_to_higig_bitmap not fetched, stock value */

/* B6i: HiGig port to-higig setup (bcm_esw_portctrl.c:7170-7200): CPU in the opcode bitmap, then bcm_esw_port_stp_set FORWARD in STG 1. */
int bcm_hr2_hg_opcode(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 port, w[MAX_ENTRY_WORDS];
	bool stp_done = false;

	for (port = 1; port < NUM_PORT; port++) {
		if (!(cfg->hg_pbmp & BIT(port)))
			continue;
		wreg(&s, BLK_IPIPE, PORT_REG(ICONTROL_OPCODE_BITMAP, port),
		     FIELD_PREP(HR2_ICONTROL_OPCODE_BITMAP_BITMAP_MASK, SDK_CPU_HG_BITMAP));
		if (!stp_done) {		/* stock rewrites STG 1 once, after the first HiGig port */
			stg_entry(cfg, w);
			mput(&s, BLK_IPIPE, MEM_BASE(STG_TAB) + SDK_STG_DEFAULT, w, MEM_WORDS(STG_TAB));
			mput(&s, BLK_EPIPE, MEM_BASE(EGR_VLAN_STG) + SDK_STG_DEFAULT, w, MEM_WORDS(EGR_VLAN_STG));
			stp_done = true;
		}
	}
	return s.bad;
}

/*
 * B6j: bcm_esw_mirror_init -> _bcm_esw_mirror_hw_clear (bcm_esw_mirror.c:19310-19580), per port of PBMP_ALL: M_ENABLE = ST port
 * (_bcm_xgs3_mirror_enable_set :18114), ingress mirror off (PORT_TAB rewrite, CPU copy to IPORT_TABLE), egress MTP 0 bitmap 0
 * (_bcm_xgs3_mirror_egr_dest_set :18462, CPU also IEMIRROR_CONTROL), RSPAN tag 0; then IMIRROR_BITMAP 0 per port (:19491).
 */
int bcm_hr2_mirror_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg), port, w[MAX_ENTRY_WORDS];

	for (port = 0; port < NUM_PORT; port++) {
		if (!(pbm & BIT(port)))
			continue;
		rmw_chg(&s, BLK_IPIPE, PORT_REG(MIRROR_CONTROL, port), HR2_MIRROR_CONTROL_M_ENABLE_MASK,
			FIELD_PREP(HR2_MIRROR_CONTROL_M_ENABLE_MASK, !!(cfg->hg_pbmp & BIT(port))));
		if (!port)
			rmw_chg(&s, BLK_IPIPE, PORT_REG(IMIRROR_CONTROL, port), HR2_IMIRROR_CONTROL_M_ENABLE_MASK, 0);
		mget(&s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
		mput(&s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
		if (!port) {
			FSET(w, PORT_TAB, PORT_TYPE, 1);
			mput(&s, BLK_IPIPE, MEM_BASE(IPORT_TABLE), w, MEM_WORDS(IPORT_TABLE));
		}
		wreg(&s, BLK_IPIPE, PORT_REG(EMIRROR_CONTROL_64, port),
		     rreg(&s, BLK_IPIPE, PORT_REG(EMIRROR_CONTROL_64, port)) & ~HR2_EMIRROR_CONTROL_64_BITMAP_MASK);
		if (!port)
			wreg(&s, BLK_IPIPE, PORT_REG(IEMIRROR_CONTROL_64, port),
			     rreg(&s, BLK_IPIPE, PORT_REG(IEMIRROR_CONTROL_64, port)) & ~HR2_IEMIRROR_CONTROL_64_BITMAP_MASK);
		wreg(&s, BLK_EPIPE, PORT_REG(EGR_RSPAN_VLAN_TAG, port), 0);
	}
	for (port = 0; port < NUM_PORT; port++)
		if (pbm & BIT(port))
			wreg(&s, BLK_IPIPE, PORT_REG(IMIRROR_BITMAP, port), 0);
	return s.bad;
}

/* Next-hop 0 = black hole, 1 = trap to CPU, EGR_L3_INTF[last] = its L2-only interface (BCM_XGS3_L3_*_IDX macros not fetched, stock values). */
#define SDK_L3_BLACK_HOLE_NH	0
#define SDK_L3_L2CPU_NH		1
#define SDK_L3_L2CPU_INTF	HR2_MEM_EGR_L3_INTF_INDEX_MAX
#define SDK_MAC_BCAST		0xffffffffffffULL

/*
 * B6k: bcm_xgs3_l3_tables_init (bcm_esw_firebolt_l3.c:7403): route table flush (soc_mem_clear PIO path writes the null entry:
 * MASK all ones), _bcm_xgs3_l3_black_hole_nh_setup (:6675), _bcm_xgs3_l3_l2cpu_nh_setup (:6734): next hop + L2-only interface
 * (L3_MTU_VALUES of the interface = max, hurricane/l3.c:59-87). Stock order: route flush, next hops, interface, MTU.
 */
int bcm_hr2_l3_defaults(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 w[MAX_ENTRY_WORDS], i;

	wclr(w);
	fset(w, HR2_MEM_L3_DEFIP_MASK_BP, 64, ~0ULL);
	fset(w, HR2_MEM_L3_DEFIP_MASK_BP + 64, HR2_MEM_L3_DEFIP_MASK_LEN - 64, ~0ULL);
	for (i = 0; i < HU2_L3_DEFIP_ENTRIES; i++)
		mput(&s, BLK_IPIPE, MEM_BASE(L3_DEFIP) + i, w, MEM_WORDS(L3_DEFIP));
	wclr(w);					/* black hole: drop, interface 0 */
	FSET(w, ING_L3_NEXT_HOP, DROP, 1);
	mput(&s, BLK_IPIPE, MEM_BASE(ING_L3_NEXT_HOP) + SDK_L3_BLACK_HOLE_NH, w, MEM_WORDS(ING_L3_NEXT_HOP));
	wclr(w);
	mput(&s, BLK_EPIPE, MEM_BASE(EGR_L3_NEXT_HOP) + SDK_L3_BLACK_HOLE_NH, w, MEM_WORDS(EGR_L3_NEXT_HOP));
	wclr(w);
	mput(&s, BLK_IPIPE, MEM_BASE(INITIAL_ING_L3_NEXT_HOP) + SDK_L3_BLACK_HOLE_NH, w, MEM_WORDS(INITIAL_ING_L3_NEXT_HOP));
	wclr(w);					/* L2-to-CPU: MAC all ones, module 0, CPU port 0, L2-only interface */
	FSET(w, ING_L3_NEXT_HOP, INTF_NUM, SDK_L3_L2CPU_INTF);
	mput(&s, BLK_IPIPE, MEM_BASE(ING_L3_NEXT_HOP) + SDK_L3_L2CPU_NH, w, MEM_WORDS(ING_L3_NEXT_HOP));
	wclr(w);
	FSET(w, EGR_L3_NEXT_HOP, MAC_ADDRESS, SDK_MAC_BCAST);
	FSET(w, EGR_L3_NEXT_HOP, INTF_NUM, SDK_L3_L2CPU_INTF);
	mput(&s, BLK_EPIPE, MEM_BASE(EGR_L3_NEXT_HOP) + SDK_L3_L2CPU_NH, w, MEM_WORDS(EGR_L3_NEXT_HOP));
	wclr(w);
	mput(&s, BLK_IPIPE, MEM_BASE(INITIAL_ING_L3_NEXT_HOP) + SDK_L3_L2CPU_NH, w, MEM_WORDS(INITIAL_ING_L3_NEXT_HOP));
	wclr(w);
	FSET(w, EGR_L3_INTF, MAC_ADDRESS, SDK_MAC_BCAST);
	FSET(w, EGR_L3_INTF, L2_SWITCH, 1);
	mput(&s, BLK_EPIPE, MEM_BASE(EGR_L3_INTF) + SDK_L3_L2CPU_INTF, w, MEM_WORDS(EGR_L3_INTF));
	wclr(w);
	FSET(w, L3_MTU_VALUES, MTU_SIZE, GENMASK(HR2_MEM_L3_MTU_VALUES_MTU_SIZE_LEN - 1, 0));
	mput(&s, BLK_IPIPE, MEM_BASE(L3_MTU_VALUES) + SDK_L3_L2CPU_INTF, w, MEM_WORDS(L3_MTU_VALUES));
	return s.bad;
}

/* PORT_TAB field set on the CPU port: IPORT_TABLE first, then PORT_TAB (_bcm_esw_port_tab_multi_set cpu_tabs, port.c:7566). */
static void cpu_tab_field(struct sdk *s, unsigned int bp, unsigned int len, u32 val)
{
	u32 w[MAX_ENTRY_WORDS];

	mget(s, BLK_IPIPE, MEM_BASE(IPORT_TABLE), w, MEM_WORDS(IPORT_TABLE));
	fset(w, bp, len, val);
	mput(s, BLK_IPIPE, MEM_BASE(IPORT_TABLE), w, MEM_WORDS(IPORT_TABLE));
	mget(s, BLK_IPIPE, MEM_BASE(PORT_TAB), w, MEM_WORDS(PORT_TAB));
	fset(w, bp, len, val);
	mput(s, BLK_IPIPE, MEM_BASE(PORT_TAB), w, MEM_WORDS(PORT_TAB));
}

#define OAM_INTR_MASK	(HR2_IP1_INTR_ENABLE_SOME_RDI_DEFECT_INTR_MASK | HR2_IP1_INTR_ENABLE_SOME_RMEP_CCM_DEFECT_INTR_MASK | \
			 HR2_IP1_INTR_ENABLE_ERROR_CCM_DEFECT_INTR_MASK | HR2_IP1_INTR_ENABLE_ANY_RMEP_TLV_PORT_DOWN_INTR_MASK | \
			 HR2_IP1_INTR_ENABLE_ANY_RMEP_TLV_PORT_UP_INTR_MASK | HR2_IP1_INTR_ENABLE_ANY_RMEP_TLV_INTERFACE_DOWN_INTR_MASK | \
			 HR2_IP1_INTR_ENABLE_ANY_RMEP_TLV_INTERFACE_UP_INTR_MASK | HR2_IP1_INTR_ENABLE_XCON_CCM_DEFECT_INTR_MASK)

/*
 * B6l: bcm_en_oam_init (bcm_esw_enduro_oam.c:1927, the Enduro/HR2 OAM module): soc_hurricane2_oam_handler_register (hurricane2.c:4586,
 * IP1_INTR_ENABLE OAM bits), bcmPortControlOAMEnable on PBMP_ALL (CPU: IPORT_TABLE then PORT_TAB), timer/CCM transmit/LMEP
 * registers (:2200-2247, HR2 register names), FilterIngress on the CPU port (:2275). LMEP_COMMON_1 does not exist on HR2.
 */
int bcm_hr2_oam_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg), port;

	wreg(&s, BLK_IPIPE, HR2_IP1_INTR_ENABLE_OFFS, rreg(&s, BLK_IPIPE, HR2_IP1_INTR_ENABLE_OFFS) | OAM_INTR_MASK);
	cpu_tab_field(&s, HR2_MEM_PORT_TAB_OAM_ENABLE_BP, HR2_MEM_PORT_TAB_OAM_ENABLE_LEN, 1);
	for (port = 1; port < NUM_PORT; port++)
		if (pbm & BIT(port)) {
			u32 w[MAX_ENTRY_WORDS];

			mget(&s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
			FSET(w, PORT_TAB, OAM_ENABLE, 1);
			mput(&s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, w, MEM_WORDS(PORT_TAB));
		}
	wreg(&s, BLK_IPIPE, HR2_IARB_OAM_REFRESH_CONTROL_OFFS, HR2_IARB_OAM_REFRESH_CONTROL_REFRESH_ENABLE_MASK | HR2_IARB_OAM_REFRESH_CONTROL_CLK_GRAN_MASK);
	wreg(&s, BLK_IPIPE, HR2_OAM_TX_CONTROL_OFFS, HR2_OAM_TX_CONTROL_TX_ENABLE_MASK | HR2_OAM_TX_CONTROL_CMIC_BUF_ENABLE_MASK);
	wreg(&s, BLK_IPIPE, HR2_LMEP_COMMON_OFFS, HR2_LMEP_COMMON_L3_MASK);
	cpu_tab_field(&s, HR2_MEM_PORT_TAB_FILTER_ENABLE_BP, HR2_MEM_PORT_TAB_FILTER_ENABLE_LEN, 1);
	return s.bad;
}

#define SDK_PPA_POLL_US		10
#define SDK_PPA_LIMIT_US	860	/* per-port age walk of L2_ENTRY: board-measured duration (#233) x1.25 */
#define SDK_REPL_EXCL		(HR2_PER_PORT_REPL_CONTROL_EXCL_STATIC_MASK | HR2_PER_PORT_REPL_CONTROL_EXCL_PENDING_MASK)	/* stock value */

/*
 * Delete the L2 entries of a port (soc_l2x_port_age, soc_esw_l2x.c:1379 inside soc_l2x_freeze/thaw): learning off on every non-HiGig
 * port (_soc_l2x_frozen_cml_save TRX path :1722: CML flags & 3), replace/age control, START, wait COMPLETE, learning restored.
 */
static void l2_flush_port(struct sdk *s, const struct bcm_hr2_cfg *cfg, u32 port)
{
	u32 pbm = pbmp_all(cfg) & ~1U & ~cfg->hg_pbmp, p, w[MAX_ENTRY_WORDS], age, us;
	ktime_t t0;
	u8 cml[NUM_PORT], mov[NUM_PORT];

	for (p = 1; p < NUM_PORT; p++) {
		if (!(pbm & BIT(p)))
			continue;
		mget(s, BLK_IPIPE, MEM_BASE(PORT_TAB) + p, w, MEM_WORDS(PORT_TAB));
		cml[p] = fget(w, HR2_MEM_PORT_TAB_CML_FLAGS_NEW_BP, HR2_MEM_PORT_TAB_CML_FLAGS_NEW_LEN);
		mov[p] = fget(w, HR2_MEM_PORT_TAB_CML_FLAGS_MOVE_BP, HR2_MEM_PORT_TAB_CML_FLAGS_MOVE_LEN);
		FSET(w, PORT_TAB, CML_FLAGS_NEW, cml[p] & 3);
		FSET(w, PORT_TAB, CML_FLAGS_MOVE, mov[p] & 3);
		mput(s, BLK_IPIPE, MEM_BASE(PORT_TAB) + p, w, MEM_WORDS(PORT_TAB));
	}
	wreg(s, BLK_IPIPE, HR2_PER_PORT_REPL_CONTROL_OFFS, SDK_REPL_EXCL);
	age = FIELD_PREP(HR2_PER_PORT_AGE_CONTROL_PORT_NUM_MASK, port);
	wreg(s, BLK_IPIPE, HR2_PER_PORT_AGE_CONTROL_OFFS, age);
	wreg(s, BLK_IPIPE, HR2_PER_PORT_AGE_CONTROL_OFFS, age | HR2_PER_PORT_AGE_CONTROL_START_MASK);
	t0 = ktime_get();
	for (us = 0; !(rreg(s, BLK_IPIPE, HR2_PER_PORT_AGE_CONTROL_OFFS) & HR2_PER_PORT_AGE_CONTROL_COMPLETE_MASK); us += SDK_PPA_POLL_US) {
		if (us >= SDK_PPA_LIMIT_US) {
			pr_err("bcm-cmic: port %u L2 flush: no COMPLETE within %u us (elapsed %lld us)\n", port, SDK_PPA_LIMIT_US,
			       ktime_us_delta(ktime_get(), t0));
			s->bad++;
			break;
		}
		udelay(SDK_PPA_POLL_US);
	}
	for (p = 1; p < NUM_PORT; p++) {
		if (!(pbm & BIT(p)))
			continue;
		mget(s, BLK_IPIPE, MEM_BASE(PORT_TAB) + p, w, MEM_WORDS(PORT_TAB));
		FSET(w, PORT_TAB, CML_FLAGS_NEW, cml[p]);
		FSET(w, PORT_TAB, CML_FLAGS_MOVE, mov[p]);
		mput(s, BLK_IPIPE, MEM_BASE(PORT_TAB) + p, w, MEM_WORDS(PORT_TAB));
	}
}

/*
 * B6m: link-up of each HiGig port (bcm_esw_port_enable_set path): egress credit reset (soc_port_credit_reset, macutil.c:3277), flush of
 * the port's L2 entries, egress drain, first statistics clear. XLPORT/XLMAC and EPC_LINK writes stay in the dropped-write list.
 */
int bcm_hr2_hg_port_up(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 port;
	int phys;

	for (port = 1; port < NUM_PORT; port++) {
		if (!(cfg->hg_pbmp & BIT(port)))
			continue;
		phys = l2p(cfg, port);
		if (phys >= 0) {
			egr_credit(&s, phys, 1);
			egr_credit(&s, phys, 0);
		}
		l2_flush_port(&s, cfg, port);
		egress_drain(&s, port);
		clear_counters(&s, cfg, port, true);
	}
	return s.bad;
}

/* B6n: HiGig2 encapsulation of the stack port (bcm_esw_port_encap_set, port.c:23060): PORT_TAB and EGR_PORT HIGIG2. Stock: first HiGig port only. */
int bcm_hr2_hg2_mode(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 port;

	for (port = 1; port < NUM_PORT; port++)
		if (cfg->hg_pbmp & BIT(port)) {
			PORT_TAB_SET(&s, port, HIGIG2, 1);
			RMW_F(&s, BLK_EPIPE, EGR_PORT, PORT_REG(EGR_PORT, port), HIGIG2, 1);
			break;
		}
	return s.bad;
}

/* ---- A6: _soc_hurricane2_parity_enable(unit, TRUE) (hurricane2.c:774) + _soc_hurricane2_tcam_ser_init, tables from the SDK arrays ---- */

struct par_row { u32 ctl, en, grp; };
struct par_grp { u8 blk; u32 reg; const struct par_row *row; unsigned int n; };

#define PAR_GRP(name, arr) { BCM_HR2_PAR_##name##_BLK, BCM_HR2_PAR_##name##_REG, arr, ARRAY_SIZE(arr) }

#define SER_BLK		19
#define SER_WORDS	2	/* SER_MEMORY entry, regdb 36 bits */
#define SDK_SER_CONFIG	1	/* SER_CONFIG_REG: soc_feature_ser_hw_bg_read absent (ser.c:2279), stock value */

/* The XLPORT groups (blk 5+) and the SER block are in cfg->blks only for the full oracle; the replay keeps them in the dropped list. */
static int parity_enable(struct sdk *s, const struct bcm_hr2_cfg *cfg)
{
	static const struct par_row mmu[] = BCM_HR2_PAR_MMU, ep[] = BCM_HR2_PAR_EP, ip0[] = BCM_HR2_PAR_IP0,
				    ip1[] = BCM_HR2_PAR_IP1, ip2[] = BCM_HR2_PAR_IP2, xlp[] = BCM_HR2_PAR_XLP;
	static const struct par_grp grps[] = { PAR_GRP(MMU, mmu), PAR_GRP(EP, ep), PAR_GRP(IP0, ip0), PAR_GRP(IP1, ip1), PAR_GRP(IP2, ip2),
					       PAR_GRP(XLP, xlp) };
	unsigned int g, i, b;

	for (g = 0; g < ARRAY_SIZE(grps); g++) {
		const struct par_grp *pg = &grps[g];

		for (b = 0; b < (pg->blk == BLK_XLPORT0 ? cfg->nxl : 1); b++) {		/* SOC_BLOCK_ITER of the group's block type */
			u32 blk = pg->blk + b, en = 0;

			if (pg->blk == BLK_XLPORT0 && !blk_on(cfg, blk))
				continue;
			for (i = 0; i < pg->n; i++) {
				if (pg->row[i].ctl)
					rmw(s, blk, pg->row[i].ctl, 0, pg->row[i].en);
				en |= pg->row[i].grp;
			}
			wreg(s, blk, pg->reg, en);
		}
	}
	rmw(s, BLK_MMU, HR2_MISCCONFIG_OFFS, 0, HR2_MISCCONFIG_E2EFC_PARITY_STAT_CLEAR_MASK);
	rmw(s, BLK_MMU, HR2_MISCCONFIG_OFFS, HR2_MISCCONFIG_E2EFC_PARITY_STAT_CLEAR_MASK,
	    HR2_MISCCONFIG_PARITY_CHECK_EN_MASK | HR2_MISCCONFIG_E2EFC_PARITY_GEN_EN_MASK);
	return s->bad;
}

struct ser_row { u32 base, n; u8 alias, mode, ilv; short bits[4][2]; };

/* soc_generic_ser_init (ser.c:2115) for the parity ranges of the wf TCAM table; SER_MEMORY sections cleared per range, alias ranges share one. */
int bcm_hr2_ser_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	static const struct ser_row rows[BCM_HR2_SER_N] = BCM_HR2_SER_INFO;
	u32 sec[BCM_HR2_SER_N], total = 0, valid = 0, zero[SER_WORDS] = { 0 };
	struct sdk s = { u };
	unsigned int n, k, i;

	for (n = 0; n < BCM_HR2_SER_N; n++) {
		const struct ser_row *r = &rows[n];
		u32 gran = 1 << r->mode, cnt = (r->n * gran + 31) / 32, cfgv;

		if (r->alias == 0xff && total + cnt > HR2_MEM_SER_MEMORY_INDEX_MAX + 1)
			break;				/* SDK: SER memory full, stop configuring */
		sec[n] = r->alias == 0xff ? total : sec[r->alias];
		if (r->alias == 0xff) {
			for (i = 0; i < cnt; i++)
				mput(&s, SER_BLK, HR2_MEM_SER_MEMORY_BASE + total + i, zero, SER_WORDS);
			total += cnt;
		}
		wreg(&s, SER_BLK, HR2_SER_RANGE_0_START_OFFS + 0x100 * n, r->base);
		wreg(&s, SER_BLK, HR2_SER_RANGE_0_END_OFFS + 0x100 * n, r->base + r->n - 1);
		wreg(&s, SER_BLK, HR2_SER_RANGE_0_ADDR_MASK_OFFS + 0x100 * n, ~0U);	/* range_disable regs absent: :2331 */
		wreg(&s, SER_BLK, HR2_SER_RANGE_0_RESULT_OFFS + 0x100 * n, sec[n]);
		valid |= BIT(n);
		for (k = 0; k < 4; k++)
			if (r->bits[k][0] != -1)
				wreg(&s, SER_BLK, HR2_SER_RANGE_0_PROT_WORD_0_OFFS + 0x100 * (4 * n + k),
				     FIELD_PREP(HR2_SER_RANGE_0_PROT_WORD_0_DATA_START_MASK, r->bits[k][0]) |
				     FIELD_PREP(HR2_SER_RANGE_0_PROT_WORD_0_DATA_END_MASK, r->bits[k][1]));
		cfgv = FIELD_PREP(HR2_SER_RANGE_0_CONFIG_BLOCK_MASK, BLK_IPIPE) | FIELD_PREP(HR2_SER_RANGE_0_CONFIG_ACC_TYPE_MASK, 1) |
		       FIELD_PREP(HR2_SER_RANGE_0_CONFIG_PROT_MODE_MASK, r->mode) | FIELD_PREP(HR2_SER_RANGE_0_CONFIG_INTERLEAVE_MODE_MASK, r->ilv);
		wreg(&s, SER_BLK, HR2_SER_RANGE_0_CONFIG_OFFS + 0x100 * n, cfgv);	/* PROT_TYPE parity = 0 */
	}
	wreg(&s, SER_BLK, HR2_SER_RING_ERR_CTRL_OFFS, 0xf);		/* :2273 */
	wreg(&s, SER_BLK, HR2_SER_RANGE_ENABLE_OFFS, valid);
	wreg(&s, SER_BLK, HR2_SER_CONFIG_REG_OFFS, SDK_SER_CONFIG);
	return s.bad;
}

int bcm_hr2_parity_enable(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };

	parity_enable(&s, cfg);
	if (blk_on(cfg, SER_BLK))
		s.bad += bcm_hr2_ser_init(u, cfg);
	return s.bad;
}

/* A7a: core clock 135 MHz when any TSC port is above 1G (:4095): load bit, then A7 writes the divider. */
int bcm_hr2_core_pll_load(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };

	if (cfg->tsc_gt1g)
		rmw(&s, BLK_TOP, HR2_TOP_MISC_CONTROL_1_OFFS, 0, HR2_TOP_MISC_CONTROL_1_CMIC_TO_CORE_PLL_LOAD_MASK);
	return s.bad;
}

/* ---- Stock application config (phases C1/C2, #233): FASTPATH API calls after chip init, values from the trace ---- */

#define APP_AGE_S		300	/* bcm_l2_age_timer_set; the driver sets the bridge's ageing time on join */
#define APP_ICMP_BIG		520	/* DOS_CONTROL BIG_ICMP(V6)_PKT_SIZE */
#define APP_IFG_BYTES		20	/* EGR_SHAPING_CONTROL: preamble 8 + IPG 12, Ethernet ports */
#define APP_COSARB_WDRR		3	/* XQCOSARBSEL COSARB */
#define APP_WDRR_WEIGHT(cos)	(8 * ((cos) + 1))
#define APP_DSCP_PRI(d)		((d) < 16 ? (d) < 8 : (d) >> 3)	/* DSCP_TABLE PRI: class selector, 0 and 1 swapped */

/*
 * Same on both units (stock unit 0 and unit 1 hold identical values, tmp/regsweep/stock_all.txt). Not written: FP keys/UDF
 * (no FP user), unknown-mcast CPU block (#127), VLAN 4094, storm quantum (us48_cmic_storm), E2EFC (XLMAC E2E_ENABLE stays 0).
 */
int bcm_hr2_app_config(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg), port, cos, i, w[2], e[MAX_ENTRY_WORDS];
	u64 v;

	RMW_F(&s, BLK_MMU, MISCCONFIG, HR2_MISCCONFIG_OFFS, IPMC_IND_MODE, 1);
	RMW_F(&s, BLK_IPIPE, L2_AUX_HASH_CONTROL, HR2_L2_AUX_HASH_CONTROL_OFFS, HASH_SELECT, 1);
	rmw(&s, BLK_IPIPE, HR2_SW2_FP_DST_ACTION_CONTROL_OFFS, 0,
	    HR2_SW2_FP_DST_ACTION_CONTROL_SRC_REMOVAL_EN_MASK | HR2_SW2_FP_DST_ACTION_CONTROL_HG_SRC_REMOVAL_EN_MASK);
	wreg(&s, BLK_IPIPE, HR2_L2_AGE_TIMER_OFFS, HR2_L2_AGE_TIMER_AGE_ENA_MASK | FIELD_PREP(HR2_L2_AGE_TIMER_AGE_VAL_MASK, APP_AGE_S));
	if (bcm_cmic_reg_read(u, BLK_IPIPE, HR2_ING_CONFIG_64_OFFS, w, 2, NULL))	/* 64-bit register */
		s.bad++;
	v = w[0] | (u64)w[1] << 32;
	v &= ~(HR2_ING_CONFIG_64_L2DST_HIT_ENABLE_MASK | HR2_ING_CONFIG_64_L3SRC_HIT_ENABLE_MASK | HR2_ING_CONFIG_64_ARP_RARP_TO_FP_MASK);
	v |= HR2_ING_CONFIG_64_SNAP_OTHER_DECODE_ENABLE_MASK | HR2_ING_CONFIG_64_SVL_ENABLE_MASK |
	     HR2_ING_CONFIG_64_LOOKUP_L2MC_WITH_FID_ID_MASK | HR2_ING_CONFIG_64_TREAT_PKTPRI_AS_DOT1P_MASK;
	w[0] = (u32)v;
	w[1] = (u32)(v >> 32);
	bcm_hr2_sdk_ops++;
	if (bcm_cmic_schan_op(u, BCM_SCHAN_WRITE_REG, BLK_IPIPE, HR2_ING_CONFIG_64_OFFS, w, 2, NULL))
		s.bad++;
	rmw(&s, BLK_IPIPE, HR2_CPU_CONTROL_1_OFFS, 0,	/* L3 exceptions to the CPU */
	    HR2_CPU_CONTROL_1_IPMCPORTMISS_TOCPU_MASK | HR2_CPU_CONTROL_1_IPMC_TTL1_ERR_TOCPU_MASK |
	    HR2_CPU_CONTROL_1_L3UC_TTL1_ERR_TOCPU_MASK | HR2_CPU_CONTROL_1_L3UC_TTL_ERR_TOCPU_MASK |
	    HR2_CPU_CONTROL_1_L3_MTU_FAIL_TOCPU_MASK | HR2_CPU_CONTROL_1_L3_SLOWPATH_TOCPU_MASK |
	    HR2_CPU_CONTROL_1_V4L3DSTMISS_TOCPU_MASK | HR2_CPU_CONTROL_1_V4L3ERR_TOCPU_MASK |
	    HR2_CPU_CONTROL_1_V6L3DSTMISS_TOCPU_MASK | HR2_CPU_CONTROL_1_V6L3ERR_TOCPU_MASK);
	RMW_F(&s, BLK_IPIPE, DOS_CONTROL, HR2_DOS_CONTROL_OFFS, BIG_ICMP_PKT_SIZE, APP_ICMP_BIG);
	RMW_F(&s, BLK_IPIPE, DOS_CONTROL_2, HR2_DOS_CONTROL_2_OFFS, BIG_ICMPV6_PKT_SIZE, APP_ICMP_BIG);
	RMW_F(&s, BLK_EPIPE, EGR_CONFIG, HR2_EGR_CONFIG_OFFS, SNAP_OTHER_DECODE_ENABLE, 1);
	rmw(&s, BLK_IPIPE, HR2_HASH_CONTROL_OFFS, 0,	/* HiGig trunk hash: L4 ports, src/dst for non-unicast */
	    HR2_HASH_CONTROL_NON_UC_TRUNK_HASH_DST_ENABLE_MASK | HR2_HASH_CONTROL_NON_UC_TRUNK_HASH_SRC_ENABLE_MASK |
	    HR2_HASH_CONTROL_UC_TRUNK_HASH_USE_SRC_PORT_MASK | HR2_HASH_CONTROL_USE_TCP_UDP_PORTS_MASK);
	RMW_F(&s, BLK_IPIPE, ING_MISC_CONFIG2, HR2_ING_MISC_CONFIG2_OFFS, IPMC_MISS_AS_L2MC, 1);
	for (port = 0; port < NUM_PORT; port++) {
		if (!(pbm & BIT(port)))
			continue;
		RMW_F(&s, BLK_EPIPE, EGR_VLAN_CONTROL_1, PORT_REG(EGR_VLAN_CONTROL_1, port), REMARK_OUTER_DOT1P, 0);
		if (!port)
			continue;
		if (!(cfg->hg_pbmp & BIT(port)))
			wreg(&s, BLK_EPIPE, PORT_REG(EGR_SHAPING_CONTROL, port),
			     FIELD_PREP(HR2_EGR_SHAPING_CONTROL_PACKET_IFG_BYTES_MASK, APP_IFG_BYTES));
		wreg(&s, BLK_MMU, PORT_REG(XQCOSARBSEL, port), FIELD_PREP(HR2_XQCOSARBSEL_COSARB_MASK, APP_COSARB_WDRR));
		for (cos = 0; cos < HR2_WRRWEIGHT_COS_NUMELS; cos++)
			RMW_F(&s, BLK_MMU, WRRWEIGHT_COS, PORT_COS(WRRWEIGHT_COS, cos, port), WEIGHT, APP_WDRR_WEIGHT(cos));
	}
	/*
	 * QoS as stock: FASTPATH "classofservice trust ip-dscp", which ubntconf always writes. The SDK fills PORT_COS_MAP
	 * (bcm_hu_cosq_config_set, hurricane/cosq.c: priority n -> COS n, 8..15 -> 7, COS_MAP_SEL 0) and ING_PRI_CNG_MAP
	 * profile 0 (802.1p n -> priority n, TRUST_DOT1P_PTR 0) with table DMA (soc_profile_mem_add), so neither is in the
	 * S-channel trace; without them every frame was in COS 0. The PORT_TAB bits and DSCP_TABLE are the trace's values:
	 * DSCP and 802.1p trusted on the Ethernet ports, outgoing 802.1p kept (bcmPortControlPreservePacketPriority), DSCP
	 * class selector -> priority with 0 and 1 swapped. The CPU queue does not follow this priority (us48_cmic_fp.c).
	 */
	for (i = 0; i < 16; i++) {
		wclr(e);
		FSET(e, PORT_COS_MAP, COS, i < 7 ? i : 7);
		mput(&s, BLK_IPIPE, MEM_BASE(PORT_COS_MAP) + i, e, MEM_WORDS(PORT_COS_MAP));
		wclr(e);
		FSET(e, ING_PRI_CNG_MAP, PRI, i >> 1);	/* index 802.1p << 1 | CFI */
		mput(&s, BLK_IPIPE, MEM_BASE(ING_PRI_CNG_MAP) + i, e, MEM_WORDS(ING_PRI_CNG_MAP));
	}
	for (port = 1; port < NUM_PORT; port++) {
		if (!(pbm & BIT(port)))
			continue;
		mget(&s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, e, MEM_WORDS(PORT_TAB));
		FSET(e, PORT_TAB, USE_INCOMING_DOT1P, 1);
		if (!(cfg->hg_pbmp & BIT(port))) {
			FSET(e, PORT_TAB, TRUST_DSCP_V4, 1);
			FSET(e, PORT_TAB, TRUST_DSCP_V6, 1);
			FSET(e, PORT_TAB, MAP_TAG_PKT_PRIORITY, 1);
		}
		mput(&s, BLK_IPIPE, MEM_BASE(PORT_TAB) + port, e, MEM_WORDS(PORT_TAB));
		for (i = 0; !(cfg->hg_pbmp & BIT(port)) && i < 64; i++) {
			wclr(e);
			FSET(e, DSCP_TABLE, DSCP, i);
			FSET(e, DSCP_TABLE, PRI, APP_DSCP_PRI(i));
			mput(&s, BLK_IPIPE, MEM_BASE(DSCP_TABLE) + port * 64 + i, e, MEM_WORDS(DSCP_TABLE));
		}
	}
	return s.bad;
}
