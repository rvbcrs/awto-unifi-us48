// SPDX-License-Identifier: GPL-2.0
/*
 * us48_cmic storm control (docs/storm-control.md, #221): per-port ingress meters for broadcast, unknown multicast and
 * unknown unicast (DLF). Registers: regdb STORM_CONTROL_METER_CONFIG / _MAPPING, memory FP_STORM_CONTROL_METERS.
 * Rate maths from OpenBCM rate.c (_bcm_trx_rate_meter_portmode_set, byte mode), see the doc.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <net/pkt_cls.h>

#include "us48_cmic.h"
#include "bcm_cmic.h"

static unsigned int storm_ctl;
module_param(storm_ctl, uint, 0444);
MODULE_PARM_DESC(storm_ctl, "storm control default: percent of port line rate allowed per class (BC, unknown MC, DLF); 0 = off (default)");

#define STORM_CFG(lp)		(0x38000200 + (lp))	/* STORM_CONTROL_METER_CONFIG, per port */
#define STORM_AUX2		0x02000100		/* AUX_ARB_CONTROL_2: bit 26 FP_REFRESH_ENABLE, meters do not refresh without it */
#define STORM_AUX2_REFRESH	BIT(26)
#define STORM_MAP		0x3a000100		/* STORM_CONTROL_METER_MAPPING */
#define STORM_METERS(i)		(0x3c1c0000 + (i))	/* FP_STORM_CONTROL_METERS, 2 words, index = lport * 4 + meter */
#define STORM_NMETER		4
#define STORM_NPORT		30			/* 120 entries / 4 */

#define CFG_BYTE_MODE		BIT(12)
#define CFG_BCAST		BIT(13)
#define CFG_UMC			(BIT(15) | BIT(17))	/* UNKNOWN_L2MC_ENABLE | UNKNOWN_IPMC_ENABLE */
#define CFG_DLF			BIT(18)			/* DLFBC_ENABLE */
#define CFG_EN_ALL		GENMASK(18, 13)
#define CFG_QUANTUM_MASK	GENMASK(11, 0)

/* Stock value (docs/init-phases-u0.md B6): BCAST 0, known MC 1, unknown MC 2, DLFBC 3 (OpenBCM rate.c default indexes). */
#define STORM_MAP_VAL		0x00000e64

enum { ST_BC, ST_UMC, ST_DLF, ST_N };
static const u32 st_cfg_bit[ST_N] = { CFG_BCAST, CFG_UMC, CFG_DLF };
static const u8 st_meter[ST_N] = { 0, 2, 3 };
static const char *const st_name[ST_N] = { "bc", "umc", "dlf" };

/* BUCKETSIZE 4 = 1 MB (rate.c _bcm_trx_rate_bucketSz_map) */
#define STORM_BUCKET		4
#define STORM_MAX_REFRESH	0x7ffff			/* REFRESHCOUNT is 19 bits */
#define STORM_KBPS_PER_REFRESH	64			/* byte mode: rate kbit/s = REFRESHCOUNT * 64 */

static DEFINE_MUTEX(storm_lock);
static u32 storm_kbps[2][STORM_NPORT][ST_N];		/* [modid][lport]: programmed limit, kbit/s, 0 = class off */

static u32 storm_line_kbps(const struct us48_port *p)
{
	if (p->cfg->copper)
		return 1000 * 1000;
	return us48_cfg_1g(p->cfg) ? 1000 * 1000 : 10 * 1000 * 1000;
}

static u32 *storm_slot(const struct us48_port *p)
{
	return storm_kbps[p->u->modid & 1][p->cfg->lport % STORM_NPORT];
}

/* EVEN_PARITY at bit 53 over the whole entry, as every table of this driver. */
static void storm_entry(u32 *e, u32 refresh)
{
	e[0] = (STORM_BUCKET & 3) << 30;
	e[1] = ((STORM_BUCKET >> 2) & 1) | refresh << 1;
	if ((hweight32(e[0]) + hweight32(e[1])) & 1)
		e[1] |= BIT(21);
}

