/* SPDX-License-Identifier: GPL-2.0 */
/*
 * bcm-cmic: shared core for the Broadcom HR2 CMIC (S-channel, MIIM).
 * Single source in common/bcm-cmic/; staged byte-identical by scripts/sync_bcm_cmic.py.
 * Facts: docs/driver-internals.md sections 1 and 4.
 */
#ifndef BCM_CMIC_H
#define BCM_CMIC_H

#include <linux/types.h>

struct bcm_cmic_unit {
	void __iomem *base;	/* unit 0: AXI 0x48000000; unit 1: PCIe BAR2 */
	void (*pre_top_release)(struct bcm_cmic_unit *u);	/* optional: CPS_RESET hook, run with BCM_HR2_INIT_CPS (#78) */
	/* optional: runs every bcm_cmic_schan_op of this unit (Linux: the owner's S-channel lock, #125); calls bcm_cmic_schan_raw */
	int (*schan_op)(struct bcm_cmic_unit *u, u32 op, u32 blk, u32 addr, u32 *data, int words, u32 *ack);
	u32 err_ctrl;		/* SCHAN_CTRL at the last failed bcm_cmic_schan_raw (caller holds the unit lock) */
	/* optional: brackets every MIIM transaction of this unit (Linux: pauses the CMIC linkscan engine, #227) */
	void (*miim_hold)(struct bcm_cmic_unit *u, bool hold);
	void *priv;		/* schan_op / miim_hold context */
	bool cps_pending;	/* cold init armed pre_top_release: the TOP reset (A1 hook or replayed op) runs it once */
};

/* CMC0 offsets, driver-internals 1 */
#define BCM_CMIC_SCHAN_CTRL		0x31000
#define BCM_CMIC_SCHAN_MSG(n)		(0x3100c + 4 * (n))
#define BCM_CMIC_SCHAN_MSG_WORDS	22
#define BCM_CMIC_MIIM_PARAM		0x31080
#define BCM_CMIC_MIIM_RDATA		0x31084
#define BCM_CMIC_MIIM_ADDR		0x31088
#define BCM_CMIC_MIIM_CTRL		0x3108c
#define BCM_CMIC_MIIM_STAT		0x31090

/* S-channel opcodes (OpenMDK xgsm_schan.h) */
#define BCM_SCHAN_READ_MEM		0x07
#define BCM_SCHAN_WRITE_MEM		0x09
#define BCM_SCHAN_READ_REG		0x0b
#define BCM_SCHAN_WRITE_REG		0x0d
#define BCM_SCHAN_TABLE_INSERT		0x24
#define BCM_SCHAN_TABLE_DELETE		0x26
#define BCM_SCHAN_TABLE_LOOKUP		0x28	/* key = data[words]; reply = response word + entry: data[words + 1] */
#define BCM_SCHAN_FIFO_POP		0x2a	/* SDK include/soc/schanmsg.h FIFO_POP_CMD_MSG; reply = entry: data[words] */

/*
 * One S-channel op. Header = op<<26 | blk<<20 | 4*words<<7 (FIFO_POP: 0, SDK _soc_mem_pop), address word = addr
 * (block only in the header). Reads fill data[words] from the reply; ack (optional) gets the reply header.
 * LOOKUP/DELETE NACK (key not in the table) and FIFO_POP NACK (FIFO empty) = -ENOENT, quiet, ack filled.
 * Raw and unguarded: callers own the write policy. Goes through u->schan_op when set.
 */
int bcm_cmic_schan_op(struct bcm_cmic_unit *u, u32 op, u32 blk, u32 addr, u32 *data, int words, u32 *ack);
/* The handshake itself, no hook: for schan_op implementations. */
int bcm_cmic_schan_raw(struct bcm_cmic_unit *u, u32 op, u32 blk, u32 addr, u32 *data, int words, u32 *ack);

static inline int bcm_cmic_reg_read(struct bcm_cmic_unit *u, u32 blk, u32 addr, u32 *data, int words, u32 *ack)
{
	return bcm_cmic_schan_op(u, BCM_SCHAN_READ_REG, blk, addr, data, words, ack);
}

