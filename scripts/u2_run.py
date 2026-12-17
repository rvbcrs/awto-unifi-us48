#!/usr/bin/env python3
"""u2_run — power-cycle the board, catch the awto-uboot 1 s autoboot window, run commands at the prompt.

Usage: u2_run.py [--no-cycle | --reboot] [--stay] "cmd" ["cmd" ...]   (reply per command printed; log tmp/logs/u2_run.log)
  cmd "@window": catch the next awto-uboot autoboot window (after `bootm` of a RAM-loaded uboot-2 image) and continue there
  --reboot  type `reboot` into the Linux shell on the console instead of cycling the relay (the relay no longer powers the board, 2026-12-06)
Spaces every 20 ms from the awto-uboot banner until the prompt (same rule as dev.py _listen).
"""
import os
import subprocess
import sys
import time
from pathlib import Path

import console
from _cli import help_guard  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
_RELAY_HOST = os.environ.get("US48_RELAY", "")  # none wired to the US-48 (#210)
RELAY = ["/mnt/2tb/git/awto-terminal/.venv/bin/python3", str(ROOT / "scripts/relay_native.py"), _RELAY_HOST] if _RELAY_HOST else []
# banner -> prompt measured ~1.0 s (docs/autochain.md); 15 s = cold start incl. uboot-1 + DDR; expiry = report tail
WINDOW_S = 15.0
# `reboot` -> uboot-1 banner: 30.0 s measured from stock (dev.log 2026-12-08T10:31:53, #210); 1.25x, added to WINDOW_S
REBOOT_SHUTDOWN_S = 37.5
# one command: reply ends at the prompt; 20 s cap (8 MiB crc32 uncached ~ few s), expiry = return what came
CMD_CAP_S = 20.0
LOG = ROOT / "tmp/logs/u2_run.log"


def catch_window(s: console.Session, cycle: bool = True, reboot: str = "") -> bool:
    """Power-cycle (cycle=True) or type `reboot` (or e.g. "reboot -f") into the Linux shell on the console (no power cycle),
    then space every 20 ms from the awto-uboot banner until its prompt. False on window expiry."""
    if reboot:
        s.buf = b""
        s.write(b"\r" + reboot.encode() + b"\r")
        window = WINDOW_S + REBOOT_SHUTDOWN_S
    elif not cycle:  # already at the prompt
        s.write(b"\r")
        s.buf = s.read_idle(0.3, 2.0)
        return True
    else:
        if not RELAY:
            raise SystemExit("no relay powers the US-48 (#210): use --reboot, or power-cycle by hand then --no-cycle")
        subprocess.run(RELAY + ["off"], check=True, capture_output=True)
        s.buf = b""
        subprocess.run(RELAY + ["on"], check=True, capture_output=True)
        window = WINDOW_S
    return wait_banner(s, window)


def wait_banner(s: console.Session, window: float) -> bool:
    """Space every 20 ms from the next awto-uboot banner until its prompt; False on window expiry."""
    t0 = time.monotonic()
    while time.monotonic() - t0 < window:
        s._pump(0.02)
        tail = s.buf[-3000:]
        i = tail.rfind(b"awto-uboot 20")
        if i >= 0 and b"awto-uboot> " in tail[i:]:
            return True
        if i >= 0 and s.backlog() == 0:  # one space in flight at most: tio reads input only while the tty is idle
            try:
                s.write(b" ")
            except console.Timeout:  # tio stalled for 1 s: this space is lost, the next one is 20 ms away (logged by console)
                pass
    return False


def main() -> int:
    a = sys.argv[1:]
    cycle = "--no-cycle" not in a
    cmds = [x for x in a if not x.startswith("--")]
    LOG.parent.mkdir(parents=True, exist_ok=True)
    if not console.restart(console.BAUD):
        print("console window not available")
        return 1
    s = console.Session()
    out = b""
    if not catch_window(s, cycle and "--reboot" not in a, "reboot" if "--reboot" in a else ""):
        print(f"no prompt in {WINDOW_S} s; tail={s.buf[-300:]!r}")
        return 1
    out = s.buf
    s.buf = b""
    s.read_idle(0.3, 1.0)
    rep = [out.decode(errors="replace")]
    for k, c in enumerate(cmds):
        t = time.monotonic()
        if k + 1 < len(cmds) and cmds[k + 1] == "@window":  # no prompt comes back: go straight to the window
            s.send_line(c)
            rep.append(f"--- {c!r} (sent, next: @window)")
            continue
        if c == "@window":  # after a chain `bootm` of another uboot-2: catch its autoboot window
            ok = wait_banner(s, WINDOW_S)
            rep.append(f"--- @window ({time.monotonic() - t:.2f} s): {'prompt' if ok else 'NO PROMPT'}\n{s.buf[-2000:].decode(errors='replace')}")
            s.buf = b""
            if not ok:
                break
            continue
        s.send_line(c)
        while time.monotonic() - t < CMD_CAP_S and not s.buf.endswith(b"awto-uboot> "):
            s._pump(0.01)
        dt = time.monotonic() - t
        r = s.buf.decode(errors="replace")
        s.buf = b""
        rep.append(f"--- {c!r} ({dt:.2f} s to prompt)\n{r}")
    text = "\n".join(rep)
    print(text)
    LOG.open("a").write(f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')}\n{text}\n")
    s.close()
    return 0


if __name__ == "__main__":
    help_guard(__doc__, strict=True, known=('--no-cycle', '--reboot', '--stay'))
    sys.exit(main())
