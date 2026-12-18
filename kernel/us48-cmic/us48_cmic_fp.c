// SPDX-License-Identifier: GPL-2.0
/*
 * Ingress field processor (FP_TCAM) offload of per-port flower rules: tc flower / nft netdev `flags offload`
 * (TC_SETUP_BLOCK, clsact ingress). Stateless match + drop / trap / redirect / priority / egress queue, per-rule HW
 * counter (#241).
 * A VLAN match (flower vlan_id) is the VLAN the ASIC classified the frame into: its tag, or the port's PVID untagged.
 */
#include <linux/etherdevice.h>
#include <linux/module.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>

#include "us48_cmic.h"

/* Memories (IPIPE), regdb/hr2_regs.py; index = slice * 256 + entry for the 2048-entry tables. */
#define FP_TCAM(i)		(0x3c040000 + (i))	/* 15 w: VALID 0:2, FULL_KEY 2:234, FULL_MASK 236:234 */
#define FP_POLICY(i)		(0x3c0c0000 + (i))	/* 8 w, EVEN_PARITY 229 */
#define FP_COUNTER(i)		(0x3c140000 + (i))	/* 3 w: PACKET 0:29, BYTE 29:35, EVEN_PARITY 65 */
#define FP_GMASK(i)		(0x3c180000 + (i))	/* 3 w: VALID 0, FULL_KEY 1:37 (IPBM 1:30), FULL_MASK 38:37 */
#define FP_PORT_FIELD_SEL(p)	(0x38000000 + (p))	/* 5 w: SLICEn F1/F2/F3 at 15n + 0/4/8, 4 b each */
#define FP_SLICE_MAP		0x3c080000		/* 2 w: virtual n -> physical 3n:3, group 24+3n:3 */
#define TCAM_W			15
#define POL_W			8
#define FP_ENT			256			/* TCAM index stride per slice */
#define FP_CAP			64			/* entries per slice: from index 64 on an entry overwrites index - 64 (measured on
							 * BCM53344, 2026-12-18; SDK feature.c says field_slice_size128) */
#define FP_NSLICE		3			/* user rule slices: 0 = IPv4, 1 = MAC, 2 = QoS */
#define FP_SYS_SLICE		3			/* driver rules: CPU queue classes (us48_cmic_cpuq.c) */
#define FP_SYS_HOST		2			/* system slice index + lport: that port's MAC if outside the us48 prefix */
#define FP_SYS_ANY		(FP_CAP - 1)		/* system slice index of the catch-all, after everything else */
/* Logical -> physical slice. A higher physical slice wins conflicting actions: user rules beat the system defaults. */
#define FP_PHYS(s)		((s) == FP_SYS_SLICE ? 0 : (s) + 1)

/* Key bit = 3 + qualifier offset (KEY), 237 + offset (MASK); offsets = SDK hurricane2/field.c ingress qualifiers. */
#define K_KEY			3
#define K_MASK			237
#define Q_IPTYPE		12	/* FIXED: IpType, IPv4 any = 0/0xe (SDK trx _bcm_field_trx_qualify_ip_type) */
#define Q_SRCPORT		206	/* F1 sel 1: SrcPort GLP, port 0:6, modid 6:8, trunk 14 */
#define Q_TCP			69	/* F2 sel 0 (slice 0): TcpControl 6 b */
#define Q_TOS			77
#define Q_DPORT			85
#define Q_SPORT			101
#define Q_PROTO			117
#define Q_DIP			125
#define Q_SIP			157
#define Q_ETYPE_F2		77	/* F2 sel 5 (slice 1): EtherType, SrcMac, DstMac */
#define Q_SMAC			93
#define Q_DMAC			141
#define Q_OVID			24	/* F3 sel 3 (both user slices): OuterVlanId 12 b, the VLAN the ASIC gave the frame */
/* F1, F2, F3 per physical slice (system, IPv4, MAC, QoS). Port match is in the key: FP_GLOBAL_MASK_TCAM IPBM is
 * ignored on BCM53344 (#241). The QoS slice has the MAC slice's key. */
static const u8 fp_sel[FP_SYS_SLICE + 1][3] = { { 1, 5, 0 }, { 1, 0, 3 }, { 1, 5, 3 }, { 1, 5, 3 } };

/* FP_POLICY_TABLE fields (lsb) and SDK trx/field.c action values; G/Y/R = meter colours, all set alike. */
#define P_R_DROP		147
#define P_Y_DROP		164
#define P_G_DROP		181
#define P_R_CPU			142
#define P_Y_CPU			159
#define P_G_CPU			186
#define P_G_REDIR		183	/* G_PACKET_REDIRECTION 3 b: 1 = REDIRECTION is a DGLP */
#define P_REDIR			42	/* REDIRECTION 15 b: modid << 6 | port */
#define P_R_CHPRI		151
#define P_Y_CHPRI		168
#define P_G_CHPRI		192	/* 1 = new COS (egress queue); 5 = new internal priority (unused: also the COS since the
					 * stock COS map, bcm_hr2_app_config) */
#define P_R_PRI			21
#define P_Y_PRI			26
#define P_G_PRI			31
#define P_CH_CPU_COS		139	/* CHANGE_CPU_COS: CPU_COS is the CPU queue, whatever the internal priority */
#define P_CPU_COS		36	/* 6 b */
#define P_CTR_MODE		125	/* 1 = count in the even counter of the pair, 2 = odd */
#define P_CTR_IDX		128	/* 7 b: pair within the slice */
#define P_PARITY		229

