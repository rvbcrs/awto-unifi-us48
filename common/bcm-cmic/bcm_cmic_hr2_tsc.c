// SPDX-License-Identifier: GPL-2.0
/*
 * Unit 1 TSC0 bring-up for xe49/xe50 (lanes 0/2, 10G SFI) after a chip reset: stage 0, microcode download, stage 2,
 * speed set (stage 3). Same steps + order as Linux us48_tsc_init (us48_tsc_fw.c), 10G only. docs/driver-internals.md 9.
 */
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/printk.h>
#include "bcm_cmic.h"
#include "bcm_cmic_tsc.h"

#define MIIM_TSC0_C45		(BIT(25) | 1 << 22 | BIT(21) | 2 << 16)	/* internal bus 1, clause 45, TSC0 = phy 2 */
#define CMIC_RATE_ADJUST_INT	0x11004
#define TSC_MDC_DIV		6	/* Linux tsc_mdc_div (#108); cold init leaves 40 */
/* C45 = 2 frames x 64 bits at 135 MHz / 12 = 11.4 us; Linux bound kept (bcm_cmic_miim.c). Expiry = log + -ETIMEDOUT. */
#define MIIM_WAIT_US		65

#define TSC_AER			0xffde
#define TSC_COMMAND		0xffc2
#define TSC_COMMAND2		0xffca
#define TSC_RAMWORD		0xffc0
#define TSC_ADDRESS		0xffc1
#define TSC_WRDATA		0xffc3
#define TSC_DLSTAT		0xffc5
#define TSC_CRC_REG		0xf015
#define TSC_VERSION_REG		0xf010
#define UC_MBOX			0xffc8
#define UC_CTRL_REG		0xc20e
#define DSC_DIAG_CTRL0_REG	0xc20d
/* OM limits as Linux (bcmi_tsc_xgxs_firmware_set.c / drv.c), 1 ms poll steps; expiry logs op + limit and aborts */
#define DL_INIT_MS		200
#define CRC_CALC_MS		100
#define PLL_LOCK_MS		52	/* per sequencer run: measured lock x 1.25, expiry restarts the run (#235) */
#define PLL_TRIES		3	/* sequencer runs per PLL lock: first + 2 restarts (#235) */
#define TSC_SETUP_START_SEQ	BIT(7)
#define UC_READY_MS		130
#define UC_MBOX_US		10000	/* Linux first-run bound, not measured */
#define RX_LOCK_MS		1000	/* RX adaptation: no OM bound; Linux us48_tsc_rx_restart first-run backstop */
#define STAGE0_LANE_MASK	0x5
#define NLANES			4

static const u8 xe_lanes[] = { 0, 2 };	/* xe49, xe50 (hwdb ports.toml: no lane polarity flip) */

static int miim(struct bcm_cmic_unit *u, u32 reg, u32 param, u32 start)
{
	u32 st = 0;
	int i;

	writel(0, u->base + BCM_CMIC_MIIM_CTRL);
	writel(param, u->base + BCM_CMIC_MIIM_PARAM);
	writel(reg, u->base + BCM_CMIC_MIIM_ADDR);	/* devad << 16 | reg */
	writel(start, u->base + BCM_CMIC_MIIM_CTRL);
	for (i = 0; i < MIIM_WAIT_US; i++) {
		st = readl(u->base + BCM_CMIC_MIIM_STAT);
		if (st & BIT(0))
			break;
		udelay(1);
	}
	if (!(st & BIT(0))) {
		writel(0, u->base + BCM_CMIC_MIIM_CTRL);
		pr_err("bcm-cmic: tsc %s %05x: no OPN_DONE in %u us\n", start == BIT(1) ? "read" : "write", reg, MIIM_WAIT_US);
		return -ETIMEDOUT;
	}
	return 0;
}

static int tsc_wr(struct bcm_cmic_unit *u, u32 reg, u16 val)
{
	int ret = miim(u, reg, MIIM_TSC0_C45 | val, BIT(0));

	writel(0, u->base + BCM_CMIC_MIIM_CTRL);
	return ret;
}

static int tsc_rd(struct bcm_cmic_unit *u, u32 reg, u16 *val)
{
	int ret = miim(u, reg, MIIM_TSC0_C45, BIT(1));

	if (!ret)
		*val = readl(u->base + BCM_CMIC_MIIM_RDATA) & 0xffff;
	writel(0, u->base + BCM_CMIC_MIIM_CTRL);
	return ret;
}

