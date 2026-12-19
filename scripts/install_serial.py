#!/usr/bin/env python3
"""Install this firmware on a UniFi US-48-500W or US-24-250W through its Console port: also on a switch in Error-A12.

  python3 scripts/install_serial.py <serial-port> [--image FILE] [--backup DIR] [--baud 460800] [--dry-run]
     serial port: macOS /dev/cu.usbserial-..., Linux /dev/ttyUSB0, Windows COM3

Needs: a USB-to-RJ45 console cable (Cisco style) in the Console port, a network cable from front port 1 to a network
with DHCP, Python 3.9+ with pyserial (pip install pyserial), and the OpenSSH client (ssh, ssh-keygen).

Stock firmware in Error-A12 starts no switch driver, so it has no network at all, and the stock U-Boot has no Ethernet
driver on this board: the console port is the only way in. Only U-Boot and this firmware itself are used, never stock
Linux (UnifiFW docs/INSTALL_FROM_STOCK.md, "A12"):
 1. You switch the switch off and on. U-Boot's autoboot is stopped; checks: U-Boot build (usw-v1.1.4.115 or
    1.1.6.122), the model in the EEPROM (sysid 0xeb62 or 0xeb31; it picks the image from the feed), a valid stock image
    in kernel1 (the fallback: uImage header and data CRC), and that neither slot already holds the build.
 2. The image is loaded into RAM (YMODEM) and started. A build that is in neither slot leaves the flash alone (rc.sh).
 3. Over the network (DHCP on port 1, SSH with a one-time key placed through the console and the host key read there):
    backup of all partitions to this computer, sha256 checked; slot B written and checked; slot A cleared.
 4. Reboot to U-Boot: the env is written (the saved env, else the one U-Boot runs, plus the A/B commands and
    force_bootsel=1, as install_from_stock.py) and read back; U-Boot then boots as it will from now on (bootcmd: the trial
    flag starts slot B). Through the console: fw-update confirm, slot B is copied to slot A. From then on: open firmware
    from A; a slot A that does not boot falls back to stock in kernel1.
Nothing is written before the backup. Never written: u-boot, shmoo, kernel1, cfg, EEPROM. --dry-run: steps 1-3 up to
the backup and the new env, then a reboot; nothing is written.
"""
from __future__ import annotations

import argparse
import binascii
import hashlib
import re
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from install_from_stock import BLOCK, BOARDS, ENV, SLOT_B, UBOOT_OK, Refused, env_build, env_parse, fetch_image, say, uimage  # noqa: E402

# Flash layout as this firmware's device tree has it (mainline/0041), in /proc/mtd order.
OURS = [("u-boot", 0xC0000), ("u-boot-env", 0x10000), ("shmoo", 0x10000), ("kernel0", 0x700000), ("kernel0b", 0x6F0000),
        ("fwtry", 0x10000), ("awto-cfg", 0x100000), ("kernel1", 0xF10000), ("cfg", 0x100000), ("EEPROM", 0x10000)]
LOAD, SCRATCH = 0x1000000, 0x2000000
# First build whose rc.sh leaves awto-cfg alone in a RAM boot. An older one mounts (and when blank formats) that region,
# which on a stock switch is part of the stock kernel0 slot, before the backup.
MIN_BUILD = 2612151228
PROMPT = b"u-boot> "