/* One clsact block bound to a port; rules belong to it. dead = port left its netns (nft keeps the cb, sends nothing). */
struct fp_bind {
	struct us48_port *p;
	bool dead;
	bool egress;			/* clsact egress block: matchall mirror only */
};

/*
 * One match + actions in hardware for the ports in lports (same unit), one HW counter. Identical tc rules of several
 * ports (same prio, key and actions; no other rule of that prio in the slice, so each port's order holds) share it:
 * its entries cover lports with aligned SrcPort blocks (fp_cover), ge2..ge24 in 5 entries instead of 23, or in 1 entry
 * behind the slice's shield (fp_layout).
 */
struct fp_rule {
	struct list_head node;		/* slice list, TCAM order */
	struct list_head membs;		/* struct fp_memb: the tc rules it stands for */
	u32 prio;
	u32 lports;
	u8 slice;
	u8 ctr;				/* counter within the slice, even, < 2 * FP_CAP */
	u8 nent, nnent;			/* entries in hardware / after fp_layout */
	int idx, nidx;			/* first entry in hardware (-1: none) / after fp_layout */
	u32 cov, ncov;			/* lports its entries cover in hardware / after fp_layout: lports, or plus the shield */
	bool dirty, skip;		/* skip: the shield, entries without action or counter */
	u32 dm[TCAM_W], pol[POL_W];	/* key + mask (not X/Y) without SrcPort; policy without counter */
};

/* One tc rule of one port; its stats are its rule's counter (shared: the hits of all its ports). */
struct fp_memb {
	struct list_head node;
	struct fp_rule *r;
	unsigned long cookie;
	struct fp_bind *b;
	struct us48_port *p;
	u64 pkts, bytes;		/* HW totals at the last stats query */
	unsigned long lastused;
};

struct fp_unit {
	bool ready;
	struct list_head rules[FP_NSLICE];
	struct fp_rule shield[FP_NSLICE];	/* first entries of the slice: lports without a rule there, no action */
	DECLARE_BITMAP(ctr_used, FP_ENT * FP_NSLICE);
	int n[FP_NSLICE];		/* entries in use */
	u8 host[32][ETH_ALEN];		/* by lport: the port's MAC if outside the us48 prefix, else zero */
};

static struct fp_unit fp_u[2];		/* by modid */
static DEFINE_MUTEX(fp_mutex);
static LIST_HEAD(fp_cb_list);

static void bput(u32 *e, unsigned int lsb, unsigned int w, u64 v)
{
	unsigned int i;

	for (i = 0; i < w; i++) {
		u32 m = BIT((lsb + i) % 32);

		if (v & BIT_ULL(i))
			e[(lsb + i) / 32] |= m;
		else
			e[(lsb + i) / 32] &= ~m;
	}
}

static u64 bget(const u32 *e, unsigned int lsb, unsigned int w)
{
	u64 v = 0;
	unsigned int i;

	for (i = 0; i < w; i++)
		if (e[(lsb + i) / 32] & BIT((lsb + i) % 32))
			v |= BIT_ULL(i);
	return v;
}

static void kput(u32 *t, unsigned int q, unsigned int w, u64 key, u64 mask)
{
	bput(t, K_KEY + q, w, key & mask);
	bput(t, K_MASK + q, w, mask);
}

/* HR2 TCAMs are X/Y: X = KEY & MASK in KEY, Y = KEY | ~MASK in MASK (same as l2u_dm_to_xy, SDK _soc_mem_tcam_dm_to_xy). */
static void dm_to_xy(u32 *e, unsigned int key, unsigned int mask, unsigned int w)
{
	unsigned int i;

	for (i = 0; i < w; i++) {
		bool k = bget(e, key + i, 1), m = bget(e, mask + i, 1);

		bput(e, key + i, 1, k && m);
		bput(e, mask + i, 1, k || !m);
	}
}

static void pol_parity(u32 *e)
{
	int i, ones = 0;

	bput(e, P_PARITY, 1, 0);
	for (i = 0; i < POL_W; i++)
		ones += hweight32(e[i]);
	bput(e, P_PARITY, 1, ones & 1);
}

static int mwr(struct us48_cmic *u, u32 a, u32 *e, int w)
{
	return us48_sbus(u, BCM_SCHAN_WRITE_MEM, BLK_IPIPE, a, e, w);
}

static int mrd(struct us48_cmic *u, u32 a, u32 *e, int w)
{
	return us48_sbus(u, BCM_SCHAN_READ_MEM, BLK_IPIPE, a, e, w);
}

/* Key selectors of our slices on every port, identity slice map. Once per unit, first bind. */
static int fp_unit_setup(struct us48_cmic *u)
{
	struct fp_unit *f = &fp_u[u->modid];
	u32 e[5], map[2];
	int p, s, ret;

	if (f->ready)
		return 0;
	for (p = 0; p < 30; p++) {
		ret = mrd(u, FP_PORT_FIELD_SEL(p), e, 5);
		if (ret)
			return ret;
		for (s = 0; s < ARRAY_SIZE(fp_sel); s++) {
			bput(e, 15 * s, 4, fp_sel[s][0]);
			bput(e, 15 * s + 4, 4, fp_sel[s][1]);
			bput(e, 15 * s + 8, 4, fp_sel[s][2]);
		}
		ret = mwr(u, FP_PORT_FIELD_SEL(p), e, 5);
		if (ret)
			return ret;
	}
	ret = mrd(u, FP_SLICE_MAP, map, 2);
	if (ret)
		return ret;
	for (s = 0; s < 8; s++) {
		bput(map, 3 * s, 3, s);
		bput(map, 24 + 3 * s, 3, s);
	}
	ret = mwr(u, FP_SLICE_MAP, map, 2);
	if (ret)
		return ret;
	for (s = 0; s < FP_NSLICE; s++)
		INIT_LIST_HEAD(&f->rules[s]);
	for (s = 0; s < FP_NSLICE; s++)
		f->shield[s] = (struct fp_rule){ .slice = s, .skip = true };
	f->ready = true;
	dev_info(u->dev, "fp: slices keyed: 0 system, 1 IPv4, 2 MAC, 3 QoS\n");
	return 0;
}

