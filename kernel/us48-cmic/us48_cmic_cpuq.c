// SPDX-License-Identifier: GPL-2.0
/*
 * CPU protection (docs/cpu-protect.md, #241): the CPU port drains its 8 queues in strict priority and queue 0 has a
 * packets/s cap. Queue = int pri (CPU_COS_MAP): floods stay 0; FP system slice sets 6 (own MACs), 7 (link-local).
 * Registers regdb MMU (blk 12); shaper sequence SDK hurricane2/cosq.c _bcm_hr2_cosq_port_packet_bandwidth_set.
 */
#include <linux/kernel.h>
#include <linux/module.h>

#include "us48_cmic.h"
#include "bcm_cmic.h"

#define BLK_MMU			12
#define XQCOSARBSEL(port)	(0x13200 + (port))		/* COSARB 0:2: 0 strict (SDK hurricane/cosq.c), 2 WRR */
#define PKTMAXBUCKETCONFIG(c)	(0x2130400 + ((c) << 8))	/* CPU port only: PKT_MAX_REFRESH 12:20 pps, THD_SEL 0:12 */
#define PKTMAXBUCKET(c)		(0x2130d00 + ((c) << 8))
#define PKTSHAPECONFIG		0x2130100			/* ENABLE 0 */
#define PKT_REFRESH_MAX		0xfffff
#define FLOOD_COS		0
#define FLOOD_BURST		RX_RING		/* packets: a longer burst overruns the RX ring anyway */

static unsigned int cpu_flood_pps = 4000;

static int wreg(struct us48_cmic *u, u32 addr, u32 v)
{
	return us48_sbus(u, BCM_SCHAN_WRITE_REG, BLK_MMU, addr, &v, 1);
}

static int cpuq_apply(struct us48_cmic *u, void *arg)
{
	u32 pps = min(cpu_flood_pps, (u32)PKT_REFRESH_MAX);
	int ret;

	/* SDK order: config 0, bucket 0, new config, shaper enable */
	ret = wreg(u, XQCOSARBSEL(0), 0);
	ret = ret ?: wreg(u, PKTMAXBUCKETCONFIG(FLOOD_COS), 0);
	ret = ret ?: wreg(u, PKTMAXBUCKET(FLOOD_COS), 0);
	ret = ret ?: wreg(u, PKTMAXBUCKETCONFIG(FLOOD_COS), pps ? pps << 12 | FLOOD_BURST : 0);
	ret = ret ?: wreg(u, PKTSHAPECONFIG, 1);
	if (ret)
		dev_warn(u->dev, "cpu protect: MMU write failed (%d)\n", ret);
	else
		dev_info(u->dev, "cpu protect: CPU port strict priority, queue %d cap %s%u pps burst %u\n", FLOOD_COS,
			 pps ? "" : "off ", pps, pps ? FLOOD_BURST : 0);
	return ret;
}

void us48_cpuq_unit_init(struct us48_cmic *u)
{
	int ret = us48_fp_sys_init(u);

	if (ret)
		dev_warn(u->dev, "cpu protect: FP system rules not written (%d): host traffic shares queue 0\n", ret);
	cpuq_apply(u, NULL);
}

static int cpu_flood_pps_set(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_uint(val, kp);

	return ret ?: us48_for_each_unit(cpuq_apply, NULL);
}

static const struct kernel_param_ops cpu_flood_pps_ops = { .set = cpu_flood_pps_set, .get = param_get_uint };
module_param_cb(cpu_flood_pps, &cpu_flood_pps_ops, &cpu_flood_pps, 0644);
MODULE_PARM_DESC(cpu_flood_pps, "CPU queue 0 (floods) cap, packets/s; 0 = no cap (docs/cpu-protect.md)");