static inline int bcm_cmic_mem_read(struct bcm_cmic_unit *u, u32 blk, u32 addr, u32 *data, int words, u32 *ack)
{
	return bcm_cmic_schan_op(u, BCM_SCHAN_READ_MEM, blk, addr, data, words, ack);
}

static inline int bcm_cmic_mem_write(struct bcm_cmic_unit *u, u32 blk, u32 addr, u32 *data, int words)
{
	return bcm_cmic_schan_op(u, BCM_SCHAN_WRITE_MEM, blk, addr, data, words, NULL);
}

static inline int bcm_cmic_reg_write(struct bcm_cmic_unit *u, u32 blk, u32 addr, u32 *data, int words)
{
	return bcm_cmic_schan_op(u, BCM_SCHAN_WRITE_REG, blk, addr, data, words, NULL);
}

/* One clause-22 MIIM read. internal: INTERNAL_SEL (bus 0 = GPHYs, bus 1 = TSC). */
int bcm_cmic_miim_read(struct bcm_cmic_unit *u, bool internal, u32 bus, u32 phy, u32 reg, u16 *val);

/* One clause-22 MIIM write. */
int bcm_cmic_miim_write(struct bcm_cmic_unit *u, bool internal, u32 bus, u32 phy, u32 reg, u16 val);
/* Broadcom clause-22 shadow and RDB data accesses; caller serializes the whole sequence. */
int bcm_cmic_miim_shadow_read(struct bcm_cmic_unit *u, bool internal, u32 bus, u32 phy, u32 shadow, u16 *val);
int bcm_cmic_miim_shadow_write(struct bcm_cmic_unit *u, bool internal, u32 bus, u32 phy, u32 shadow, u16 val);
int bcm_cmic_miim_rdb_read(struct bcm_cmic_unit *u, bool internal, u32 bus, u32 phy, u32 reg, u16 *val);
int bcm_cmic_miim_rdb_write(struct bcm_cmic_unit *u, bool internal, u32 bus, u32 phy, u32 reg, u16 val);

/*
 * HR2 unit-1 (BCM53346) front-panel port 50 (xe1, logical port 27) bring-up and CPU packet I/O.
 * Same chip programming for Linux and U-Boot (bcm_cmic_hr2.c); reference history: us48_cmic_core.c.
 * DMA memory must be below the chip's 128 MiB inbound window (driver-internals 14.3).
 */
/* uboot-2 port on unit 0 (this CMIC): logical 26 lane 0 = front 51, logical 27 lane 2 = front 52 (docs/port-map.md). */
#define BCM_HR2_XE1_PORT	26
#define BCM_HR2_XE1_PHYS	26	/* physical port of logical 26 (hwdb/board/ports.toml front 51): EGR_ENABLE index */
#define BCM_HR2_XE1_LANE	0
#define BCM_HR2_PRIVATE_VID	48
#define BCM_HR2_RX_RING		32
#define BCM_HR2_BUF_SZ		2048
#define BCM_HR2_DCB_BYTES	64

/* Caller-provided memory; *_bus = address the chip uses, ptr = address the CPU uses. */
struct bcm_hr2_dma {
	__le32 *rx_dcb;			/* RX_RING x 16 words */
	u32 rx_dcb_bus;
	u8 *rx_buf;			/* RX_RING x BUF_SZ */
	u32 rx_buf_bus;
	__le32 *tx_dcb;			/* 2 x 16 words */
	u32 tx_dcb_bus;
	u8 *tx_buf;			/* BUF_SZ */
	u32 tx_buf_bus;
	int rx_next;
	unsigned int tx_len;		/* 0 = idle */
	u8 tx_port;			/* logical port the TX module header targets */
	u16 vid;			/* private VLAN whose tag RX strips */
};