static u32 ctr_addr(const struct fp_rule *r)
{
	return FP_COUNTER(FP_PHYS(r->slice) * FP_ENT + r->ctr);
}

/* Entry at slice index i: TCAM invalid first so no packet sees the key with the old policy. */
static int fp_write(struct us48_cmic *u, int slice, int i, u32 *tcam, u32 *pol)
{
	u32 hw = FP_PHYS(slice) * FP_ENT + i, zero[TCAM_W] = {}, g[3] = {};

	dm_to_xy(g, 1, 38, 37);		/* IPBM don't care; VALID still required (SDK trx field.c, HR2) */
	bput(g, 0, 1, 1);
	return mwr(u, FP_TCAM(hw), zero, TCAM_W) ?: mwr(u, FP_POLICY(hw), pol, POL_W) ?:
	       mwr(u, FP_GMASK(hw), g, 3) ?: mwr(u, FP_TCAM(hw), tcam, TCAM_W);
}

static int fp_clear(struct us48_cmic *u, int slice, int i)
{
	u32 hw = FP_PHYS(slice) * FP_ENT + i, z[TCAM_W] = {};

	return mwr(u, FP_TCAM(hw), z, TCAM_W) ?: mwr(u, FP_GMASK(hw), z, 3) ?: mwr(u, FP_POLICY(hw), z, POL_W);
}

/* Aligned lport blocks that cover lports exactly: port value and 6-bit port mask each. At most 16. */
static int fp_cover(u32 lports, u8 *val, u8 *msk)
{
	int n = 0, lp = 0, sz;

	while (lp < 32) {
		if (!(lports & BIT(lp))) {
			lp++;
			continue;
		}
		for (sz = 32; sz > 1; sz >>= 1)
			if (!(lp & (sz - 1)) && ((u64)lports >> lp & (BIT_ULL(sz) - 1)) == BIT_ULL(sz) - 1)
				break;
		val[n] = lp;
		msk[n++] = 0x3f & ~(sz - 1);
		lp += sz;
	}
	return n;
}

/* Rule r at its new place (nidx): an entry per port block, each with r's policy and counter. */
static int fp_write_rule(struct us48_cmic *u, struct fp_rule *r)
{
	u32 t[TCAM_W], pol[POL_W];
	u8 val[16], msk[16];
	int k, n = r->ncov ? fp_cover(r->ncov, val, msk) : 0, ret = 0;

	memcpy(pol, r->pol, sizeof(pol));
	if (!r->skip) {
		bput(pol, P_CTR_MODE, 3, 1 + (r->ctr & 1));
		bput(pol, P_CTR_IDX, 7, r->ctr >> 1);
	}
	pol_parity(pol);
	for (k = 0; k < n && !ret; k++) {
		memcpy(t, r->dm, sizeof(t));
		kput(t, Q_SRCPORT, 15, (u->modid & 0xff) << 6 | val[k], 0x7fc0 | msk[k]);
		dm_to_xy(t, 2, 236, 234);
		bput(t, 0, 2, 3);
		ret = fp_write(u, r->slice, r->nidx + k, t, pol);
	}
	if (!ret) {
		r->idx = r->nidx;
		r->nent = r->nnent;
		r->cov = r->ncov;
		r->dirty = false;
	}
	return ret;
}

/* Entries with shield sh first and rules widened by wide where that takes fewer: nidx, nnent, ncov set; total back. */
static int fp_plan(struct fp_unit *f, int slice, u32 sh, u32 wide)
{
	struct fp_rule *h = &f->shield[slice], *r;
	u8 val[16], msk[16];
	int n, e, w;

	h->nidx = 0;
	h->ncov = sh;
	h->nnent = sh ? fp_cover(sh, val, msk) : 0;
	n = h->nnent;
	list_for_each_entry(r, &f->rules[slice], node) {
		e = fp_cover(r->lports, val, msk);
		w = wide ? fp_cover(r->lports | wide, val, msk) : e;
		r->ncov = w < e ? r->lports | wide : r->lports;
		r->nnent = min(e, w);
		r->nidx = n;
		n += r->nnent;
	}
	return n;
}

static bool fp_moves_up(struct fp_rule *r)
{
	return r->dirty && (r->nidx < r->idx || (r->nidx == r->idx && r->nnent <= r->nent));
}

/*
 * Plan written: rules that moved or changed. -ENOSPC (nothing written) past FP_CAP. Rules that move up or keep their
 * entries go first-to-last, the others last-to-first: a rule overwrites only entries already moved or freed, so every
 * rule stays in hardware throughout. The shield goes first in both passes' order.
 */
