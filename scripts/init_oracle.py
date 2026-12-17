#!/usr/bin/env python3
"""init_oracle: offline oracle for the chip init (#233): final register/memory state of ours vs the stock trace.

Usage: python3 scripts/init_oracle.py stock [--unit 0|1] [--upto PHASE] [--dump FILE]
       python3 scripts/init_oracle.py ours  [--src FILE] [--entry FN] [--mask HEX] [--preload FILE]
       python3 scripts/init_oracle.py diff  [--src FILE ...] [--upto PHASE] [--phases A10,A11] [--explain-filter] [--allow FILE] [--verbose]
- stock: unit-0 trace tmp/schan_stock_init.log -> {(kind, blk, addr): words}, last write wins; named via regdb/, phased via init_phases.PHASES markers.
- ours: host build (gcc, tmp/oracle_build/) of --src + tools/init_oracle_mock.c (recording S-channel mock, tools/init_oracle_shim/),
  entry --entry (default bcm_hr2_u0_cold_init, mask default BCM_HR2_INIT_ALL|FORCE); records every write op in order.
- diff: per phase and per register name: identical / differs / only in stock / only in ours. Exit 0 only if nothing is unexplained.
  Explained = line in --allow (default scripts/init_oracle_allow.txt: "<name-or-blkN:0xADDR glob> <reason>") or, with --explain-filter,
  dropped by the replay filter of gen_bcm_hr2_init.py (reimplemented here; also checks ours == the filtered-stock model exactly).
- Filter: C1/C2 (stock app config) ops are dropped except APP_REGS (written in C by bcm_hr2_app_config).
- --upto: stock state as of the end of that phase. --phases: only keys whose last stock write is in those phases (ours-only keys stay).
- Mock reads: preload (scripts/init_oracle_preload.txt + --preload) > last written value > regdb reset value (rst_lo/rst_hi, gen + per-port registers; build_ours writes them as "rst" lines) > 0, DONE bits (ING_HW_RESET_CONTROL_2 / EGR_HW_RESET_CONTROL_1) always set, no read blocks.
- --unit 1: same against the unit-1 rows of the trace (BCM53346); entry bcm_hr2_u1_cold_init, replay filter of the unit-1 header (XLPORT0 kept,
  late tables after seq 82416), sub-phase windows mapped from unit 0 by op alignment (align_u1).
- Inputs: tmp/*.log are found in this checkout or the main checkout (worktrees). Log: tmp/logs/init_oracle.log; table: tmp/logs/init_oracle_diff.tsv
"""
import argparse
import collections
import fnmatch
import pathlib
import re
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402
import schan_summarize as ss  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
WRITE = {0x0d: "R", 0x09: "M"}
SEQ_LO = 1108            # gen_bcm_hr2_init.py: first write of the unit-0 trace
MEM_SEQ_HI = 59000       # gen_bcm_hr2_init.py: tables after this are runtime churn
U1_SEQ_OFF = 24523 - 1108   # unit 1 runs the same init this many seqs later (gen_bcm_hr2_init.py --unit 1)
DEFAULT_SRC = ["common/bcm-cmic/bcm_cmic_hr2_init.c", "common/bcm-cmic/bcm_hr2_sdk_init.c"]
DEFAULT_MASK = 0x1015f   # BCM_HR2_INIT_ALL | BCM_HR2_INIT_FORCE
# Same patterns as gen_bcm_hr2_init.py; kept in sync by tests (validate step), not imported (module-level argv parsing there).
SKIP_NAME = re.compile(r"PARITY|ECC|INTR|BISR|LEDUP|EEE|DEBUG|MEMFAIL|TIMESYNC|"
                       r"^SER_|CMIC_|IPMCGROUP|OTPC|GBOD|EPC_LINK_BMAP|XLPORT|XLMAC|MAXBUCKETCONFIG|"
                       r"^IARB_PKT_ECC|E2EFC|^TOP_HW_TAP|I2CM|FLUSH_CONTROL")
