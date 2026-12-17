// SPDX-License-Identifier: GPL-2.0
/*
 * bcm-cmic HR2 unit-1 port 50 (xe1): chip programming shared by Linux and U-Boot.
 * Ported 1:1 from kernel/us48-cmic/us48_cmic_core.c; facts in docs/driver-internals.md 1, 5, 13.5, 14.
 */
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <asm/byteorder.h>
#include "bcm_cmic.h"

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
#define TX_CH			0
#define RX_CH			1
#define DCB_W1_CHAIN		BIT(16)
#define DCB_W1_SG		BIT(17)
#define DCB_W1_RELOAD		BIT(18)
#define DCB_W1_HG		BIT(19)
#define DCB_W1_STAT		BIT(20)
#define DCB_W15_DONE		BIT(31)
#define DCB_W15_ERR		BIT(18)

#define BLK_IPIPE		10
#define BLK_EPIPE		11
#define BLK_XLPORT		5
#define EPC_LINK_BMAP_64	0x46002700
#define PORT_TAB(p)		(0x04000000 + (p))
#define VLAN_TAB(i)		(0x14000000 + (i))
#define STG_TAB(i)		(0x14040000 + (i))
#define EGR_VLAN(i)		(0x100c0000 + (i))
#define EGR_VLAN_STG(i)		(0x10100000 + (i))
#define EGR_ENABLE(phys)	(0x345c0000 + (phys))	/* physical port index (#124) */
#define UMC_BLOCK_MASK(p)	(0x44000200 + (p))	/* UNKNOWN_MCAST_BLOCK_MASK_64, logical ingress port */
#define L2X			0x1c000000	/* hashed: TABLE_INSERT, no index */
#define UNIT1_MODID		1
#define XE1_PORT		BCM_HR2_XE1_PORT
#define XE1_LANE		BCM_HR2_XE1_LANE	/* TSC0 lane, XLPORT low address byte */
#define OUR_VID			BCM_HR2_PRIVATE_VID
#define BUF_SZ			BCM_HR2_BUF_SZ
#define RX_RING			BCM_HR2_RX_RING
#define ETH_ZLEN		60
#define ETH_FCS_LEN		4
/* Internal bus 1, clause 45 (INTERNAL_SEL b25, BUS_ID [24:22], C45 b21); TSC0 at address 2. */
#define MIIM_TSC0		(BIT(25) | 1 << 22 | BIT(21) | 2 << 16)
/* C45 op = address + data frame, 2 x 26 us at MDC 2.5 MHz; x1.25. Expiry logged. */
#define MIIM_WAIT_US		65
/* Abort completes after one in-flight descriptor (tens of us); 10 ms backstop, logged on expiry. */
#define ABORT_WAIT_US		10000

static u32 rd(struct bcm_cmic_unit *u, u32 off) { return readl(u->base + off); }
static void wr(struct bcm_cmic_unit *u, u32 off, u32 v) { writel(v, u->base + off); }

static int sbus(struct bcm_cmic_unit *u, u32 op, u32 blk, u32 addr, u32 *data, int words)
{
	return bcm_cmic_schan_op(u, op, blk, addr, data, words, NULL);
}

/* Set bits (bit numbers into the entry) and keep EVEN_PARITY at bit par consistent. */
static void smem_set_bits(struct bcm_cmic_unit *u, u32 blk, u32 addr, int words, int par,
			  const int *bits, int n)
{
	u32 e[4];
	int i, flips = 0;

	if (bcm_cmic_mem_read(u, blk, addr, e, words, NULL))
		return;
	for (i = 0; i < n; i++) {
		if (!(e[bits[i] / 32] & BIT(bits[i] % 32)))
			flips++;
		e[bits[i] / 32] |= BIT(bits[i] % 32);
	}
	if (flips & 1)
		e[par / 32] ^= BIT(par % 32);
	if (flips)
		bcm_cmic_mem_write(u, blk, addr, e, words);
}

static void set_even_parity(u32 *e, int par)
{
	int i, ones = 0;

	e[par / 32] &= ~BIT(par % 32);
	for (i = 0; i <= par / 32; i++)
		ones += hweight32(e[i]);
	if (ones & 1)
		e[par / 32] |= BIT(par % 32);
}

static void set_field(u32 *e, int lsb, int width, u64 v)
{
	int i;

	for (i = 0; i < width; i++)
		if (v & BIT_ULL(i))
			e[(lsb + i) / 32] |= BIT((lsb + i) % 32);
}

/*
 * Private VLAN OUR_VID with only the CPU and xe1: VLAN 1 also holds the HiGig links to unit 0.
 * Fields cloned from VLAN 1 (STG, profile, flood pointers), bitmaps replaced.
 */