static int fp_place(struct us48_cmic *u, int slice, u32 sh, u32 wide)
{
	struct fp_unit *f = &fp_u[u->modid];
	struct fp_rule *h = &f->shield[slice], *r;
	int n = fp_plan(f, slice, sh, wide), ret = 0;

	if (n > FP_CAP)
		return -ENOSPC;
	h->dirty |= h->nidx != h->idx || h->nnent != h->nent || h->ncov != h->cov;
	list_for_each_entry(r, &f->rules[slice], node)
		r->dirty |= r->nidx != r->idx || r->nnent != r->nent || r->ncov != r->cov;
	if (fp_moves_up(h))
		ret = fp_write_rule(u, h);
	list_for_each_entry(r, &f->rules[slice], node)
		if (!ret && fp_moves_up(r))
			ret = fp_write_rule(u, r);
	list_for_each_entry_reverse(r, &f->rules[slice], node)
		if (!ret && r->dirty)
			ret = fp_write_rule(u, r);
	if (!ret && h->dirty)
		ret = fp_write_rule(u, h);
	for (; !ret && f->n[slice] > n; f->n[slice]--)
		ret = fp_clear(u, slice, f->n[slice] - 1);
	if (!ret)
		f->n[slice] = n;
	return ret;
}

/*
 * Slice laid out again in list order. IPBM is ignored on BCM53344 (#241), so a rule matches ports by SrcPort blocks.
 * The shield: first entries without action for every lport that has no rule in the slice; its frames end the slice
 * there. Behind it a rule may cover its lports plus the shield's, which aligns better: ge2..ge24 take 1 entry, not 5.
 * Used only when it saves entries. A shield change goes in two steps, so no frame ever meets a rule of other ports:
 * first the old and new shield together with rules widened by both only, then the new layout.
 */
static int fp_layout(struct us48_cmic *u, int slice)
{
	struct fp_unit *f = &fp_u[u->modid];
	u32 used = 0, sh, old = f->shield[slice].cov;
	struct fp_rule *r;
	int ret, n = fp_plan(f, slice, 0, 0);

	list_for_each_entry(r, &f->rules[slice], node)
		used |= r->lports;
	sh = ~used;
	if (!used || fp_plan(f, slice, sh, sh) >= n)
		sh = 0;
	else
		n = fp_plan(f, slice, sh, sh);
	if (n > FP_CAP)
		return -ENOSPC;
	if (old != sh && fp_plan(f, slice, old | sh, old & sh) <= FP_CAP) {
		ret = fp_place(u, slice, old | sh, old & sh);
		if (ret)
			return ret;
	}
	return fp_place(u, slice, sh, sh);
}

/* extack wants a literal */
#define fp_reject(c, why)	({ NL_SET_ERR_MSG_MOD((c)->common.extack, why); -EOPNOTSUPP; })

#define FP_KEYS	(BIT_ULL(FLOW_DISSECTOR_KEY_CONTROL) | BIT_ULL(FLOW_DISSECTOR_KEY_BASIC) | \
		 BIT_ULL(FLOW_DISSECTOR_KEY_ETH_ADDRS) | BIT_ULL(FLOW_DISSECTOR_KEY_IPV4_ADDRS) | \
		 BIT_ULL(FLOW_DISSECTOR_KEY_PORTS) | BIT_ULL(FLOW_DISSECTOR_KEY_IP) | BIT_ULL(FLOW_DISSECTOR_KEY_TCP) | \
		 BIT_ULL(FLOW_DISSECTOR_KEY_VLAN))

/* flower match -> TCAM key/mask (no port) + slice. */
static int fp_key(struct flow_cls_offload *c, struct fp_rule *r)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(c);
	u64 used = rule->match.dissector->used_keys;
	struct flow_match_basic basic = {};
	bool mac = false, l3 = false;	/* mac: only for the reject below */
	u16 et = 0, etm = 0;

	if (used & ~FP_KEYS)
		return fp_reject(c, "us48 fp: match key not offloadable (EtherType, MACs, VLAN ID, IPv4 5-tuple, TOS, TCP flags only)");
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC)) {
		flow_rule_match_basic(rule, &basic);
		et = ntohs(basic.key->n_proto);
		etm = ntohs(basic.mask->n_proto);
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CONTROL)) {
		struct flow_match_control m;

		flow_rule_match_control(rule, &m);
		if (m.mask->flags)
			return fp_reject(c, "us48 fp: fragment flags not offloadable");
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ETH_ADDRS)) {
		struct flow_match_eth_addrs m;

		flow_rule_match_eth_addrs(rule, &m);
		mac = !is_zero_ether_addr(m.mask->src) || !is_zero_ether_addr(m.mask->dst);
		kput(r->dm, Q_SMAC, 48, ether_addr_to_u64(m.key->src), ether_addr_to_u64(m.mask->src));
		kput(r->dm, Q_DMAC, 48, ether_addr_to_u64(m.key->dst), ether_addr_to_u64(m.mask->dst));
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN)) {
		struct flow_match_vlan m;

		flow_rule_match_vlan(rule, &m);
		if (m.mask->vlan_priority || m.mask->vlan_dei || (m.mask->vlan_tpid && m.key->vlan_tpid != htons(ETH_P_8021Q)))
			return fp_reject(c, "us48 fp: VLAN match on the 802.1Q VLAN ID only");
		kput(r->dm, Q_OVID, 12, m.key->vlan_id, m.mask->vlan_id);
	}
	if (basic.mask && basic.mask->ip_proto) {
		kput(r->dm, Q_PROTO, 8, basic.key->ip_proto, basic.mask->ip_proto);
		l3 = true;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS)) {
		struct flow_match_ipv4_addrs m;

		flow_rule_match_ipv4_addrs(rule, &m);
		kput(r->dm, Q_SIP, 32, ntohl(m.key->src), ntohl(m.mask->src));
		kput(r->dm, Q_DIP, 32, ntohl(m.key->dst), ntohl(m.mask->dst));
		l3 |= m.mask->src || m.mask->dst;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS)) {
		struct flow_match_ports m;

		flow_rule_match_ports(rule, &m);
		kput(r->dm, Q_SPORT, 16, ntohs(m.key->src), ntohs(m.mask->src));
		kput(r->dm, Q_DPORT, 16, ntohs(m.key->dst), ntohs(m.mask->dst));
		l3 |= m.mask->src || m.mask->dst;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IP)) {
		struct flow_match_ip m;

		flow_rule_match_ip(rule, &m);
		if (m.mask->ttl)
			return fp_reject(c, "us48 fp: TTL match not offloadable");
		kput(r->dm, Q_TOS, 8, m.key->tos, m.mask->tos);
		l3 |= m.mask->tos;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_TCP)) {
		struct flow_match_tcp m;

		flow_rule_match_tcp(rule, &m);
		kput(r->dm, Q_TCP, 6, ntohs(m.key->flags), ntohs(m.mask->flags) & 0x3f);
		l3 |= m.mask->flags;
	}
	if (mac && l3)
		return fp_reject(c, "us48 fp: MAC and IPv4 fields in one rule not offloadable (separate key slices)");
	if (l3 && (etm != 0xffff || et != ETH_P_IP))
		return fp_reject(c, "us48 fp: IPv4 fields need EtherType 0x0800");
	/* slice 0 = IPv4 (F2 sel 0, IpType), slice 1 = L2 (F2 sel 5: EtherType, MACs); fp_actions moves a QoS-only L2
	 * rule to slice 2 */
	r->slice = !l3;
	if (l3)
		kput(r->dm, Q_IPTYPE, 4, 0, 0xe);
	else
		kput(r->dm, Q_ETYPE_F2, 16, et, etm);
	return 0;	/* SrcPort, X/Y, VALID: fp_write_rule */
}

