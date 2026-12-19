// SPDX-License-Identifier: GPL-2.0
/*
 * phylib drivers for the copper PHYs of the BCM5334x/BCM56150 family and their netdev glue (docs/phy.md).
 * - 0x600d85b0: 16 integrated GPHYs per unit (internal MIIM bus 0). 0x600d845b: external BCM54282 octal (bus 0).
 * - The octal top reset (once per octal, read-back) stays in bcm_hr2_ge_bringup (GPORT block init, first open).
 * - Register recipe: docs/driver-internals.md 4, 7, 12.4 (OM bcm56150_phy_init, stock phy_bcm542xx_reset_setup).
 */
#include <linux/ethtool.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/phy.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/pse-pd/pse.h>
#include <linux/rtnetlink.h>

#include "bcm-phy-lib.h"
#include "us48_cmic.h"

/* Resolved at run time with symbol_get: no load-order dependency on bcm59111. */
extern void bcm59111_pse_hold(bool hold);

#define US48_PHY_ID_GPHY	0x600d85b0
#define US48_PHY_ID_OCTAL	0x600d8450	/* live ID 0x600d845b: revision nibble masked */

#define RDB_POWER_MII_CTRL	0x02a		/* b5 SUPER_ISOLATE */
#define RDB_DSP_TAP10		0x125
#define SHD_SGMII_SLAVE		0x15		/* b0 AUTO_DETECT */
#define SHD_AUTO_DETECT_MEDIUM	0x1e		/* b5 QFSD_WITH_SYNC_STATUS */
#define ECR_LED_TRAFFIC_EN	BIT(5)		/* MII_PHY_ECR reg 0x10 */
#define EEE_CTRL_MASK		(LPI_FEATURE_EN | LPI_FEATURE_EN_DIG1000X)	/* MMD 7 0x803d b15/b14 */

static bool phy_ecd;
module_param(phy_ecd, bool, 0644);
MODULE_PARM_DESC(phy_ecd, "1 = ethtool --cable-test runs the BCM54xx ECD (exp 0x0fc0..); not yet proven on the BCM54282");
static bool pse_attach = true;
module_param(pse_attach, bool, 0444);
MODULE_PARM_DESC(pse_attach, "attach the DT port node's pses (PoE PI) to the PHY while the port is open: ethtool --show-pse/--set-pse (#155); admin-down cuts the port PoE, admin-up and module removal as in docs/poe-pse.md; pins bcm59111; default on (#155)");
static bool phy_eee;
module_param(phy_eee, bool, 0444);
MODULE_PARM_DESC(phy_eee, "1 = report EEE abilities and drive the LPI feature bits; the MAC has no LPI support yet");

static bool phy_apd = true;
module_param(phy_apd, bool, 0644);
MODULE_PARM_DESC(phy_apd, "1 (default) = auto power-down: an up port without link sleeps, wakes on line energy; applied at the next admin up (#204)");

static uint phy_dbg;
module_param(phy_dbg, uint, 0644);
MODULE_PARM_DESC(phy_dbg, "1 = log copper PHY registers + phylib state at connect, adjust_link and every 5th poll while down");

struct us48_phy_priv {
	u64 *stats;			/* shadow of the clear-on-read counters (bcm-phy-lib) */
	unsigned int polls;		/* phy_dbg: read_status calls */
	bool lane_init;			/* octal lane init done: runs once per phydev, not on every re-attach */
};

/* Read-only: BMSR twice (latched low), no RDB/shadow access. */
static void us48_phy_dump(struct phy_device *ph, const char *when)
{
	int bmcr, bmsr, bmsr2, anar, lpa, c1000, s1000, aux;

	if (!phy_dbg)
		return;
	bmcr = phy_read(ph, MII_BMCR);
	bmsr = phy_read(ph, MII_BMSR);
	bmsr2 = phy_read(ph, MII_BMSR);
	anar = phy_read(ph, MII_ADVERTISE);
	lpa = phy_read(ph, MII_LPA);
	c1000 = phy_read(ph, MII_CTRL1000);
	s1000 = phy_read(ph, MII_STAT1000);
	aux = phy_read(ph, 0x19);
	phydev_info(ph, "%s: BMCR %04x BMSR %04x/%04x ANAR %04x LPA %04x CTRL1000 %04x STAT1000 %04x AUX19 %04x | state %d link %d aneg %d speed %d dup %d susp %d sup %08lx adv %08lx\n",
		    when, bmcr & 0xffff, bmsr & 0xffff, bmsr2 & 0xffff, anar & 0xffff, lpa & 0xffff, c1000 & 0xffff,
		    s1000 & 0xffff, aux & 0xffff, ph->state, ph->link, ph->autoneg, ph->speed,
		    ph->duplex, ph->suspended, ph->supported[0], ph->advertising[0]);
}