/* Abort both channels, then ch0 = TX, ch1 = RX, all CPU COS to ch1. */
void bcm_hr2_dma_init(struct bcm_cmic_unit *u);
/* Abort one channel (0 TX, 1 RX); safe on idle channels. */
void bcm_hr2_dma_abort(struct bcm_cmic_unit *u, int ch);
/* CPU port in/out of private VLAN vid (VLAN_TAB PORT_BITMAP bit 0); returns the previous membership, -EIO on an S-channel error. */
int bcm_hr2_cpu_vlan(struct bcm_cmic_unit *u, u32 vid, bool member);
/* xe1 MAC/serdes enable (skipped if already enabled), link bitmap, EGR_ENABLE, private VLAN, PORT_VID. */
int bcm_hr2_xe1_bringup(struct bcm_cmic_unit *u, int cml);
/* Static L2X entry mac -> CPU in the private VLAN (del: remove it). */
int bcm_hr2_l2_cpu(struct bcm_cmic_unit *u, const u8 *mac, bool add);
/* Put PORT_TAB[27].PORT_VID back to VLAN 1 (shutdown). */
void bcm_hr2_port_vid_restore(struct bcm_cmic_unit *u);

void bcm_hr2_rx_arm(struct bcm_cmic_unit *u, struct bcm_hr2_dma *d);
/* Next received frame (CRC and private VLAN tag stripped): length > 0 and *pkt, or 0 if none. */
int bcm_hr2_rx_next(struct bcm_cmic_unit *u, struct bcm_hr2_dma *d, u8 **pkt);
/* Consume the frame bcm_hr2_rx_next returned; re-arms the ring when the chain ends. */
void bcm_hr2_rx_done(struct bcm_cmic_unit *u, struct bcm_hr2_dma *d);
/* Start TX of one frame (no FCS) straight to port 27; -EBUSY if one is in flight, -EMSGSIZE if too long. */
int bcm_hr2_tx_start(struct bcm_cmic_unit *u, struct bcm_hr2_dma *d, const u8 *frame, unsigned int len);
/* true once the frame in flight is finished (channel stopped, d->tx_len cleared). */
bool bcm_hr2_tx_reap(struct bcm_cmic_unit *u, struct bcm_hr2_dma *d);

/*
 * Copper port (GPORT block + lane, PHY on internal or external MIIM bus 0), e.g. unit 0 front 1:
 * blk 2, lane 7, logical 2, phy 9. Private VLAN `vid` holds the CPU and this port only (VLAN 1 is
 * stock's and may bridge ports); MAC left RX/TX off until bcm_hr2_ge_mac_up().
 * Frames reach the CPU via the static L2 entry (modid = unit's MY_MODID, port 0).
 * blk_ready: an earlier port of this GPORT block ran the block-wide steps (GPORT_CONFIG, CNTMAXSIZE, octal
 * top reset); skip them, they disturb running lanes. false (default) = first port of the block.
 */
struct bcm_hr2_ge {
	u8 blk, lane, phy, lport, modid;
	u8 phys;			/* physical port: EGR_ENABLE is indexed by it (SDK hurricane2.c port_l2p_mapping, #124) */
	u16 vid;
	bool external_phy;		/* BCM54282 octal on external MIIM bus 0, lane 0 at phy - lane */
	bool blk_ready;
	bool phy_managed;		/* a phylib driver (Linux) owns the PHY: bring-up does the octal top reset only */
	bool tx_pause, rx_pause;	/* mac_up: pause the link negotiated; false = the MAC sends none / ignores received ones */
};

/* GPORT MAC init, PHY AN start (unless phy_managed), private VLAN, PORT_VID, EGR_ENABLE, link bitmap. */
int bcm_hr2_ge_bringup(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge);
/* Unknown multicast from lport may reach the CPU (UNKNOWN_MCAST_BLOCK_MASK_64 CPU bit 0, #127). */
int bcm_hr2_umc_cpu_unblock(struct bcm_cmic_unit *u, int lport);
/*
 * Unit 0 cold init (chip after power-on, no stock): CMIC SBUS ring map + timeout + MIIM rate, then the stock
 * S-channel writes of docs/driver-internals.md 2 from bcm_cmic_hr2_init_data.h (generated by scripts/gen_bcm_hr2_init.py:
 * TOP reset release, pipe reset, port maps, TDM, MMU, defaults; CPU port and front 1 only).
 * Returns 0; without BCM_HR2_INIT_FORCE the init is skipped (*ops = 0) if the SBUS ring map is already set; *errs = failed ops.
 */
