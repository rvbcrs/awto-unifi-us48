// SPDX-License-Identifier: GPL-2.0
/*
 * Ingress field processor (FP_TCAM) offload of per-port flower rules: tc flower / nft netdev `flags offload`
 * (TC_SETUP_BLOCK, clsact ingress). Stateless match + drop / trap / redirect / priority, per-rule HW counter (#241).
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
#define FP_CAP			128			/* usable entries per slice: BCM53344 field_slice_size128 (SDK feature.c) */
#define FP_NSLICE		2			/* user rule slices: 0 = IPv4, 1 = MAC */
#define FP_SYS_SLICE		2			/* driver rules: CPU queue classes (us48_cmic_cpuq.c) */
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
/* F1, F2, F3 per physical slice (system, IPv4, MAC). Port match is in the key: FP_GLOBAL_MASK_TCAM IPBM is ignored
 * on BCM53344 (#241). */
static const u8 fp_sel[FP_SYS_SLICE + 1][3] = { { 1, 5, 0 }, { 1, 0, 0 }, { 1, 5, 0 } };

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
#define P_G_CHPRI		192	/* 5 = new COS/internal priority */
#define P_R_PRI			21
#define P_Y_PRI			26
#define P_G_PRI			31
#define P_CTR_MODE		125	/* 1 = count in the even counter of the pair, 2 = odd */
#define P_CTR_IDX		128	/* 7 b: pair within the slice */
#define P_PARITY		229

/* One clsact block bound to a port; rules belong to it. dead = port left its netns (nft keeps the cb, sends nothing). */
struct fp_bind {
	struct us48_port *p;
	bool dead;
	bool egress;			/* clsact egress block: matchall mirror only */
};

struct fp_rule {
	struct list_head node;		/* slice list, TCAM order */
	unsigned long cookie;
	struct fp_bind *b;
	struct us48_port *p;
	u32 prio;
	u8 slice;
	u8 ctr;				/* counter within the slice, 0..255 */
	u32 tcam[TCAM_W], gmask[3], pol[POL_W];
	u64 pkts, bytes;		/* HW totals at the last stats query */
	unsigned long lastused;
};

struct fp_unit {
	bool ready;
	struct list_head rules[FP_NSLICE];
	DECLARE_BITMAP(ctr_used, FP_ENT * FP_NSLICE);
	int n[FP_NSLICE];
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
	f->ready = true;
	dev_info(u->dev, "fp: slices keyed: 0 system, 1 IPv4, 2 MAC\n");
	return 0;
}

static u32 ctr_addr(const struct fp_rule *r)
{
	return FP_COUNTER(FP_PHYS(r->slice) * FP_ENT + r->ctr);
}

/* Entry r at slice index i: TCAM invalid first so no packet sees r's key with the old policy. */
static int fp_write(struct us48_cmic *u, struct fp_rule *r, int i)
{
	u32 hw = FP_PHYS(r->slice) * FP_ENT + i, zero[TCAM_W] = {};

	return mwr(u, FP_TCAM(hw), zero, TCAM_W) ?: mwr(u, FP_POLICY(hw), r->pol, POL_W) ?:
	       mwr(u, FP_GMASK(hw), r->gmask, 3) ?: mwr(u, FP_TCAM(hw), r->tcam, TCAM_W);
}

static int fp_clear(struct us48_cmic *u, int slice, int i)
{
	u32 hw = FP_PHYS(slice) * FP_ENT + i, z[TCAM_W] = {};

	return mwr(u, FP_TCAM(hw), z, TCAM_W) ?: mwr(u, FP_GMASK(hw), z, 3) ?: mwr(u, FP_POLICY(hw), z, POL_W);
}

/* Rewrite entries from index `from` to the end of the slice list (after an insert or delete). */
static int fp_rewrite(struct us48_cmic *u, int slice, int from, bool down)
{
	struct fp_unit *f = &fp_u[u->modid];
	struct fp_rule *r;
	int i = 0, n = f->n[slice], ret;

	if (down) {	/* insert: last first, so each entry is present at some index throughout */
		i = n - 1;
		list_for_each_entry_reverse(r, &f->rules[slice], node) {
			if (i < from)
				break;
			ret = fp_write(u, r, i--);
			if (ret)
				return ret;
		}
		return 0;
	}
	list_for_each_entry(r, &f->rules[slice], node) {
		if (i >= from) {
			ret = fp_write(u, r, i);
			if (ret)
				return ret;
		}
		i++;
	}
	return fp_clear(u, slice, n);
}