static int us48_phy_read_status(struct phy_device *ph)
{
	struct us48_phy_priv *priv = ph->priv;
	int ret = genphy_read_status(ph);

	if (phy_dbg && !ph->link && priv->polls++ % 5 == 0)
		us48_phy_dump(ph, "poll");
	return ret;
}

/* RDB access as stock does it: enter (exp 0x0f7e <- 0), 0x1e/0x1f access, exit (RDB 0x87 <- 0x8000), docs 12.4. */
static int rdb_modify(struct phy_device *ph, u16 rdb, u16 mask, u16 set, bool force)
{
	int val, ret, exit_ret;

	phy_lock_mdio_bus(ph);
	ret = __bcm_phy_write_exp(ph, BCM54XX_EXP_REG7E, 0);
	if (!ret) {
		val = force ? 0 : __bcm_phy_read_rdb(ph, rdb);
		ret = val < 0 ? val : 0;
		if (!ret && (force || ((val & ~mask) | set) != val))
			ret = __bcm_phy_write_rdb(ph, rdb, (val & ~mask) | set);
	}
	exit_ret = __bcm_phy_write_rdb(ph, BCM54XX_RDB_REG0087, BCM54XX_ACCESS_MODE_LEGACY_EN);
	phy_unlock_mdio_bus(ph);
	return ret ?: exit_ret;
}

/*
 * BMCR PDN set/clear: unconditional write (an RMW skips it when the read is stale), then read back.
 * Wait: the PHY leaves/enters PDN within one 30 ms phy_start gap on the board; 5 x 10 ms re-reads, warn on expiry.
 */
#define PDN_RECHECKS	5
#define PDN_RECHECK_MS	10
static int us48_phy_pdn(struct phy_device *ph, bool down)
{
	int bmcr = phy_read(ph, MII_BMCR), ret, i;

	if (bmcr < 0)
		return bmcr;
	ret = phy_write(ph, MII_BMCR, down ? bmcr | BMCR_PDOWN : bmcr & ~BMCR_PDOWN);
	if (ret)
		return ret;
	for (i = 0; i < PDN_RECHECKS; i++) {
		bmcr = phy_read(ph, MII_BMCR);
		if (bmcr < 0)
			return bmcr;
		if (!!(bmcr & BMCR_PDOWN) == down)
			return 0;
		msleep(PDN_RECHECK_MS);
	}
	phydev_warn(ph, "BMCR %04x: PDN not %s after %d ms\n", bmcr, down ? "set" : "clear", PDN_RECHECKS * PDN_RECHECK_MS);
	return -EIO;
}

static int us48_phy_probe(struct phy_device *ph)
{
	struct us48_phy_priv *priv = devm_kzalloc(&ph->mdio.dev, sizeof(*priv), GFP_KERNEL);

	if (!priv)
		return -ENOMEM;
	priv->stats = devm_kcalloc(&ph->mdio.dev, bcm_phy_get_sset_count(ph), sizeof(u64), GFP_KERNEL);
	if (!priv->stats)
		return -ENOMEM;
	ph->priv = priv;
	/* Down until the netdev opens: SDK _bcm_port_probe leaves ports disabled (#133). */
	return us48_phy_pdn(ph, true);
}

/* The MAC runs full duplex only (bcm_hr2_ge_mac_up sets no HD_ENA). */
static int us48_phy_get_features(struct phy_device *ph)
{
	int ret = genphy_read_abilities(ph);

	if (ret)
		return ret;
	linkmode_clear_bit(ETHTOOL_LINK_MODE_10baseT_Half_BIT, ph->supported);
	linkmode_clear_bit(ETHTOOL_LINK_MODE_100baseT_Half_BIT, ph->supported);
	linkmode_clear_bit(ETHTOOL_LINK_MODE_1000baseT_Half_BIT, ph->supported);
	if (!phy_eee)
		linkmode_zero(ph->supported_eee);
	return 0;
}