static void private_vlan_init(struct bcm_cmic_unit *u)
{
	static const int stg[] = { 0, 1, 2 * XE1_PORT, 2 * XE1_PORT + 1 };	/* SP_TREE 3 = forward */
	u32 e[4], g[3], one = 1;

	if (bcm_cmic_mem_read(u, BLK_IPIPE, VLAN_TAB(1), e, 4, NULL) ||
	    bcm_cmic_mem_read(u, BLK_EPIPE, EGR_VLAN(1), g, 3, NULL))
		return;
	e[0] = BIT(0) | BIT(XE1_PORT);			/* PORT_BITMAP 0:30 */
	set_even_parity(e, 126);
	bcm_cmic_mem_write(u, BLK_IPIPE, VLAN_TAB(OUR_VID), e, 4);
	g[0] = BIT(0) | BIT(XE1_PORT) | BIT(30);	/* UT_BITMAP 0:30, PORT_BITMAP 30:30 (low bits) */
	/* PORT_BITMAP bit 30 + 27 = 57 = w1 bit 25; keep VLAN 1's EGR STG (w1 b31:28), else STG 0 = unconfigured */
	g[1] = (g[1] & 0xf0000000) | BIT(XE1_PORT - 2);
	set_even_parity(g, 76);
	bcm_cmic_mem_write(u, BLK_EPIPE, EGR_VLAN(OUR_VID), g, 3);
	smem_set_bits(u, BLK_IPIPE, STG_TAB(1), 2, 60, stg, 4);
	smem_set_bits(u, BLK_EPIPE, EGR_VLAN_STG(1), 2, 60, stg, 4);
	/* Stock's port disable leaves EGR_ENABLE = 0: every frame to xe1 dies before the MAC. Index = physical (#124). */
	bcm_cmic_mem_write(u, BLK_EPIPE, EGR_ENABLE(BCM_HR2_XE1_PHYS), &one, 1);
}

/*
 * PORT_TAB[27].PORT_VID (24:12) and, for our VLAN, CML_FLAGS_NEW/MOVE (121:4, 125:4); stock's 8 drops
 * every unicast here. cml < 0 keeps stock.
 */
static void port_vid_set(struct bcm_cmic_unit *u, u32 vid, int cml)
{
	u32 e[8];

	if (bcm_cmic_mem_read(u, BLK_IPIPE, PORT_TAB(XE1_PORT), e, 8, NULL))
		return;
	e[0] = (e[0] & 0x00ffffff) | (vid << 24);
	e[1] = (e[1] & ~0xfu) | (vid >> 8);
	if (cml >= 0 && vid == OUR_VID) {
		e[3] = (e[3] & ~(0xfu << 25 | 0x7u << 29)) | (cml & 0xf) << 25 | (cml & 0x7) << 29;
		e[4] = (e[4] & ~1u) | ((cml >> 3) & 1);
	}
	bcm_cmic_mem_write(u, BLK_IPIPE, PORT_TAB(XE1_PORT), e, 8);
}

void bcm_hr2_port_vid_restore(struct bcm_cmic_unit *u)
{
	port_vid_set(u, 1, -1);
}

static int tsc_wr(struct bcm_cmic_unit *u, u32 reg, u16 val)
{
	u32 st = 0;
	int i;

	wr(u, BCM_CMIC_MIIM_CTRL, 0);
	wr(u, BCM_CMIC_MIIM_PARAM, MIIM_TSC0 | val);
	wr(u, BCM_CMIC_MIIM_ADDR, reg);			/* devad 0 */
	wr(u, BCM_CMIC_MIIM_CTRL, BIT(0));		/* WR_START */
	for (i = 0; i < MIIM_WAIT_US; i++) {
		st = rd(u, BCM_CMIC_MIIM_STAT);
		if (st & BIT(0))
			break;
		udelay(1);
	}
	wr(u, BCM_CMIC_MIIM_CTRL, 0);
	if (!(st & BIT(0))) {
		pr_err("bcm-cmic: tsc write %04x <- %04x: no OPN_DONE in %u us\n", reg, val, MIIM_WAIT_US);
		return -ETIMEDOUT;
	}
	return 0;
}

/* TX_X4_CREDIT0 0 then CREDITENABLE | 0x21 (driver-internals 13.7); Linux us48_cmic tx_credit_cycle. */
static int tx_credit_cycle(struct bcm_cmic_unit *u)
{
	return tsc_wr(u, 0xffde, XE1_LANE) ?: tsc_wr(u, 0xc100, 0x0000) ?: tsc_wr(u, 0xc100, 0x4021);
}