/* Datasheet-less delays: OM value - 10 % */
static void tsc_delay(unsigned int us)
{
	udelay(us * 9 / 10);
}

static int rmw(struct bcm_cmic_unit *u, u8 aer, u32 reg, u16 mask, u16 val)
{
	u16 v = 0;

	if (tsc_wr(u, TSC_AER, aer) || (mask != 0xffff && tsc_rd(u, reg, &v)))
		return -EIO;
	return tsc_wr(u, reg, (v & ~mask) | val);
}

static int step_rmw(struct bcm_cmic_unit *u, const struct tsc_step *s, u8 lane)
{
	u32 reg = s->devad << 16 | s->reg;
	int l, ret = 0;

	switch (s->scope) {
	case TSC_ALL:
		for (l = 0; !ret && l < NLANES; l++)
			ret = rmw(u, l, reg, s->mask, s->val);
		return ret;
	case TSC_SHARED:
		return rmw(u, 0, reg, s->mask, s->val);
	case TSC_PAIR:
		return rmw(u, lane & ~1, reg, s->mask, s->val);
	default:
		return rmw(u, lane, reg, s->mask, s->val);
	}
}

static int poll(struct bcm_cmic_unit *u, u16 reg, u16 mask, unsigned int limit_ms, const char *what)
{
	unsigned int i;
	u16 v = 0;

	if (tsc_wr(u, TSC_AER, 0))
		return -EIO;
	for (i = 0; i < limit_ms; i++) {
		if (tsc_rd(u, reg, &v))
			return -EIO;
		if (v & mask)
			return 0;
		tsc_delay(1000);
	}
	pr_err("bcm-cmic: tsc %s: reg %04x = %04x after %u ms (limit)\n", what, reg, v, limit_ms);
	return -ETIMEDOUT;
}

/* PLL calibration can end without PLLSEQPASS (#235): restart the sequencer (OM order: 0, 1 ms, 1), poll again. */
static int pll_lock(struct bcm_cmic_unit *u)
{
	int try, i;
	u16 v = 0;

	for (try = 0; try < PLL_TRIES; try++) {
		if (try) {
			pr_warn("bcm-cmic: tsc PLL lock: reg %04x = %04x, restarting the sequencer (try %d of %d)\n",
				TSC_PLLSTAT_REG, v, try + 1, PLL_TRIES);
			if (rmw(u, 0, TSC_SETUP_REG, TSC_SETUP_START_SEQ, 0))
				return -EIO;
			tsc_delay(1000);
			if (rmw(u, 0, TSC_SETUP_REG, TSC_SETUP_START_SEQ, TSC_SETUP_START_SEQ))
				return -EIO;
		}
		if (tsc_wr(u, TSC_AER, 0))
			return -EIO;
		for (i = 0; i < PLL_LOCK_MS; i++) {
			if (tsc_rd(u, TSC_PLLSTAT_REG, &v))
				return -EIO;
			if (v & TSC_PLLSTAT_PASS)
				return 0;
			tsc_delay(1000);
		}
	}
	pr_err("bcm-cmic: tsc PLL lock: reg %04x = %04x after %d tries (limit %u ms each)\n", TSC_PLLSTAT_REG, v,
	       PLL_TRIES, PLL_LOCK_MS);
	return -ETIMEDOUT;
}

/* uC mailbox proxy write of one RAM word (Linux us48_tsc_uc_ram_wr, driver-internals 13.3b). */
static int uc_ram_wr(struct bcm_cmic_unit *u, u8 lane, u16 ram, u16 data)
{
	unsigned int us;
	u16 v = 0;

	if (tsc_wr(u, TSC_AER, 0) || tsc_wr(u, UC_MBOX, 0) || tsc_wr(u, TSC_RAMWORD, ram) || tsc_wr(u, TSC_ADDRESS, lane) ||
	    tsc_wr(u, TSC_WRDATA, data) || tsc_wr(u, UC_MBOX, 0x0019))	/* REQ | WR | RAM */
		return -EIO;
	for (us = 0; us < UC_MBOX_US; us += 100) {
		if (tsc_rd(u, UC_MBOX, &v))
			return -EIO;
		if (v & BIT(15))
			break;
		udelay(100);
	}
	tsc_wr(u, UC_MBOX, 0);
	if (!(v & BIT(15))) {
		pr_err("bcm-cmic: tsc uC mailbox ram %04x lane %u: no done in %u us (mailbox %04x)\n", ram, lane, UC_MBOX_US, v);
		return -ETIMEDOUT;
	}
	return 0;
}

