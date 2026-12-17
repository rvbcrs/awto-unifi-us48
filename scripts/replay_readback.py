#!/usr/bin/env python3
"""replay_readback: read back, on the running mainline board, every address a unit-0 replay table writes; compare to the replayed value (#233).

Usage:
  replay_readback.py read [--table common/bcm-cmic/bcm_cmic_hr2_init_data.h] --out tmp/readback/NAME.tsv
  replay_readback.py diff A.tsv B.tsv        rows whose read value differs between two boards/builds
- Table: last value per (op, blk, addr) of the non-hook, non-delay entries. Reads only (_board.schan_batch rreg/rmem, unit 0).
- Out row: name, op, blk, addr, written, read, same (1 = chip holds the replayed value).
Log: tmp/logs/replay_readback.log
"""
import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _board  # noqa: E402
import init_oracle as io  # noqa: E402
from _cli import help_guard  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/replay_readback.log"


def log(msg: str) -> None:
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(msg + "\n")
    print(msg)


def entries(table: Path) -> dict:
    w = [int(x, 16) for x in re.findall(r"0x([0-9a-f]{8})", re.sub(r"/\*.*?\*/", "", table.read_text()))]
    last, i = {}, 0
    while i < len(w):
        h = w[i]
        if h >> 24 in (0xfd, 0xfe, 0xff):
            i += 1
            continue
        op, blk, n = (h >> 16) & 0xff, (h >> 8) & 0xff, h & 0xff
        key = (op, blk, w[i + 1])
        last.pop(key, None)
        last[key] = w[i + 2:i + 2 + n]
        i += 2 + n
    return last


def read(a) -> int:
    namer = io.Namer()
    last = entries(ROOT / a.table)
    ops = [(0, "rmem" if op == 0x09 else "rreg", blk, addr, len(d), None) for (op, blk, addr), d in last.items()]
    res = _board.schan_batch(ops)
    out, nsame = [], 0
    for ((op, blk, addr), d), r in zip(last.items(), res):
        got = r["data"] if r["status"] == "ok" else None
        same = got == d
        nsame += same
        nm = namer.name("M" if op == 0x09 else "R", blk, addr) or f"blk{blk}:{addr:#x}"
        out.append("\t".join([nm, f"{op:#x}", str(blk), f"{addr:#010x}", " ".join(f"{x:08x}" for x in d),
                              " ".join(f"{x:08x}" for x in got) if got is not None else r.get("line", "err"), str(int(same))]))
    Path(a.out).parent.mkdir(parents=True, exist_ok=True)
    Path(a.out).write_text("\n".join(out) + "\n")
    log(f"read {a.table}: {len(last)} addresses, {nsame} hold the replayed value, {len(last) - nsame} differ -> {a.out}")
    return 0


def diff(a) -> int:
    rows = [{tuple(f[1:4]): f for f in (ln.split("\t") for ln in Path(p).read_text().splitlines())} for p in (a.a, a.b)]
    n = 0
    for k, fa in rows[0].items():
        fb = rows[1].get(k)
        if fb is None or fa[5] != fb[5]:
            n += 1
            print(f"{fa[0]}\t{k[1]}\t{k[2]}\twritten {fa[4]}\tA {fa[5]}\tB {fb[5] if fb else '-'}")
    log(f"diff {a.a} {a.b}: {n} of {len(rows[0])} addresses read differently")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("read")
    r.add_argument("--table", default="common/bcm-cmic/bcm_cmic_hr2_init_data.h")
    r.add_argument("--out", required=True)
    d = sub.add_parser("diff")
    d.add_argument("a")
    d.add_argument("b")
    a = ap.parse_args()
    return read(a) if a.cmd == "read" else diff(a)


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
