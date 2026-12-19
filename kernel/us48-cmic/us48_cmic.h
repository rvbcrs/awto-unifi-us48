/* SPDX-License-Identifier: GPL-2.0 */
/* Shared by us48_cmic.ko (core + unit 0) and us48_cmic_xe.ko (unit 1 PCI front-end, loadable on its own). */
#ifndef US48_CMIC_H
#define US48_CMIC_H

#include <linux/bits.h>
#include <linux/hrtimer.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/phylink.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "bcm_cmic.h"
#include "us48_cmic_poe.h"

#define CMIC_BAR		2
#define DMA_CTRL(ch)		(0x31140 + 4 * (ch))
#define  DMA_DIR_TX		BIT(0)
#define  DMA_EN			BIT(1)
#define  DMA_ABORT		BIT(2)
#define  DMA_ENDIAN		(BIT(4) | BIT(5))
#define DMA_STAT		0x31150
#define  DMA_ACTIVE(ch)		BIT(8 + (ch))
#define DMA_DESC(ch)		(0x31158 + 4 * (ch))
#define COS_CTRL_RX_0(ch)	(0x31168 + 8 * (ch))
#define COS_CTRL_RX_1(ch)	(0x3116c + 8 * (ch))
#define DMA_STAT_CLR		0x311a4
#define MIIM_PARAM		0x31080
#define MIIM_READ_DATA		0x31084
#define MIIM_ADDRESS		0x31088
#define MIIM_CTRL		0x3108c
#define MIIM_STAT		0x31090
/* Internal bus 1, clause 45 (INTERNAL_SEL b25, BUS_ID [24:22], C45 b21). TSC0 answers at 1-4, TSC1 (HiGig) at 5-8 (#57). */
#define MIIM_TSC_C45		(BIT(25) | 1 << 22 | BIT(21))
#define TSC0_PHY		2
#define TSC1_PHY		5
/* C45 op = address + data frame, 2 x 26 us at MDC 2.5 MHz (section 13); 1.25x. Expiry logged. */
#define MIIM_TIMEOUT_US		65
/* Abort completes after one in-flight descriptor (tens of us); 10 ms backstop, logged on expiry. */
#define ABORT_TIMEOUT_US	10000
/* Unit 1 (PCIe, no IRQ route yet, #170): poll every 1 ms; NAPI drains the ring. Unit 0 uses the DMA interrupts. */
#define POLL_NS			(1000 * 1000)
/* IRQ mode backstop kick: a stalled RX ring raises no interrupt (#209); 100 ms bounds the outage, ~0 CPU */
#define KICK_NS			(100 * 1000 * 1000)
/* Copper carrier once a second: a link change needs no faster reaction. xe ports: phylink's 1 s PCS poll. */

#define TX_CH			0
#define RX_CH			1
#define BUF_SZ			2048
#define RX_RING			256	/* 1 ms poll x 83 frames/ms at 1G line rate = 83 min */
#define TX_RING			64	/* frames in flight; power of 2 (index mask) */
#define SKB_POOL		128	/* preallocated RX skbs, refilled from process context */
#define SKB_POOL_LEN		1600	/* data bytes per pooled skb: fits a 2 KiB slab with headroom + shinfo */
#define DCB_W1_CHAIN		BIT(16)
#define DCB_W1_RELOAD		BIT(18)
#define DCB_W1_SG		BIT(17)
#define DCB_W1_HG		BIT(19)
#define DCB_W1_STAT		BIT(20)
#define DCB_W15_DONE		BIT(31)
#define DCB_W15_ERR		BIT(18)

#define BLK_XLPORT		5
#define BLK_IPIPE		10
#define BLK_EPIPE		11
#define EPC_LINK_BMAP_64	0x46002700
#define PORT_TAB(p)		(0x04000000 + (p))
#define VLAN_TAB(i)		(0x14000000 + (i))
#define STG_TAB(i)		(0x14040000 + (i))
#define EGR_VLAN(i)		(0x100c0000 + (i))
#define EGR_VLAN_STG(i)		(0x10100000 + (i))
#define EGR_ENABLE(phys)	(0x345c0000 + (phys))	/* physical port index (#124) */
#define L2X			0x1c000000	/* hashed: TABLE_INSERT/DELETE; also readable by index */
/* switchdev (us48_cmic_sw.c): bcm_cmic_hr2_memtab.h / regtab.h (generated from regdb) */
#define L2X_ENTRIES		16384
#define L2_USER_ENTRY(i)	(0x1c100000 + (i))
#define L2U_ENTRIES		128
#define L2_AGE_TIMER		0x02000400	/* IPIPE register */