class Console:
    """the switch's console: U-Boot commands, YMODEM, and this firmware's root shell (askfirst, no login)"""

    def __init__(self, port: str, log: Path):
        import serial  # pyserial
        self.serial = serial
        self.s = serial.Serial(port, 115200, timeout=0.2)
        self.log = open(log, "ab")

    def read(self) -> bytes:
        d = self.s.read(4096)
        if d:
            self.log.write(d)
            self.log.flush()
        return d

    def expect(self, want: list[bytes], timeout: float, what: str) -> bytes:
        buf, end = b"", time.time() + timeout
        while time.time() < end:
            buf += self.read()
            if any(w in buf for w in want):
                return buf
        raise Refused(f"no {what} within {timeout:.0f} s (console log: {self.log.name})")

    def catch(self, timeout: float = 600) -> None:
        self.expect([b"Hit any key to stop autoboot"], timeout, "U-Boot autoboot message")
        self.stop_autoboot()

    def stop_autoboot(self) -> None:
        """after "Hit any key to stop autoboot": keys, then the prompt (only these keys: Ctrl-C at boot retrains shmoo)"""
        for _ in range(5):
            self.s.write(b" ")
            time.sleep(0.05)
        self.s.write(b"\n")
        self.expect([PROMPT], 10, "U-Boot prompt")
        time.sleep(0.3)
        self.read()

    def uboot(self, line: str, timeout: float = 30) -> str:
        self.s.write(line.encode() + b"\n")
        out = self.expect([PROMPT], timeout, f"prompt after '{line}'").decode(errors="replace")
        return out.replace("\r", "").split("\n", 1)[-1].rsplit(PROMPT.decode(), 1)[0]

    def flash(self, off: int, n: int) -> bytes:
        """n bytes of flash (small n: through md.b)"""
        self.uboot(f"sf read {SCRATCH:#x} {off:#x} {n:#x}")
        return mdump(self.uboot(f"md.b {SCRATCH:#x} {n:#x}"))

    def crc32(self, addr: int, n: int) -> int | None:
        got = re.search(r"==> ([0-9a-f]{8})", self.uboot(f"crc32 {addr:#x} {n:#x}", 120))
        return int(got[1], 16) if got else None

    def loady(self, data: bytes, baud: int) -> None:
        self.s.write(f"loady {LOAD:#x} {baud}\n".encode() if baud != 115200 else f"loady {LOAD:#x}\n".encode())
        if baud != 115200:
            self.expect([b"press ENTER"], 5, f"U-Boot switching to {baud} baud")
            time.sleep(0.2)
            self.s.baudrate = baud
            self.s.write(b"\r")
        self.s.timeout = 5  # per block: U-Boot answers each 1 KiB block (as UnifiFW tools/ramboot.py)
        ok = ymodem_send(self.s, data)
        self.s.timeout = 0.2
        if baud != 115200:
            time.sleep(0.5)
            self.s.baudrate = 115200
            self.s.write(b"\x1b")
        if not ok:
            raise Refused("YMODEM transfer failed (nothing was written)")
        self.s.write(b"\n")
        self.expect([PROMPT], 15, "prompt after the transfer")
        time.sleep(0.3)
        self.read()
        if self.crc32(LOAD, len(data)) != zlib.crc32(data):
            raise Refused("CRC of the data in the switch's RAM differs from the file")

    def shell_up(self, timeout: float = 300) -> None:
        self.expect([b"Please press Enter to activate this console"], timeout, "console of the open firmware")
        time.sleep(1)
        self.s.write(b"\r")
        time.sleep(1)
        self.s.write(b"dmesg -n 1\r")  # kernel messages off the console: they would land in command output
        time.sleep(1)
        self.read()

    def sh(self, cmd: str, timeout: float = 60) -> str:
        """one shell command; output between markers that the echoed command line does not contain"""
        self.s.write(f'echo "__B""EGIN__"; {cmd}; echo "__E""ND__ $?"\r'.encode())
        buf, end = b"", time.time() + timeout
        while not (m := re.search(rb"__BEGIN__\r?\n(.*)__END__ (\d+)\r?\n", buf, re.S)):
            if time.time() > end:
                raise Refused(f"no end of '{cmd[:40]}' within {timeout} s (console log: {self.log.name})")
            if re.search(rb"(?m)^U-Boot usw-v", buf):  # no command prints this banner: the switch restarted
                raise Refused(f"the switch restarted during '{cmd[:40]}' (console log: {self.log.name})")
            buf += self.read()
        text = m[1].decode(errors="replace").replace("\r", "")
        if int(m[2]):
            raise Refused(f"'{cmd[:60]}' failed on the switch: {text.strip()[-300:]}")
        return text


def ymodem_send(s, data: bytes, name: str = "image.bin") -> bool:
    """YMODEM-1K sender (U-Boot loady); CRC-16/XMODEM = binascii.crc_hqx(..., 0)"""
    def wait(ch: int, t: float) -> bool:
        end = time.time() + t
        while time.time() < end:
            b = s.read(1)
            if b and b[0] == ch:
                return True
        return False

    def block(seq: int, payload: bytes, size: int) -> bytes:
        payload = payload.ljust(size, b"\x1a" if seq else b"\0")
        return bytes([0x02 if size == 1024 else 0x01, seq & 0xFF, 0xFF - (seq & 0xFF)]) + payload + \
            struct.pack(">H", binascii.crc_hqx(payload, 0))

    if not wait(ord("C"), 30):
        return False
    s.write(block(0, f"{name}\0{len(data)}\0".encode(), 128))
    if not (wait(0x06, 10) and wait(ord("C"), 10)):
        return False
    for seq, off in enumerate(range(0, len(data), 1024), 1):
        for _ in range(5):
            s.write(block(seq, data[off:off + 1024], 1024))
            r = s.read(1)
            if r == b"\x06":
                break
            if r == b"\x18":
                return False
        else:
            return False
        if seq % 512 == 0:
            say(f"  {off * 100 // len(data)}% sent")
    s.write(b"\x04")
    if s.read(1) == b"\x15":
        s.write(b"\x04")
        wait(0x06, 5)
    if wait(ord("C"), 5):
        s.write(block(0, b"", 128))
        wait(0x06, 5)
    return True