extern unsigned int bcm_hr2_init_gaps;	/* 1 = also sleep the stock trace gaps (cat 0xfe), default 0 */
void bcm_hr2_cmic_setup(struct bcm_cmic_unit *u);
int bcm_hr2_u0_cold_init(struct bcm_cmic_unit *u, unsigned int mask, int *ops, int *errs);
/* Dropped stock writes (bcm_cmic_hr2_init_x.h), groups = bits of xmask (see gen_bcm_hr2_init.py XGROUPS). */
int bcm_hr2_u0_extra(struct bcm_cmic_unit *u, unsigned int xmask, int *ops, int *errs);
/* Memory image dump/diff/sync (bcm_cmic_hr2_mem.c, `hr2mem` command): sparse RAM image of all IPIPE/EPIPE/MMU memories. */
int bcm_hr2_mem_ntab(void);
const char *bcm_hr2_mem_name(int t);
u32 bcm_hr2_mem_dump(struct bcm_cmic_unit *u, u32 *img, int first, int last, int *errs);
int bcm_hr2_mem_cmp(struct bcm_cmic_unit *u, const u32 *img, int first, int last, bool write, int *total, int *errs);
/* Register image dump/diff/sync (bcm_cmic_hr2_reg.c, `hr2reg` command): IPIPE/EPIPE/MMU/TOP gen+port registers (ports 0 and 2). */
u32 bcm_hr2_reg_ninst(void);
u32 bcm_hr2_reg_dump(struct bcm_cmic_unit *u, u32 *img, int *errs);
int bcm_hr2_reg_cmp(struct bcm_cmic_unit *u, const u32 *img, u32 first, u32 last, bool write, int *total, int *errs);
/* Replay stock write list entries [first, last] (entry ordinals incl. delays) of the categories in mask on the live chip; no init guard. */
int bcm_hr2_u0_replay(struct bcm_cmic_unit *u, unsigned int mask, unsigned int first, unsigned int last, int *ops, int *errs);
size_t bcm_hr2_u0_replay_entries(void);
/*
 * SDK-derived init (bcm_hr2_sdk_init.c, #233): C code in place of replayed stock phases, written like OpenBCM 6.5.16
 * hurricane2.c from the board config. Each returns the number of failed S-channel ops (0 = ok);
 * bcm_hr2_sdk_ops counts the ops issued (for the caller's totals).
 */