/* Graceful uC stop (0) / resume (2) of one lane (Linux tsc_uc_cmd, OM _tsc_uc_cmd_seq). */
static int uc_cmd(struct bcm_cmic_unit *u, u8 lane, u8 cmd)
{
	unsigned int ms;
	u16 v = 0;

	if (tsc_wr(u, TSC_AER, lane) || tsc_rd(u, DSC_DIAG_CTRL0_REG, &v))
		return -EIO;
	if (v & BIT(0))		/* DIAGNOSTICS_EN: OM skips */
		return 0;
	for (ms = 0; ms < UC_READY_MS; ms++) {
		if (tsc_rd(u, UC_CTRL_REG, &v))
			return -EIO;
		if (v & BIT(7))
			break;
		tsc_delay(1000);
	}
	if (!(v & BIT(7))) {
		pr_err("bcm-cmic: tsc uC cmd %u lane %u: UC_CTRL %04x not ready in %u ms\n", cmd, lane, v, UC_READY_MS);
		return -ETIMEDOUT;
	}
	if (tsc_wr(u, UC_CTRL_REG, v & ~(BIT(7) | BIT(6) | GENMASK(5, 4))) || tsc_wr(u, UC_CTRL_REG, cmd << 8 | 1))
		return -EIO;
	tsc_delay(1000);
	return 0;
}

/* bcmi_tsc_xgxs_firmware_set: init RAM, image as LE 16-bit words (padded to 16 B), check, start the 8051. */
static int download(struct bcm_cmic_unit *u, const u8 *fw, size_t len)
{
	size_t n = ALIGN(len, 16), i;
	u16 v = 0;
	int ret;

	ret = tsc_wr(u, TSC_AER, 0) ?: tsc_wr(u, TSC_COMMAND, BIT(15)) ?:	/* INIT */
	      poll(u, TSC_DLSTAT, BIT(15), DL_INIT_MS, "RAM init");
	ret = ret ?: tsc_rd(u, TSC_COMMAND2, &v) ?: tsc_wr(u, TSC_COMMAND2, v | 0xf) ?:	/* TMR_EN */
	      tsc_wr(u, TSC_RAMWORD, n - 1) ?: tsc_wr(u, TSC_ADDRESS, 0) ?: tsc_wr(u, TSC_COMMAND, BIT(3) | BIT(0));
	for (i = 0; !ret && i < n; i += 2)
		ret = tsc_wr(u, TSC_WRDATA, (i < len ? fw[i] : 0) | (i + 1 < len ? fw[i + 1] << 8 : 0));
	ret = ret ?: tsc_wr(u, TSC_COMMAND, BIT(1)) ?: tsc_rd(u, TSC_DLSTAT, &v);	/* STOP */
	if (ret)
		return ret;
	if (v & (BIT(0) | BIT(1))) {
		pr_err("bcm-cmic: tsc download: DOWNLOAD_STATUS %04x (ERR0/ERR1)\n", v);
		return -EIO;
	}
	return tsc_wr(u, TSC_CRC_REG, 0) ?: tsc_wr(u, TSC_COMMAND, BIT(4));	/* CRC calc on, UC_RESET_N */
}

