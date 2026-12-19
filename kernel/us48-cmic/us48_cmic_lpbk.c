// SPDX-License-Identifier: GPL-2.0
/*
 * Loopback test mode per port, for the diagnose tool (UnifiFW docs/DIAGNOSE_TOOL.md 5.2): frames the CPU sends on the
 * port come back on it without a cable, and the MAC MIB (ethtool -S) shows whether all of them did. Off by default,
 * only on `echo 1 > /sys/class/net/<port>/loopback_test`; RAM state only, nothing survives a restart.
 *
 * Copper: PHY loopback at forced 1000 full (phy_loopback; phylib reports the link up and holds it while loopback is on,
 * so adjust_link keeps the MAC on and the carrier up). The loop is in the PHY: MAC -> QSGMII -> PHY -> back, the path
 * that failed on BOARD-1. xe: local PCS loopback of the TSC lane (MAIN0_LOOPBACK_CONTROL 0x9009, LOCAL_PCS_LOOPBACK
 * bit 4 + lane, shared by the 4 lanes: masked RMW at AER 0); phylink stops, the driver holds the MAC link and carrier.
 * Both: SP_TREE 0 for the port while the test runs (us48_sw_lpbk_sync), so looped frames do not reach other ports.
 * Measured on 48-1, 2026-12-19 (ge2, ge18, xe51, xe52): rx = tx, 0 errors, restore exact. driver-internals.md.
 */
#include <linux/netdevice.h>
#include <linux/phy.h>
#include <linux/phylink.h>
#include <linux/rtnetlink.h>

#include "us48_cmic.h"

#define TSC_AER			0xffde
#define TSC_LOOPBACK_CTRL	0x9009		/* MAIN0_LOOPBACK_CONTROL */

static int lpbk_pcs(struct us48_port *p, bool on)
{
	struct us48_cmic *u = p->u;
	u16 bit = BIT(4 + p->cfg->lane), v = 0;
	int ret;

	mutex_lock(&u->mdio);
	ret = us48_tsc_wr(u, TSC_AER, 0) ?: us48_tsc_rd(u, TSC_LOOPBACK_CTRL, &v) ?:
	      us48_tsc_wr(u, TSC_LOOPBACK_CTRL, on ? v | bit : v & ~bit);
	mutex_unlock(&u->mdio);
	netdev_info(p->ndev, "loopback test: TSC 0x9009 %04x -> %04x: %d\n", v, on ? v | bit : v & ~bit, ret);
	return ret;
}

/* rtnl held. Enabling needs the port up; disabling also runs from ndo_stop, where netif_running is already false. */
int us48_lpbk_set(struct us48_port *p, bool on)
{
	struct phy_device *ph = p->ndev->phydev;
	int ret = 0;

	ASSERT_RTNL();
	if (on == p->lpbk)
		return 0;
	if (on && !netif_running(p->ndev))
		return -ENETDOWN;
	if (p->cfg->copper ? !ph : !p->pl)
		return -ENODEV;
	if (on) {
		p->lpbk = true;
		ret = us48_sw_lpbk_sync(p);
		if (!ret && p->cfg->copper) {
			ret = phy_loopback(ph, true, SPEED_1000);
		} else if (!ret) {
			phylink_stop(p->pl);
			ret = lpbk_pcs(p, true);
			if (ret) {
				phylink_start(p->pl);
			} else {
				us48_xe_mac_link(p, true);
				netif_carrier_on(p->ndev);
			}
		}
		if (ret) {
			p->lpbk = false;
			us48_sw_lpbk_sync(p);
		}
	} else {
		if (p->cfg->copper) {
			ret = phy_loopback(ph, false, 0);
		} else {
			netif_carrier_off(p->ndev);
			us48_xe_mac_link(p, false);
			ret = lpbk_pcs(p, false);
			phylink_start(p->pl);	/* also from ndo_stop, which stops phylink right after */
		}
		p->lpbk = false;
		ret = us48_sw_lpbk_sync(p) ?: ret;
	}
	netdev_info(p->ndev, "loopback test %s: %d\n", on ? "on" : "off", ret);
	return ret;
}

static ssize_t loopback_test_show(struct device *d, struct device_attribute *attr, char *buf)
{
	struct us48_port *p = netdev_priv(to_net_dev(d));

	return sysfs_emit(buf, "%d\n", READ_ONCE(p->lpbk));
}

static ssize_t loopback_test_store(struct device *d, struct device_attribute *attr, const char *buf, size_t len)
{
	struct us48_port *p = netdev_priv(to_net_dev(d));
	bool on;
	int ret = kstrtobool(buf, &on);

	if (ret)
		return ret;
	if (!rtnl_trylock())
		return restart_syscall();
	ret = us48_lpbk_set(p, on);
	rtnl_unlock();
	return ret ?: len;
}

DEVICE_ATTR_RW(loopback_test);