/* One offloaded bridge on one unit: VLAN-unaware = slot ASIC VLAN + STG; VLAN-aware = ASIC VLAN per VID (docs/switchdev.md). */
#define US48_BR_MAX		8
struct us48_br {
	struct net_device *dev;		/* bridge; NULL = free slot */
	u16 vid;			/* slot ASIC VLAN (VLAN-unaware), also its FID_ID (L2 key) */
	u8 stg;				/* slot STG (VLAN-unaware) */
	bool aware;			/* VLAN-aware: ASIC VLAN = bridge VID, STG = astg */
	u8 astg;			/* STG of every VID of a VLAN-aware bridge: VLAN 1's (the private VLANs') */
	u32 members;			/* logical port bitmap */
	bool hg;			/* HiGig 28/29 in the bridge VLAN(s) + STG: the bridge spans both units (stage 2) */
	struct list_head fdbs;		/* static/local FDB entries (struct us48_fdb), all VIDs; rtnl */
	struct list_head mdbs;		/* multicast groups in L2MC (us48_cmic_sw.c IGMP snooping); rtnl */
	u32 mrouters;			/* multicast router ports (lports) */
	bool br_mrouter;		/* the bridge itself is a multicast router: the CPU gets every group */
};

/* A bond of ports of one unit = an ASIC trunk group (us48_cmic_sw.c "Link aggregation"); rtnl. */
#define US48_LAG_MAX		32	/* trunk ids 0..31: inside both ING_CONFIG_64.TRUNKS128 modes */
struct us48_lag {
	struct net_device *dev;		/* the bond */
	struct us48_cmic *u;		/* unit of its ports */
	u8 tgid;			/* trunk id */
	u32 members, tx;		/* lports in the bond / those LACP lets transmit (link up, tx_enabled) */
};

/* Logical port numbers are the chip's p2l view of the physical SerDes: board.md "Physical -> logical". */
struct port_cfg {
	const char *name;
	u8 front, lport, lane;
	u8 phys;			/* physical port: EGR_ENABLE index (#124); lport for everything else */
	bool copper;
	u16 vid;			/* private VLAN id */
	u8 blk, phy;			/* copper: GPORT block and MIIM PHY address */
	bool external_phy;		/* copper PHY is on external MIIM bus 0 */
	bool tx_pol, rx_pol;		/* xe: invert the TSC lane TX / RX (hwdb ports.toml, #78) */
	u16 max_speed;			/* xe: cage rated Mb/s (hwdb speed_cap); 0 = 10G */
};

#define MAXPORTS	26		/* unit 1: 24 copper + 2 xe */

struct us48_cmic;
struct us48_ser;
struct netlink_callback;

/* One S-channel op under the unit owner's lock (unit 1: us48_pci_schan, shared with us48_pvtmon, #125). NULL = raw (unit 0). */
typedef int (*us48_schan_fn)(void *ctx, u32 op, u32 blk, u32 addr, u32 *data, int words, u32 *ack);

