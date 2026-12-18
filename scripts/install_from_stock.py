#!/usr/bin/env python3
"""Install this firmware on a UniFi US-48-500W or US-24-250W that runs stock UniFi firmware: over SSH, no serial cable.

  python3 scripts/install_from_stock.py <switch-ip> [--user U] [--password P] [--image FILE] [--backup DIR] [--dry-run]
  python3 scripts/install_from_stock.py <ip> --confirm-only     # after the reboot, if the switch came back elsewhere

Python 3.9+ standard library and the OpenSSH client (macOS, Linux). The SSH login is the stock one: ubnt/ubnt on a
switch that was never adopted, else the device credentials the UniFi controller set (Settings > System > Device SSH).

What it does (UnifiFW docs/INSTALL_FROM_STOCK.md):
 1. Checks, read-only: stock flash layout by name and size, the model in the EEPROM (sysid 0xeb62 or 0xeb31), a tested U-Boot,
    a valid stock image in kernel1 (the fallback), writable partitions, not already this firmware.
 2. Backup of all seven partitions to the PC, each compared with a sha256 taken on the switch.
 3. The image (default: newest release of the update feed for that model, sha256 from its manifest) to slot B in kernel0, read back;
    the start of slot A blanked, and in its second block the controller URL and key of an adopted stock switch (read
    by the new firmware at its first boot: usr/sbin/informd-handover, so the switch stays adopted; the key never goes
    over the SSH session after the reboot, whose host key cannot be checked); the trial flag TRY1 set; then the
    U-Boot env: the stock one plus
        bootcmd=sf probe; run bttry; run bta; run ubntappinit ubntboot     force_bootsel=1
    so U-Boot boots slot B once, then slot A, and else stock from kernel1 (force_bootsel=1 makes stock's own boot pick
    kernel1). Until the env is written every reboot starts stock unchanged; a power cut while the env is written leaves a
    bad CRC, U-Boot falls back to its built-in env and starts stock.
 4. Reboot. The new firmware boots once from slot B. The installer logs in (ubnt/ubnt, the firmware's default) and runs
    fw-update confirm: the firmware copies slot B to slot A and boots from A from then on. Without that confirmation (or
    an answer from a controller within 10 minutes of booting) the next reboot starts stock again.
Never written: u-boot, shmoo, kernel1, cfg, EEPROM, and the stock bootsel record (last block of kernel1).
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
import zlib
from pathlib import Path

FEED = "https://github.com/rvbcrs/awto-unifi-us48/releases/latest/download"
# Stock flash layout (mtdparts in the stock bootargs), in /proc/mtd order.
STOCK = [("u-boot", 0xC0000), ("u-boot-env", 0x10000), ("shmoo", 0x10000), ("kernel0", 0xF00000),
         ("kernel1", 0xF10000), ("cfg", 0x100000), ("EEPROM", 0x10000)]
BLOCK = 0x10000
# Inside kernel0 (flash 0xE0000): slot A at 0, slot B at 0x700000 (flash 0x7E0000), trial flag at 0xDF0000 (0xED0000).
SLOT_B, SLOT_B_MAX, FLAG = 0x700000, 0x6F0000, 0xDF0000
# U-Boot builds whose boot commands (hush if, itest.l, sf erase, bootm returning on a bad image) were tried on hardware.
# 1.1.6.122 (stock 7.5 and later): same default env and env check as 1.1.4.115, plus a 30 s watchdog that bootm stops;
# A/B chain, stock fallback and install_serial.py live on a US-48 on 2026-12-18 (UnifiFW docs/INSTALL_FROM_STOCK.md 2).
UBOOT_OK = ("usw-v1.1.4.115", "usw-v1.1.6.122")
BOARDS = {"eb62": "US-48", "eb31": "US-24"}  # EEPROM sysid -> board in image names and the feed (us48-latest.txt)
ENV = {  # added to the stock env; bttry/bta/btb as on the A/B update path (UnifiFW docs/OTA_PLAN.md 5)
    "bttry": "sf read 0x2000000 0xed0000 4; if itest.l *0x2000000 == 0x31595254; then sf probe; sf erase 0xed0000 0x10000;"
             " sf read 0x2000000 0xed0000 4; if itest.l *0x2000000 == 0xffffffff; then run btb; fi; fi",
    "bta": "sf read 0x1000000 0xe0000 0x700000; bootm 0x1000000",
    "btb": "sf read 0x1000000 0x7e0000 0x6f0000; bootm 0x1000000",
    "force_bootsel": "1",
    "bootcmd": "sf probe; run bttry; run bta; run ubntappinit ubntboot",
}


class Refused(Exception):
    pass


def say(msg: str) -> None:
    print(f"install: {msg}", flush=True)


# ---- uImage, U-Boot env ---------------------------------------------------------------------------------------------

def uimage(data: bytes) -> str:
    """name of a legacy uImage with valid header and data CRC, else Refused"""
    if len(data) < 64 or struct.unpack(">I", data[:4])[0] != 0x27051956:
        raise Refused("no uImage header")
    hcrc, size, dcrc = struct.unpack(">I", data[4:8])[0], struct.unpack(">I", data[12:16])[0], struct.unpack(">I", data[24:28])[0]
    if zlib.crc32(data[:4] + b"\0" * 4 + data[8:64]) != hcrc:
        raise Refused("uImage header CRC wrong")
    if len(data) < 64 + size or zlib.crc32(data[64:64 + size]) != dcrc:
        raise Refused("uImage data CRC wrong")
    return data[32:64].split(b"\0")[0].decode(errors="replace")


def env_parse(blob: bytes) -> list[tuple[str, str]]:
    """stock U-Boot env (CRC32 LE over the remaining 0xFFFC bytes, one copy) -> ordered variables"""
    if len(blob) != BLOCK or struct.unpack("<I", blob[:4])[0] != zlib.crc32(blob[4:]):
        raise Refused("U-Boot env CRC wrong (U-Boot runs on its built-in env)")
    out = []
    for kv in blob[4:].split(b"\0\0")[0].split(b"\0"):
        k, sep, v = kv.decode().partition("=")
        if not sep:
            raise Refused(f"U-Boot env entry without '=': {k!r}")
        out.append((k, v))
    return out


def env_build(stock: list[tuple[str, str]], pad: bytes) -> bytes:
    d = dict(stock)
    for k in ("ubntappinit", "ubntboot", "bootargs"):
        if k not in d:
            raise Refused(f"U-Boot env has no {k}: not a stock env")
    keys = [k for k, _ in stock] + [k for k in ENV if k not in d]
    d.update(ENV)
    body = b"\0".join(f"{k}={d[k]}".encode() for k in keys) + b"\0\0"
    if len(body) > BLOCK - 4:
        raise Refused("U-Boot env too large")
    body += pad * (BLOCK - 4 - len(body))
    return struct.pack("<I", zlib.crc32(body)) + body


# ---- transport ------------------------------------------------------------------------------------------------------

class Switch:
    """one host, password logins through SSH_ASKPASS (no prompt); run() = one ssh call. For the offline test the
    transport is replaced (argv prefix + command string) and every switch path gets a root prefix."""

    def __init__(self, host: str, user: str, password: str, work: Path, tag: str, argv: list[str] | None = None,
                 root: str = ""):
        self.root = root
        if argv:
            self.argv, self.env = argv, None
            return
        ask = work / "askpass"
        ask.write_text('#!/bin/sh\nprintf "%s\\n" "$INSTALL_SSH_PW"\n')
        ask.chmod(0o700)
        self.env = {**os.environ, "SSH_ASKPASS": str(ask), "SSH_ASKPASS_REQUIRE": "force", "DISPLAY": "none",
                    "INSTALL_SSH_PW": password}
        # the stock host key is pinned at the first login (accept-new); the new firmware makes its key at first boot,
        # and polling for it may still reach stock, so nothing is pinned there
        pin = ["StrictHostKeyChecking=accept-new", f"UserKnownHostsFile={work}/known_hosts"] if tag == "stock" else \
            ["StrictHostKeyChecking=no", "UserKnownHostsFile=/dev/null"]
        self.argv = ["ssh", "-o", pin[0], "-o", pin[1],
                     "-o", "HostKeyAlgorithms=+ssh-rsa", "-o", "PubkeyAuthentication=no",
                     "-o", "PreferredAuthentications=password,keyboard-interactive", "-o", "NumberOfPasswordPrompts=1",
                     "-o", "ConnectTimeout=10", "-o", "ServerAliveInterval=15", "-o", "LogLevel=ERROR",
                     f"{user}@{host}"]

    def run(self, cmd: str, data: bytes | None = None, check: bool = True) -> bytes:
        r = subprocess.run([*self.argv, cmd], input=data if data is not None else b"", capture_output=True, env=self.env)
        if check and r.returncode:
            raise Refused(f"command failed on the switch (rc {r.returncode}): {cmd.split(';')[0][:60]}: "
                          f"{r.stderr.decode(errors='replace').strip()[:300]}")
        return r.stdout

    def text(self, cmd: str, check: bool = True) -> str:
        return self.run(cmd, check=check).decode(errors="replace")

    def p(self, path: str) -> str:
        return self.root + path


# ---- steps ----------------------------------------------------------------------------------------------------------

def preflight(sw: Switch) -> dict:
    if sw.text(f"cat {sw.p('/etc/fw-build')} 2>/dev/null", check=False).strip():
        raise Refused("this switch already runs the open firmware: use the Update button in the UniFi controller")
    mtds = re.findall(r'^(mtd\d+): ([0-9a-f]+) ([0-9a-f]+) "([^"]+)"', sw.text(f"cat {sw.p('/proc/mtd')}"), re.M)
    got = [(name, int(size, 16)) for _, size, _, name in mtds]
    if got != STOCK or any(f"mtd{i}" != m[0] or int(m[2], 16) != BLOCK for i, m in enumerate(mtds)):
        raise Refused(f"flash layout is not the stock one: {got}")
    for i, (name, _) in enumerate(STOCK):
        flags = sw.text(f"cat {sw.p(f'/sys/class/mtd/mtd{i}/flags')} 2>/dev/null", check=False).strip()
        if name in ("u-boot-env", "kernel0") and flags and not int(flags, 16) & 0x400:
            raise Refused(f"{name} is not writable (flags {flags})")
    cmdline = sw.text(f"cat {sw.p('/proc/cmdline')}")
    uboot = (re.search(r"\bubootver=(\S+)", cmdline) or [None, ""])[1]
    if not uboot.startswith(UBOOT_OK):
        raise Refused(f"U-Boot '{uboot or '?'}' is not one this installer was tested with ({', '.join(UBOOT_OK)})")
    sysid = sw.run(f"dd if={sw.p('/dev/mtd6')} bs=2 skip=6 count=1 2>/dev/null").hex()
    board = BOARDS.get(sysid)
    if not board:
        raise Refused(f"EEPROM sysid 0x{sysid} is not a US-48-500W or US-24-250W ({', '.join('0x' + s for s in BOARDS)})")
    bootid = (re.search(r"\bubntbootid=(\d)", cmdline) or [None, "?"])[1]
    say(f"stock firmware on a {board}, U-Boot {uboot}, running from kernel{bootid}")
    return {"uboot": uboot, "bootid": bootid, "board": board}


def backup(sw: Switch, out: Path) -> dict[str, bytes]:
    out.mkdir(parents=True, exist_ok=False)
    parts, sums = {}, []
    for i, (name, size) in enumerate(STOCK):
        data = sw.run(f"cat {sw.p(f'/dev/mtd{i}')}")
        remote = sw.text(f"sha256sum {sw.p(f'/dev/mtd{i}')}").split()[0]
        local = hashlib.sha256(data).hexdigest()
        if len(data) != size or local != remote:
            raise Refused(f"backup of {name} does not match the switch ({len(data)} bytes)")
        (out / f"mtd{i}-{name}.bin").write_bytes(data)
        sums.append(f"{local}  mtd{i}-{name}.bin\n")
        parts[name] = data
    (out / "sha256").write_text("".join(sums))
    say(f"backup: {out} (7 partitions, sha256 checked against the switch)")
    return parts


def fetch_image(board: str) -> bytes:
    slug = board.replace("-", "").lower()
    man = dict(line.split("=", 1) for line in urllib.request.urlopen(f"{FEED}/{slug}-latest.txt", timeout=60)
               .read().decode().splitlines() if "=" in line)
    if man.get("board") != board or "/" in man.get("file", "/"):
        raise Refused(f"feed manifest not usable: {man}")
    data = urllib.request.urlopen(f"{FEED}/{man['file']}", timeout=300).read()
    if len(data) != int(man["size"]) or hashlib.sha256(data).hexdigest() != man["sha256"]:
        raise Refused("downloaded image does not match the feed manifest")
    return data


def write(sw: Switch, mtd: int, block: int, data: bytes) -> None:
    """whole 64 KiB blocks into kernel0 (mtd3, below kernel1) or u-boot-env (mtd1); read back through /dev/mtdN"""
    name = STOCK[mtd][0]
    n = len(data) // BLOCK
    assert len(data) % BLOCK == 0 and n > 0
    assert (name == "u-boot-env" and block == 0 and n == 1) or (name == "kernel0" and block + n <= STOCK[3][1] // BLOCK), \
        f"refusing to write {name} blocks {block}+{n}"
    sw.run(f"dd of={sw.p(f'/dev/mtdblock{mtd}')} bs={BLOCK} seek={block} conv=notrunc,fsync 2>/dev/null && sync", data)
    got = sw.text(f"dd if={sw.p(f'/dev/mtd{mtd}')} bs={BLOCK} skip={block} count={n} 2>/dev/null | sha256sum").split()[0]
    if got != hashlib.sha256(data).hexdigest():
        raise Refused(f"read-back of {name} block {block} differs")


def mgmt(sw: Switch) -> tuple[str, str] | None:
    """inform URL and key of an adopted stock switch (never printed), else None"""
    m = dict(re.findall(r"^mgmt\.([\w.]+)=(.*)$", sw.text(f"cat {sw.p('/etc/persistent/cfg/mgmt')} 2>/dev/null",
                                                            check=False), re.M))
    url, key = m.get("servers.1.url", ""), m.get("authkey", "")
    if m.get("is_default") == "false" and re.fullmatch(r"http://[A-Za-z0-9._:/%-]+", url) and re.fullmatch(r"[0-9a-f]{32}", key):
        return url, key
    return None


def install(sw: Switch, image: bytes | None, backup_dir: Path, reboot: bool = True, dry: bool = False) -> tuple[str, str] | None:
    board = preflight(sw)["board"]
    image = fetch_image(board) if image is None else image
    name = uimage(image)
    if not name.startswith(f"{board} ") or len(image) > SLOT_B_MAX:
        raise Refused(f"image '{name}' ({len(image)} bytes) is not a {board} build of this firmware for slot B")
    parts = backup(sw, backup_dir)
    try:
        say(f"fallback: kernel1 holds '{uimage(parts['kernel1'])}'")
    except Refused as e:
        raise Refused(f"kernel1 holds no valid stock image ({e}): no fallback, not installing") from None
    stock_env = env_parse(parts["u-boot-env"])
    pad = parts["u-boot-env"][4:].split(b"\0\0", 1)[1][-1:] or b"\0"
    env = env_build(stock_env, pad)
    assert dict(env_parse(env)) == {**dict(stock_env), **ENV}
    adopted = mgmt(sw)
    say(f"stock switch is adopted by {adopted[0]}: the new firmware takes that over" if adopted else "stock switch not adopted")
    if dry:
        say("dry run: every check passed, backup made, nothing written")
        return adopted
    img = image + b"\xff" * (-len(image) % BLOCK)
    say(f"writing '{name}' to slot B")
    write(sw, 3, SLOT_B // BLOCK, img)
    # slot A: block 0 blank ("Bad Magic", U-Boot goes on to stock until the commit fills A); block 1 the handover
    hand = b"openfw-handover\nurl=%s\nauthkey=%s\n" % (adopted[0].encode(), adopted[1].encode()) if adopted else b""
    write(sw, 3, 0, b"\0" * BLOCK + hand + b"\xff" * (BLOCK - len(hand)))
    write(sw, 3, FLAG // BLOCK, b"TRY1" + b"\xff" * (BLOCK - 4))
    say("writing the U-Boot env (switch-over point)")
    write(sw, 1, 0, env)
    if reboot:
        sw.run("sync; reboot", check=False)
        say("rebooting into the new firmware")
    return adopted


def confirm(sw: Switch, wait: int = 600) -> None:
    t0 = time.monotonic()
    while True:
        try:
            build = sw.text(f"cat {sw.p('/etc/fw-build')}").strip()
            break
        except Refused:
            if time.monotonic() - t0 > wait:
                raise Refused("the switch did not answer as the open firmware; if it got a new address, run this again "
                              "with that address and --confirm-only; without a confirmation it starts stock at its next "
                              "reboot") from None
            time.sleep(10)
    say(f"open firmware {build} is up")
    sw.run("fw-update confirm")
    for _ in range(30):
        if "done" in sw.text("grep 'fw-update' /tmp/messages | tail -n 1", check=False):
            say("committed: slot A holds the new firmware, stock stays in kernel1")
            return
        time.sleep(5)
    say("confirmation given; the copy to slot A did not report back yet (see /tmp/messages on the switch)")


def main() -> int:
    a = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    a.add_argument("host")
    a.add_argument("--user", default="ubnt", help="SSH user of the stock switch (default ubnt)")
    a.add_argument("--password", default="ubnt", help="SSH password of the stock switch (default ubnt)")
    a.add_argument("--image", help="local image instead of the newest release of the feed")
    a.add_argument("--backup", help="backup directory (default ./unifi-backup-<time>)")
    a.add_argument("--confirm-only", action="store_true", help="only the step after the reboot")
    a.add_argument("--dry-run", action="store_true", help="checks and backup only, nothing written")
    args = a.parse_args()
    with tempfile.TemporaryDirectory() as w:
        work = Path(w)
        try:
            if not args.confirm_only:
                image = Path(args.image).read_bytes() if args.image else None
                out = Path(args.backup or f"unifi-backup-{time.strftime('%Y%m%d-%H%M%S')}")
                install(Switch(args.host, args.user, args.password, work, "stock"), image, out, dry=args.dry_run)
                if args.dry_run:
                    return 0
                time.sleep(30)
            # the new firmware's default login; its host key is new and not checked, so nothing secret goes this way
            confirm(Switch(args.host, "ubnt", "ubnt", work, "open"))
        except Refused as e:
            say(f"stopped: {e}")
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