static void pol3(u32 *e, unsigned int r, unsigned int y, unsigned int g, unsigned int w, u64 v)
{
	bput(e, r, w, v);
	bput(e, y, w, v);
	bput(e, g, w, v);
}

/* flower actions -> FP_POLICY_TABLE. */
static int fp_actions(struct flow_cls_offload *c, struct fp_rule *r)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(c);
	struct flow_action_entry *a;
	struct us48_port *t;
	u32 q;
	int i, other = 0;

	flow_action_for_each(i, a, &rule->action) {
		other |= a->id != FLOW_ACTION_PRIORITY && a->id != FLOW_ACTION_RX_QUEUE_MAPPING;
		switch (a->id) {
		case FLOW_ACTION_ACCEPT:	/* DropCancel: also overrides a drop from the other slice */
			pol3(r->pol, P_R_DROP, P_Y_DROP, P_G_DROP, 2, 2);
			break;
		case FLOW_ACTION_DROP:
			pol3(r->pol, P_R_DROP, P_Y_DROP, P_G_DROP, 2, 1);
			break;
		case FLOW_ACTION_TRAP:
			pol3(r->pol, P_R_CPU, P_Y_CPU, P_G_CPU, 3, 1);
			pol3(r->pol, P_R_DROP, P_Y_DROP, P_G_DROP, 2, 1);
			break;
		case FLOW_ACTION_REDIRECT:
			if (!a->dev || !us48_is_port(a->dev))
				return fp_reject(c, "us48 fp: redirect target is not a switch port");
			t = netdev_priv(a->dev);
			bput(r->pol, P_G_REDIR, 3, 1);
			bput(r->pol, P_REDIR, 15, (t->u->modid & 0x7f) << 6 | (t->cfg->lport & 0x3f));
			break;
		case FLOW_ACTION_PRIORITY:	/* skbedit priority N: CPU queue N */
		case FLOW_ACTION_RX_QUEUE_MAPPING:	/* skbedit queue_mapping N skip_sw: egress queue N (measured 2026-12-18) */
			q = a->id == FLOW_ACTION_PRIORITY ? a->priority : a->rx_queue;
			if (q > 7)
				return fp_reject(c, "us48 fp: priority and queue 0..7 only");
			if (a->id == FLOW_ACTION_PRIORITY ? bget(r->pol, P_CH_CPU_COS, 1) : bget(r->pol, P_G_CHPRI, 3))
				return fp_reject(c, "us48 fp: one priority and one queue_mapping per rule");
			if (a->id == FLOW_ACTION_PRIORITY) {
				bput(r->pol, P_CH_CPU_COS, 1, 1);
				bput(r->pol, P_CPU_COS, 6, q);
				break;
			}
			pol3(r->pol, P_R_CHPRI, P_Y_CHPRI, P_G_CHPRI, 3, 1);
			pol3(r->pol, P_R_PRI, P_Y_PRI, P_G_PRI, 5, q);
			break;
		default:
			return fp_reject(c, "us48 fp: action not offloadable (accept, drop, trap, redirect, priority, queue_mapping)");
		}
	}
	/* A rule that only sets a priority or queue goes to a slice of its own (stock FASTPATH: QoS and ACLs are separate
	 * groups). In the MAC slice it was the first hit and hid the MAC ACL rules after it (measured 2026-12-18). */
	if (r->slice == 1 && !other && i)
		r->slice = 2;
	return 0;
}

static struct fp_memb *fp_find(unsigned long cookie, struct fp_bind *b)
{
	struct fp_unit *f = &fp_u[b->p->u->modid];
	struct fp_rule *r;
	struct fp_memb *m;
	int s;

	if (!f->ready)
		return NULL;
	for (s = 0; s < FP_NSLICE; s++)
		list_for_each_entry(r, &f->rules[s], node)
			list_for_each_entry(m, &r->membs, node)
				if (m->cookie == cookie && m->b == b)
					return m;
	return NULL;
}