def mdump(text: str) -> bytes:
    """U-Boot md.b output -> bytes"""
    return bytes(int(h, 16) for line in text.splitlines() if re.match(r"^[0-9a-f]{8}:", line)
                 for h in line.split(":", 1)[1].split("    ")[0].split())


def printenv(text: str) -> list[tuple[str, str]]:
    return [tuple(line.split("=", 1)) for line in text.splitlines() if re.match(r"^[A-Za-z_][\w.]*=", line)]


class Ssh:
    def __init__(self, ip: str, key: Path, known: Path):
        self.argv = ["ssh", "-i", str(key), "-o", "IdentitiesOnly=yes", "-o", "StrictHostKeyChecking=yes",
                     "-o", f"UserKnownHostsFile={known}", "-o", "ConnectTimeout=10", "-o", "LogLevel=ERROR",
                     "-o", "BatchMode=yes", f"root@{ip}"]

    def run(self, cmd: str, data: bytes = b"") -> bytes:
        r = subprocess.run([*self.argv, cmd], input=data, capture_output=True)
        if r.returncode:
            raise Refused(f"over SSH: '{cmd[:60]}' failed: {r.stderr.decode(errors='replace').strip()[:300]}")
        return r.stdout


def check(image: bytes, board: str | None) -> str:
    """name of an image of this firmware for slot B (for that board, when known) that is safe to RAM-boot, else Refused"""
    name = uimage(image)
    b, build = (name.split() + ["", ""])[:2]
    if b not in BOARDS.values() or board not in (None, b) or len(image) > 0x6F0000:
        raise Refused(f"image '{name}' is not a {board or 'US-48/US-24'} build of this firmware for slot B")
    if not build.isdigit() or int(build) < MIN_BUILD:
        raise Refused(f"build '{build}' is older than {MIN_BUILD}: a RAM boot of it would write to flash before the backup")
    return name


def in_slot(header: bytes, build: str) -> bool:
    """does this slot header (64 bytes) hold that build? The same test as rc.sh: name at byte 32, "<board> <build> ..." """
    return re.match(rf"[^ ]* {re.escape(build)} ", header[32:64].replace(b"\0", b"").decode("latin-1")) is not None