/*
 * Octal lane init, the order of the former bcm54282_link_init (stock 0x10d116c + OM steps 2-5, driver-internals 4, 7):
 * writes before the PDN clear land with PDN set, as verified on the board.
 */
static int octal_config_init(struct phy_device *ph)
{
	struct us48_phy_priv *priv = ph->priv;
	int val, ret;

	/* master/slave stays per attach (former GB_CTRL 0x0600); the lane writes run once (a repeat per open broke links). */
	ph->master_slave_set = MASTER_SLAVE_CFG_MASTER_PREFERRED;
	if (priv->lane_init)
		return 0;
	ret = phy_write(ph, MII_BCM54XX_AUX_CTL, 0x0c00);		/* MII_AUX_CTRL = ENABLE_DSP_CLOCK | RESERVED */
	ret = ret ?: rdb_modify(ph, RDB_DSP_TAP10, 0, 0x011b, true);	/* stock + OM */
	ret = ret ?: rdb_modify(ph, RDB_POWER_MII_CTRL, BIT(5), 0, false);	/* SUPER_ISOLATE = 0 */
	val = ret ? ret : bcm_phy_read_shadow(ph, BCM54XX_SHD_MODE);	/* MODE_CTRL */
	ret = val < 0 ? val : bcm_phy_write_shadow(ph, BCM54XX_SHD_MODE, val & ~(BIT(1) | BIT(2)));	/* MODE_SEL 0 */
	ret = ret ?: us48_phy_pdn(ph, false);		/* later writes need PDN clear */
	val = ret ? ret : bcm_phy_read_shadow(ph, SHD_SGMII_SLAVE);
	ret = val < 0 ? val : bcm_phy_write_shadow(ph, SHD_SGMII_SLAVE, val | BIT(0));	/* AUTO_DETECT */
	ret = ret ?: bcm_phy_write_shadow(ph, SHD_AUTO_DETECT_MEDIUM, BIT(5));	/* whole reg: OM step 5 */
	ret = ret ?: phy_set_bits(ph, MII_BCM54XX_ECR, ECR_LED_TRAFFIC_EN);
	ret = ret ?: phy_write(ph, MII_BCM54XX_AUX_CTL, 0x4c00);	/* 0x0c00 | EXT_PKT_LEN: OM step 5 */
	/* Former GB_CTRL 0x0600: SWITCH_DEV (prefer master) is CTRL1000 b10, written by genphy_config_aneg. */
	if (!ret)
		priv->lane_init = true;
	return ret;
}

/* LPI feature before the advertisement goes out (OM EEE_803D); EEE_ADV itself is phylib's. */
static int us48_phy_config_aneg(struct phy_device *ph)
{
	int ret = 0;

	if (phy_eee)
		ret = phy_modify_mmd(ph, MDIO_MMD_AN, BRCM_CL45VEN_EEE_CONTROL, EEE_CTRL_MASK,
				     ph->eee_cfg.eee_enabled ? EEE_CTRL_MASK : 0);
	return ret < 0 ? ret : genphy_config_aneg(ph);
}

/* Admin down: BMCR PDN (RMW), the peer loses link (#133). Counters clear on power-down: keep their shadow. */
static int us48_phy_suspend(struct phy_device *ph)
{
	struct us48_phy_priv *priv = ph->priv;

	mutex_lock(&ph->lock);
	bcm_phy_update_stats_shadow(ph, priv->stats);
	mutex_unlock(&ph->lock);
	us48_phy_dump(ph, "suspend");
	return us48_phy_pdn(ph, true);
}

/* APD shadow 0x0a: on = APD_EN + single-link-pulse wake (bcm-phy-lib), off = those bits clear. */
static int us48_phy_apd(struct phy_device *ph)
{
	int val;

	if (phy_apd)
		return bcm_phy_enable_apd(ph, false);
	val = bcm_phy_read_shadow(ph, BCM54XX_SHD_APD);
	return val < 0 ? val : bcm_phy_write_shadow(ph, BCM54XX_SHD_APD, val & BCM_APD_CLR_MASK);
}

/* PDN clear + AN restart, as the bring-up value 0x1340 did (#133). */
static int us48_phy_resume(struct phy_device *ph)
{
	int ret = us48_phy_pdn(ph, false);

	us48_phy_dump(ph, "resume");
	if (!ret)
		ret = us48_phy_apd(ph);
	if (!ret && ph->autoneg == AUTONEG_ENABLE)
		ret = genphy_restart_aneg(ph);
	return ret < 0 ? ret : 0;
}