struct us48_port {
	struct us48_cmic *u;
	struct net_device *ndev;
	const struct port_cfg *cfg;
	u16 vid;			/* private VLAN id (hwdb_gen ports_c: HW_CONST_VID_PRIVATE_BASE + front) */
	bool open;
	bool registered;
	struct us48_poe poe;		/* PoE admin state across admin-down/up (#155) */
	bool rx_tuned;			/* xe: one RX restart after the first link up (#87) */
	bool copper_ready;		/* copper: MAC/PHY/VLAN bring-up done (first ndo_open) */
	s8 fw_mode;			/* xe: lane FIRMWARE_MODE set (0 optic, 2 DAC); -1 = TSC not initialised */
	s8 an_1g;			/* xe 1G: CL37 AN enabled on the lane; -1 = not configured */
	bool sgmii_kicked;		/* xe 1G SGMII: lane AN kicked for this copper link-up */
	bool an_sgmii;			/* xe 1G: the lane CL37 AN runs as SGMII slave (copper module PHY) */
	struct phylink *pl;		/* xe: SFP cage (us48_cmic_phylink.c), NULL = no DT port node */
	struct phylink_config plc;
	struct phylink_pcs pcs;		/* the TSC lane */
	struct fwnode_handle *moddef0;	/* xe: GPIO controller of the cage's mod-def0 line, NULL = unknown */
	u32 moddef0_line;
	bool moddef0_low;		/* GPIO_ACTIVE_LOW: raw 0 = present */
	u16 speed;			/* copper: Mb/s of the last MAC link up (sysfs link_speed) */
	bool pause_rx, pause_tx;	/* copper: pause to advertise (ethtool -A, UniFi flowctrl); off by default, as stock */
	/* xe SFP module state (us48_cmic_sfp.c, #147): sysfs sfp_state / sfp_info */
	spinlock_t sfp_lock;
	char sfp_state[48];		/* none | ok | unsupported:<reason> | fault:<reason> */
	char sfp_info[192];		/* insert line or the rejection rule */
	struct delayed_work sfp_work;
	bool sfp_seen;			/* module present at the last poll */
	bool sfp_flogged;		/* fault logged for this insertion */
	u8 sfp_stage;			/* 0 ID unread, 1 ID read once (settle), 2 judged */
	unsigned long sfp_t0;		/* jiffies at insertion */
	u8 sfp_id[96];			/* A0h 0..95 as read */
	u8 sfp_snap[96];		/* A0h 0..95 at insert / last logged change (sfp_watch) */
	bool sfp_snap_ok;		/* snapshot taken for this insertion */
	bool sfp_unread;		/* EEPROM unreadable since the snapshot */
	bool sfp_a2;			/* A2h present (cheap clones: none) */
	u8 sfp_st110;			/* A2h byte 110 as last read */
	u32 sfp_changes;		/* EEPROM change events this insertion */
	u32 sfp_npoll;			/* polls with the module present this insertion */
	struct us48_br *br;		/* offloaded bridge (switchdev), NULL = private VLAN; rtnl */
	struct us48_lag *lag;		/* trunk group of the bond the port is in (us48_cmic_sw.c), NULL = none; rtnl */
	u8 stp;				/* BR_STATE_* of the port in br */
	bool learning;			/* BR_LEARNING: PORT_TAB CML 8 while in br */
	bool locked;			/* BR_PORT_LOCKED (802.1X): PORT_TAB CML 3 while in br, unknown SA to the CPU only */
	bool lpbk;			/* loopback test mode on (us48_cmic_lpbk.c, sysfs loopback_test); rtnl */
	bool isolated;			/* BR_ISOLATED while in br: EGR_MASK (us48_cmic_sw.c isolation_sync); rtnl */
	unsigned long mir_cookie[2];	/* tc matchall mirror with this port as source, [0] ingress [1] egress; 0 = none */
	u16 rx_vid;			/* VLAN tag stripped on RX: vid, br->vid while bridged, none (0xffff) VLAN-aware */
	struct us48_pvlan *pv;		/* bridge VLANs of the port (us48_cmic_sw.c) while in br; rtnl */
	struct us48_pstats *hw;		/* hardware counters (us48_cmic_stats.c), NULL = CPU-path stats only */
};

/* S-channel failure counters (both units) + unit 1 PCIe error interrupt state, us48_cmic_err.c (#225). */
struct us48_err {
	atomic_t schan_fail, schan_nack, schan_ser, schan_timeout, schan_nodone, schan_quiet_nack;
	u32 last_op, last_blk, last_addr, last_ctrl, last_serr;
	atomic_t pcie_ecrc, pcie_cleanup, pcie_stuck;
	bool armed;			/* unit 1: error bits unmasked in PCIE_IRQ_MASK1 */
	u32 unmasked, off;		/* STAT1 error bits: currently unmasked / masked by the handler, awaiting re-arm */
	u32 stat1, aer_uncor, aer_cor, lnksta;	/* at the last PCIe error */
	struct delayed_work work;
};