static int run(struct bcm_cmic_unit *u, const struct tsc_step *st, int n, u8 lane, u8 lane_mask, const u8 *fw, size_t len)
{
	u16 m, v = 0;
	int i, ret = 0;

	for (i = 0; !ret && i < n; i++) {
		switch (st[i].op) {
		case TSC_RMW:
			ret = step_rmw(u, &st[i], lane);
			break;
		case TSC_DELAY:
			tsc_delay(st[i].val);
			break;
		case TSC_LANE_RESET:
			m = lane_mask << TSC_RESET_RX_SHIFT | lane_mask << TSC_RESET_TX_SHIFT;
			ret = rmw(u, 0, TSC_RESET_REG, m, st[i].val ? m : 0);
			break;
		case TSC_UC_CMD:
			ret = uc_cmd(u, lane, st[i].val);
			break;
		case TSC_UC_RX:
			ret = uc_ram_wr(u, lane, 0x04d0 + 0x100 * lane, st[i].val ? 0x0e00 : 0x0d00);
			break;
		case TSC_FW:
			ret = download(u, fw, len);
			break;
		case TSC_PLL:
			ret = pll_lock(u);
			break;
		case TSC_CRC:
			ret = poll(u, TSC_CRC_REG, 0xffff, CRC_CALC_MS, "ucode CRC") ?:
			      tsc_rd(u, TSC_CRC_REG, &m) ?: tsc_rd(u, TSC_VERSION_REG, &v);
			if (!ret && (v != TSC_FW_VERSION || m != TSC_FW_CRC))
				pr_err("bcm-cmic: tsc ucode version %04x CRC %04x, expected %04x %04x\n", v, m,
				       TSC_FW_VERSION, TSC_FW_CRC);
			break;
		}
		if (ret)
			pr_err("bcm-cmic: tsc step %d (op %d reg %04x) failed: %d\n", i, st[i].op, st[i].reg, ret);
	}
	return ret;
}

int bcm_hr2_u1_tsc_init(struct bcm_cmic_unit *u, const u8 *fw, size_t len)
{
	int i, ret;

	writel(1 << 16 | TSC_MDC_DIV, u->base + CMIC_RATE_ADJUST_INT);
	/* PhyConfig_Mode: 4 x 1-lane ports (PORT_MODE_SEL 0, SINGLE_PORT_MODE 0) */
	ret = rmw(u, 0, TSC_SETUP_REG, TSC_SETUP_MODE_MASK | BIT(3), 0) ?:
	      run(u, tsc_stage0, ARRAY_SIZE(tsc_stage0), 0, STAGE0_LANE_MASK, fw, len);
	for (i = 0; !ret && i < ARRAY_SIZE(xe_lanes); i++) {
		ret = run(u, tsc_stage2, ARRAY_SIZE(tsc_stage2), xe_lanes[i], BIT(xe_lanes[i]), fw, len) ?:
		      run(u, tsc_stage3, ARRAY_SIZE(tsc_stage3), xe_lanes[i], BIT(xe_lanes[i]), fw, len);
	}
	return ret;
}

/* PCS link (RX_X4 PCS live status b1) of one lane. */
bool bcm_hr2_u1_tsc_link(struct bcm_cmic_unit *u, u8 lane)
{
	u16 v = 0;

	return !tsc_wr(u, TSC_AER, lane) && !tsc_rd(u, 0xc154, &v) && (v & BIT(1));
}

/*
 * RX restart once after the first link up (Linux us48_tsc_rx_restart, #87): without it the DFE keeps the pre-link
 * adaptation and xe1 RX takes FCS errors (#213). Returns ms to PMD lock + PCS link, or -ETIMEDOUT.
 */
int bcm_hr2_u1_tsc_rx_restart(struct bcm_cmic_unit *u, u8 lane)
{
	u16 ram = 0x04d0 + 0x100 * lane, pmd = 0, pcs = 0;
	unsigned int ms;
	int ret;

	ret = rmw(u, lane, 0xc138, BIT(2) | BIT(1), 0) ?: uc_ram_wr(u, lane, ram, 0x0d00) ?:	/* uC lane stop */
	      rmw(u, lane, 0xc137, BIT(0), 0) ?: rmw(u, lane, 0xc21e, 0, BIT(15)) ?:		/* RSTB_LANE 0, RXSEQSTART */
	      uc_ram_wr(u, lane, ram, 0x0e00);						/* uC lane start */
	if (ret)
		return ret;
	for (ms = 0; ms < RX_LOCK_MS; ms += 10) {
		if (!tsc_wr(u, TSC_AER, lane) && !tsc_rd(u, 0xc150, &pmd) && !tsc_rd(u, 0xc154, &pcs) &&
		    (pmd & BIT(3)) && (pcs & BIT(1)))
			return ms;
		mdelay(10);
	}
	pr_err("bcm-cmic: tsc lane %u: no RX lock in %u ms after restart (PMD %04x PCS %04x)\n", lane, RX_LOCK_MS, pmd, pcs);
	return -ETIMEDOUT;
}
