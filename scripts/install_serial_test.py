#!/usr/bin/env python3
"""Offline checks for install_serial.py: U-Boot output parsers, and the YMODEM sender against lrzsz's receiver (rb/lrb,
over a pty) when it is installed. No switch, no serial port.  python3 scripts/install_serial_test.py"""
import os
import pty
import select
import shutil
import struct
import sys
import tempfile
import time
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from install_from_stock import Refused  # noqa: E402
from install_serial import Console, check, in_slot, install, mdump, printenv, ymodem_send  # noqa: E402

# md.b and printenv as U-Boot usw-v1.1.4.115 prints them (console log of 2026-12-15)
MD = """02000000: 27 05 19 56 1b ca 08 e6 6b 20 db bb 00 58 3c 25    '..V....k ...X<%
02000010: 00 01 80 00 00 01 80 00 b1 82 4f ed 05 02 02 00    ..........O.....
02000020: 55 53 2d 34 38 20 6d 61 69 6e 6c 69 6e 65 20 37    US-48 mainline 7
"""
assert mdump(MD)[:4] == bytes.fromhex("27051956") and mdump(MD)[32:38] == b"US-48 " and len(mdump(MD)) == 48
assert mdump("02000000: ff ff ff ff ff ff ff ff ff ff ff ff eb 62 07 77    .............b.w\n")[12:14].hex() == "eb62"
ENV = """bootdelay=1
bootcmd=run ubntappinit ubntboot
ubntappinit=go ${ubntaddr} uappinit;go ${ubntaddr} ureset_button;urescue;go ${ubntaddr} uwrite;go ${ubntaddr} ubntboot
bootargs=console=ttyS0,115200 mem=128M@0x0 mtdparts=spi1.0:768k(u-boot)

Environment size: 412/65532 bytes
"""
env = dict(printenv(ENV))
assert env["bootcmd"] == "run ubntappinit ubntboot" and env["bootargs"].endswith("768k(u-boot)") and len(env) == 4


class Fake:
    """console that answers in pieces: the echoed line, output, marker and its newline in separate reads"""
    def __init__(self, *chunks):
        self.chunks = list(chunks)

    def write(self, b):
        pass

    def read(self, n):
        return self.chunks.pop(0) if self.chunks else b""


con = Console.__new__(Console)
con.log = tempfile.TemporaryFile()
con.s = Fake(b'echo "__B""EGIN__"; cat /etc/fw-build; echo "__E""ND__ $?"\r\n__BEGIN__\r\n2612151200\r\n__END__ 0',
             b"\r\n# ")
assert con.sh("cat /etc/fw-build") == "2612151200\n"
con.s = Fake(b"__BEGIN__\r\nno such file\r\n__END__ 1\r\n# ")
try:
    con.sh("cat /x")
    raise AssertionError("status 1 not refused")
except Refused:
    pass
con.s = Fake(b"   \r\nu-boot> ", b"")
con.stop_autoboot()  # spaces and Enter after "Hit any key to stop autoboot", then the prompt (second half of catch)
print("ok parsers")


def uimg(name: bytes) -> bytes:
    data = b"\0" * 100
    h = bytearray(struct.pack(">7I", 0x27051956, 0, 0, len(data), 0, 0, zlib.crc32(data)) + b"\0\0\0\0" + name.ljust(32, b"\0"))
    h[4:8] = struct.pack(">I", zlib.crc32(bytes(h)))
    return bytes(h) + data


for old in (b"US-48 2612151111 7.4.0-rc6-norm", b"US-48 mainline 7.4.0"):  # refused before any port is opened
    try:
        install("/nonexistent", uimg(old), Path("/nonexistent"), 115200, Path(tempfile.gettempdir()))
        raise AssertionError(f"{old} not refused")
    except Refused as e:
        assert "older than" in str(e), e
print("ok minimum build")
assert check(uimg(b"US-24 2612151400 x"), "US-24") and check(uimg(b"US-48 2612151400 x"), None)
for img, board in ((b"US-24 2612151400 x", "US-48"), (b"US-16 2612151400 x", None)):
    try:
        check(uimg(img), board)
        raise AssertionError(f"{img} for {board} not refused")
    except Refused as e:
        assert "build of this firmware" in str(e), e
print("ok board match")
# a build already in a slot boots from RAM as if installed (rc.sh: "^[^ ]* $B "): /config mounted, B copied to A
assert in_slot(uimg(b"US-48 2612182202 7.4.0-rc6-norm"), "2612182202")
assert in_slot(uimg(b"US-24 2612182202 x"), "2612182202")  # rc.sh does not look at the board
for h in (uimg(b"US-48 2612181953 7.4.0-rc6-norm"), uimg(b"US-48 26121822020 x"), uimg(b"Ubiquiti 7.6.11.17272"),
          b"\xff" * 64, b"\0" * 64, b""):
    assert not in_slot(h, "2612182202"), h[32:]
print("ok build already in a slot")


class Pty:
    """serial-port stand-in on a pty master: read(n) with the timeout attribute, write"""
    def __init__(self, fd):
        self.fd, self.timeout = fd, 5

    def read(self, n):
        return os.read(self.fd, n) if select.select([self.fd], [], [], self.timeout)[0] else b""

    def write(self, b):
        os.write(self.fd, b)


rb = shutil.which("lrb") or shutil.which("rb")
if not rb:
    print("skip ymodem: no lrzsz receiver (brew install lrzsz)")
    sys.exit(0)
data = os.urandom(70000) + b"\x1a"  # not a multiple of 1 KiB, ends in the pad byte
with tempfile.TemporaryDirectory() as d:
    pid, fd = pty.fork()
    if pid == 0:
        os.chdir(d)
        os.execv(rb, [rb, "-q", "--ymodem"])
    import termios
    import tty
    tty.setraw(fd)
    termios.tcflush(fd, termios.TCIOFLUSH)
    assert ymodem_send(Pty(fd), data, "image.bin"), "ymodem_send failed"
    _, st = os.waitpid(pid, 0)
    got = (Path(d) / "image.bin").read_bytes()
    assert st == 0 and got == data, (st, len(got))
print(f"ok ymodem ({len(data)} bytes to {Path(rb).name})")