struct us48_cmic {
	struct device *dev;			/* devres owner, log, netdev parent */
	struct device *dma_dev;		/* DMA mask and mappings (the PCI device for unit 1) */
	const struct port_cfg *cfgs;
	int nports;
	u8 modid;			/* PORT_TAB.MY_MODID: unit 0 = 0, unit 1 = 1 */
	void __iomem *cmic;
	struct bcm_cmic_unit cu;		/* every S-channel op of this unit (driver, shared core, schan param) */
	us48_schan_fn schan_fn;
	void *schan_ctx;
	struct mutex schan_seq;		/* one op, or one schan-param read/write/read-back sequence */
	struct us48_port *port[MAXPORTS];
	struct net_device *napi_dev;	/* NAPI needs a netdev; the rings serve all ports */
	struct napi_struct napi;
	struct hrtimer poll_timer;	/* unit 1 only */
	int dma_irq[2];			/* unit 0: virq of CMC0 IRQ_STAT0 ch0 / ch1 DESC_DONE (us48_cmic_irq); 0 = unit polls */
	unsigned long irq_dis;		/* bit i (0 = TX, 1 = RX): handler masked that source until NAPI completes */
	u8 irq_mode;			/* 0 = 1 ms poll, 1 = us48_cmic_irq virqs (unit 0), 2 = shared PCIe INTx (unit 1) */
	int pcie_irq;			/* irq_mode 2: the endpoint's INTx (DT interrupt-map) */
	spinlock_t irq_lock;		/* irq_mode 2: PCIE_IRQ_MASK0 read-modify-write, handler vs NAPI */
	struct us48_err err;
	atomic_t irq_nopend;		/* irq_mode 2: INTx with none of our sources pending (shared line) */
	struct mutex mdio;		/* TSC AER lane select + access must not interleave */
	u8 tsc_phy;			/* MIIM address of us48_tsc_rd/wr: 0 = TSC0_PHY; set only while holding mdio */
	struct mutex link_lock;		/* copper bring-up / MAC up-down vs the link poll */
	struct us48_ls *ls;		/* CMIC hardware linkscan (us48_cmic_linkscan.c), NULL = phylib polls */
	struct mii_bus *mdio_bus[2];	/* phylib: [1] internal MIIM bus 0 (GPHYs), [0] external bus 0 (octal) */
	struct mutex stats_lock;	/* hardware counter reads + stats_nactive/stats_off (stats.c); above schan_seq */
	struct delayed_work stats_work;
	unsigned int stats_nactive, stats_tick;
	bool stats_off;
	u8 blk_ready;			/* bit = GPORT block whose block-wide init (+ octal top reset) ran */
	u8 octal_off;			/* bit g = GPORT g octal powered down by pwrsave (us48_cmic_pwr.c); link_lock */
	bool xe_off;			/* unit 0 XLPORT0 + TSC0 powered down by the gate (#143); link_lock */
	bool xe_poll;			/* xe_pwr_work initialised and running */
	struct delayed_work xe_pwr_work;
	spinlock_t tx_lock;
	int nopen;
	bool removing;			/* module removal: port closes must leave PoE untouched (#155) */
	bool quiesced;			/* DMA stopped for good: NAPI must not re-arm RX */
	__le32 *rx_dcb;			/* RX_RING x 16 words */
	dma_addr_t rx_dcb_dma;
	void *rx_buf;			/* RX_RING x BUF_SZ */
	dma_addr_t rx_buf_dma;
	int rx_next;
	struct sk_buff_head skb_pool;	/* ready RX skbs; consumed in NAPI, topped up by pool_work */
	struct work_struct pool_work;
	__le32 *tx_dcb;			/* TX_RING x 2 DCBs x 16 words */
	dma_addr_t tx_dcb_dma;
	void *tx_buf;			/* TX_RING x BUF_SZ */
	dma_addr_t tx_buf_dma;
	u32 tx_meta[TX_RING];		/* port index << 16 | frame length, for the stats at reap */
	unsigned int tx_head;		/* next free slot (free-running) */
	unsigned int tx_run;		/* end of the chain the engine runs; tx_tail..tx_run in flight */
	unsigned int tx_tail;		/* oldest unreaped slot */
	bool tx_stopped;		/* port queues stopped on ring full; reap wakes them once */
	struct us48_ser *ser;		/* table parity/ECC detection (us48_cmic_ser.c), NULL = off */
	struct us48_br br[US48_BR_MAX];	/* switchdev bridges on this unit; rtnl */
	DECLARE_BITMAP(l2mc_used, 1024);	/* L2MC entries in use (IGMP snooping groups); rtnl */
	u8 l2_modid;			/* MODULE_ID of own ports in L2X/L2_USER_ENTRY (PORT_TAB.MY_MODID); rtnl */
	struct us48_port *mir_to;	/* mirror destination (MTP slot 0) while mir_in | mir_out; fp_mutex */
	u32 mir_in, mir_out;		/* lports mirrored on ingress / egress (us48_mirror_set) */
#define US48_L2U_TRAPS	2
	int l2u[US48_L2U_TRAPS];	/* L2_USER_ENTRY index of each CPU trap (us48_cmic_sw.c l2u_trap), -1 = none */
	bool l2u_ours[US48_L2U_TRAPS];	/* we wrote it (removed with the last bridge) */
	struct delayed_work l2mod;	/* L2_MOD_FIFO drain -> bridge FDB (us48_cmic_sw.c), runs while a bridge exists */
	struct us48_l2rec *l2shadow;	/* L2X_ENTRIES: entries reported to the bridge; rtnl */
	u32 *l2buf;			/* one resync chunk of raw L2X entries */
	u32 *l2snap;			/* fdb dump: the valid L2X entries, 4 words each, read once per dump (us48_sw_fdb_dump) */
	int l2snap_n;
	u32 l2snap_pid, l2snap_seq;	/* the netlink dump l2snap belongs to */
	u32 *l2pop;			/* popped L2_MOD_FIFO entries */
	unsigned long l2resync_at;	/* jiffies: earliest next overflow resync */
	unsigned long l2check_at;	/* jiffies: next consistency walk */
	u32 l2ev, l2full, l2resyncs, l2mismatch, l2fast;	/* since the FIFO went on (logged when it goes off) */
	bool l2resync;			/* FIFO was full or a pop failed: events may be lost; rtnl */
	bool l2mod_on;			/* rtnl */
	struct us48_ledu *leds;		/* LEDUP0 port LEDs (us48_cmic_led.c), NULL = none */
	u32 v1_vt[4], v1_ev[3];		/* VLAN_TAB/EGR_VLAN[1] before a VLAN-aware bridge took VID 1; rtnl */
	bool v1_held;
	u32 rx_holes;			/* RX slots skipped after an overrun hole (#209) */
	unsigned long rx_hole_scan;	/* jiffies of the last hole scan */
	u32 rx_foreign;			/* RX copies from HiGig 28/29 (the other unit's floods), dropped: no netdev */
	u32 vflush;			/* lports with a removed bridge VID: dynamic L2X entries to flush; rtnl */
	struct work_struct vflush_work;
	dma_addr_t zc_xdma;		/* zc: rx_buf in the other unit's DMA space (cross-unit TX from RX slots) */
	bool zc_xok;			/* zc_xdma mapped; zc_mutex */
	u8 zc_kick;			/* zc: bit = unit whose TX ring got frames this poll, launched at its end */
};