static void us48_phy_get_stats(struct phy_device *ph, struct ethtool_stats *stats, u64 *data)
{
	struct us48_phy_priv *priv = ph->priv;

	bcm_phy_get_stats(ph, priv->stats, stats, data);
}

static int us48_phy_get_tunable(struct phy_device *ph, struct ethtool_tunable *tuna, void *data)
{
	return tuna->id == ETHTOOL_PHY_DOWNSHIFT ? bcm_phy_downshift_get(ph, data) : -EOPNOTSUPP;
}

static int us48_phy_set_tunable(struct phy_device *ph, struct ethtool_tunable *tuna, const void *data)
{
	return tuna->id == ETHTOOL_PHY_DOWNSHIFT ? bcm_phy_downshift_set(ph, *(const u8 *)data) : -EOPNOTSUPP;
}

static int us48_phy_cable_start(struct phy_device *ph)
{
	return phy_ecd ? bcm_phy_cable_test_start(ph) : -EOPNOTSUPP;
}

static int us48_phy_cable_status(struct phy_device *ph, bool *finished)
{
	return phy_ecd ? bcm_phy_cable_test_get_status(ph, finished) : -EOPNOTSUPP;
}

/*
 * Loopback test mode (us48_cmic_lpbk.c): BMCR loopback at forced 1000 full. Without an earlier link phydev->duplex is
 * unknown and genphy_loopback would force half duplex (BMCR 0x4040, then 0x1040 after the restore instead of 0x1140;
 * 48-1, 2026-12-19). Both PHY types report link in loopback, so genphy_loopback's BMSR wait holds. phydev->lock is held.
 */
static int us48_phy_set_loopback(struct phy_device *ph, bool enable, int speed)
{
	if (enable)
		ph->duplex = DUPLEX_FULL;
	return genphy_loopback(ph, enable, speed);
}

/* PHY_POLL_CABLE_TEST: the cable test completes by polling also when linkscan=2 leaves phylib without a poll. */
#define US48_PHY_COMMON \
	.flags			= PHY_POLL_CABLE_TEST, \
	.probe			= us48_phy_probe, \
	.get_features		= us48_phy_get_features, \
	.config_aneg		= us48_phy_config_aneg, \
	.read_status		= us48_phy_read_status, \
	.suspend		= us48_phy_suspend, \
	.resume			= us48_phy_resume, \
	.get_sset_count		= bcm_phy_get_sset_count, \
	.get_strings		= bcm_phy_get_strings, \
	.get_stats		= us48_phy_get_stats, \
	.get_tunable		= us48_phy_get_tunable, \
	.set_tunable		= us48_phy_set_tunable, \
	.cable_test_start	= us48_phy_cable_start, \
	.cable_test_get_status	= us48_phy_cable_status, \
	.set_loopback		= us48_phy_set_loopback

static struct phy_driver us48_phy_drivers[] = {
	{
		PHY_ID_MATCH_MODEL(US48_PHY_ID_GPHY),
		.name		= "BCM56150 integrated GPHY",
		US48_PHY_COMMON,
	}, {
		PHY_ID_MATCH_MODEL(US48_PHY_ID_OCTAL),
		.name		= "BCM54282 octal GPHY",
		.config_init	= octal_config_init,
		US48_PHY_COMMON,
	},
};

int us48_phy_init(void)
{
	return phy_drivers_register(us48_phy_drivers, ARRAY_SIZE(us48_phy_drivers), THIS_MODULE);
}

void us48_phy_exit(void)
{
	phy_drivers_unregister(us48_phy_drivers, ARRAY_SIZE(us48_phy_drivers));
}

/* PHY link change (phydev->lock held): MAC speed + RX/TX follow the link; carrier is phylib's. */
static void us48_adjust_link(struct net_device *nd)
{
	struct us48_port *p = netdev_priv(nd);
	struct phy_device *ph = nd->phydev;
	struct bcm_cmic_unit cu = p->u->cu;
	struct bcm_hr2_ge ge = us48_ge_of(p);

	mutex_lock(&p->u->link_lock);
	if (ph->link) {
		phy_get_pause(ph, &ge.tx_pause, &ge.rx_pause);
		bcm_hr2_ge_mac_up(&cu, &ge, ph->speed);
		WRITE_ONCE(p->speed, ph->speed);
	} else {
		bcm_hr2_ge_mac_down(&cu, &ge);
	}
	mutex_unlock(&p->u->link_lock);
	us48_phy_dump(ph, "adjust_link");
	netdev_info(nd, "link %s%s\n", ph->link ? "up" : "down",
		    !ph->link ? "" : ph->speed == SPEED_1000 ? " 1000M" : ph->speed == SPEED_100 ? " 100M" : " 10M");
}

