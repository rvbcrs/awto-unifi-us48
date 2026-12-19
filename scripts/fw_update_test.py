#!/usr/bin/env python3
"""Host test for mainline/rootfs/overlay/usr/sbin/fw-update (A/B firmware updates, UnifiFW docs/OTA_PLAN.md).

The flash slots are plain files behind a fake /proc/mtd; writing is cp, the reboot a marker file, the signature check a
stub that accepts a .sig reading "good" (the Ed25519 check itself: fw-verify -T). Runs in the busybox:1.37 image (the
rootfs busybox version, which has crc32).
  python3 scripts/fw_update_test.py
"""
import hashlib
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent.parent / "mainline/rootfs/overlay/usr/sbin/fw-update"


def uimage(name: str, data: bytes) -> bytes:
    def header(hcrc: int) -> bytes:
        return struct.pack(">IIIIIIIBBBB32s", 0x27051956, hcrc, 0, len(data), 0x18000, 0x18000, zlib.crc32(data),
                           5, 2, 2, 0, name.encode()[:31])
    return header(zlib.crc32(header(0))) + data


OLD = uimage("US-48 2612150800 7.4.0-rc6-norm+", b"old" * 3000)
NEW = uimage("US-48 2612151000 7.4.0-rc6-norm+", b"new" * 4000)
US24 = uimage("US-24 2612151000 7.4.0-rc6-norm+", b"new" * 4000)
STOCK = b"UBNT" + b"\0" * 5000
BADCRC = NEW[:-1] + b"X"
BIG = uimage("US-48 2612151000 big", b"\0" * 0x6F0000)


def run(t: Path, args: list[str], **env: str) -> subprocess.CompletedProcess:
    e = {"R": str(t), "PATH": f"{t}/bin:/bin:/usr/bin", "FLASHCP": "cp", "ERASE": ":", "REBOOT": f"touch {t}/rebooted",
         "FETCH": "fetchstub", "SRV": f"{t}/srv", "WAIT": "0", "VERIFY": "verifystub", **env}
    cmd = ["docker", "run", "--rm", "-v", f"{t}:{t}", "-v", f"{SCRIPT.parent}:{SCRIPT.parent}:ro",
           *sum((["-e", f"{k}={v}"] for k, v in e.items()), []), "busybox:1.37", "sh", str(SCRIPT), *args]
    return subprocess.run(cmd, capture_output=True, text=True)


def setup(t: Path, own: bytes, a: bytes, b: bytes) -> None:
    for d in ("proc/device-tree", "dev", "etc", "run", "tmp", "config", "bin", "srv"):
        (t / d).mkdir(parents=True, exist_ok=True)
    (t / "proc/mtd").write_text('mtd3: 00700000 00001000 "kernel0"\nmtd4: 006f0000 00001000 "kernel0b"\n'
                                'mtd5: 00010000 00001000 "fwtry"\nmtd6: 00100000 00001000 "awto-cfg"\n')
    (t / "proc/mounts").write_text("/dev/mtdblock6 /config jffs2 rw 0 0\n")
    (t / "proc/device-tree/compatible").write_bytes(b"ubnt,unifi-us-48-500w\0brcm,bcm53344\0")
    (t / "etc/fw-build").write_text(own[32:64].rstrip(b"\0").decode().split()[1] + "\n")
    (t / "dev/mtd3").write_bytes(a)
    (t / "dev/mtd4").write_bytes(b)
    (t / "dev/mtd5").write_bytes(b"\xff" * 16)
    for name, body in (("fetchstub", 'cat "$SRV/${1##*/}"'), ("verifystub", '[ -s "$1" ] && [ "$(cat "$3")" = good ]')):
        (t / "bin" / name).write_text(f"#!/bin/sh\n{body}\n")
        (t / "bin" / name).chmod(0o755)
    (t / "etc/fw-sign.pub").write_text("00" * 32 + "\n")
    (t / "config/fw-feed").write_text("http://feed/fw\n")
    for name, img in (("new.bin", NEW), ("us24.bin", US24), ("stock.bin", STOCK), ("bad.bin", BADCRC), ("big.bin", BIG)):
        (t / "srv" / name).write_bytes(img)