/* TX ring slot n: 2 DCBs (module header + DA/SA, rest of the frame) */
static inline __le32 *us48_tx_slot_dcb(struct us48_cmic *u, unsigned int n)
{
	return u->tx_dcb + 32 * (n % TX_RING);
}

/* Core TX ring + RX helpers (us48_cmic_core.c) shared with the zc fast path; tx_lock held for the tx_* ones. */
struct us48_port *us48_port_by_lport(struct us48_cmic *u, unsigned int lport);
void us48_tx_reap_locked(struct us48_cmic *u);
void us48_tx_launch(struct us48_cmic *u);

/* Zero-copy IPv4 route/NAT fast path (us48_cmic_zc.c, docs/route-nat-fw.md, #208): flows from the nft flowtable (TC_SETUP_FT). */
extern bool us48_zc;
bool us48_zc_rx(struct us48_cmic *u, int i, u32 w15);	/* NAPI: true = slot i forwarded (synced, queued) */
void us48_zc_kick(struct us48_cmic *u);			/* NAPI, end of poll: launch the TX rings it queued to */
int us48_zc_setup_tc(struct net_device *nd, enum tc_setup_type type, void *type_data);
void us48_zc_unit_init(struct us48_cmic *u);		/* end of probe */
void us48_zc_unit_exit(struct us48_cmic *u);		/* start of remove: flows of the unit gone, maps undone */

/* Ingress FP offload of per-port flower rules (us48_cmic_fp.c, #241); ndo_setup_tc = us48_setup_tc (FT -> zc). */
int us48_setup_tc(struct net_device *nd, enum tc_setup_type type, void *type_data);
void us48_fp_unit_exit(struct us48_cmic *u);
void us48_fp_host_mac(struct us48_port *p);		/* after a MAC change: CPU queue 6 rule if outside the prefix */
int us48_fp_sys_init(struct us48_cmic *u);		/* system slice: CPU queue classes (us48_cmic_cpuq.c) */		/* start of remove: the unit's rules out of the hardware */
void us48_fp_port_gone(struct us48_port *p);		/* NETDEV_UNREGISTER of a port (incl. netns move) */
/* Port mirroring (us48_cmic_sw.c), from tc matchall + mirred mirror in us48_cmic_fp.c; caller holds fp_mutex. */
int us48_mirror_set(struct us48_port *src, struct us48_port *to, bool egress, bool on);
struct tc_tbf_qopt_offload;
int us48_tbf_setup(struct us48_port *p, struct tc_tbf_qopt_offload *q);	/* root tbf -> egress meter (us48_cmic_storm.c) */
void us48_mirror_port_gone(struct us48_port *p);

/* Table parity/ECC error detection (us48_cmic_ser.c, docs/ser.md, #219): probe end / remove; unit 1 INTx hook; ethtool -S. */
void us48_ser_unit_init(struct us48_cmic *u);
void us48_ser_unit_exit(struct us48_cmic *u);
bool us48_ser_irq(struct us48_cmic *u);
unsigned int us48_ser_nstats(void);
void us48_ser_strings(u8 **data);
void us48_ser_stats(struct us48_cmic *u, u64 *data);