/* Program the meters and enables of one port to kbps[]; storm_lock held. */
static int storm_port_set(struct us48_port *p, const u32 *kbps)
{
	struct us48_cmic *u = p->u;
	u32 cfg, e[2], refresh;
	int i, ret;

	for (i = 0; i < ST_N; i++)
		if (kbps[i] && DIV_ROUND_UP(kbps[i], STORM_KBPS_PER_REFRESH) > STORM_MAX_REFRESH)
			return -ERANGE;

	ret = us48_sbus(u, BCM_SCHAN_READ_REG, BLK_IPIPE, STORM_CFG(p->cfg->lport), &cfg, 1);
	if (ret)
		return ret;
	cfg = (cfg & (CFG_QUANTUM_MASK | CFG_BYTE_MODE)) | CFG_BYTE_MODE;	/* enables rewritten below */

	for (i = 0; i < ST_N; i++) {
		if (!kbps[i])
			continue;
		refresh = max_t(u32, 1, DIV_ROUND_UP(kbps[i], STORM_KBPS_PER_REFRESH));
		storm_entry(e, refresh);
		ret = us48_sbus(u, BCM_SCHAN_WRITE_MEM, BLK_IPIPE, STORM_METERS(p->cfg->lport * STORM_NMETER + st_meter[i]), e, 2);
		if (ret)
			return ret;
		cfg |= st_cfg_bit[i];
	}
	ret = us48_sbus(u, BCM_SCHAN_WRITE_REG, BLK_IPIPE, STORM_CFG(p->cfg->lport), &cfg, 1);
	if (!ret)
		memcpy(storm_slot(p), kbps, sizeof(u32) * ST_N);
	return ret;
}

static void storm_defaults(const struct us48_port *p, u32 *kbps)
{
	u32 r = (u64)storm_line_kbps(p) * min(storm_ctl, 100u) / 100;
	int i;

	for (i = 0; i < ST_N; i++)
		kbps[i] = storm_ctl ? r : 0;
}

void us48_storm_unit_init(struct us48_cmic *u)
{
	u32 map = STORM_MAP_VAL, kbps[ST_N], aux;
	int i, ret;

	ret = us48_sbus(u, BCM_SCHAN_READ_REG, BLK_IPIPE, STORM_AUX2, &aux, 1);
	if (!ret && !(aux & STORM_AUX2_REFRESH)) {
		aux |= STORM_AUX2_REFRESH;
		ret = us48_sbus(u, BCM_SCHAN_WRITE_REG, BLK_IPIPE, STORM_AUX2, &aux, 1);
	}
	if (ret) {
		dev_warn(u->dev, "storm control: meter refresh enable failed (%d), left off\n", ret);
		return;
	}
	ret = us48_sbus(u, BCM_SCHAN_WRITE_REG, BLK_IPIPE, STORM_MAP, &map, 1);
	if (ret) {
		dev_warn(u->dev, "storm control: meter mapping write failed (%d), left off\n", ret);
		return;
	}
	mutex_lock(&storm_lock);
	for (i = 0; i < u->nports; i++) {
		struct us48_port *p = u->port[i];

		if (!p)
			continue;
		storm_defaults(p, kbps);
		ret = storm_port_set(p, kbps);
		if (ret)
			dev_warn(u->dev, "storm control: %s not programmed (%d)\n", p->cfg->name, ret);
	}
	mutex_unlock(&storm_lock);
	dev_info(u->dev, "storm control: %u%% of line rate (BC, unknown MC, DLF), 0 = off\n", storm_ctl);
}

/* "<bc> <umc> <dlf>" kbit/s, 0 = class off (store also takes "<n>%" per class) */
static ssize_t storm_ctl_show(struct device *d, struct device_attribute *attr, char *buf)
{
	struct us48_port *p = netdev_priv(to_net_dev(d));
	u32 k[ST_N];

	mutex_lock(&storm_lock);
	memcpy(k, storm_slot(p), sizeof(k));
	mutex_unlock(&storm_lock);
	return sysfs_emit(buf, "%u %u %u\n", k[ST_BC], k[ST_UMC], k[ST_DLF]);
}

/*
 * One class: kbit/s, or "<n>%" of the port's line rate (UniFi stormctrl level; ponytail: the port's top speed, not the
 * link's: a 100M link gets 10x the share, reprogram on link change when that matters), at least 1 kbit/s.
 */
static int storm_tok(const struct us48_port *p, char *t, u32 *k)
{
	size_t n = strlen(t);
	bool pct = n && t[n - 1] == '%';
	int ret;

	if (pct)
		t[n - 1] = 0;
	ret = kstrtou32(t, 10, k);
	if (ret || !pct)
		return ret;
	if (*k > 100)
		return -EINVAL;
	if (*k)
		*k = max_t(u32, 1, div_u64((u64)storm_line_kbps(p) * *k, 100));
	return 0;
}