/* Undo stock's port disable on "xe1" (SFP+ 1, front 49, lane 0): verified order, driver-internals 13.5. */
static int xe1_enable(struct bcm_cmic_unit *u)
{
	static const u16 seq[][2] = {
		{ 0xffde, XE1_LANE },			/* AER: lane select */
		{ 0xc138, 0x0009 },			/* RX_SIGDET: drop the forced signal-detect bits */
		{ 0xc101, 0x0084 }, { 0xc100, 0x4021 },	/* TX credits, CREDITENABLE */
		{ 0xc017, 0x2020 },			/* ANATX_DRIVER: clear ELEC_IDLE */
		{ 0xc01a, 0x0000 },			/* ANATX_CONTROL6: clear TX disable */
		{ 0xc113, 0xc1c8 }, { 0xc113, 0xc1cb },	/* TX lane reset pulse, after credits */
		{ 0xc137, 0x0001 },			/* RX lane reset release */
	};
	u32 v[2];
	int i, ret;

	/* MAC already on (warm, left by Linux/stock): only re-arm the TX credits, else the far end gets CRC errors (13.7, #17) */
	if (!bcm_cmic_reg_read(u, BLK_XLPORT, 0x60000 | XE1_LANE, v, 2, NULL) && (v[0] & 0x43) == 0x03)
		return tx_credit_cycle(u);
	for (i = 0; i < ARRAY_SIZE(seq); i++) {
		ret = tsc_wr(u, seq[i][0], seq[i][1]);
		if (ret)
			return ret;
	}
	v[0] = 7;
	bcm_cmic_reg_write(u, BLK_XLPORT, 0x20300 | XE1_LANE, v, 1);	/* XLPORT_TXFIFO_CTRL clear counts */
	v[0] = 4;
	bcm_cmic_reg_write(u, BLK_XLPORT, 0x20300 | XE1_LANE, v, 1);
	v[0] = 0x1003; v[1] = 0;				/* XLMAC_CTRL: TX_EN, RX_EN, SOFT_RESET 0 */
	bcm_cmic_reg_write(u, BLK_XLPORT, 0x60000 | XE1_LANE, v, 2);
	v[0] = 7;						/* XLMAC_CLEAR_RX_LSS_STATUS pulse */
	bcm_cmic_reg_write(u, BLK_XLPORT, 0x60c00 | XE1_LANE, v, 2);
	v[0] = 0;
	bcm_cmic_reg_write(u, BLK_XLPORT, 0x60c00 | XE1_LANE, v, 2);
	return tx_credit_cycle(u);	/* after the MAC is up: TX encoder otherwise never runs (13.7) */
}

int bcm_hr2_xe1_bringup(struct bcm_cmic_unit *u, int cml)
{
	u32 link[2];
	int ret = xe1_enable(u);

	if (ret)
		return ret;
	if (!bcm_cmic_reg_read(u, BLK_IPIPE, EPC_LINK_BMAP_64, link, 2, NULL) &&
	    (link[0] & (BIT(0) | BIT(XE1_PORT))) != (BIT(0) | BIT(XE1_PORT))) {
		link[0] |= BIT(0) | BIT(XE1_PORT);
		bcm_cmic_reg_write(u, BLK_IPIPE, EPC_LINK_BMAP_64, link, 2);
	}
	private_vlan_init(u);
	port_vid_set(u, OUR_VID, cml);
	return 0;
}

/* Static L2X entry: mac in the private VLAN -> CPU (modid 1, port 0). TX bypasses learning. */
int bcm_hr2_l2_cpu(struct bcm_cmic_unit *u, const u8 *mac, bool add)
{
	u32 e[4] = { };
	u64 m = 0;
	int i, ones = 0;

	for (i = 0; i < 6; i++)
		m = m << 8 | mac[i];
	set_field(e, 2, 12, OUR_VID);			/* VLAN_ID */
	set_field(e, 14, 48, m);			/* MAC_ADDR */
	set_field(e, 62, 6, 0);				/* PORT_NUM: CPU */
	set_field(e, 68, 7, UNIT1_MODID);		/* MODULE_ID */
	set_field(e, 91, 1, 1);				/* CPU: copy to CPU */
	set_field(e, 97, 1, 1);				/* STATIC_BIT */
	set_field(e, 99, 1, 1);				/* VALID */
	for (i = 0; i < 4; i++)
		ones += hweight32(e[i]);
	set_field(e, 100, 1, ones & 1);			/* EVEN_PARITY */
	return sbus(u, add ? BCM_SCHAN_TABLE_INSERT : BCM_SCHAN_TABLE_DELETE, BLK_IPIPE, L2X, e, 4);
}

/*
 * CPU port (physical 0) membership of private VLAN `vid`: VLAN_TAB PORT_BITMAP bit 0 (IPIPE, 0:30, EVEN_PARITY bit 126),
 * the field ge_vlan_init/private_vlan_init write (regdb/hr2_mems.tsv VLAN_TAB). Flood/broadcast copies are masked with it
 * in the IPIPE, so with the bit clear no frame is queued for the CPU (#104). Returns the previous state, or -EIO.
 */
int bcm_hr2_cpu_vlan(struct bcm_cmic_unit *u, u32 vid, bool member)
{
	u32 e[4];
	bool was;

	if (bcm_cmic_mem_read(u, BLK_IPIPE, VLAN_TAB(vid), e, 4, NULL))
		return -EIO;
	was = e[0] & 1;
	if (was != member) {
		e[0] = (e[0] & ~1u) | member;
		set_even_parity(e, 126);
		if (bcm_cmic_mem_write(u, BLK_IPIPE, VLAN_TAB(vid), e, 4))
			return -EIO;
	}
	return was;
}