/* Second chip (unit 1, PCIe): SFP+ 1/2 plus copper test ports. */
extern const struct port_cfg us48_unit1_cfgs[];
extern const int us48_unit1_nports;

struct firmware;
/* Optional SerDes bring-up (unit 1: TSC microcode), run before the ports are enabled; failure is logged, not fatal. */
typedef int (*us48_serdes_init_t)(struct us48_cmic *u, const struct firmware *fw);

int us48_probe_common(struct device *dev, struct device *dma_dev, void __iomem *cmic, us48_schan_fn schan_fn,
		      void *schan_ctx, const struct port_cfg *cfgs, int nports, u8 modid, const struct firmware *fw,
		      us48_serdes_init_t serdes_init, struct us48_cmic **out);
/* Reset + full cold init of one chip (every load, whatever state it is in), DMA stopped first. unit 0 or 1. */
int us48_chip_cold_init(struct device *dev, void __iomem *cmic, us48_schan_fn schan_fn, void *schan_ctx, int unit);
/* TCAM SER engine (us48_cmic_ser_tcam.c, #224): setup in cold init, error poll while the unit is probed. */
int us48_ser_tcam_cold(struct device *dev, struct bcm_cmic_unit *cu, int unit);
void us48_ser_tcam_start(struct us48_cmic *u);
void us48_ser_tcam_stop(struct us48_cmic *u);

/* S-channel failure counters + unit 1 PCIe error irq (us48_cmic_err.c, #225). */
void us48_err_schan(struct us48_cmic *u, u32 op, u32 blk, u32 addr, int ret);
bool us48_err_irq(struct us48_cmic *u);
int us48_err_init(struct us48_cmic *u);
void us48_err_exit(struct us48_cmic *u);
void us48_mdio_scan(struct us48_cmic *u);
/* Unbind: stop link polling, unregister the netdevs (ndo_stop), stop DMA for good and self-check. */
void us48_remove_common(struct us48_cmic *u);
/* Stop link polling and DMA, park the ports in VLAN 1 (shutdown). */
void us48_quiesce(struct us48_cmic *u);
/* TSC MIIM access (clause 45, AER via 0xffde), caller holds u->mdio. */
int us48_tsc_wr(struct us48_cmic *u, u32 reg, u16 val);
int us48_tsc_rd(struct us48_cmic *u, u32 reg, u16 *val);
int us48_tsc_uc_ram_wr(struct us48_cmic *u, u8 lane, u16 ram, u16 data);
/* TSC stage 0 + microcode + stage 2 for every xe port (us48_tsc_fw.c, linked into us48_cmic_xe.ko). */
int us48_tsc_init(struct us48_cmic *u, const struct firmware *fw);
/* Read-only TSC / XLMAC status of every xe port, logged (write-only 'tsc' param of the front-end). */
void us48_tsc_dump(struct us48_cmic *u);

/* CMIC hardware linkscan (us48_cmic_linkscan.c, docs/linkscan.md, #227): link-change interrupt kicks phylib. */
void us48_ls_init(struct us48_cmic *u);			/* probe, after the MDIO buses; failure logged, ports poll */
void us48_ls_exit(struct us48_cmic *u);			/* quiesce / remove, idempotent */
void us48_ls_hold(struct bcm_cmic_unit *cu, bool hold);	/* around every MIIM transaction (bcm_cmic miim_hold hook) */
bool us48_ls_nopoll(const struct us48_cmic *u);		/* linkscan=2 and running: phylib is kicked, not polled */
void us48_ls_port_add(struct us48_port *p);		/* phydev attached: PHY joins the scan */
void us48_ls_port_del(struct us48_port *p);		/* before phy_disconnect */