/* #155: ethnl finds the PSE through the attached PHY (netdev->phydev), so the control lives exactly as long as the attachment. */
static void us48_pse_get(struct us48_port *p, struct phy_device *ph)
{
	struct pse_control_config cfg = { .c33_admin_control = ETHTOOL_C33_PSE_ADMIN_STATE_ENABLED };
	struct netlink_ext_ack extack = {};
	struct fwnode_handle *fw;
	struct pse_control *psec;
	int ret;

	if (!pse_attach || ph->psec)
		return;
	fw = us48_port_node(p->u, p->cfg->front);
	if (!fw)
		return;
	if (!fwnode_property_present(fw, "pses")) {
		fwnode_handle_put(fw);
		return;
	}
	psec = of_pse_control_get(to_of_node(fw), ph);
	fwnode_handle_put(fw);
	if (IS_ERR(psec)) {
		netdev_dbg(p->ndev, "no PSE control yet (%pe): retried by pse_rescan / the next open\n", psec);
		return;
	}
	ph->psec = psec;
	if (!us48_poe_restore(&p->poe))
		return;
	ret = pse_ethtool_set_config(psec, &extack, &cfg);
	if (ret)
		netdev_warn(p->ndev, "PoE restore after admin-up failed: %d\n", ret);
}

/* S15us48-poe writes 1 after bcm59111 loads: ports opened earlier at boot get their PSE control without a link bounce. */
static int us48_pse_rescan_set(const char *val, const struct kernel_param *kp)
{
	struct net_device *nd;

	rtnl_lock();
	for_each_netdev(&init_net, nd) {
		struct phy_device *ph = us48_is_port(nd) ? nd->phydev : NULL;

		if (ph)
			us48_pse_get(netdev_priv(nd), ph);
	}
	rtnl_unlock();
	return 0;
}

static const struct kernel_param_ops pse_rescan_ops = { .set = us48_pse_rescan_set };
module_param_cb(pse_rescan, &pse_rescan_ops, NULL, 0200);

/* Admin-down releases the control (the PSE core disables an enabled PI); module removal holds the disable. */
static void us48_pse_put(struct us48_port *p, struct phy_device *ph)
{
	struct ethtool_pse_control_status st = {};
	struct netlink_ext_ack extack = {};
	void (*hold)(bool) = NULL;
	bool removing = us48_poe_hold_on_put(READ_ONCE(p->u->removing));

	if (!ph->psec)
		return;
	if (removing) {
		hold = symbol_get(bcm59111_pse_hold);
		if (hold)
			hold(true);
		else
			netdev_warn(p->ndev, "bcm59111_pse_hold missing: PoE may be cut on removal\n");
	} else {
		/* get_status can fail on later fields (class of an unpowered port); the admin state is filled first */
		pse_ethtool_get_status(ph->psec, &extack, &st);
		if (st.c33_admin_state <= ETHTOOL_C33_PSE_ADMIN_STATE_UNKNOWN) {
			netdev_warn(p->ndev, "PoE admin state unreadable at stop: not restored at the next open\n");
			p->poe.valid = false;
		} else {
			us48_poe_stop(&p->poe, st.c33_admin_state == ETHTOOL_C33_PSE_ADMIN_STATE_ENABLED);
		}
	}
	pse_control_put(ph->psec);
	ph->psec = NULL;
	if (hold) {
		hold(false);
		symbol_put(bcm59111_pse_hold);
	}
}