static int fp_add(struct fp_bind *b, struct flow_cls_offload *c)
{
	struct us48_port *p = b->p;
	struct us48_cmic *u = p->u;
	struct fp_unit *f = &fp_u[u->modid];
	struct fp_rule *r, *x, *same = NULL;
	struct list_head *pos;
	struct fp_memb *m;
	u32 lp = BIT(p->cfg->lport), e[3] = {};
	int nprio = 0, ctr, ret;

	if (b->dead)
		return fp_reject(c, "us48 fp: port left this namespace, rebind");
	if (fp_find(c->cookie, b))
		return -EEXIST;
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	r = kzalloc(sizeof(*r), GFP_KERNEL);
	ret = -ENOMEM;
	if (!m || !r)
		goto free;
	m->cookie = c->cookie;
	m->b = b;
	m->p = p;
	m->lastused = jiffies;
	INIT_LIST_HEAD(&r->membs);
	r->prio = c->common.prio;
	r->lports = lp;
	r->idx = -1;
	ret = fp_key(c, r) ?: fp_actions(c, r);
	if (ret)
		goto free;
	/* after every rule of lower or equal prio: equal prio keeps insertion order (nft chain order) */
	pos = &f->rules[r->slice];
	list_for_each_entry(x, &f->rules[r->slice], node) {
		if (x->prio > r->prio)
			break;
		if (x->prio == r->prio) {
			nprio++;
			same = x;
		}
		pos = &x->node;
	}
	if (nprio == 1 && !(same->lports & lp) && !memcmp(same->dm, r->dm, sizeof(r->dm)) &&
	    !memcmp(same->pol, r->pol, sizeof(r->pol))) {
		same->lports |= lp;
		same->dirty = true;
		ret = fp_layout(u, same->slice);
		if (ret) {
			same->lports &= ~lp;
			fp_layout(u, same->slice);
			goto full;
		}
		kfree(r);
		r = same;
		mrd(u, ctr_addr(r), e, 3);	/* this port's stats start at the rule's count now */
		m->pkts = bget(e, 0, 29);
		m->bytes = bget(e, 29, 35);
	} else {
		/* one counter pair per rule, even slot: the odd slot (mode 2) mapping is unverified on HR2 */
		for (ctr = 0; ctr < 2 * FP_CAP && test_bit(r->slice * FP_ENT + ctr, f->ctr_used); ctr += 2)
			;
		ret = -ENOSPC;
		if (ctr >= 2 * FP_CAP)
			goto full;
		r->ctr = ctr;
		ret = mwr(u, ctr_addr(r), e, 3);
		if (ret)
			goto free;
		list_add(&r->node, pos);
		ret = fp_layout(u, r->slice);
		if (ret) {
			list_del(&r->node);
			fp_layout(u, r->slice);
			goto full;
		}
		set_bit(r->slice * FP_ENT + ctr, f->ctr_used);
	}
	m->r = r;
	list_add_tail(&m->node, &r->membs);
	netdev_dbg(p->ndev, "fp: rule %lx prio %u slice %u: %d entries at %d, lports %x\n", m->cookie, r->prio,
		   r->slice, r->nent, r->idx, r->lports);
	return 0;
full:
	if (ret == -ENOSPC)
		ret = fp_reject(c, "us48 fp: slice full (64 TCAM entries)");
free:
	kfree(r);
	kfree(m);
	return ret;
}

/* A tc rule out: its port leaves the rule, the rule goes with its last port. */
static int fp_del_memb(struct us48_cmic *u, struct fp_memb *m)
{
	struct fp_unit *f = &fp_u[u->modid];
	struct fp_rule *r = m->r;
	int slice = r->slice, ret;

	r->lports &= ~BIT(m->p->cfg->lport);
	r->dirty = true;
	list_del(&m->node);
	kfree(m);
	if (list_empty(&r->membs)) {
		list_del(&r->node);
		clear_bit(slice * FP_ENT + r->ctr, f->ctr_used);
		kfree(r);
	}
	ret = fp_layout(u, slice);
	/* ponytail: a port out can need more entries (a block splits); with the slice full the rule keeps it */
	if (ret == -ENOSPC)
		dev_warn(u->dev, "fp: slice %d full, a removed rule still matches its port\n", slice);
	return ret;
}

static int fp_stats(struct fp_bind *b, struct flow_cls_offload *c)
{
	struct fp_memb *m = fp_find(c->cookie, b);
	u64 pk, by, dp, db;
	u32 e[3];
	int ret;

	if (!m)
		return -ENOENT;
	ret = mrd(b->p->u, ctr_addr(m->r), e, 3);
	if (ret)
		return ret;
	pk = bget(e, 0, 29);
	by = bget(e, 29, 35);
	dp = (pk - m->pkts) & GENMASK_ULL(28, 0);
	db = (by - m->bytes) & GENMASK_ULL(34, 0);
	m->pkts = pk;
	m->bytes = by;
	if (dp)
		m->lastused = jiffies;
	flow_stats_update(&c->stats, db, dp, 0, m->lastused, FLOW_ACTION_HW_STATS_IMMEDIATE);
	return 0;
}

/*
 * tc matchall with one "mirred egress mirror" action on the clsact ingress or egress of a port -> the ASIC's port
 * mirroring of that direction to the other port (us48_mirror_set). The UniFi mirror session: cfg-apply.
 */