/* Per-lane RX restart without firmware download (13.3b): signal present but PCS unlocked. */
int us48_tsc_rx_restart(struct us48_cmic *u, const struct port_cfg *c);
/* Lane FIRMWARE_MODE (0 optic/SFI, 2 DAC/CR) inside a uC stop/resume + RX restart; from pcs_config (#105, #21). */
int us48_tsc_fw_mode(struct us48_port *p, u16 mode);
/* xe lane runs 1000BASE-X (hwdb speed_cap 1000, unless sfp_unit0_10g): 1G TSC mode, CL37 AN, XLMAC 1G (#78). */
bool us48_cfg_1g(const struct port_cfg *c);
int us48_tsc_1g_an(struct us48_port *p, bool an, bool sgmii);
int us48_tsc_1g_an_type(struct us48_port *p, bool sgmii);
void us48_tsc_1g_an_restart(struct us48_port *p);
int us48_tsc_1g_linkup(struct us48_port *p);
int us48_xe_mac_1g(struct us48_cmic *u, const struct port_cfg *c);
/* 1G link state: PCS_LIVE link, AN complete, LP base page (0 if unread). */
int us48_tsc_1g_status(struct us48_port *p, u16 *live, u16 *an_misc, u16 *lp);
/* xe port on phylink + sfp (us48_cmic_phylink.c): create before register_netdev, destroy after unregister, no rtnl. */
int us48_xe_phylink_create(struct us48_port *p);
void us48_xe_phylink_destroy(struct us48_port *p);
/* SFP module state per xe port (us48_cmic_sfp.c, #147): init at port alloc, start after phylink_create, stop before phylink_destroy. */
extern const struct attribute_group us48_xe_group;
void us48_xe_sfp_init(struct us48_port *p);
void us48_xe_sfp_start(struct us48_port *p);
void us48_xe_sfp_stop(struct us48_port *p);

void us48_tsc_range(struct us48_cmic *u, const struct port_cfg *c, u32 lo, u32 hi, int aer);

/* S-channel op on that unit, under its S-channel lock (schan_seq + the owner's lock). */
int us48_sbus(struct us48_cmic *u, u32 op, u32 blk, u32 addr, u32 *data, int words);
/* Unit 0's driver state while us48_cmic_u0 is bound, else NULL. */
struct us48_cmic *us48_unit0(void);
/* Opt-in HiGig link bring-up of logical 28/29 (XLPORT1 + TSC1, 12.73G HiGig2) on one unit; no table writes (#57). */
int us48_higig_up(struct us48_cmic *u, const struct firmware *fw);
void us48_higig_status(struct us48_cmic *u);

bool us48_is_port(const struct net_device *nd);
/* Hardware port counters (us48_cmic_stats.c, docs/port-stats.md, #220): stats64 + ethtool; start/stop from ndo_open/ndo_stop. */
struct ethtool_stats;
struct ethtool_pause_stats;
struct rtnl_link_stats64;
void us48_stats_unit_init(struct us48_cmic *u);	/* probe, after the port structs exist */
void us48_stats_unit_exit(struct us48_cmic *u);	/* remove / quiesce: poll stopped for good */
void us48_stats_start(struct us48_port *p);
void us48_stats_stop(struct us48_port *p);
void us48_stats64(struct net_device *nd, struct rtnl_link_stats64 *s);
int us48_ethtool_sset_count(struct net_device *nd, int sset);
void us48_ethtool_strings(struct net_device *nd, u32 sset, u8 *data);
void us48_ethtool_stats(struct net_device *nd, struct ethtool_stats *es, u64 *data);
void us48_ethtool_pause_stats(struct net_device *nd, struct ethtool_pause_stats *ps);
#define US48_ETHTOOL_STATS_OPS \
	.get_sset_count = us48_ethtool_sset_count, .get_strings = us48_ethtool_strings, \
	.get_ethtool_stats = us48_ethtool_stats, .get_pause_stats = us48_ethtool_pause_stats
