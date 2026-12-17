#!/usr/bin/env python3
"""boot_log_diff: diff two boots from the console log (tmp/logs/tio-us48.log), timing numbers masked.

Usage: boot_log_diff.py --list [N]          last N boots (default 20): index, line, autoboot/interrupted, boot cause, Linux image, uboot-2 banner
- Compare like with like: same cause (power_on vs reboot changes PCIe/PVTMON lines) and same Linux image
       boot_log_diff.py A B                 diff boot A vs B (indexes from --list); exit 1 if they differ
- A boot = from a uboot-1 banner (`U-Boot usw-`) to the next `us48-health up=` line (Linux ready) or the next uboot-1 banner.
- Masked: dmesg timestamps, durations (`N ms/us/s`), `up=`, temperatures, poll counts, rates. Not masked: image sizes, banners, op counts, crcs.
- Async lines (SFP CHANGE, bridge) can swap order between boots: a moved line is not a change.
- Log: tmp/logs/boot_log_diff.log
"""
import difflib
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
TTY = ROOT / "tmp/logs/tio-us48.log"
LOG = ROOT / "tmp/logs/boot_log_diff.log"
MASKS = [(re.compile(r"\[\s*\d+\.\d+\]"), "[T]"),
         (re.compile(r"-?\d+(\.\d+)? C\b"), "N C"),
         (re.compile(r"\bpolls \d+"), "polls N"),
         (re.compile(r"\b\d+(\.\d+)?\s*(ms|us|s)\b"), "N\\2"),
         (re.compile(r"\b(up|die0|die1|48|49|4a|4b)[=:]\d+(\.\d+)?"), "\\1=N"),
         (re.compile(r"\d+(\.\d+)? (KiB|MiB)/s"), "N \\2/s"),
         (re.compile(r"\x1b\[[0-9;]*[A-Za-z]"), ""),
         (re.compile(r"(Hit any key to stop autoboot: )\d"), "\\1N"),
         (re.compile(r"\s+$"), "")]


def boots() -> list[tuple[int, list[str]]]:
    lines = TTY.read_text(errors="replace").splitlines()
    starts = [i for i, ln in enumerate(lines) if ln.startswith("U-Boot usw-")]
    out = []
    for k, s in enumerate(starts):
        end = starts[k + 1] if k + 1 < len(starts) else len(lines)
        for j in range(s, end):
            if "us48-health up=" in lines[j]:
                end = j + 1
                break
        out.append((s + 1, lines[s:end]))
    return out


def norm(seg: list[str]) -> list[str]:
    res = []
    for ln in seg:
        for rx, rep in MASKS:
            ln = rx.sub(rep, ln)
        if ln.strip():
            res.append(ln)
    return res


def main() -> int:
    a = sys.argv[1:]
    bs = boots()
    if a and a[0] == "--list":
        n = int(a[1]) if len(a) > 1 else 20
        for idx in range(max(0, len(bs) - n), len(bs)):
            ln, seg = bs[idx]
            ban = next((x.strip() for x in seg if "awto-uboot 20" in x), "-")
            kind = "interrupted" if any("awto-uboot> " in x for x in seg) else "autoboot"
            h = next((x for x in seg if "us48-health up=" in x), "")
            cause = re.search(r"cause=(\S+)", h)
            img = re.search(r"img=(\S+)", h)
            print(f"{idx:4d} line {ln:7d} {kind:11s} {cause.group(1) if cause else 'no-linux':9s} {img.group(1) if img else '-':28s} {ban}")
        return 0
    if len(a) != 2:
        print(__doc__)
        return 2
    x, y = (norm(bs[int(i)][1]) for i in a)
    diff = list(difflib.unified_diff(x, y, f"boot {a[0]}", f"boot {a[1]}", lineterm="", n=0))
    text = "\n".join(diff) if diff else f"boots {a[0]} and {a[1]}: identical after masking ({len(x)} lines)"
    print(text)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.open("a").write(text + "\n")
    return 1 if diff else 0


if __name__ == "__main__":
    help_guard(__doc__, strict=False)
    sys.exit(main())