/* extack wants a literal */
#define fp_reject(c, why)	({ NL_SET_ERR_MSG_MOD((c)->common.extack, why); -EOPNOTSUPP; })

#define FP_KEYS	(BIT_ULL(FLOW_DISSECTOR_KEY_CONTROL) | BIT_ULL(FLOW_DISSECTOR_KEY_BASIC) | \
		 BIT_ULL(FLOW_DISSECTOR_KEY_ETH_ADDRS) | BIT_ULL(FLOW_DISSECTOR_KEY_IPV4_ADDRS) | \
		 BIT_ULL(FLOW_DISSECTOR_KEY_PORTS) | BIT_ULL(FLOW_DISSECTOR_KEY_IP) | BIT_ULL(FLOW_DISSECTOR_KEY_TCP))

/* flower match -> TCAM key/mask + slice. */
static int fp_key(struct flow_cls_offload *c, struct fp_rule *r)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(c);
	u64 used = rule->match.dissector->used_keys;
	struct flow_match_basic basic = {};
	bool mac = false, l3 = false;	/* mac: only for the reject below */
	u16 et = 0, etm = 0;

	if (used & ~FP_KEYS)
		return fp_reject(c, "us48 fp: match key not offloadable (EtherType, MACs, IPv4 5-tuple, TOS, TCP flags only)");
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
		kput(r->tcam, Q_SMAC, 48, ether_addr_to_u64(m.key->src), ether_addr_to_u64(m.mask->src));
		kput(r->tcam, Q_DMAC, 48, ether_addr_to_u64(m.key->dst), ether_addr_to_u64(m.mask->dst));
	}
	if (basic.mask && basic.mask->ip_proto) {
		kput(r->tcam, Q_PROTO, 8, basic.key->ip_proto, basic.mask->ip_proto);
		l3 = true;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS)) {
		struct flow_match_ipv4_addrs m;

		flow_rule_match_ipv4_addrs(rule, &m);
		kput(r->tcam, Q_SIP, 32, ntohl(m.key->src), ntohl(m.mask->src));
		kput(r->tcam, Q_DIP, 32, ntohl(m.key->dst), ntohl(m.mask->dst));
		l3 |= m.mask->src || m.mask->dst;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS)) {
		struct flow_match_ports m;

		flow_rule_match_ports(rule, &m);
		kput(r->tcam, Q_SPORT, 16, ntohs(m.key->src), ntohs(m.mask->src));
		kput(r->tcam, Q_DPORT, 16, ntohs(m.key->dst), ntohs(m.mask->dst));
		l3 |= m.mask->src || m.mask->dst;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IP)) {
		struct flow_match_ip m;

		flow_rule_match_ip(rule, &m);
		if (m.mask->ttl)
			return fp_reject(c, "us48 fp: TTL match not offloadable");
		kput(r->tcam, Q_TOS, 8, m.key->tos, m.mask->tos);
		l3 |= m.mask->tos;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_TCP)) {
		struct flow_match_tcp m;

		flow_rule_match_tcp(rule, &m);
		kput(r->tcam, Q_TCP, 6, ntohs(m.key->flags), ntohs(m.mask->flags) & 0x3f);
		l3 |= m.mask->flags;
	}
	if (mac && l3)
		return fp_reject(c, "us48 fp: MAC and IPv4 fields in one rule not offloadable (separate key slices)");
	if (l3 && (etm != 0xffff || et != ETH_P_IP))
		return fp_reject(c, "us48 fp: IPv4 fields need EtherType 0x0800");
	/* slice 0 = IPv4 (F2 sel 0, IpType), slice 1 = L2 (F2 sel 5: EtherType, MACs) */
	r->slice = !l3;
	if (l3)
		kput(r->tcam, Q_IPTYPE, 4, 0, 0xe);
	else
		kput(r->tcam, Q_ETYPE_F2, 16, et, etm);
	kput(r->tcam, Q_SRCPORT, 15, (r->p->u->modid & 0xff) << 6 | (r->p->cfg->lport & 0x3f), 0x7fff);
	dm_to_xy(r->tcam, 2, 236, 234);
	bput(r->tcam, 0, 2, 3);
	dm_to_xy(r->gmask, 1, 38, 37);		/* IPBM don't care; VALID still required (SDK trx field.c, HR2) */
	bput(r->gmask, 0, 1, 1);
	return 0;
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
	struct us48_port *q;
	int i;

	flow_action_for_each(i, a, &rule->action) {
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
			q = netdev_priv(a->dev);
			bput(r->pol, P_G_REDIR, 3, 1);
			bput(r->pol, P_REDIR, 15, (q->u->modid & 0x7f) << 6 | (q->cfg->lport & 0x3f));
			break;
		case FLOW_ACTION_PRIORITY:
			if (a->priority > 7)
				return fp_reject(c, "us48 fp: priority 0..7 only");
			pol3(r->pol, P_R_CHPRI, P_Y_CHPRI, P_G_CHPRI, 3, 5);
			pol3(r->pol, P_R_PRI, P_Y_PRI, P_G_PRI, 5, a->priority);
			break;
		default:
			return fp_reject(c, "us48 fp: action not offloadable (accept, drop, trap, redirect, priority)");
		}
	}
	bput(r->pol, P_CTR_MODE, 3, 1 + (r->ctr & 1));
	bput(r->pol, P_CTR_IDX, 7, r->ctr >> 1);
	pol_parity(r->pol);
	return 0;
}