# (id, base phase, first seq, last seq): the SDK function the C hook mirrors is in docs/sdk-init-map.md
def _counter_op(name, o):
    """Per-port statistics clear (bcm_hr2_stat_init clear_counters) incl. the XLPORT/GPORT1/2 ones the replay drops."""
    return bool(re.match(r"^(R[A-Z0-9_]+|T[A-Z0-9_]+|IMRP[46]|I[A-Z]+|HOL_DROP|G[RT][A-Z0-9_]*|EGR_PERQ_XMT_COUNTERS|EGRDROPPKTCOUNT_COS|CNGDROPCOUNT\d)$", name)
                or (not name and o.blk == 12 and 0x101000 <= o.addr < 0x101800))


SUBPHASES = [
    ("B6a", "B6", 19503, 19527, ("STORM_CONTROL_METER_CONFIG", "STORM_CONTROL_METER_MAPPING")),    # _bcm_esw_rate_init
    ("B6b", "B6", 19536, 19694, ("TCP_FN", "TTL_FN", "TOS_FN")),                                    # _bcm_field_trx_tcp_ttl_tos_init
    ("B6c", "B6", 19976, 20961, ("MMU_IPMC_GROUP_TBL0", "MMU_IPMC_GROUP_TBL1", "MMU_IPMC_GROUP_TBL2", "MMU_IPMC_GROUP_TBL3",
                                 "MMU_IPMC_GROUP_TBL4", "MMU_IPMC_GROUP_TBL5", "MMU_IPMC_VLAN_TBL", "MISCCONFIG")),   # bcm_fb_ipmc_repl_init
    ("B6d", "B6", 20962, 20975, ("EGR_IPMC_CFG2",)),
    ("B6e", "B6", 19695, 19747, ("PORT_TAB", "EGR_PORT", "EFP_METER_CONTROL", "AUX_ARB_CONTROL_2")),   # _bcm_field_hu_init tail
    ("B6f", "B6", 19858, 19975, ("PORT_TAB",)),
    ("B6g", "B6", 23016, 24452, None),
    ("B6i", "B6", 19500, 19503, None),            # HiGig opcode bitmap + STG 1 (portctrl to-higig)
    ("B6j", "B6", 19749, 19826, None),            # bcm_esw_mirror_init hw clear
    ("B6k", "B6", 19827, 19858, None),            # L3 tables init: route flush, black hole / CPU next hop
    ("B6l", "B6", 20976, 21017, None),            # bcm_en_oam_init
    ("B6m", "B6", 21018, 21395, None),            # HiGig port link-up: credit reset, L2 flush, drain, first counter clear
    ("A7a", "A6", 2074, 2074, ("TOP_MISC_CONTROL_1",)),             # CMIC_TO_CORE_PLL_LOAD, the first op of SDK :4095 (A7 starts at the divider write)
    ("B6n", "B6", 52594, 52595, None),            # HiGig2 encapsulation of the stack port
    ("B6h", "B6", 21396, 22830, _counter_op),     # counter clear: Ethernet ports, then both HiGig ports                                                                # MMU limits by port class                                                       # L3 / IPMC port enables                                                  # bcm_esw_ipmc_egress_port_init
]
LOG = ROOT / "tmp/logs/init_oracle.log"
TSV = ROOT / "tmp/logs/init_oracle_diff.tsv"
BUILD = ROOT / "tmp/oracle_build"


def say(msg=""):
    print(msg)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(msg + "\n")


def data_file(rel):
    """tmp/ is gitignored: a worktree reads the main checkout's copy."""
    for base in (ROOT, pathlib.Path(subprocess.check_output(
            ["git", "-C", str(ROOT), "rev-parse", "--git-common-dir"], text=True).strip()).resolve().parent):
        if (base / rel).exists():
            return base / rel
    sys.exit(f"missing input {rel} (looked in {ROOT} and the main checkout)")