def install(port: str, image: bytes | None, out: Path, baud: int, work: Path, dry: bool = False) -> None:
    if image is not None:
        check(image, None)  # before the power cycle
    con = Console(port, work / "console.log")
    say("Now switch the switch off and on again (unplug the power cable, plug it back in)")
    con.catch()
    ver = con.uboot("version")
    if not any(v in ver for v in UBOOT_OK):
        raise Refused(f"U-Boot is not one this installer was tested with ({', '.join(UBOOT_OK)}): {ver.strip()[:80]}")
    env = printenv(con.uboot("printenv"))
    if not {"ubntappinit", "ubntboot", "bootargs"} <= dict(env).keys():
        raise Refused("the U-Boot env has no ubntappinit/ubntboot/bootargs: not a stock env")
    con.uboot("sf probe")
    sysid = con.flash(0x1FF0000, 0x10)[12:14].hex()
    board = BOARDS.get(sysid)
    if not board:
        raise Refused(f"EEPROM sysid 0x{sysid or '?'} is not a US-48-500W or US-24-250W ({', '.join('0x' + s for s in BOARDS)})")
    image = fetch_image(board) if image is None else image  # newest release of the feed for this model
    name = check(image, board)
    h = con.flash(0xFE0000, 64)  # kernel1 (this U-Boot has no iminfo): uImage header, then data CRC in U-Boot
    magic, hcrc, _, size, _, _, dcrc = struct.unpack(">7I", h[:28]) if len(h) == 64 else (0,) * 7
    if magic != 0x27051956 or zlib.crc32(h[:4] + b"\0" * 4 + h[8:]) != hcrc or 64 + size > 0xF10000:
        raise Refused("kernel1 holds no valid stock image (header): no fallback, not installing")
    con.uboot(f"sf read {LOAD:#x} 0xfe0000 {64 + size:#x}", 180)
    if con.crc32(LOAD + 64, size) != dcrc:
        raise Refused("kernel1 holds no valid stock image (data CRC): no fallback, not installing")
    for slot, off in (("A", 0xE0000), ("B", 0xE0000 + SLOT_B)):
        if in_slot(con.flash(off, 64), name.split()[1]):  # rc.sh would take the RAM boot for an installed one
            raise Refused(f"build {name.split()[1]} is already in slot {slot}: started from RAM it would mount /config "
                          "and could copy slot B to A before the backup. Use a newer build, or the Update button in "
                          "the UniFi controller")
    say("U-Boot {}, {}, image '{}', fallback in kernel1: {}".format(
        next(v for v in UBOOT_OK if v in ver), board, name, h[32:].split(b"\0")[0].decode(errors="replace")))

    say(f"loading '{name}' into RAM at {baud} baud (a few minutes) ...")
    con.loady(image, baud)
    con.s.write(f"bootm {LOAD:#x}\n".encode())
    con.shell_up()
    if con.sh("cat /etc/fw-build").strip() != name.split()[1]:
        raise Refused("the switch did not start the image from RAM")
    say("open firmware runs from RAM; waiting for an address on port 1 (DHCP) ...")
    ip, end = None, time.time() + 180
    while not ip and time.time() < end:
        ip = (re.search(r"inet (\d+\.\d+\.\d+\.\d+)/", con.sh("ip -4 -o addr show ge1")) or [None, None])[1]
        time.sleep(0 if ip else 5)
    if not ip:
        raise Refused("no DHCP address on front port 1: connect port 1 to a network with a DHCP server")
    subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(work / "key")], check=True)
    pub = (work / "key.pub").read_text().split()[:2]
    con.sh(f"mkdir -p /root/.ssh && echo '{' '.join(pub)} installer' >> /root/.ssh/authorized_keys")
    host = con.sh("D=/etc/dropbear; grep -q ' /config jffs2' /proc/mounts && D=/config; "
                  "dropbearkey -y -f $D/dropbear_ed25519_host_key | grep '^ssh-ed25519'").split()
    if len(host) < 2 or host[0] != "ssh-ed25519":
        raise Refused("could not read the switch's SSH host key on the console")
    (work / "known_hosts").write_text(f"{ip} {host[0]} {host[1]}\n")
    ssh = Ssh(ip, work / "key", work / "known_hosts")
    mtd = re.findall(r'^(mtd\d+): ([0-9a-f]+) [0-9a-f]+ "([^"]+)"', ssh.run("cat /proc/mtd").decode(), re.M)
    if [(n, int(s, 16)) for _, s, n in mtd] != OURS:
        raise Refused(f"unexpected flash layout under the open firmware: {mtd}")
    dev = {n: f"/dev/{m}" for m, _, n in mtd}

    out.mkdir(parents=True, exist_ok=False)
    sums = []
    for m, _, n in mtd:
        data = ssh.run(f"cat /dev/{m}")
        remote = ssh.run(f"sha256sum /dev/{m}").split()[0].decode()
        if hashlib.sha256(data).hexdigest() != remote:
            raise Refused(f"backup of {n} does not match the switch")
        (out / f"{m}-{n}.bin").write_bytes(data)
        sums.append(f"{remote}  {m}-{n}.bin\n")
    (out / "sha256").write_text("".join(sums))
    say(f"backup: {out} ({len(mtd)} partitions over the network, sha256 checked against the switch)")
    raw = (out / f"{dev['u-boot-env'][5:]}-u-boot-env.bin").read_bytes()
    try:  # as install_from_stock.py: the saved env; a switch whose saved env is not valid runs U-Boot's built-in one
        env, pad = env_parse(raw), raw[4:].split(b"\0\0", 1)[1][-1:] or b"\0"
    except Refused:
        pad = b"\0"
        say("note: the saved U-Boot env is not valid (U-Boot runs its built-in env); the new env is built from that")
    blob = env_build(env, pad)
    assert len(blob) == BLOCK and dict(env_parse(blob)) == {**dict(env), **ENV}
    (out / "u-boot-env.new").write_bytes(blob)
    if dry:
        con.s.write(b"reboot\r")
        say(f"dry run: every check passed, backup made, new env in {out / 'u-boot-env.new'}; nothing written, the switch "
            "restarts as before")
        return

    say("writing slot B")
    ssh.run("cat > /tmp/b.bin", image)
    if ssh.run(f"flashcp /tmp/b.bin {dev['kernel0b']} && rm /tmp/b.bin && fw-update check {dev['kernel0b']}").decode().strip() != name:
        raise Refused("slot B did not read back")
    a = b"\0" * BLOCK + b"\xff" * BLOCK  # slot A: "Wrong Image Format" for U-Boot until the commit, no handover
    ssh.run(f"cat > /tmp/a.bin && flashcp /tmp/a.bin {dev['kernel0']} && rm /tmp/a.bin", a)
    if ssh.run(f"dd if={dev['kernel0']} bs={BLOCK} count=2 2>/dev/null | sha256sum").split()[0].decode() != hashlib.sha256(a).hexdigest():
        raise Refused("slot A did not read back")
    flag = b"TRY1" + b"\xff" * (BLOCK - 4)  # U-Boot's bttry: boot slot B once
    ssh.run(f"cat > /tmp/f.bin && flashcp /tmp/f.bin {dev['fwtry']} && rm /tmp/f.bin", flag)
    if ssh.run(f"sha256sum < {dev['fwtry']}").split()[0].decode() != hashlib.sha256(flag).hexdigest():
        raise Refused("the trial flag did not read back")

    say("restarting into U-Boot to write its env")
    con.s.write(b"reboot\r")
    con.catch(180)
    con.loady(blob, 115200)
    con.uboot("sf probe")
    con.uboot("sf erase 0xc0000 0x10000", 60)
    con.uboot(f"sf write {LOAD:#x} 0xc0000 0x10000", 60)
    con.uboot(f"sf read {SCRATCH:#x} 0xc0000 0x10000")
    if con.crc32(SCRATCH, 0x10000) != zlib.crc32(blob):
        raise Refused("the U-Boot env did not read back (stock still starts; run the installer again)")
    say("env written; U-Boot boots as from now on (trial flag: slot B)")
    con.s.write(b"run bootcmd\n")
    con.shell_up()
    if con.sh("cat /etc/fw-build").strip() != name.split()[1]:
        raise Refused("slot B did not start; a power cycle starts stock again")
    con.sh("fw-update confirm")
    say("confirmed; copying slot B to slot A (a few minutes) ...")
    end = time.time() + 600
    while "done" not in (last := con.sh("grep -a 'fw-update' /tmp/messages | tail -n 1")):
        if "failed" in last:
            raise Refused(f"copy to slot A: {last.strip()} (a power cycle starts stock: run the installer again)")
        if time.time() > end:
            raise Refused("the copy to slot A did not finish in 10 minutes (see /tmp/messages on the switch)")
        time.sleep(10)
    ip = (re.search(r"inet (\d+\.\d+\.\d+\.\d+)/", con.sh("ip -4 -o addr show ge1")) or [None, "?"])[1]
    say(f"done: open firmware '{name}' in slot A, stock stays in kernel1. Address now: {ip}. "
        "Adopt it in the UniFi controller (it informs http://unifi:8080/inform), or: set-inform http://<controller>:8080/inform")


def main() -> int:
    a = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    a.add_argument("port")
    a.add_argument("--image", help="local image instead of the newest release of the feed")
    a.add_argument("--backup", help="backup directory (default ./unifi-backup-<time>)")
    a.add_argument("--baud", type=int, default=460800, help="YMODEM speed (default 460800; 115200 if that fails)")
    a.add_argument("--dry-run", action="store_true", help="RAM boot, checks and backup only; nothing is written")
    args = a.parse_args()
    with tempfile.TemporaryDirectory() as w:
        try:
            install(args.port, Path(args.image).read_bytes() if args.image else None,
                    Path(args.backup or f"unifi-backup-{time.strftime('%Y%m%d-%H%M%S')}"), args.baud, Path(w), args.dry_run)
        except Refused as e:
            say(f"stopped: {e}")
            log = Path(w) / "console.log"
            if log.exists():
                Path("install-console.log").write_bytes(log.read_bytes())
                say("console log saved as install-console.log")
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