void bcm_hr2_dma_abort(struct bcm_cmic_unit *u, int ch)
{
	u32 ctrl = rd(u, DMA_CTRL(ch)), stat = 0;
	int i;

	if (rd(u, DMA_STAT) & DMA_ACTIVE(ch)) {
		wr(u, DMA_CTRL(ch), ctrl | DMA_EN | DMA_ABORT);
		for (i = 0; i < ABORT_WAIT_US; i++) {
			stat = rd(u, DMA_STAT);
			if (!(stat & DMA_ACTIVE(ch)))
				break;
			udelay(1);
		}
		if (stat & DMA_ACTIVE(ch))
			pr_err("bcm-cmic: ch%d abort: still active after %u us, DMA_STAT %08x\n",
			       ch, ABORT_WAIT_US, stat);
	}
	wr(u, DMA_CTRL(ch), rd(u, DMA_CTRL(ch)) & ~(DMA_EN | DMA_ABORT));
	wr(u, DMA_DESC(ch), 0);		/* no descriptor left pointing into RAM the next stage owns */
	wr(u, DMA_STAT_CLR, BIT(ch));
}

#define CMIC_RXBUF_EP_RLS_CRED	0x1a000		/* CMIC cpureg, bit 0 RELEASE_ALL_CREDITS (OM bmd_xgsm_dma_init) */

void bcm_hr2_dma_init(struct bcm_cmic_unit *u)
{
	/* Release all credits to the EPIPE; edge-acting, so pulse it (#46: a held 1 does nothing after the EP pipe reset). */
	wr(u, CMIC_RXBUF_EP_RLS_CRED, 0);
	wr(u, CMIC_RXBUF_EP_RLS_CRED, 1);
	/* Stock's DCBs live in RAM that may be reused: stop both channels before anything else. */
	bcm_hr2_dma_abort(u, RX_CH);
	bcm_hr2_dma_abort(u, TX_CH);
	/* Keep stock's endian bits. */
	wr(u, DMA_CTRL(TX_CH), (rd(u, DMA_CTRL(TX_CH)) & DMA_ENDIAN) | DMA_DIR_TX);
	wr(u, DMA_CTRL(RX_CH), rd(u, DMA_CTRL(RX_CH)) & DMA_ENDIAN);
	wr(u, COS_CTRL_RX_0(RX_CH), 0xffffffff);
	wr(u, COS_CTRL_RX_1(RX_CH), 0xffff);
}

/* Ring: RX_RING data DCBs (CHAIN) + one RELOAD DCB pointing back at DCB 0: the engine never stops (docs/driver-internals.md 4). */
void bcm_hr2_rx_arm(struct bcm_cmic_unit *u, struct bcm_hr2_dma *d)
{
	int i;

	memset(d->rx_dcb, 0, (RX_RING + 1) * BCM_HR2_DCB_BYTES);
	for (i = 0; i < RX_RING; i++) {
		d->rx_dcb[16 * i] = cpu_to_le32(d->rx_buf_bus + i * BUF_SZ);
		d->rx_dcb[16 * i + 1] = cpu_to_le32(BUF_SZ | DCB_W1_CHAIN);
	}
	d->rx_dcb[16 * RX_RING] = cpu_to_le32(d->rx_dcb_bus);
	d->rx_dcb[16 * RX_RING + 1] = cpu_to_le32(DCB_W1_CHAIN | DCB_W1_RELOAD);
	d->rx_next = 0;
	wmb();
	wr(u, DMA_CTRL(RX_CH), rd(u, DMA_CTRL(RX_CH)) & ~DMA_EN);
	wr(u, DMA_STAT_CLR, BIT(RX_CH));
	wr(u, DMA_DESC(RX_CH), d->rx_dcb_bus);
	wr(u, DMA_CTRL(RX_CH), rd(u, DMA_CTRL(RX_CH)) | DMA_EN);
}

void bcm_hr2_rx_done(struct bcm_cmic_unit *u, struct bcm_hr2_dma *d)
{
	/* Hand the slot back: clear its status; the engine reaches it again after RX_RING-1 other frames. */
	d->rx_dcb[16 * d->rx_next + 15] = 0;
	if (d->rx_next == RX_RING - 1)		/* the RELOAD DCB also gets DONE; a stale DONE halts the engine (#46) */
		d->rx_dcb[16 * RX_RING + 15] = 0;
	wmb();
	d->rx_next = (d->rx_next + 1) % RX_RING;
}

int bcm_hr2_rx_next(struct bcm_cmic_unit *u, struct bcm_hr2_dma *d, u8 **pkt)
{
	{
		int i = d->rx_next;
		u32 w15 = le32_to_cpu(*(volatile __le32 *)&d->rx_dcb[16 * i + 15]);
		u8 *p = d->rx_buf + i * BUF_SZ;
		unsigned int len = w15 & 0xffff;

		if (!(w15 & DCB_W15_DONE))
			return 0;
		rmb();
		if ((w15 & DCB_W15_ERR) || len < ETH_ZLEN + ETH_FCS_LEN || len > BUF_SZ) {
			bcm_hr2_rx_done(u, d);
			return bcm_hr2_rx_next(u, d, pkt);
		}
		len -= ETH_FCS_LEN;
		/* CPU copy may carry our VLAN tag: drop it, keeping DA+SA. */
		if (p[12] == 0x81 && p[13] == 0x00 && (((p[14] << 8) | p[15]) & 0xfff) == (d->vid ?: OUR_VID)) {
			memmove(p + 4, p, 12);
			p += 4;
			len -= 4;
		}
		*pkt = p;
		return len;
	}
	return 0;
}