class Namer:
    """regdb name lookup: regs by offset (or offset with the low port byte stripped) per block, mems by index range."""

    def __init__(self):
        def blks(col):
            return {int(x, 16) for x in col.split(",") if x.startswith("0x")}
        self.mems = []
        self.regs = collections.defaultdict(list)
        for ln in (ROOT / "regdb/hr2_mems.tsv").read_text().splitlines()[1:]:
            f = ln.split("\t")
            self.mems.append((int(f[10], 16), int(f[7]), f[1], blks(f[14])))
        self.mems.sort()
        for ln in (ROOT / "regdb/hr2_regs.tsv").read_text().splitlines()[1:]:
            f = ln.split("\t")
            self.regs[int(f[7], 16)].append((f[1], blks(f[6])))
        self.cache = {}

    def name(self, kind, blk, addr):
        k = (kind, blk, addr)
        if k not in self.cache:
            self.cache[k] = self._name(kind, blk, addr)
        return self.cache[k]

    def _name(self, kind, blk, addr):
        if kind == "R":
            for key in (addr, addr & ~0xFF):
                for nm, bs in self.regs.get(key, []):
                    if blk in bs:
                        return nm
            return ""
        for base, mx, nm, bs in reversed(self.mems):
            if base <= addr <= base + mx and blk in bs:
                return nm
        return ""


class Op(collections.namedtuple("Op", "seq kind blk addr words")):
    __slots__ = ()

    @property
    def key(self):
        return (self.kind, self.blk, self.addr)