static int mirror_tc(struct fp_bind *b, struct tc_cls_matchall_offload *m)
{
	struct us48_port *p = b->p;
	unsigned long *ck = &p->mir_cookie[b->egress];
	const struct flow_action_entry *a = &m->rule->action.entries[0];
	int ret;

	switch (m->command) {
	case TC_CLSMATCHALL_REPLACE:
		if (m->common.chain_index || m->common.protocol != htons(ETH_P_ALL) ||
		    !flow_offload_has_one_action(&m->rule->action) || a->id != FLOW_ACTION_MIRRED)
			return fp_reject(m, "us48 mirror: matchall, all protocols, chain 0, one mirred mirror action");
		if (!a->dev || !us48_is_port(a->dev) || a->dev == p->ndev)
			return fp_reject(m, "us48 mirror: the destination must be another port of the switch");
		if (*ck)
			return fp_reject(m, "us48 mirror: one mirror filter per port and direction");
		ret = us48_mirror_set(p, netdev_priv(a->dev), b->egress, true);
		if (ret == -EXDEV)
			return fp_reject(m, "us48 mirror: source and destination must be on the same switch unit");
		if (ret == -EBUSY)
			return fp_reject(m, "us48 mirror: the unit mirrors to another port already (one destination per unit)");
		if (!ret)
			*ck = m->cookie;
		return ret;
	case TC_CLSMATCHALL_DESTROY:
		if (!*ck || *ck != m->cookie)
			return -ENOENT;
		*ck = 0;
		return us48_mirror_set(p, NULL, b->egress, false);
	default:
		return -EOPNOTSUPP;
	}
}

static int fp_cb(enum tc_setup_type type, void *type_data, void *cb_priv)
{
	struct flow_cls_offload *c = type_data;
	struct fp_bind *b = cb_priv;
	struct us48_port *p = b->p;
	struct fp_memb *m;
	int ret;

	if (type == TC_SETUP_CLSMATCHALL) {
		mutex_lock(&fp_mutex);
		ret = mirror_tc(b, type_data);
		mutex_unlock(&fp_mutex);
		return ret;
	}
	if (type != TC_SETUP_CLSFLOWER || b->egress)
		return -EOPNOTSUPP;
	if (c->common.chain_index)
		return fp_reject(c, "us48 fp: chain 0 only");
	mutex_lock(&fp_mutex);
	switch (c->command) {
	case FLOW_CLS_REPLACE:
		ret = fp_unit_setup(p->u) ?: fp_add(b, c);
		break;
	case FLOW_CLS_DESTROY:
		m = fp_find(c->cookie, b);
		ret = m ? fp_del_memb(p->u, m) : -ENOENT;
		break;
	case FLOW_CLS_STATS:
		ret = fp_stats(b, c);
		break;
	default:
		ret = -EOPNOTSUPP;
	}
	mutex_unlock(&fp_mutex);
	return ret;
}

/* Rules of unit u owned by bind b (b NULL: all) or on port p (p NULL: any) out of the hardware. */
static void fp_flush(struct us48_cmic *u, struct fp_bind *b, struct us48_port *p)
{
	struct fp_unit *f = &fp_u[u->modid];
	struct fp_rule *r;
	struct fp_memb *m;
	int s;

	if (!f->ready)
		return;
again:	/* ponytail: a rescan per tc rule out (its rule may go with it), at most 64 rules */
	for (s = 0; s < FP_NSLICE; s++)
		list_for_each_entry(r, &f->rules[s], node)
			list_for_each_entry(m, &r->membs, node)
				if ((!b || m->b == b) && (!p || m->p == p)) {
					fp_del_memb(u, m);
					goto again;
				}
}

static void fp_cb_release(void *cb_priv)
{
	struct fp_bind *b = cb_priv;

	mutex_lock(&fp_mutex);
	fp_flush(b->p->u, b, NULL);
	if (b->p->mir_cookie[b->egress]) {	/* the block went without a DESTROY of its mirror filter */
		b->p->mir_cookie[b->egress] = 0;
		us48_mirror_set(b->p, NULL, b->egress, false);
	}
	mutex_unlock(&fp_mutex);
	kfree(b);
}