/* TX to xe1 with the module header: DCB0 = DA+SA (12 B), DCB1 = rest at +16, HG on both. */
int bcm_hr2_tx_start(struct bcm_cmic_unit *u, struct bcm_hr2_dma *d, const u8 *frame, unsigned int len)
{
	unsigned int n = len < ETH_ZLEN ? ETH_ZLEN : len;

	if (d->tx_len)
		return -EBUSY;
	if (len < 12 || n + 16 > BUF_SZ)
		return -EMSGSIZE;
	memset(d->tx_buf, 0, n + 16);		/* DCB1 reads buf[16, n + 8) */
	memcpy(d->tx_buf, frame, 12);
	memcpy(d->tx_buf + 16, frame + 12, len - 12);
	memset(d->tx_dcb, 0, 128);
	d->tx_dcb[0] = cpu_to_le32(d->tx_buf_bus);
	d->tx_dcb[1] = cpu_to_le32(12 | DCB_W1_CHAIN | DCB_W1_SG | DCB_W1_STAT | DCB_W1_HG);
	d->tx_dcb[2] = cpu_to_le32(0x81000000);
	d->tx_dcb[3] = cpu_to_le32(d->tx_port ?: XE1_PORT);
	d->tx_dcb[4] = cpu_to_le32(0x00040000);	/* txq 0 */
	d->tx_dcb[16] = cpu_to_le32(d->tx_buf_bus + 16);
	/* +4: XLMAC CRC mode is 'replace': the last 4 bytes are overwritten with the FCS, not added. */
	d->tx_dcb[17] = cpu_to_le32((n + ETH_FCS_LEN - 12) | DCB_W1_STAT | DCB_W1_HG);
	memcpy(&d->tx_dcb[18], &d->tx_dcb[2], 16);	/* header on both DCBs */
	d->tx_len = n;
	wmb();
	wr(u, DMA_DESC(TX_CH), d->tx_dcb_bus);
	wr(u, DMA_CTRL(TX_CH), rd(u, DMA_CTRL(TX_CH)) | DMA_EN);
	return 0;
}

bool bcm_hr2_tx_reap(struct bcm_cmic_unit *u, struct bcm_hr2_dma *d)
{
	if (!d->tx_len)
		return true;
	if (!(le32_to_cpu(*(volatile __le32 *)&d->tx_dcb[16 + 15]) & DCB_W15_DONE))
		return false;
	wr(u, DMA_CTRL(TX_CH), rd(u, DMA_CTRL(TX_CH)) & ~DMA_EN);
	wr(u, DMA_STAT_CLR, BIT(TX_CH));
	d->tx_len = 0;
	return true;
}

/* ---- copper ports (unit 0 front 1 = ge1); generic over block/lane/lport, from us48_cmic_core.c ---- */

#define GP_CC(l)		(0x10200 | (l))		/* GPORT UMAC COMMAND_CONFIG */
#define GP_CC_BASE		0x01800058		/* reset released, RX/TX off, 1G code (stock's final init value) */
#define GP_CC_SWRST		BIT(13)
#define GP_CC_PAUSE_IGNORE	BIT(8)			/* received pause frames ignored */
#define GP_CC_IGNORE_TX_PAUSE	BIT(28)			/* no pause frames sent */

static void gp_wr(struct bcm_cmic_unit *u, u8 blk, u32 addr, u32 val)
{
	bcm_cmic_reg_write(u, blk, addr, &val, 1);
}

static void ge_vlan_init(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge)
{
	const int cpu_stg[] = { 0, 1 }, stg_bits[] = { 2 * ge->lport, 2 * ge->lport + 1 };
	u32 e[4], g[3], one = 1, stg;
	int lp = ge->lport;

	if (bcm_cmic_mem_read(u, BLK_IPIPE, VLAN_TAB(ge->vid), e, 4, NULL) || (e[1] & BIT(6))) {	/* VALID b38 */
		pr_warn("bcm-cmic: VLAN %d not free (or unreadable): not touching\n", ge->vid);
		return;
	}
	if (bcm_cmic_mem_read(u, BLK_IPIPE, VLAN_TAB(1), e, 4, NULL) ||
	    bcm_cmic_mem_read(u, BLK_EPIPE, EGR_VLAN(1), g, 3, NULL))
		return;
	stg = (e[1] >> 7) & 0x1ff;			/* STG b39..47 */
	e[0] &= ~0x3fffffffu;				/* PORT_BITMAP 0:30 */
	e[0] |= BIT(0) | BIT(lp);
	set_even_parity(e, 126);
	bcm_cmic_mem_write(u, BLK_IPIPE, VLAN_TAB(ge->vid), e, 4);
	g[0] = 0;					/* UT_BITMAP 0:30 + PORT_BITMAP 30:30 */
	g[1] &= ~0x0fffffffu;
	g[0] |= BIT(0) | BIT(lp);
	g[0] |= BIT(30);
	g[1] |= BIT(lp - 2);				/* PORT_BITMAP bit 30 + lp = w1 bit lp - 2 */
	set_even_parity(g, 76);
	bcm_cmic_mem_write(u, BLK_EPIPE, EGR_VLAN(ge->vid), g, 3);
	/* SP_TREE state 3 = forwarding, for the CPU and this port, in the cloned STG. */
	smem_set_bits(u, BLK_IPIPE, STG_TAB(stg), 2, 60, cpu_stg, 2);
	smem_set_bits(u, BLK_IPIPE, STG_TAB(stg), 2, 60, stg_bits, 2);
	smem_set_bits(u, BLK_EPIPE, EGR_VLAN_STG(stg), 2, 60, cpu_stg, 2);
	smem_set_bits(u, BLK_EPIPE, EGR_VLAN_STG(stg), 2, 60, stg_bits, 2);
	/* Stock's port disable leaves EGR_ENABLE = 0: every frame to the port dies before the MAC. Index = physical (#124). */
	bcm_cmic_mem_write(u, BLK_EPIPE, EGR_ENABLE(ge->phys), &one, 1);
}