def case(name: str):
    def deco(fn):
        with tempfile.TemporaryDirectory(dir="/tmp") as d:
            fn(Path(d))
        print(f"  ok  {name}")
        return fn
    return deco


@case("check: valid image, stock, other board, bad CRC, too big")
def _(t):
    setup(t, OLD, OLD, OLD)
    r = run(t, ["check", f"{t}/srv/new.bin"])
    assert r.returncode == 0 and r.stdout.strip() == "US-48 2612151000 7.4.0-rc6-norm", r
    for f, why in (("stock.bin", "no uImage header"), ("us24.bin", "not for this board"), ("bad.bin", "data CRC"),
                   ("big.bin", "does not fit")):
        r = run(t, ["check", f"{t}/srv/{f}"])
        assert r.returncode == 1 and why in r.stderr, (f, r)


@case("check: the data CRC is not read 64 bytes at a time (48-1, 2026-12-19: minutes of CPU on every boot)")
def _(t):
    setup(t, OLD, OLD, OLD)
    (t / "bin/dd").write_text('#!/bin/sh\necho "$*" >> "$R/dd.log"\nexec /bin/dd "$@"\n')
    (t / "bin/dd").chmod(0o755)
    r = run(t, ["check", f"{t}/dev/mtd3"])
    assert r.returncode == 0 and r.stdout.strip() == "US-48 2612150800 7.4.0-rc6-norm", r
    calls = (t / "dd.log").read_text().splitlines()
    assert calls and all("count=" in c for c in calls), calls


@case("install: new image -> slot B, trial flag, pending, reboot")
def _(t):
    setup(t, OLD, OLD, OLD)
    r = run(t, ["http://ctl:8080/new.bin"])
    assert r.returncode == 0, r
    assert (t / "dev/mtd4").read_bytes() == NEW and (t / "dev/mtd3").read_bytes() == OLD
    assert (t / "dev/mtd5").read_bytes() == b"TRY1" and (t / "rebooted").exists()
    assert (t / "config/fw-pending").read_text().strip() == "US-48 2612151000 7.4.0-rc6-norm"


@case("install: stock, other board, bad CRC, bad scheme, same build -> nothing written")
def _(t):
    for url, why in (("http://x/stock.bin", "no uImage header"), ("http://x/us24.bin", "not for this board"),
                     ("http://x/bad.bin", "data CRC"), ("ftp://x/new.bin", "usage"), ("http://x/big.bin", "larger than the slot")):
        setup(t, OLD, OLD, OLD)
        r = run(t, [url])
        assert r.returncode != 0 and why in r.stderr, (url, r)
        assert (t / "dev/mtd4").read_bytes() == OLD and (t / "dev/mtd5").read_bytes() == b"\xff" * 16
        assert not (t / "rebooted").exists() and not (t / "config/fw-pending").exists()
    setup(t, NEW, NEW, OLD)
    r = run(t, ["http://x/new.bin"])
    assert r.returncode == 0 and "already running" in r.stderr and (t / "dev/mtd4").read_bytes() == OLD, r


@case("commit: trial from B, controller answered -> A = B, pending gone")
def _(t):
    setup(t, NEW, OLD, NEW)
    (t / "config/fw-pending").write_text("US-48 2612151000 7.4.0-rc6-norm\n")
    (t / "run/informd.http").touch()
    r = run(t, ["commit"])
    assert r.returncode == 0 and "done" in r.stderr, r
    assert (t / "dev/mtd3").read_bytes() == NEW and not (t / "config/fw-pending").exists()


@case("commit: trial from B, no answer -> reboot, A untouched")
def _(t):
    setup(t, NEW, OLD, NEW)
    (t / "config/fw-pending").write_text("US-48 2612151000 7.4.0-rc6-norm\n")
    r = run(t, ["commit"])
    assert r.returncode == 1 and (t / "rebooted").exists() and (t / "dev/mtd3").read_bytes() == OLD, r