/* ndo_open (re-attached on every open, detached in ndo_stop), no driver lock held (phydev->lock is taken before link_lock by adjust_link). */
int us48_phy_connect(struct us48_port *p)
{
	struct phy_device *ph = us48_port_phy(p);
	int ret;

	if (p->ndev->phydev)
		return 0;
	if (!ph) {
		netdev_err(p->ndev, "no PHY at MIIM %s0 address %#x\n", p->cfg->external_phy ? "ext" : "int", p->cfg->phy);
		return -ENODEV;
	}
	ph->irq = us48_ls_nopoll(p->u) ? PHY_MAC_INTERRUPT : PHY_POLL;
	ret = phy_connect_direct(p->ndev, ph, us48_adjust_link,
				 p->cfg->external_phy ? PHY_INTERFACE_MODE_QSGMII : PHY_INTERFACE_MODE_INTERNAL);
	if (ret) {
		netdev_err(p->ndev, "phy_connect_direct failed (%d)\n", ret);
	} else {
		linkmode_set_pause(ph->advertising, p->pause_tx, p->pause_rx);	/* phy_start's AN sends it */
		us48_pse_get(p, ph);
		us48_ls_port_add(p);
		us48_phy_dump(ph, "connect");
	}
	return ret;
}

void us48_phy_start(struct us48_port *p)
{
	if (p->ndev->phydev) {
		phy_start(p->ndev->phydev);
		us48_phy_dump(p->ndev->phydev, "started");
	}
}

void us48_phy_disconnect(struct us48_port *p)
{
	if (p->ndev->phydev) {
		us48_ls_port_del(p);
		us48_pse_put(p, p->ndev->phydev);
		phy_disconnect(p->ndev->phydev);
	}
}

/* ndo_stop: link down + BMCR PDN inside phy_stop (HALTED), then detach: an attached PHY pins this module (drv_owner). */
void us48_phy_stop(struct us48_port *p)
{
	if (p->ndev->phydev) {
		phy_stop(p->ndev->phydev);
		us48_phy_disconnect(p);
	}
}

/* Never-opened ports of a re-powered octal (us48_cmic_pwr.c): no phydev attached, BMCR only. */
int us48_copper_power(struct us48_port *p, bool on)
{
	struct phy_device *ph = us48_port_phy(p);
	int ret;

	if (!ph)
		return -ENODEV;
	ret = us48_phy_pdn(ph, !on);
	if (ret < 0)
		netdev_warn(p->ndev, "PHY power %s failed: %d\n", on ? "up" : "down", ret);
	return ret < 0 ? ret : 0;
}

/* Settings of a never-opened port come from the unattached phydev (down, speed unknown). */
static int us48_get_ksettings(struct net_device *nd, struct ethtool_link_ksettings *k)
{
	struct phy_device *ph = nd->phydev ?: us48_port_phy(netdev_priv(nd));

	if (!ph)
		return -ENODEV;
	phy_ethtool_ksettings_get(ph, k);
	return 0;
}

static int us48_get_eee(struct net_device *nd, struct ethtool_keee *e)
{
	return nd->phydev ? phy_ethtool_get_eee(nd->phydev, e) : -ENODEV;
}

static int us48_set_eee(struct net_device *nd, struct ethtool_keee *e)
{
	return nd->phydev ? phy_ethtool_set_eee(nd->phydev, e) : -ENODEV;
}

static void us48_get_pause(struct net_device *nd, struct ethtool_pauseparam *pp)
{
	struct us48_port *p = netdev_priv(nd);

	pp->autoneg = AUTONEG_ENABLE;
	pp->rx_pause = p->pause_rx;
	pp->tx_pause = p->pause_tx;
}

/* Pause is negotiated only (ponytail: no forced pause, add when a peer without AN needs it); adjust_link sets the MAC. */
static int us48_set_pause(struct net_device *nd, struct ethtool_pauseparam *pp)
{
	struct us48_port *p = netdev_priv(nd);

	if (!pp->autoneg)
		return -EOPNOTSUPP;
	p->pause_rx = pp->rx_pause;
	p->pause_tx = pp->tx_pause;
	if (nd->phydev)
		phy_set_asym_pause(nd->phydev, pp->rx_pause, pp->tx_pause);	/* AN restart when it changed */
	return 0;
}

static const struct ethtool_ops us48_copper_ethtool_ops = {
	.get_link		= ethtool_op_get_link,
	.get_link_ksettings	= us48_get_ksettings,
	.set_link_ksettings	= phy_ethtool_set_link_ksettings,
	.nway_reset		= phy_ethtool_nway_reset,
	.get_pauseparam		= us48_get_pause,
	.set_pauseparam		= us48_set_pause,
	.get_eee		= us48_get_eee,
	.set_eee		= us48_set_eee,
	US48_ETHTOOL_STATS_OPS,
};

void us48_phy_netdev_init(struct net_device *nd)
{
	nd->ethtool_ops = &us48_copper_ethtool_ops;
}