/* CML_FLAGS_NEW/MOVE (121:4, 125:4) 0: stock's 8 ('do HW learn') drops every unicast frame here (docs 14.4). */
static void ge_port_tab(struct bcm_cmic_unit *u, int lport, u32 vid, bool cml_off)
{
	u32 e[8];

	if (bcm_cmic_mem_read(u, BLK_IPIPE, PORT_TAB(lport), e, 8, NULL))
		return;
	e[0] = (e[0] & 0x00ffffff) | (vid << 24);
	e[1] = (e[1] & ~0xfu) | (vid >> 8);
	if (cml_off) {
		e[3] &= ~(0xfu << 25 | 0x7u << 29);
		e[4] &= ~1u;
	}
	bcm_cmic_mem_write(u, BLK_IPIPE, PORT_TAB(lport), e, 8);
}

/*
 * UNKNOWN_MCAST_BLOCK_MASK_64[lport].BLK_BITMAP bit 0 (CPU) <- 0 = regdb reset value. Stock writes 1 on every front port
 * (trace ords 60045+ u0, 62231+ u1): no 33:33 / 01:00:5e frame (IPv6 NDP) reaches the CPU in the private VLAN (#127).
 */
int bcm_hr2_umc_cpu_unblock(struct bcm_cmic_unit *u, int lport)
{
	u32 v;
	int ret = bcm_cmic_reg_read(u, BLK_IPIPE, UMC_BLOCK_MASK(lport), &v, 1, NULL);

	if (ret || !(v & BIT(0)))
		return ret;
	v &= ~BIT(0);
	return bcm_cmic_reg_write(u, BLK_IPIPE, UMC_BLOCK_MASK(lport), &v, 1);
}

/*
 * Stock meters the CPU port (MMU blk 12, MAXBUCKETCONFIG addr 0x19c00 + cos << 8, port 0): cos0 0x0004808d,
 * cos1-3 0x0001802f. That caps frames to the CPU at ~130/s (TFTP 185 KiB/s, #34). 0 = no limit, as stock writes for
 * every front port.
 */
static void cpu_meter_off(struct bcm_cmic_unit *u)
{
	u32 z[2] = { 0, 0 };
	int cos;

	for (cos = 0; cos < 4; cos++)
		bcm_cmic_reg_write(u, 12, 0x19c00 + (cos << 8), z, 2);
}

/*
 * TOP_MISC_GLOBAL_RESET (RDB 0x82b) = TOP_MII_REG_SOFT_RST | RESET_1588: resets the octal-wide top block (RDB 0x800-0xaff,
 * OpenBCM phy542xx.c:2628), so once per octal, through lane 0. No settle delay: stock 0x10d116c and OpenBCM issue the
 * next access right after it; the bits self-clear, checked by one read-back (driver-internals 12.4).
 */
static int bcm54282_top_reset(struct bcm_cmic_unit *u, u8 phy0)
{
	u16 v;
	int ret = bcm_cmic_miim_rdb_write(u, false, 0, phy0, 0x82b, 0x8400);

	ret = ret ?: bcm_cmic_miim_rdb_read(u, false, 0, phy0, 0x82b, &v);
	if (ret)
		return ret;
	if (v & 0x8400) {
		pr_err("bcm-cmic: octal phy %02x TOP_MISC_GLOBAL_RESET still %04x after the reset write\n", phy0, v);
		return -EIO;
	}
	return 0;
}

/*
 * Per-port subset of stock phy_bcm542xx_reset_setup (0x10d116c) + OM bcm56150_phy_init (driver-internals 4, 7):
 * DSP clock, DSP_TAP10, SUPER_ISOLATE off, SGMII-to-copper, AN 1000FD, SGMII auto-detect, LED traffic, EXT_PKT_LEN.
 * Not done: per-port MII reset, EEE off, LED selectors/LED_CTRL/LED_GPIO (stock does them).
 */