@case("commit: back on A after a failed trial -> logged, pending gone, nothing written")
def _(t):
    setup(t, OLD, OLD, NEW)
    (t / "config/fw-pending").write_text("US-48 2612151000 7.4.0-rc6-norm\n")
    r = run(t, ["commit"])
    assert r.returncode == 0 and "failed" in r.stderr and not (t / "config/fw-pending").exists(), r
    assert (t / "dev/mtd3").read_bytes() == OLD and (t / "dev/mtd4").read_bytes() == NEW


@case("confirm: fresh install from stock (A blank, no pending, no controller) -> A = B; without confirm A stays")
def _(t):
    setup(t, NEW, b"\0" * 0x10000, NEW)
    r = run(t, ["commit"])
    assert r.returncode == 1 and "stays as it is" in r.stderr and not (t / "rebooted").exists(), r
    assert run(t, ["confirm"]).returncode == 0 and (t / "run/fw-confirmed").exists()
    r = run(t, ["commit"])
    assert r.returncode == 0 and "done" in r.stderr and (t / "dev/mtd3").read_bytes() == NEW, r


@case("commit: A damaged, running B -> A repaired; RAM boot -> nothing")
def _(t):
    setup(t, NEW, BADCRC, NEW)
    (t / "run/informd.http").touch()
    r = run(t, ["commit"])
    assert r.returncode == 0 and (t / "dev/mtd3").read_bytes() == NEW, r
    setup(t, uimage("US-48 2612151111 ram", b"r"), OLD, NEW)
    (t / "dev/mtd3").write_bytes(OLD)
    r = run(t, ["commit"])
    assert r.returncode == 0 and r.stderr == "" and (t / "dev/mtd3").read_bytes() == OLD, r


def feed(t: Path, img: bytes, sig: str = "good", board: str = "US-48", file: str = "us48-2612151000.bin", sha: bytes = None):
    build = img[32:64].rstrip(b"\0").decode().split()[1]
    (t / "srv" / file.split("/")[-1]).write_bytes(img)
    (t / "srv/us48-latest.txt").write_text(f"board={board}\nbuild={build}\nname=x\nfile={file}\nsize={len(img)}\n"
                                           f"sha256={hashlib.sha256(sha or img).hexdigest()}\n")
    (t / "srv/us48-latest.sig").write_text(sig + "\n")


@case("feed: newer signed build -> slot B, trial flag, reboot")
def _(t):
    setup(t, OLD, OLD, OLD)
    feed(t, NEW)
    r = run(t, ["feed"])
    assert r.returncode == 0 and (t / "dev/mtd4").read_bytes() == NEW and (t / "dev/mtd5").read_bytes() == b"TRY1", r
    assert (t / "rebooted").exists()


@case("feed: not newer, bad signature, wrong sha256, other board, bad file name, no feed, no key -> nothing written")
def _(t):
    for why, prep in (("no newer build", lambda: feed(t, OLD, file="us48-2612150800.bin")),
                      ("bad signature", lambda: feed(t, NEW, sig="evil")),
                      ("sha256 differs", lambda: feed(t, NEW, sha=OLD)),
                      ("not usable for US-48: board", lambda: feed(t, NEW, board="US-24")),
                      ("not usable for US-48: file", lambda: feed(t, NEW, file="..x.bin")),
                      ("no update feed", lambda: (feed(t, NEW), (t / "config/fw-feed").unlink())),
                      ("no signing key", lambda: (feed(t, NEW), (t / "etc/fw-sign.pub").unlink()))):
        setup(t, OLD, OLD, OLD)
        prep()
        r = run(t, ["feed"])
        assert why in r.stderr, (why, r)
        assert (t / "dev/mtd4").read_bytes() == OLD and not (t / "rebooted").exists(), why


@case("poll: newer build -> /run/fw-available, none newer -> removed")
def _(t):
    setup(t, OLD, OLD, OLD)
    feed(t, NEW)
    r = run(t, ["poll"])
    assert (t / "run/fw-available").read_text().strip() == "2612151000" and "available" in r.stderr, r
    feed(t, OLD, file="us48-2612150800.bin")
    run(t, ["poll"])
    assert not (t / "run/fw-available").exists() and (t / "dev/mtd4").read_bytes() == OLD


print("fw_update_test: ok (busybox:1.37)")
sys.exit(0)