static struct fp_rule *fp_find(unsigned long cookie, struct fp_bind *b)
{
	struct fp_unit *f = &fp_u[b->p->u->modid];
	struct fp_rule *r;
	int s;

	if (!f->ready)
		return NULL;
	for (s = 0; s < FP_NSLICE; s++)
		list_for_each_entry(r, &f->rules[s], node)
			if (r->cookie == cookie && r->b == b)
				return r;
	return NULL;
}

static int fp_add(struct fp_bind *b, struct flow_cls_offload *c)
{
	struct us48_port *p = b->p;
	struct us48_cmic *u = p->u;
	struct fp_unit *f = &fp_u[u->modid];
	struct list_head *pos;
	struct fp_rule *r, *x;
	u32 zero[3] = {};
	int i = 0, ctr, ret;

	if (b->dead)
		return fp_reject(c, "us48 fp: port left this namespace, rebind");
	if (fp_find(c->cookie, b))
		return -EEXIST;
	r = kzalloc(sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	r->cookie = c->cookie;
	r->b = b;
	r->p = p;
	r->prio = c->common.prio;
	r->lastused = jiffies;
	ret = fp_key(c, r);
	if (ret)
		goto free;
	if (f->n[r->slice] >= FP_CAP) {
		ret = fp_reject(c, "us48 fp: slice full (128 rules)");
		goto free;
	}
	/* one counter pair per rule, even slot: the odd slot (mode 2) mapping is unverified on HR2 */
	for (ctr = FP_ENT * r->slice; ctr < FP_ENT * (r->slice + 1) && test_bit(ctr, f->ctr_used); ctr += 2)
		;
	if (ctr >= FP_ENT * (r->slice + 1)) {
		ret = fp_reject(c, "us48 fp: no free counter (128 per slice)");
		goto free;
	}
	r->ctr = ctr - FP_ENT * r->slice;
	ret = fp_actions(c, r);
	if (ret)
		goto free;
	ret = mwr(u, ctr_addr(r), zero, 3);
	if (ret)
		goto free;
	/* after every rule of lower or equal prio: equal prio keeps insertion order (nft chain order) */
	pos = &f->rules[r->slice];
	list_for_each_entry(x, &f->rules[r->slice], node) {
		if (x->prio > r->prio)
			break;
		pos = &x->node;
		i++;
	}
	list_add(&r->node, pos);
	f->n[r->slice]++;
	ret = fp_rewrite(u, r->slice, i, true);
	if (ret) {
		list_del(&r->node);
		f->n[r->slice]--;
		fp_rewrite(u, r->slice, i, false);
		goto free;
	}
	set_bit(ctr, f->ctr_used);
	netdev_dbg(p->ndev, "fp: rule %lx prio %u at slice %u index %d\n", r->cookie, r->prio, r->slice, i);
	return 0;
free:
	kfree(r);
	return ret;
}

static int fp_del_rule(struct us48_cmic *u, struct fp_rule *r)
{
	struct fp_unit *f = &fp_u[u->modid];
	struct fp_rule *x;
	int i = 0, ret;

	list_for_each_entry(x, &f->rules[r->slice], node) {
		if (x == r)
			break;
		i++;
	}
	list_del(&r->node);
	f->n[r->slice]--;
	ret = fp_rewrite(u, r->slice, i, false);
	clear_bit(r->slice * FP_ENT + r->ctr, f->ctr_used);
	kfree(r);
	return ret;
}

static int fp_stats(struct fp_bind *b, struct flow_cls_offload *c)
{
	struct fp_rule *r = fp_find(c->cookie, b);
	u64 pk, by, dp, db;
	u32 e[3];
	int ret;

	if (!r)
		return -ENOENT;
	ret = mrd(b->p->u, ctr_addr(r), e, 3);
	if (ret)
		return ret;
	pk = bget(e, 0, 29);
	by = bget(e, 29, 35);
	dp = (pk - r->pkts) & GENMASK_ULL(28, 0);
	db = (by - r->bytes) & GENMASK_ULL(34, 0);
	r->pkts = pk;
	r->bytes = by;
	if (dp)
		r->lastused = jiffies;
	flow_stats_update(&c->stats, db, dp, 0, r->lastused, FLOW_ACTION_HW_STATS_IMMEDIATE);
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
	struct fp_rule *r;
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
		r = fp_find(c->cookie, b);
		ret = r ? fp_del_rule(p->u, r) : -ENOENT;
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
	struct fp_rule *r, *t;
	int s;

	if (!f->ready)
		return;
	for (s = 0; s < FP_NSLICE; s++)
		list_for_each_entry_safe(r, t, &f->rules[s], node)
			if ((!b || r->b == b) && (!p || r->p == p))
				fp_del_rule(u, r);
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

/* System slice: CPU queue by DMAC on every port (docs/cpu-protect.md). Lowest index wins. */
static const struct { u64 dmac, mask; u8 pri; } fp_sys[] = {
	{ 0x0180c2000000ULL, 0xfffffffffff0ULL, 7 },	/* link-local control: STP, LACP, 802.1X, LLDP */
	{ 0x027573343800ULL, 0xffffffffff00ULL, 6 },	/* the driver's own MACs (us48 prefix): host traffic */
};

int us48_fp_sys_init(struct us48_cmic *u)
{
	struct fp_rule r;
	int i, ret;

	mutex_lock(&fp_mutex);
	ret = fp_unit_setup(u);
	for (i = 0; !ret && i < ARRAY_SIZE(fp_sys); i++) {
		memset(&r, 0, sizeof(r));
		r.slice = FP_SYS_SLICE;
		kput(r.tcam, Q_DMAC, 48, fp_sys[i].dmac, fp_sys[i].mask);
		dm_to_xy(r.tcam, 2, 236, 234);
		bput(r.tcam, 0, 2, 3);
		dm_to_xy(r.gmask, 1, 38, 37);
		bput(r.gmask, 0, 1, 1);
		pol3(r.pol, P_R_CHPRI, P_Y_CHPRI, P_G_CHPRI, 3, 5);
		pol3(r.pol, P_R_PRI, P_Y_PRI, P_G_PRI, 5, fp_sys[i].pri);
		bput(r.pol, P_CTR_MODE, 3, 1);
		bput(r.pol, P_CTR_IDX, 7, i);
		pol_parity(r.pol);
		ret = fp_write(u, &r, i);
	}
	mutex_unlock(&fp_mutex);
	return ret;
}

/* Start of unit remove: its rules out of the hardware; the slice setup is redone at the next bind. */
void us48_fp_unit_exit(struct us48_cmic *u)
{
	int i;

	mutex_lock(&fp_mutex);
	fp_flush(u, NULL, NULL);
	for (i = 0; i < ARRAY_SIZE(fp_sys); i++)
		fp_clear(u, FP_SYS_SLICE, i);
	fp_u[u->modid].ready = false;
	mutex_unlock(&fp_mutex);
}