static int bcm54282_link_init(struct bcm_cmic_unit *u, u8 phy)
{
	u16 val;
	int ret;

	/* MII_AUX_CTRL (reg 0x18 shadow 000) = ENABLE_DSP_CLOCK | RESERVED: OM step 2, OpenBCM phy542xx.c:2653. */
	ret = bcm_cmic_miim_write(u, false, 0, phy, 0x18, 0x0c00);
	ret = ret ?: bcm_cmic_miim_rdb_write(u, false, 0, phy, 0x125, 0x011b);	/* DSP_TAP10: stock + OM */
	ret = ret ?: bcm_cmic_miim_rdb_read(u, false, 0, phy, 0x02a, &val);	/* POWER_MII_CTRL */
	if (!ret && (val & BIT(5)))
		ret = bcm_cmic_miim_rdb_write(u, false, 0, phy, 0x02a, val & ~BIT(5));	/* SUPER_ISOLATE = 0 */
	ret = ret ?: bcm_cmic_miim_shadow_read(u, false, 0, phy, 0x1f, &val);	/* MODE_CTRL */
	ret = ret ?: bcm_cmic_miim_shadow_write(u, false, 0, phy, 0x1f, val & 0x03ff & ~(BIT(1) | BIT(2)));	/* MODE_SEL 0 */
	ret = ret ?: bcm_cmic_miim_write(u, false, 0, phy, 9, 0x0600);		/* GB_CTRL: SWITCH_DEV, 1000T FD */
	ret = ret ?: bcm_cmic_miim_write(u, false, 0, phy, 0, 0x1340);		/* AN + restart, FD, 1000, PDN 0 */
	ret = ret ?: bcm_cmic_miim_shadow_read(u, false, 0, phy, 0x15, &val);	/* SGMII_SLAVE */
	ret = ret ?: bcm_cmic_miim_shadow_write(u, false, 0, phy, 0x15, (val & 0x03ff) | BIT(0));	/* AUTO_DETECT */
	/* AUTO_DETECT_MEDIUM whole = QFSD_WITH_SYNC_STATUS, rest 0: OM step 5. */
	ret = ret ?: bcm_cmic_miim_shadow_write(u, false, 0, phy, 0x1e, BIT(5));
	ret = ret ?: bcm_cmic_miim_read(u, false, 0, phy, 0x10, &val);		/* MII_PHY_ECR */
	ret = ret ?: bcm_cmic_miim_write(u, false, 0, phy, 0x10, val | BIT(5));	/* LED_TRAFFIC_EN */
	/* MII_AUX_CTRL = 0x0c00 | EXT_PKT_LEN (b14): OM step 5. */
	return ret ?: bcm_cmic_miim_write(u, false, 0, phy, 0x18, 0x4c00);
}

int bcm_hr2_ge_bringup(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge)
{
	u8 b = ge->blk, l = ge->lane;
	u32 link[2];
	int ret;

	/* Stock's per-lane copper MAC init (docs/driver-internals.md 12): MAC left RX/TX off. */
	if (!ge->blk_ready) {
		gp_wr(u, b, 0x02020000, 2);		/* GPORT_CONFIG (block-wide): CLR_CNT, then run with GPORT_EN */
		gp_wr(u, b, 0x02020000, 3);
		gp_wr(u, b, 0x02020000, 1);
		gp_wr(u, b, 0x02020800, GE_MAX_FRAME);	/* GPORT_CNTMAXSIZE (block-wide) */
	}
	gp_wr(u, b, 0x10500 | l, GE_MAX_FRAME);	/* FRM_LENGTH */
	gp_wr(u, b, GP_CC(l), 0x01802058);
	gp_wr(u, b, 0x1cc00 | l, 0x2c000);		/* PAUSE_CONTROL */
	gp_wr(u, b, 0x10600 | l, 0xffff);		/* PAUSE_QUANT */
	gp_wr(u, b, 0x11700 | l, 0xc);			/* TX_IPG_LENGTH */
	gp_wr(u, b, GP_CC(l), GP_CC_BASE);
	if (ge->external_phy && !ge->blk_ready)
		ret = bcm54282_top_reset(u, ge->phy - l);
	else
		ret = 0;
	if (!ge->phy_managed) {
		if (ge->external_phy)
			ret = ret ?: bcm54282_link_init(u, ge->phy);
		else
			/* Integrated GPHY powers up with BMCR PDN set: AN enable + restart + FD + 1000, PDN clear (OM step 4). */
			ret = ret ?: bcm_cmic_miim_write(u, true, 0, ge->phy, 0, 0x1340);
	}
	if (ret)
		return ret;
	cpu_meter_off(u);
	ge_vlan_init(u, ge);
	ge_port_tab(u, ge->lport, ge->vid, true);
	bcm_hr2_umc_cpu_unblock(u, ge->lport);
	if (!bcm_cmic_reg_read(u, BLK_IPIPE, EPC_LINK_BMAP_64, link, 2, NULL)) {
		link[0] |= BIT(0) | BIT(ge->lport);
		bcm_cmic_reg_write(u, BLK_IPIPE, EPC_LINK_BMAP_64, link, 2);
	}
	return 0;
}