/* clsact ingress block of one port (tc flower, nft netdev offload, matchall mirror); egress: matchall mirror. */
static int fp_setup_block(struct us48_port *p, struct flow_block_offload *f)
{
	struct flow_block_cb *cb;
	struct fp_bind *b;

	if (f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS && f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_EGRESS)
		return -EOPNOTSUPP;
	f->driver_block_list = &fp_cb_list;
	switch (f->command) {
	case FLOW_BLOCK_BIND:	/* ident = block: one cb per (block, port), several blocks per port allowed */
		b = kzalloc(sizeof(*b), GFP_KERNEL);
		if (!b)
			return -ENOMEM;
		b->p = p;
		b->egress = f->binder_type == FLOW_BLOCK_BINDER_TYPE_CLSACT_EGRESS;
		cb = flow_block_cb_alloc(fp_cb, f->block, b, fp_cb_release);
		if (IS_ERR(cb)) {
			kfree(b);
			return PTR_ERR(cb);
		}
		flow_block_cb_add(cb, f);
		list_add_tail(&cb->driver_list, &fp_cb_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		cb = NULL;
		list_for_each_entry(cb, &fp_cb_list, driver_list)
			if (cb->cb_ident == f->block && ((struct fp_bind *)cb->cb_priv)->p == p)
				break;
		if (list_entry_is_head(cb, &fp_cb_list, driver_list))
			cb = NULL;
		if (!cb)
			return -ENOENT;
		flow_block_cb_remove(cb, f);
		list_del(&cb->driver_list);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

int us48_setup_tc(struct net_device *nd, enum tc_setup_type type, void *type_data)
{
	switch (type) {
	case TC_SETUP_FT:
		return us48_zc_setup_tc(nd, type, type_data);
	case TC_SETUP_BLOCK:
		return fp_setup_block(netdev_priv(nd), type_data);
	case TC_SETUP_QDISC_TBF:
		return us48_tbf_setup(netdev_priv(nd), type_data);
	default:
		return -EOPNOTSUPP;
	}
}

/* NETDEV_UNREGISTER (also a netns move): nft may keep its cb without unbinding; rules out, binds dead (rtnl). */
void us48_fp_port_gone(struct us48_port *p)
{
	struct flow_block_cb *cb;

	mutex_lock(&fp_mutex);
	list_for_each_entry(cb, &fp_cb_list, driver_list)
		if (((struct fp_bind *)cb->cb_priv)->p == p)
			((struct fp_bind *)cb->cb_priv)->dead = true;
	fp_flush(p->u, NULL, p);
	us48_mirror_port_gone(p);
	mutex_unlock(&fp_mutex);
}

/*
 * System slice: CPU queue by DMAC on every port (docs/cpu-protect.md). Lowest index wins. The CPU queue is set as such
 * (CHANGE_CPU_COS), not as internal priority: that follows DSCP and 802.1p since the stock QoS trust, and a frame
 * marked 7 would otherwise reach CPU queue 7 past the queue 0 cap. Then one rule per port whose MAC is outside the
 * prefix (FP_SYS_HOST), and last a rule that keeps everything else in queue 0 (FP_SYS_ANY).
 */
static const struct { u64 dmac, mask; u8 pri; } fp_sys[FP_SYS_HOST] = {
	{ 0x0180c2000000ULL, 0xfffffffffff0ULL, 7 },	/* link-local control: STP, LACP, 802.1X, LLDP */
	{ 0x027573343800ULL, 0xffffffffff00ULL, 6 },	/* the driver's own MACs (us48 prefix): host traffic */
};

/* System rule i: DMAC (and ingress port lport if >= 0) -> CPU queue. */
static int fp_sys_put(struct us48_cmic *u, int i, u64 dmac, u64 mask, int lport, u8 queue)
{
	u32 t[TCAM_W] = {}, pol[POL_W] = {};

	kput(t, Q_DMAC, 48, dmac, mask);
	if (lport >= 0)
		kput(t, Q_SRCPORT, 15, (u->modid & 0xff) << 6 | lport, 0x7fff);
	dm_to_xy(t, 2, 236, 234);
	bput(t, 0, 2, 3);
	bput(pol, P_CH_CPU_COS, 1, 1);
	bput(pol, P_CPU_COS, 6, queue);
	bput(pol, P_CTR_MODE, 3, 1);
	bput(pol, P_CTR_IDX, 7, i);
	pol_parity(pol);
	return fp_write(u, FP_SYS_SLICE, i, t, pol);
}

int us48_fp_sys_init(struct us48_cmic *u)
{
	struct fp_unit *f = &fp_u[u->modid];
	int i, ret;

	mutex_lock(&fp_mutex);
	ret = fp_unit_setup(u);
	for (i = 0; !ret && i < ARRAY_SIZE(fp_sys); i++)
		ret = fp_sys_put(u, i, fp_sys[i].dmac, fp_sys[i].mask, -1, fp_sys[i].pri);
	for (i = 0; !ret && i < ARRAY_SIZE(f->host); i++)
		if (!is_zero_ether_addr(f->host[i]))
			ret = fp_sys_put(u, FP_SYS_HOST + i, ether_addr_to_u64(f->host[i]), ~0ULL >> 16, i, 6);
	if (!ret)
		ret = fp_sys_put(u, FP_SYS_ANY, 0, 0, -1, 0);	/* anything else: floods, whatever their DSCP or 802.1p */
	mutex_unlock(&fp_mutex);
	return ret;
}

/*
 * After a MAC change: a port MAC outside the us48 prefix (ge1 carries the board's MAC, S04us48-net) gets its own CPU
 * queue 6 rule, for frames that enter through that port only: a flood to the same MAC on another port stays in queue 0.
 */
void us48_fp_host_mac(struct us48_port *p)
{
	struct us48_cmic *u = p->u;
	struct fp_unit *f = &fp_u[u->modid];
	u64 mac = ether_addr_to_u64(p->ndev->dev_addr);
	int lp = p->cfg->lport, ret = 0;
	bool extra = (mac & fp_sys[1].mask) != fp_sys[1].dmac;

	if (lp >= ARRAY_SIZE(f->host))
		return;
	mutex_lock(&fp_mutex);
	if (extra)
		ether_addr_copy(f->host[lp], p->ndev->dev_addr);
	else
		eth_zero_addr(f->host[lp]);
	if (f->ready)
		ret = extra ? fp_sys_put(u, FP_SYS_HOST + lp, mac, ~0ULL >> 16, lp, 6) : fp_clear(u, FP_SYS_SLICE, FP_SYS_HOST + lp);
	mutex_unlock(&fp_mutex);
	if (ret)
		netdev_warn(p->ndev, "cpu protect: no CPU queue 6 rule for %pM (%d)\n", p->ndev->dev_addr, ret);
}

/* Start of unit remove: its rules out of the hardware; the slice setup is redone at the next bind. */
void us48_fp_unit_exit(struct us48_cmic *u)
{
	int i;

	mutex_lock(&fp_mutex);
	fp_flush(u, NULL, NULL);
	for (i = 0; i < FP_CAP; i++)
		fp_clear(u, FP_SYS_SLICE, i);
	memset(fp_u[u->modid].host, 0, sizeof(fp_u[u->modid].host));
	fp_u[u->modid].ready = false;
	mutex_unlock(&fp_mutex);
}