/* phylib glue (us48_cmic_mdio.c, us48_cmic_phy.c, docs/phy.md): MDIO buses, PHY drivers, netdev attach. */
struct us48_mdio {
	struct us48_cmic *u;
	bool internal;
};
int us48_mdio_register(struct us48_cmic *u);
struct phy_device *us48_port_phy(const struct us48_port *p);
int us48_phy_init(void);
void us48_phy_exit(void);
struct fwnode_handle *us48_port_node(struct us48_cmic *u, u8 front);	/* DT ethernet-ports child with reg = front, put after use */
int us48_phy_connect(struct us48_port *p);	/* ndo_open, no driver lock held */
void us48_phy_start(struct us48_port *p);
void us48_phy_stop(struct us48_port *p);
void us48_phy_disconnect(struct us48_port *p);
void us48_phy_netdev_init(struct net_device *nd);
struct bcm_hr2_ge us48_ge_of(const struct us48_port *p);
/* BMCR power of a never-attached copper port (#133); attached ports follow phy_start/phy_stop. */
int us48_copper_power(struct us48_port *p, bool on);
/* Power save of unused blocks (us48_cmic_pwr.c, #25): restore before the port setup, save after it, octal up on first open. */
void us48_pwr_restore(struct us48_cmic *u);
void us48_pwr_save(struct us48_cmic *u);
int us48_pwr_octal_up(struct us48_port *p);
/* Unit 0 XLPORT0 gate (#143): 300 ms poll off while both cages are empty and both xe ports down; up on open, link_lock held. */
void us48_pwr_xe_start(struct us48_cmic *u);
void us48_pwr_xe_stop(struct us48_cmic *u);
int us48_pwr_xe_up(struct us48_cmic *u);
void us48_xe_port_enable(struct us48_port *p);
void us48_xe_mac_link(struct us48_port *p, bool up);
/* Loopback test mode per port (us48_cmic_lpbk.c): rtnl held; sysfs loopback_test in the copper and xe groups. */
int us48_lpbk_set(struct us48_port *p, bool on);
extern struct device_attribute dev_attr_loopback_test;
/* SFP cage presence from the sfp node's mod-def0 GPIO (read only): 1 present, 0 empty, < 0 unknown. */
int us48_xe_cage_present(struct us48_port *p);
/* Port LEDs (us48_cmic_led.c, docs/leds.md): module init/exit, per unit after register_netdev / before unregister. */
int us48_led_init(void);
void us48_led_exit(void);
void us48_led_unit_init(struct us48_cmic *u);
void us48_led_pre_reset(void __iomem *cmic, int unit);	/* before the cold-init CMIC reset: reload detection */
void us48_led_unit_exit(struct us48_cmic *u);
void us48_led_chain_cfg(struct us48_cmic *u);	/* XLPORT LED chain delay, after an XLPORT power-up */
/* Storm control meters (us48_cmic_storm.c, docs/storm-control.md, #221): programmed per unit at probe; per-port sysfs group. */
extern struct attribute *us48_storm_attrs[];
void us48_storm_unit_init(struct us48_cmic *u);
/* CPU protection (docs/cpu-protect.md, #241): CPU queue = internal priority (CPU_COS_MAP rows); floods stay at 0. */
void us48_cpuq_unit_init(struct us48_cmic *u);
int us48_for_each_unit(int (*fn)(struct us48_cmic *u, void *arg), void *arg);
void us48_prof_unit_init(struct us48_cmic *u);
/* switchdev L2 offload, stage 1 (us48_cmic_sw.c, docs/switchdev.md); rtnl held unless noted. */
#if IS_ENABLED(CONFIG_NET_SWITCHDEV)
int us48_sw_init(void);			/* module init, no rtnl */
void us48_sw_exit(void);		/* module exit, no rtnl */
void us48_sw_unit_init(struct us48_cmic *u);	/* probe, before the netdevs register */
void us48_sw_unit_exit(struct us48_cmic *u);	/* remove, after the netdevs are gone, no rtnl */
void us48_sw_port_reapply(struct us48_port *p);	/* after copper bring-up rewrote PORT_TAB */
int us48_sw_parent_id(struct net_device *nd, struct netdev_phys_item_id *ppid);
int us48_sw_fdb_dump(struct sk_buff *skb, struct netlink_callback *cb, struct net_device *dev,
		     struct net_device *filter_dev, int *idx);
void us48_sw_port_flush_dynamic(struct us48_port *p);	/* learn limit set: flush the port's dynamic L2X entries; rtnl */
int us48_sw_lpbk_sync(struct us48_port *p);	/* loopback test: SP_TREE after p->lpbk changed; rtnl */
/* Stage 2: stacking tables on both units (HiGig links up first); one hwdom, cross-unit bridges in HW. No rtnl held. */
int us48_sw_stack_up(struct us48_cmic *u0, struct us48_cmic *u1);
#else
static inline int us48_sw_stack_up(struct us48_cmic *u0, struct us48_cmic *u1) { return -EOPNOTSUPP; }
static inline void us48_sw_port_flush_dynamic(struct us48_port *p) { }
static inline int us48_sw_init(void) { return 0; }
static inline void us48_sw_exit(void) { }
static inline void us48_sw_unit_init(struct us48_cmic *u) { }
static inline void us48_sw_unit_exit(struct us48_cmic *u) { }
static inline void us48_sw_port_reapply(struct us48_port *p) { }
static inline int us48_sw_lpbk_sync(struct us48_port *p) { return 0; }
#endif

/* Learn limit + station moves (us48_cmic_learn.c, #226): sysfs group for sysfs_groups[3]; event hook per L2_MOD_FIFO entry (rtnl). */
const struct attribute_group *us48_learn_group(void);
void us48_learn_event(struct us48_cmic *u, const u32 *f);
/* ethtool -S rows for the stats owner: names + values in the same order (US48_LEARN_NSTATS u64). */
#define US48_LEARN_NSTATS	2
extern const char us48_learn_stat_names[US48_LEARN_NSTATS][ETH_GSTRING_LEN];
void us48_learn_stats(struct us48_port *p, u64 *data);

#endif