int bcm_hr2_ge_l2_cpu(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge, const u8 *mac, bool add)
{
	u32 e[4] = { };
	u64 m = 0;
	int i, ones = 0;

	for (i = 0; i < 6; i++)
		m = m << 8 | mac[i];
	set_field(e, 2, 12, ge->vid);			/* VLAN_ID */
	set_field(e, 14, 48, m);			/* MAC_ADDR */
	set_field(e, 68, 7, ge->modid);			/* MODULE_ID, PORT_NUM 0 = CPU */
	set_field(e, 91, 1, 1);				/* CPU: copy to CPU */
	set_field(e, 97, 1, 1);				/* STATIC_BIT */
	set_field(e, 99, 1, 1);				/* VALID */
	for (i = 0; i < 4; i++)
		ones += hweight32(e[i]);
	set_field(e, 100, 1, ones & 1);			/* EVEN_PARITY */
	return sbus(u, add ? BCM_SCHAN_TABLE_INSERT : BCM_SCHAN_TABLE_DELETE, BLK_IPIPE, L2X, e, 4);
}

/*
 * MII_CTRL b11 POWER_DOWN (IEEE 802.3 22.2.4.1.5): RMW set, as SDK phy_bcm542xx_enable_set / phy_54680_enable_set(0).
 * Up = the bring-up's MII_CTRL 0x1340 (PDN 0, AN + restart), so the link renegotiates.
 */
int bcm_hr2_ge_phy_power(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge, bool on)
{
	bool internal = !ge->external_phy;
	u16 v;
	int ret;

	if (on)
		return bcm_cmic_miim_write(u, internal, 0, ge->phy, 0, 0x1340);
	ret = bcm_cmic_miim_read(u, internal, 0, ge->phy, 0, &v);
	return ret ?: bcm_cmic_miim_write(u, internal, 0, ge->phy, 0, v | BIT(11));
}

bool bcm_hr2_ge_link(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge, int *speed)
{
	u16 bmsr = 0, lpa = 0, st1000 = 0;
	bool internal = !ge->external_phy;

	/* Any failed read = link unknown = down: decoding a stale 0 would report "up 10M" (#46 flap). */
	if (bcm_cmic_miim_read(u, internal, 0, ge->phy, 1, &bmsr) ||
	    bcm_cmic_miim_read(u, internal, 0, ge->phy, 1, &bmsr) ||
	    bcm_cmic_miim_read(u, internal, 0, ge->phy, 5, &lpa) ||
	    bcm_cmic_miim_read(u, internal, 0, ge->phy, 10, &st1000))
		return false;
	*speed = (st1000 & BIT(11)) ? 1000 : (lpa & (BIT(8) | BIT(7))) ? 100 : 10;
	return bmsr & BIT(2);
}

/*
 * Stock's CC sequence: reset pulse, speed (ETH_SPEED [3:2]: 2 -> 1G, 1 -> 100M), then TX_ENA | RX_ENA. Pause as
 * negotiated (OpenBCM unimac mac_uni_pause_set: the two ignore bits under the reset pulse).
 */
void bcm_hr2_ge_mac_up(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge, int speed)
{
	u32 sp = speed == 1000 ? 8 : speed == 100 ? 4 : 0;
	u32 cc = (GP_CC_BASE & ~0xfu) | sp;

	if (!ge->tx_pause)
		cc |= GP_CC_IGNORE_TX_PAUSE;
	if (!ge->rx_pause)
		cc |= GP_CC_PAUSE_IGNORE;

	gp_wr(u, ge->blk, GP_CC(ge->lane), cc | GP_CC_SWRST);
	gp_wr(u, ge->blk, GP_CC(ge->lane), cc);
	gp_wr(u, ge->blk, GP_CC(ge->lane), cc | 3);
}

/*
 * OpenBCM mac_uni_frame_max_set: a running RX is switched off around the FRM_LENGTH write, after the time the largest
 * frame takes at 10M (16 KB: 13 ms).
 */
void bcm_hr2_ge_frame_max(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge, u16 frame, u16 block_max)
{
	u32 cc;
	bool rx = !bcm_cmic_reg_read(u, ge->blk, GP_CC(ge->lane), &cc, 1, NULL) && (cc & BIT(1));	/* RX_ENA */

	if (rx) {
		gp_wr(u, ge->blk, GP_CC(ge->lane), cc & ~BIT(1));
		mdelay(14);
	}
	gp_wr(u, ge->blk, 0x10500 | ge->lane, frame);		/* FRM_LENGTH */
	if (rx)
		gp_wr(u, ge->blk, GP_CC(ge->lane), cc);
	gp_wr(u, ge->blk, 0x02020800, block_max);		/* GPORT_CNTMAXSIZE */
}

void bcm_hr2_ge_mac_down(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge)
{
	gp_wr(u, ge->blk, GP_CC(ge->lane), GP_CC_BASE);
}

void bcm_hr2_ge_park(struct bcm_cmic_unit *u, const struct bcm_hr2_ge *ge)
{
	bcm_hr2_ge_mac_down(u, ge);
	ge_port_tab(u, ge->lport, 1, false);
}