static ssize_t storm_ctl_store(struct device *d, struct device_attribute *attr, const char *buf, size_t len)
{
	struct us48_port *p = netdev_priv(to_net_dev(d));
	char t[ST_N][12];
	u32 k[ST_N] = { };
	int i, ret;

	if (!sysfs_streq(buf, "off")) {
		if (sscanf(buf, "%11s %11s %11s", t[0], t[1], t[2]) != ST_N)
			return -EINVAL;
		for (i = 0; i < ST_N; i++) {
			ret = storm_tok(p, t[i], &k[i]);
			if (ret)
				return ret;
		}
	}
	mutex_lock(&storm_lock);
	ret = storm_port_set(p, k);
	mutex_unlock(&storm_lock);
	return ret ?: len;
}
static DEVICE_ATTR_RW(storm_ctl);

/* Per class: limit, and the live bucket (a bucket at 0 = the meter is limiting now). */
static ssize_t storm_meters_show(struct device *d, struct device_attribute *attr, char *buf)
{
	struct us48_port *p = netdev_priv(to_net_dev(d));
	ssize_t n = 0;
	int i, ret;

	mutex_lock(&storm_lock);
	for (i = 0; i < ST_N; i++) {
		u32 e[2], on = !!storm_slot(p)[i];

		ret = us48_sbus(p->u, BCM_SCHAN_READ_MEM, BLK_IPIPE, STORM_METERS(p->cfg->lport * STORM_NMETER + st_meter[i]), e, 2);
		if (ret)
			break;
		n += sysfs_emit_at(buf, n, "%s on=%u kbps=%u refresh=%u bucketsize=%u bucketcount=%u\n", st_name[i], on,
				   storm_slot(p)[i], (e[1] >> 1) & STORM_MAX_REFRESH, (e[0] >> 30) | ((e[1] & 1) << 2),
				   e[0] & (u32)GENMASK(29, 0));
	}
	mutex_unlock(&storm_lock);
	return ret ? ret : n;
}
static DEVICE_ATTR_RO(storm_meters);

struct attribute *us48_storm_attrs[] = {
	&dev_attr_storm_ctl.attr,
	&dev_attr_storm_meters.attr,
	NULL
};

/*
 * Egress rate limit: tc tbf as the root qdisc of a port -> the port's MMU egress meter (EGRMETERINGCONFIG: REFRESH
 * 12:18 in 64 kbit/s steps, THD_SEL 0:12 = bucket in 4 KB steps, linear: MISCCONFIG has no ITU_MODE_SEL; its
 * METERING_CLK_EN is on after init). SDK bcm/esw/firebolt/port.c bcm_fb_port_rate_egress_set, firebolt/meter.c
 * _bcm_xgs_kbits_to_bucket_encoding at granularity 3. Board test 2026-12-18 (raw writes): 10 Mbit/s on ge17 let
 * ~12 Mbit of 1514-byte frames through in 1 s, bucket and queue included; off: 315 Mbit/s.
 */
#define BLK_MMU			12
#define EGR_METER_CFG(lp)	(0x15600 | (lp))
#define EGR_METER_BUCKET(lp)	(0x15700 | (lp))
#define EGR_METER_MAX_REFRESH	0x3ffff
#define EGR_METER_MAX_BUCKET	0xfff

static int egr_meter(struct us48_port *p, u64 bytes_ps, u32 burst)
{
	u32 lp = p->cfg->lport, v = 0;
	int ret = us48_sbus(p->u, BCM_SCHAN_WRITE_REG, BLK_MMU, EGR_METER_CFG(lp), &v, 1) ?:
		  us48_sbus(p->u, BCM_SCHAN_WRITE_REG, BLK_MMU, EGR_METER_BUCKET(lp), &v, 1);

	if (ret || !bytes_ps)
		return ret;
	v = clamp_t(u64, DIV_ROUND_UP_ULL(bytes_ps * 8, 64000), 1, EGR_METER_MAX_REFRESH) << 12 |
	    clamp_t(u32, DIV_ROUND_UP(burst, 4096), 1, EGR_METER_MAX_BUCKET);
	ret = us48_sbus(p->u, BCM_SCHAN_WRITE_REG, BLK_MMU, EGR_METER_CFG(lp), &v, 1);
	if (!ret)
		netdev_info(p->ndev, "egress meter: %llu kbit/s, burst %u B (EGRMETERINGCONFIG 0x%05x)\n",
			    div_u64(bytes_ps * 8, 1000), burst, v);
	return ret;
}

int us48_tbf_setup(struct us48_port *p, struct tc_tbf_qopt_offload *q)
{
	if (q->parent != TC_H_ROOT)
		return -EOPNOTSUPP;
	switch (q->command) {
	case TC_TBF_REPLACE:
		return egr_meter(p, q->replace_params.rate.rate_bytes_ps, q->replace_params.max_size);
	case TC_TBF_DESTROY:
		return egr_meter(p, 0, 0);
	default:
		return -EOPNOTSUPP;
	}
}