def load_stock(unit=0):
    ops = []
    for ln in data_file("tmp/schan_stock_init.log").read_text().splitlines():
        f = ln.split()
        if len(f) < 5 or f[2] != f"u{unit}":
            continue
        hdr, addr = int(f[3], 16), int(f[4], 16)
        op, blk = hdr >> 26, (hdr >> 20) & 0x3f
        words = tuple(int(x, 16) for x in f[5:5 + ((hdr >> 7) & 0x7f) // 4])
        if op in WRITE and words:
            ops.append(Op(int(f[0]), WRITE[op], blk, addr, words))
    return ops


def assign_phases(ops, namer, unit=0):
    """Phase of every op: first op named like the marker (in order, after the previous marker) starts the phase."""
    import init_phases  # noqa: PLC0415 - heavy import (hwdb), only needed here
    names = [namer.name(o.kind, o.blk, o.addr) for o in ops]
    starts, pos = [], 0
    for pid, _t, marker, _w in init_phases.PHASES:
        k = next((i for i in range(pos, len(ops)) if names[i] == marker), None)
        if k is not None:
            starts.append((pid, k))
            pos = k + 1
    ph = [""] * len(ops)
    for n, (pid, k) in enumerate(starts):
        end = starts[n + 1][1] if n + 1 < len(starts) else len(ops)
        for i in range(k, end):
            ph[i] = pid
    ids = [p for p, _k in starts]
    for sid, base, lo, hi, only in (SUBPHASES if unit == 0 else subphases_u1()):     # sub-ranges of a phase (stock seq window, optional names), ids follow their base phase
        for i, o in enumerate(ops):
            if ph[i] == base and lo <= o.seq <= hi and (only is None or (only(namer.name(o.kind, o.blk, o.addr), o) if callable(only) else namer.name(o.kind, o.blk, o.addr) in only)):
                ph[i] = sid
        if base in ids and sid not in ids:
            ids.insert(max(i for i, p in enumerate(ids) if p == base or p.startswith(base)) + 1, sid)
    return ph, ids


_SUB_U1 = []


def align_u1():
    """Stock write ops of unit 0 and 1 aligned (difflib over kind/blk/addr/words): u0 write ordinal -> u1 write ordinal, plus both seq lists."""
    import difflib  # noqa: PLC0415
    a, b = load_stock(0), load_stock(1)
    ka, kb = [o[1:] for o in a], [o[1:] for o in b]
    sm = difflib.SequenceMatcher(None, ka, kb, autojunk=False)
    return a, b, sm.get_matching_blocks()


def subphases_u1():
    """SUBPHASES with the seq windows mapped to the unit-1 trace: window start/end = the aligned unit-1 op of the unit-0 window's first/last op."""
    if _SUB_U1:
        return _SUB_U1
    import bisect  # noqa: PLC0415
    a, b, blocks = align_u1()
    seqs_a = [o.seq for o in a]
    starts = [m.a for m in blocks]

    def to_b(i, forward):
        k = bisect.bisect_right(starts, i) - 1
        if k >= 0 and i < blocks[k].a + blocks[k].size:
            return blocks[k].b + (i - blocks[k].a)
        if forward:     # next matched op after i
            return blocks[k + 1].b if k + 1 < len(blocks) else len(b) - 1
        return blocks[k].b + blocks[k].size - 1 if k >= 0 else 0

    for sid, base, lo, hi, only in SUBPHASES:
        ia = bisect.bisect_left(seqs_a, lo)
        ja = bisect.bisect_right(seqs_a, hi) - 1
        _SUB_U1.append((sid, base, b[to_b(ia, True)].seq, b[to_b(ja, False)].seq, only))
    return _SUB_U1


APP_PHASES = ("C1", "C2")   # gen_bcm_hr2_init.py default --drop-phases: stock FASTPATH app config, not chip init (#233)
# Registers of those phases that bcm_hr2_app_config writes in C: their stock writes stay in the model (WRRWEIGHT_COS cos 1-7 by address)
APP_REGS = {"MISCCONFIG", "L2_AUX_HASH_CONTROL", "SW2_FP_DST_ACTION_CONTROL", "L2_AGE_TIMER", "ING_CONFIG_64", "CPU_CONTROL_1",
            "DOS_CONTROL", "DOS_CONTROL_2", "EGR_CONFIG", "HASH_CONTROL", "ING_MISC_CONFIG2", "EGR_VLAN_CONTROL_1",
            "EGR_SHAPING_CONTROL", "XQCOSARBSEL", "WRRWEIGHT_COS"}


def app_reg(namer, o):
    if o.kind == "R" and o.blk == 12 and 0x13300 <= (o.addr & 0xfff00) <= 0x13a00:
        return True
    return o.kind == "R" and (namer.name(o.kind, o.blk, o.addr) or "").split("[")[0] in APP_REGS


def filter_reasons(ops, unit=0, phases=None):
    """Per op: why gen_bcm_hr2_init.py drops it, or '' if kept. TOP names from regdb by block, as there. Unit 1 keeps XLPORT0 (blk 5) and the blk 6 MIB reset.
    phases (per op, from assign_phases): ops of APP_PHASES are dropped too."""
    _mems, regs = ss.load_names()
    memcount = collections.Counter((o.blk, o.addr >> 12) for o in ops if o.kind == "M")
    namer = Namer() if (unit or phases) else None
    out = []
    for i, o in enumerate(ops):
        r = ""
        if phases and phases[i] in APP_PHASES and not app_reg(namer, o):
            r = "stock app config C1/C2 (not written; driver owns stack/VLAN/QoS, #233)"
        elif unit and o.blk == 6 and namer.name(o.kind, o.blk, o.addr) == "XLPORT_MIB_RESET":
            r = ""                                  # HiGig XLPORT1 MIB reset: A5 hook (cfg mib_blks)
        elif o.blk in ((3, 4, 6, 19) if unit else (3, 4, 5, 6, 19)):
            r = "blk 3/4/5/6/19 (GPORT1/2, XLPORT, SER)"
        elif unit and o.blk == 5 and _counter_op(namer.name(o.kind, o.blk, o.addr), o):
            r = "XLMAC statistics clear (zero after the chip reset)"
        elif o.kind == "M" and o.seq > (MEM_SEQ_HI + U1_SEQ_OFF if unit else MEM_SEQ_HI):
            r = "late table (runtime churn, seq > 59000)"
        elif o.blk == 10 and o.addr == 0x46002700:
            r = "EPC_LINK_BMAP_64 (driver sets its own bits)"
        elif o.blk == 16 and SKIP_NAME.search(ss.reg_name(regs, o.addr, 16)):
            r = "TOP LED/debug/TAP/OTP (regdb name)"
        elif o.kind == "M" and not any(o.words) and memcount[(o.blk, o.addr >> 12)] > 100 and o.blk != 12:
            r = "all-zero table write (pipe reset clears)"
        out.append(r)
    return out


def final_state(ops, phases, upto=None, keep=None):
    """{key: (words, phase, seq)}, last write wins. upto = phase id: ignore later phases. keep = per-op bool list."""
    order = None
    if upto:
        order = {p: i for i, p in enumerate(PHASE_IDS)}
    st = {}
    for i, o in enumerate(ops):
        if upto and (not phases[i] or order[phases[i]] > order[upto]):
            continue
        if keep is not None and not keep[i]:
            continue
        st[o.key] = (o.words, phases[i], o.seq)
    return st


PHASE_IDS = []


def reset_lines():
    """Mock "rst <blk> <addr> <lo> [hi]" lines: regdb reset values of S-channel registers (port registers: ports 0..63, arrays: index x 0x100)."""
    out = []
    for ln in (ROOT / "regdb/hr2_regs.tsv").read_text().splitlines()[1:]:
        f = ln.split("\t")
        if f[3] not in ("gen", "port"):
            continue
        lo, hi = int(f[10], 16), int(f[11], 16)
        if not lo and not hi:
            continue
        wide = int(f[9], 16) & 1
        for blk in (int(x, 16) for x in f[6].split(",")):
            for i in range(int(f[8])):
                for p in range(64 if f[3] == "port" else 1):
                    out.append(f"rst {blk} {int(f[7], 16) + i * 0x100 + p:x} {lo:x}" + (f" {hi:x}" if wide or hi else ""))
    return out


def build_ours(src, entry, mask, preload, defs=()):
    BUILD.mkdir(parents=True, exist_ok=True)
    allpre = BUILD / "preload_all.txt"
    allpre.write_text("\n".join(reset_lines()) + "\n" + (ROOT / "scripts/init_oracle_preload.txt").read_text() +
                      (pathlib.Path(preload).read_text() if preload else ""))
    preload = str(allpre)
    exe, rec = BUILD / "init_oracle_run", BUILD / "ours.rec"
    cmd = ["gcc", "-std=gnu11", "-O1", "-Wall", "-Wno-unused-function", f"-I{ROOT / 'tools/init_oracle_shim'}",
           f"-I{ROOT / 'common/bcm-cmic'}", f"-DORACLE_ENTRY={entry}", *[f"-D{d}" for d in defs], "-o", str(exe), str(ROOT / "tools/init_oracle_mock.c")]
    cmd += [str(ROOT / s) if not pathlib.Path(s).is_absolute() else s for s in src]
    subprocess.run(cmd, check=True, cwd=ROOT)
    run = [str(exe), str(rec), f"{mask:x}"] + ([preload] if preload else [])
    r = subprocess.run(run, capture_output=True, text=True, cwd=ROOT)
    say(r.stderr.strip())
    if r.returncode:
        sys.exit(f"oracle run failed rc={r.returncode}")
    return parse_record(rec)


def parse_record(path):
    """-> (ordered write list [(op, blk, addr, words)], final {key: words}, summary dict)."""
    seq, st, info = [], {}, {"inserts": 0, "mmio": 0, "delay_us": 0}
    for ln in pathlib.Path(path).read_text().splitlines():
        f = ln.split()
        if f[0] == "W":
            op, blk, addr, n = int(f[1], 16), int(f[2]), int(f[3], 16), int(f[4])
            w = tuple(int(x, 16) for x in f[5:5 + n])
            if op in WRITE:
                st[(WRITE[op], blk, addr)] = w
                seq.append((op, blk, addr, w))
            else:
                info["inserts"] += 1
        elif f[0] == "C":
            info["mmio"] += 1
        elif f[0] == "D":
            info["delay_us"] += int(f[1])
    return seq, st, info


def load_allow(path):
    out = []
    p = pathlib.Path(path)
    if p.exists():
        for ln in p.read_text().splitlines():
            ln = ln.strip()
            if ln and not ln.startswith("#"):
                pat, _, why = ln.partition(" ")
                out.append((pat, why.strip() or "(no reason)"))
    return out


def allowed(allow, name, key):
    tag = f"blk{key[1]}:0x{key[2]:08x}"
    for pat, why in allow:
        if fnmatch.fnmatchcase(name, pat) or fnmatch.fnmatchcase(tag, pat):
            return why
    return ""


def cmd_stock(a, ops, phases, namer, ph_ids):
    st = final_state(ops, phases, a.upto)
    cnt = collections.Counter(v[1] for v in st.values())
    say(f"stock u{a.unit}: {len(ops)} write ops, {len(st)} final keys (R {sum(k[0] == 'R' for k in st)}, M {sum(k[0] == 'M' for k in st)}); phases found: {' '.join(ph_ids)}")
    say("keys per phase (phase of last write): " + ", ".join(f"{p or '-'}={cnt[p]}" for p in [""] + ph_ids if cnt[p]))
    if a.dump:
        with open(a.dump, "w") as f:
            for k, (w, p, s) in sorted(st.items(), key=lambda kv: kv[1][2]):
                f.write(f"{s}\t{p}\t{k[0]}\tblk{k[1]}\t0x{k[2]:08x}\t{namer.name(*k)}\t{' '.join(f'{x:08x}' for x in w)}\n")
        say(f"dumped to {a.dump}")


def cmd_ours(a):
    seq, st, info = build_ours(a.src, a.entry, int(a.mask, 16), a.preload)
    say(f"ours: {len(seq)} write ops in order, {len(st)} final keys, {info['inserts']} insert/delete ops, {info['mmio']} CMIC MMIO writes, "
        f"{info['delay_us'] / 1000:.0f} ms of delays (not slept)")
    return st


def cmd_diff(a, ops, phases, namer, ph_ids):
    reasons = filter_reasons(ops, a.unit, phases)
    stock = final_state(ops, phases, a.upto)
    ours = cmd_ours(a)
    only_ph = set(a.phases.split(",")) if a.phases else None
    full = final_state(ops, phases) if (a.upto or only_ph) else {}
    allow = load_allow(a.allow)
    filtered = final_state(ops, phases, a.upto, [not r for r in reasons]) if a.explain_filter else {}
    last_drop = {}
    for i, o in enumerate(ops):
        if reasons[i]:
            last_drop[o.key] = (o.seq, reasons[i])
    rows = []   # (phase, name, key, cat, stock, ours, expl)
    for k in sorted(set(stock) | set(ours), key=lambda k: (stock[k][2] if k in stock else 10**9, k)):
        s, o = stock.get(k), ours.get(k)
        ph = s[1] if s else "-"
        if only_ph and s and ph not in only_ph:
            continue
        if not s and k in full:      # written by stock in a phase outside the selection: not this comparison's business
            continue
        nm = namer.name(*k) or f"blk{k[1]}:{k[2]:#010x}"
        if k[0] == "M" and namer.name(*k):
            nm = f"{namer.name(*k)}[{k[2] - next(b for b, mx, n, bs in reversed(namer.mems) if n == namer.name(*k) and b <= k[2] <= b + mx and k[1] in bs)}]"
        base = nm.split("[")[0]
        if s and o is not None:
            cat = "identical" if s[0] == o else "differs"
        else:
            cat = "only_stock" if s else "only_ours"
        expl = ""
        if cat != "identical":
            expl = allowed(allow, base, k) or allowed(allow, nm, k)
            if expl:
                expl = "allow: " + expl
            elif a.explain_filter:
                f = filtered.get(k)
                if cat == "only_stock" and k in last_drop and f is None:
                    expl = "filter: " + last_drop[k][1]
                elif cat == "differs" and f and f[0] == o and k in last_drop and last_drop[k][0] > f[2]:
                    expl = "filter: later write dropped, " + last_drop[k][1]
        rows.append((ph, base, nm, k, cat, s[0] if s else None, o, expl))
    # model check: ours must equal the filtered-stock model exactly (except allowlisted keys)
    model_bad = []
    if a.explain_filter:
        for k in set(filtered) | set(ours):
            f, o = filtered.get(k), ours.get(k)
            if (f[0] if f else None) != o:
                nm = namer.name(*k)
                if not allowed(allow, nm, k):
                    model_bad.append((k, f[0] if f else None, o))
    table = collections.OrderedDict()
    for ph, base, nm, k, cat, s, o, expl in rows:
        table.setdefault(ph, collections.Counter())[cat] += 1
        if cat != "identical" and not expl:
            table[ph]["unexplained"] += 1
    say(f"\n=== diff vs stock u{a.unit} (upto={a.upto or 'all'}, phases={a.phases or 'all'}, filter model={'on' if a.explain_filter else 'off'}) ===")
    say(f"{'phase':6} {'identical':>9} {'differs':>8} {'only_stock':>10} {'only_ours':>9} {'unexplained':>11}")
    tot = collections.Counter()
    for ph in ph_ids + ["-"]:
        c = table.get(ph)
        if c:
            say(f"{ph:6} {c['identical']:9} {c['differs']:8} {c['only_stock']:10} {c['only_ours']:9} {c['unexplained']:11}")
            tot.update(c)
    say(f"{'total':6} {tot['identical']:9} {tot['differs']:8} {tot['only_stock']:10} {tot['only_ours']:9} {tot['unexplained']:11}")
    groups = collections.OrderedDict()
    for ph, base, nm, k, cat, s, o, expl in rows:
        if cat != "identical":
            g = groups.setdefault((cat, expl or "UNEXPLAINED"), collections.Counter())
            g[(ph, base)] += 1
    say("\nnon-identical by category / explanation (keys; top names):")
    for (cat, expl), g in sorted(groups.items(), key=lambda kv: (kv[0][1] != "UNEXPLAINED", kv[0])):
        top = ", ".join(f"{b}@{p}x{n}" for (p, b), n in g.most_common(None if a.verbose else 6))
        say(f"  {cat:10} {sum(g.values()):6}  {expl}\n             {top}")
    with TSV.open("w") as f:
        f.write("phase\tname\tblk\taddr\tcategory\tstock\tours\texplanation\n")
        for ph, base, nm, k, cat, s, o, expl in rows:
            fmt = lambda w: " ".join(f"{x:08x}" for x in w) if w else "-"  # noqa: E731
            f.write(f"{ph}\t{nm}\t{k[1]}\t{k[2]:#010x}\t{cat}\t{fmt(s)}\t{fmt(o)}\t{expl}\n")
    say(f"full table: {TSV}")
    if a.explain_filter:
        say(f"filter-model check: ours == filtered-stock model on {len(set(filtered) | set(ours)) - len(model_bad)} of "
            f"{len(set(filtered) | set(ours))} keys, {len(model_bad)} mismatches (allowlisted keys excluded)")
        for k, f, o in model_bad[:20]:
            say(f"  MISMATCH {k[0]} blk{k[1]} {k[2]:#010x} {namer.name(*k)} model={f} ours={o}")
    bad = tot["unexplained"] + len(model_bad)
    say(f"RESULT: {'OK' if not bad else 'FAIL'} ({tot['unexplained']} unexplained differences, {len(model_bad)} model mismatches)")
    return 0 if not bad else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("mode", choices=("stock", "ours", "diff"))
    ap.add_argument("--src", nargs="+", default=DEFAULT_SRC, help="C file(s) built with the mock")
    ap.add_argument("--unit", type=int, choices=(0, 1), default=0, help="stock unit of the trace (1 = BCM53346)")
    ap.add_argument("--entry", help="default bcm_hr2_u<unit>_cold_init")
    ap.add_argument("--mask", default=f"{DEFAULT_MASK:x}", help="hex mask passed to the entry")
    ap.add_argument("--preload", help="mock preload file (see tools/init_oracle_mock.c)")
    ap.add_argument("--upto", help="stock state as of the end of this phase id")
    ap.add_argument("--phases", help="comma list of phase ids to compare")
    ap.add_argument("--allow", default=str(ROOT / "scripts/init_oracle_allow.txt"))
    ap.add_argument("--explain-filter", action="store_true", help="explain drops of the current replay filter + model check")
    ap.add_argument("--dump")
    ap.add_argument("--verbose", action="store_true")
    a = ap.parse_args()
    a.entry = a.entry or f"bcm_hr2_u{a.unit}_cold_init"
    if a.mode == "ours":
        cmd_ours(a)
        return 0
    namer = Namer()
    ops = load_stock(a.unit)
    phases, ph_ids = assign_phases(ops, namer, a.unit)
    PHASE_IDS[:] = ph_ids
    if a.mode == "stock":
        cmd_stock(a, ops, phases, namer, ph_ids)
        return 0
    return cmd_diff(a, ops, phases, namer, ph_ids)


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
