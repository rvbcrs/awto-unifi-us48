#!/usr/bin/env python3
"""init_oracle_phase: SDK hooks alone vs the stock ops of their phases, op by op (#233).

Usage: python3 scripts/init_oracle_phase.py [--unit 0|1] [--full] [A1,A2,A3,A4,A5,A7,A8,A9,A10,A11,B1,B2,B3,B4,B5,B6a..B6n,A6,A7a]   (sub-phases: SUBPHASES in init_oracle.py)
- Per phase: builds the hook alone (tools/init_oracle_hooks_entry.c, mock with regdb reset values + PRELOAD below), compares
  the op sequence (kind, block, address, data) and the final value per key with the stock ops of that phase.
- Default = production config: only what the replay kept (filter of gen_bcm_hr2_init.py: no GPORT1/2, XLPORT, SER, EPC_LINK, late/zero tables).
  --full = every GPORT/XLPORT block and EPC_LINK on, against all stock ops of the phase (unit 0 A5: blk 5/6 stay out, its XLPORT_MIB_RESET is off: cfg mib_blks).
  A11/B2/B3/B5/B6x start from the stock register/memory state before the phase (rst lines) and are only comparable replay-equivalent (the zero-table writes are not in C).
- --unit 1: stock = unit-1 rows (BCM53346), hook config bcm_hr2_u1_cfg (GPORT0 + XLPORT0), replay filter keeps blk 5. Stock ops of the phase that the hook
  does not issue are the replay residual (listed per phase, must be blk 5/6 only); ours must be a subsequence of the stock ops, values and order equal.
- Exit 0 only with no mismatch and no ours-only keys. Log: tmp/logs/init_oracle.log
"""
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import init_oracle as io  # noqa: E402
from _cli import help_guard  # noqa: E402

# Register state left by the previous phase (hooks run alone here); other reads: regdb reset values + scripts/init_oracle_preload.txt.
# A11, B2, B3, B5: pre-state = the stock state (last write of every key) before the phase's first op, as "rst" lines (below written values).
SEEDED = ("A11", "B1", "B2", "B3", "B4", "B5", "B6a", "B6b", "B6c", "B6d", "B6e", "B6f", "B6g", "B6h", "B6i", "B6j", "B6k", "B6l", "B6m", "B6n", "A6", "A7a")
PRELOAD = {
    "A5": "",
    "A7": "",
    "A8": "",
    "A9": "12 02025a00 1d61\n",           # MISCCONFIG after A7 (METERING_CLK_EN)
    "A10": "12 02025a00 1d6d\n",          # MISCCONFIG after A9 (SKIDMARKER = 3)
    "A11": "", "B1": "", "B2": "", "B3": "", "B4": "", "B5": "",
    "A4": "", "A3": "", "A1": "", "A2": "5 02021400 c0\n6 02021400 c0\n",   # XGXS0_CTRL_REG after power-on (PWRDWN, TSCCLK_EN)
    "B6a": "", "B6b": "", "B6c": "", "B6d": "", "B6e": "", "B6f": "", "B6g": "", "B6h": "",
    "B6i": "", "B6j": "", "B6k": "", "B6l": "", "B6m": "", "B6n": "", "A6": "", "A7a": "",
}


def seed_lines(ops, ph, p):
    """rst lines for every key written by stock before phase p starts (hooks run alone, so the chip state comes from the trace)."""
    first = next(i for i, x in enumerate(ph) if x == p)
    st = {}
    for o in ops[:first]:
        st[o.key] = o.words
    return "".join(f"rst {k[1]} {k[2]:x} " + " ".join(f"{x:x}" for x in w) + "\n" for k, w in st.items())


def run_phase(ops, ph, drop, p, unit, full):
    """Build hook p alone; -> (ours seq, ours final state, matched stock op indexes, residual stock op indexes, ours ops with no stock match)."""
    pre = io.BUILD / f"hooks_preload_{p}.txt"
    pre.write_text(PRELOAD[p] + (seed_lines(ops, ph, p) if p in SEEDED else ""))
    defs = (["ORACLE_FULL"] if full else []) + (["ORACLE_UNIT1"] if unit else [])
    seq, st, _info = io.build_ours(["tools/init_oracle_hooks_entry.c", "common/bcm-cmic/bcm_hr2_sdk_init.c"], f"hook_{p}", io.DEFAULT_MASK, str(pre), defs)
    want = [i for i, o in enumerate(ops) if ph[i] == p and not (not unit and p == "A5" and o.blk in (5, 6)) and (full or not drop[i])]
    ours_seq = [(("R", "M")[op == 0x09], blk, addr, w) for op, blk, addr, w in seq]
    matched, resid, unmatched, j = [], [], [], 0
    for o in ours_seq:
        k = next((x for x in range(j, len(want)) if (ops[want[x]].kind, ops[want[x]].blk, ops[want[x]].addr, ops[want[x]].words) == o), None)
        if k is None:
            unmatched.append(o)
            continue
        resid += want[j:k]
        matched.append(want[k])
        j = k + 1
    resid += want[j:]
    return ours_seq, st, matched, resid, unmatched


def main() -> int:
    args = [a for a in sys.argv[1:] if a not in ("--full", "--unit", "0", "1")]
    full = "--full" in sys.argv
    unit = int(sys.argv[sys.argv.index("--unit") + 1]) if "--unit" in sys.argv else 0
    phases = (args[0] if args else "A1,A2,A3,A4,A5,A7,A8,A9,A10,A11,B1,B2,B3,B4,B5,B6a,B6b,B6c,B6d,B6e,B6f,B6g,B6h,B6i,B6j,B6k,B6l,B6m,B6n,A6,A7a").split(",")
    io.BUILD.mkdir(parents=True, exist_ok=True)
    ops = io.load_stock(unit)
    ph, _ids = io.assign_phases(ops, io.Namer(), unit)
    drop = io.filter_reasons(ops, unit)
    bad = 0
    names = io.Namer()
    for p in phases:
        ours_seq, st, matched, resid, unmatched = run_phase(ops, ph, drop, p, unit, full)
        ex = {ops[i].key: ops[i].words for i in matched}
        mm = [k for k in ex if st.get(k) != ex[k]]
        extra = [k for k in st if k not in ex]
        tag = f"u{unit} " + ("full" if full else "replay-equivalent")
        io.say(f"{p} ({tag}): {len(ex)} stock keys, {len(mm)} mismatches {mm[:3]}; ours-only keys {len(extra)} {extra[:3]}; "
               f"ops ours {len(ours_seq)} / stock {len(matched) + len(resid)}, ours not in stock {len(unmatched)}, replay residual {len(resid)}, "
               f"op sequence {'equal' if not unmatched and not resid else 'subsequence of stock' if not unmatched else 'DIFFERS'}")
        if unmatched:
            io.say(f"  first ours op without stock match: {unmatched[0]}")
        if resid:
            import collections  # noqa: PLC0415
            c = collections.Counter((ops[i].blk, names.name(ops[i].kind, ops[i].blk, ops[i].addr).split("[")[0] or f"{ops[i].addr:#x}") for i in resid)
            io.say("  residual: " + ", ".join(f"blk{b} {n} x{k}" for (b, n), k in c.most_common(8)))
        bad += len(mm) + len(extra) + len(unmatched) + (len(resid) if not unit else sum(1 for i in resid if ops[i].blk not in (5, 6)))
    return 1 if bad else 0


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