struct bcm_hr2_gport {
	u8 logical, blk, lane;		/* GE port: GPORT S-channel block, lane = low address byte of its per-port registers */
};
struct bcm_hr2_cfg {
	const s8 *p2l;			/* physical -> logical port, -1 unused (SDK soc_hu2_get_port_mapping) */
	unsigned int nphys;
	u32 hg_pbmp;			/* logical ports in HiGig mode (SDK IS_HG_PORT) */
	u32 xl_1g_pbmp;			/* TSC ports with SDK port_speed_max 1000 (else 10G) */
	u16 xq_aging_ms[8];		/* SDK property mmu_xq_aging.cos<n>, 0 = aging off */
	const struct bcm_hr2_gport *ge;	/* GE ports ascending (SDK IS_GE_PORT && !IS_XL_PORT) */
	unsigned int nge;
	unsigned int xl_phys0, nxl;	/* first TSC physical port, XLPORT blocks (4 physical ports each) */
	bool tsc_gt1g;			/* any TSC port above 1G: SDK core clock 135 MHz */
	u8 config_id;			/* SDK property bcm5615x_config (hu2_config_id) */
	u32 blks;			/* GPORT/XLPORT S-channel blocks (BIT(blk)) A7/A8 write; the replay never wrote the others */
	u32 mib_blks;			/* XLPORT blocks whose MIB counters A5 resets (unit 0: none, its XLPORTs are powered down) */
	bool epc_link;			/* A8 writes EPC_LINK_BMAP_64 (the driver sets its own bits, replay dropped it) */
};
extern const struct bcm_hr2_cfg bcm_hr2_u0_cfg, bcm_hr2_u1_cfg;
extern unsigned int bcm_hr2_sdk_ops;
/* A5: ING/EGR/MMU port number maps (soc_hu2_init_port_mapping). */
int bcm_hr2_port_maps(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* A7: core PLL, GPORT EEE timers, MISCCONFIG metering clock (soc_hurricane2_misc_init up to the SDK-60041 EEE WAR). */
int bcm_hr2_core_misc(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* A8: rest of soc_hurricane2_misc_init: aux hash, EGR_ENABLE, GPORT/XLPORT enable + mode, ING/EGR config, per-port EP defaults. */
int bcm_hr2_port_enable(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* A9: _soc_hu2_tdm_init, CFAPCONFIG, MISCCONFIG skid, IP_TO_CMICM credit (soc_hurricane2_mmu_init before the per-port loop). */
int bcm_hr2_tdm_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* A10: MMU thresholds, aging, CAM TM, port enable (soc_hurricane2_mmu_init after the TDM/MISCCONFIG part). */
int bcm_hr2_mmu_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* A11: priority maps, VLAN action profiles, EGR_PORT/PORT_TAB per port (bcm_esw_port_init). */
int bcm_hr2_port_defaults(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* B2: per-port outer/inner TPID, VLAN protocol indices, SYSTEM_CONFIG_TABLE (bcm_port_tpid_set, _bcm_tr2_system_tpid_init). */
int bcm_hr2_port_tpid(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* B3: default VLAN and STG, MAC limit, age timer (bcm_esw_stg_init, bcm_esw_vlan_init). */
int bcm_hr2_vlan_stg(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* B5: CPU COS map, debug counter selects, per-port counter clear, port table rewrite (bcm_stat_init). */
int bcm_hr2_stat_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* B1: GE MAC init + disable (mac_uni_init, mac_uni_enable_set), TSC port credit reset/drain, CPU outer TPID (bcm_esw_port_probe). */
int bcm_hr2_port_mac(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* B4: bandwidth/scheduler reset and MMU static/dynamic limits (bcm_hu_cosq_init). */
int bcm_hr2_cosq_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* A4: IPMC VLAN and group tables 0/1 clear (soc_hurricane2_pipe_mem_clear). */
int bcm_hr2_ipmc_mem_clear(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* B6a: storm control meters (_bcm_esw_rate_init). */
int bcm_hr2_rate_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* B6b: TCP/TTL/TOS_FN tables (_bcm_field_trx_tcp_ttl_tos_init). */
int bcm_hr2_field_fn_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* B6c: IPMC replication tables (bcm_fb_ipmc_repl_init). */
int bcm_hr2_ipmc_repl_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* B6d: EGR_IPMC_CFG2 per port (bcm_esw_ipmc_egress_port_init). */
int bcm_hr2_ipmc_egress_port_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* B6e: field processor port filter and meter refresh enables (_bcm_field_hu_init). */
int bcm_hr2_field_enable(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* B6f: V4L3/V6L3 and IPMC port enables. */
int bcm_hr2_l3_port_enable(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* B6g: MMU limits by port class after bcm_hu_cosq_init (stock application values). */
int bcm_hr2_mmu_classes(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* A1: TOP PLL/soft reset. */
int bcm_hr2_top_reset(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* A2: XLPORT TSC/XGXS reset + XMAC reset pulse (XLPORT blocks in cfg->blks only). */
int bcm_hr2_tsc_reset(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* A3: IPIPE/EPIPE hardware table reset + CAM clear. */
int bcm_hr2_pipe_reset(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* B6h: per-port counter clear (Ethernet ports, then the HiGig ports). */
int bcm_hr2_stat_clear_ports(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* B6i..B6n: HiGig opcode map, mirror, L3 defaults, OAM, HiGig port up, HiGig2 mode */
int bcm_hr2_hg_opcode(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
int bcm_hr2_mirror_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
int bcm_hr2_l3_defaults(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
int bcm_hr2_oam_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
int bcm_hr2_hg_port_up(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
int bcm_hr2_hg2_mode(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* Stock application config (C1/C2): hashing, L2 age, CPU exceptions, DoS sizes, CoS WDRR weights, egress remark/IFG. */
int bcm_hr2_app_config(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* A6 SER range setup alone (SDK soc_generic_ser_init for the HR2 parity TCAM ranges). */
int bcm_hr2_ser_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
int bcm_hr2_parity_enable(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
int bcm_hr2_core_pll_load(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg);
/* Unit 1 (generated from the stock unit-1 trace): cold init = CMIC ring map/timeout/MIIM rate + the filtered write list. */
int bcm_hr2_u1_cold_init(struct bcm_cmic_unit *u, unsigned int mask, int *ops, int *errs);
/* Unit 1 TSC0 xe49/xe50 10G SFI bring-up after a chip reset (bcm_cmic_hr2_tsc.c): fw = microcode image (us48-tsc.bin). */
int bcm_hr2_u1_tsc_init(struct bcm_cmic_unit *u, const u8 *fw, size_t len);
bool bcm_hr2_u1_tsc_link(struct bcm_cmic_unit *u, u8 lane);
/* One RX restart after the first link up (#87); ms to RX lock or -errno. */
int bcm_hr2_u1_tsc_rx_restart(struct bcm_cmic_unit *u, u8 lane);
int bcm_hr2_u1_replay(struct bcm_cmic_unit *u, unsigned int mask, unsigned int first, unsigned int last, int *ops, int *errs);
size_t bcm_hr2_u1_replay_entries(void);
/* Cold init flag: run the full init even if the SBUS ring map is already set (Linux modules: every load). */
#define BCM_HR2_INIT_FORCE	0x10000
/* Copper MAC max frame: stock 0x5ee = 1518 (1500 + 14 + 4 FCS) drops VLAN-tagged full-size frames; 1522 = + one 802.1Q tag (bench #173) */
#define GE_MAX_FRAME	0x5f2

#define BCM_HR2_INIT_CPS	0x20000	/* unit 0: CMIC_CPS_RESET at stock's place in the TOP reset order (#78) */
#define BCM_HR2_INIT_ALL	0x15f	/* gen_bcm_hr2_init.py categories: 1 TOP, 2 global, 4 port, 8 tables, 16 other ports, 64 ecc */
/* Static L2X entry mac -> CPU in the port's VLAN (add or delete). */
int bcm_hr2_ge_l2_cpu(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge, const u8 *mac, bool add);
/* Copper PHY power: false = MII_CTRL POWER_DOWN (peer loses link), true = PDN clear + AN restart (#133). */
int bcm_hr2_ge_phy_power(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge, bool on);
/* GPHY link (BMSR latched, read twice); *speed = 10/100/1000 from the partner abilities. */
bool bcm_hr2_ge_link(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge, int *speed);
/* MAC speed + pause (ge->tx_pause, ge->rx_pause) + RX/TX on (link up). */
void bcm_hr2_ge_mac_up(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge, int speed);
/* Largest frame the MAC takes (FRM_LENGTH, the port) and above which the MIB counts oversize (GPORT_CNTMAXSIZE, block-wide). */
void bcm_hr2_ge_frame_max(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge, u16 frame, u16 block_max);
/* MAC RX/TX off (link down). */
void bcm_hr2_ge_mac_down(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge);
/* PORT_TAB[lport].PORT_VID back to VLAN 1, MAC off (shutdown). */
void bcm_hr2_ge_park(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge);

#endif /* BCM_CMIC_H */
