#!/usr/bin/env python3
"""Host test for scripts/install_from_stock.py: a fake stock US-48 (flash partitions as files behind a fake /proc/mtd)
in a busybox:1.37 container, reached with docker exec instead of SSH. Covers the install up to the reboot and the
refusals that must stop before anything is written.
  python3 scripts/install_from_stock_test.py
"""
import hashlib
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import install_from_stock as I  # noqa: E402

HANDOVER = Path(__file__).resolve().parent.parent / "mainline/rootfs/overlay/usr/sbin/informd-handover"


def uimage(name: str, data: bytes) -> bytes:
    def header(hcrc: int) -> bytes:
        return struct.pack(">IIIIIIIBBBB32s", 0x27051956, hcrc, 0, len(data), 0x8000, 0x8000, zlib.crc32(data),
                           5, 2, 2, 0, name.encode()[:31])
    return header(zlib.crc32(header(0))) + data


def env(pairs: dict) -> bytes:
    body = b"\0".join(f"{k}={v}".encode() for k, v in pairs.items()) + b"\0\0"
    body += b"\0" * (0xFFFC - len(body))
    return struct.pack("<I", zlib.crc32(body)) + body


STOCK_ENV = {"bootargs": "console=ttyS0,115200 mtdparts=spi1.0:768k(u-boot)", "bootcmd": "run ubntappinit ubntboot",
             "bootdelay": "3", "ubntaddr": "67030020", "ubntappinit": "go ${ubntaddr} uappinit;go ${ubntaddr} ubntboot",
             "ubntboot": "bootm 0x01000000"}
IMAGE = uimage("US-48 2612151200 7.4.0-rc6-norm", bytes(range(256)) * 9000)
KEY = "0123456789abcdef0123456789abcdef"


def parts(**over) -> dict:
    eeprom = bytearray(b"\xff" * 0x10000)
    eeprom[0x0C:0x10] = bytes.fromhex("eb620777")
    k1 = uimage("US.bcm5334x.v7.1.26", b"stock" * 50000)
    p = {"u-boot": b"U" * 0xC0000, "u-boot-env": env(STOCK_ENV), "shmoo": b"S" * 0x10000,
         "kernel0": uimage("US.bcm5334x.v7.1.26", b"k0" * 4000000).ljust(0xF00000, b"\xff"),
         "kernel1": k1.ljust(0xF10000, b"\xff"), "cfg": b"C" * 0x100000, "EEPROM": bytes(eeprom)}
    p.update(over)
    return p


def fake(t: Path, p: dict, cmdline: str = "console=ttyS0 ubootver=usw-v1.1.4.115-g14af1ee6 ubntbootid=1",
         adopted: bool = True, mtd: str | None = None) -> None:
    for d in ("proc", "dev", "etc/persistent/cfg"):
        (t / d).mkdir(parents=True, exist_ok=True)
    (t / "proc/mtd").write_text(mtd or "dev:    size   erasesize  name\n" + "".join(
        f'mtd{i}: {size:08x} 00010000 "{name}"\n' for i, (name, size) in enumerate(I.STOCK)))
    (t / "proc/cmdline").write_text(cmdline + "\n")
    for i, (name, _) in enumerate(I.STOCK):
        (t / f"dev/mtd{i}").write_bytes(p[name])
        (t / f"dev/mtdblock{i}").unlink(missing_ok=True)
        (t / f"dev/mtdblock{i}").symlink_to(f"mtd{i}")
        (t / f"sys/class/mtd/mtd{i}").mkdir(parents=True, exist_ok=True)
        (t / f"sys/class/mtd/mtd{i}/flags").write_text("0xc00\n")
    (t / "etc/persistent/cfg/mgmt").write_text(
        f"mgmt.is_default={'false' if adopted else 'true'}\nmgmt.authkey={KEY}\n"
        "mgmt.servers.1.url=http://192.0.2.10:8080/inform\nmgmt.use_aes_gcm=true\n")


def flash(t: Path) -> dict:
    return {name: (t / f"dev/mtd{i}").read_bytes() for i, (name, _) in enumerate(I.STOCK)}


def main() -> int:
    with tempfile.TemporaryDirectory(dir="/tmp") as d:
        t = Path(d)
        cid = subprocess.run(["docker", "run", "-d", "--rm", "-v", f"{t}:{t}", "-v", f"{HANDOVER}:{HANDOVER}:ro",
                              "busybox:1.37", "sleep", "600"],
                             capture_output=True, text=True, check=True).stdout.strip()
        try:
            sw = lambda: I.Switch("x", "u", "p", t, "stock", ["docker", "exec", "-i", cid, "sh", "-c"], str(t / "root"))  # noqa: E731
            root = t / "root"

            def refused(why: str, p: dict, **kw) -> None:
                fake(root, p, **kw)
                before = flash(root)
                try:
                    I.install(sw(), IMAGE, t / f"bk-{why[:8]}", reboot=False)
                except I.Refused as e:
                    assert why in str(e), (why, e)
                    assert flash(root) == before, f"{why}: flash changed"
                    print(f"  ok  refused: {why}")
                    return
                raise AssertionError(f"not refused: {why}")

            p = parts()
            fake(root, p)
            I.install(sw(), IMAGE, t / "dry", reboot=False, dry=True)
            assert flash(root) == p and (t / "dry/mtd4-kernel1.bin").read_bytes() == p["kernel1"]
            print("  ok  dry run: backup, nothing written")
            # full install
            fake(root, p)
            adopted = I.install(sw(), IMAGE, t / "backup", reboot=False)
            f = flash(root)
            img = IMAGE + b"\xff" * (-len(IMAGE) % I.BLOCK)
            k0 = f["kernel0"]
            assert k0[I.SLOT_B:I.SLOT_B + len(img)] == img
            assert k0[:I.BLOCK] == b"\0" * I.BLOCK and k0[I.FLAG:I.FLAG + I.BLOCK] == b"TRY1" + b"\xff" * (I.BLOCK - 4)
            assert k0[I.BLOCK:2 * I.BLOCK].startswith(b"openfw-handover\nurl=http://192.0.2.10:8080/inform\nauthkey=" + KEY.encode())
            assert k0[2 * I.BLOCK:I.SLOT_B] == p["kernel0"][2 * I.BLOCK:I.SLOT_B] and k0[I.FLAG + I.BLOCK:] == p["kernel0"][I.FLAG + I.BLOCK:]
            assert dict(I.env_parse(f["u-boot-env"])) == {**STOCK_ENV, **I.ENV}
            for name in ("u-boot", "shmoo", "kernel1", "cfg", "EEPROM"):
                assert f[name] == p[name], name
            for i, (name, _) in enumerate(I.STOCK):
                assert (t / f"backup/mtd{i}-{name}.bin").read_bytes() == p[name], name
            assert adopted == ("http://192.0.2.10:8080/inform", KEY)
            print("  ok  install: slot B, slot A blank, TRY1, env (stock + A/B, force_bootsel=1), rest untouched, backup")
            # first boot of the new firmware: informd-handover reads the controller from slot A block 1, once
            (root / "proc/mtd").write_text('mtd3: 00700000 00010000 "kernel0"\n')
            (root / "config").mkdir(exist_ok=True)
            hand = lambda: subprocess.run(["docker", "exec", "-e", f"R={root}", cid, "sh", str(HANDOVER), "/config/informd.state"],  # noqa: E731
                                          capture_output=True, text=True)
            r = hand()
            assert r.returncode == 0 and (root / "config/informd.state").read_text() == \
                f"url=http://192.0.2.10:8080/inform\nauthkey={KEY}\ncfgversion=\ngcm=1\n", r
            (root / "config/informd.state").write_text("url=http://other/inform\n")
            assert hand().returncode == 0 and (root / "config/informd.state").read_text() == "url=http://other/inform\n"
            print("  ok  first boot: informd-handover takes the controller URL and key over, only without a state")
            fake(root, parts(), adopted=False)
            assert I.install(sw(), IMAGE, t / "backup2", reboot=False) is None
            assert flash(root)["kernel0"][I.BLOCK:2 * I.BLOCK] == b"\xff" * I.BLOCK  # an old handover is cleared
            print("  ok  install: a stock switch that is not adopted hands nothing over")

            fake(root, parts())
            (root / "etc/fw-build").write_text("2612150927\n")
            try:
                I.install(sw(), IMAGE, t / "bk-open", reboot=False)
                raise AssertionError("not refused: open firmware")
            except I.Refused as e:
                assert "already runs the open firmware" in str(e)
            (root / "etc/fw-build").unlink()
            print("  ok  refused: already runs the open firmware")
            eeprom = lambda sysid: b"\xff" * 12 + bytes.fromhex(sysid) + b"\xff" * (0x10000 - 14)  # noqa: E731
            refused("is not a US-48-500W or US-24-250W", parts(EEPROM=eeprom("eb30")))
            refused("is not a US-24 build", parts(EEPROM=eeprom("eb31")))  # a US-48 image on a US-24
            fake(root, parts(EEPROM=eeprom("eb31")))
            assert I.install(sw(), uimage("US-24 2612151200 x", b"x"), t / "bk-us24ok", reboot=False, dry=True)
            print("  ok  US-24-250W (sysid eb31): its own image passes every check (dry run)")
            refused("is not one this installer was tested with", parts(), cmdline="ubootver=usw-v1.1.7.1 ubntbootid=0")
            fake(root, parts(), cmdline="console=ttyS0 ubntbootid=1 ubnt_active_slot=1 ubnt_current_slot=1 "
                                        "ubootver=usw-v1.1.6.122-gd2310f3e")  # as stock 7.5+ (docs/uboot.md)
            assert I.install(sw(), IMAGE, t / "bk-uboot122", reboot=False, dry=True)
            print("  ok  U-Boot usw-v1.1.6.122 (stock 7.5 and later) passes every check (dry run)")
            refused("no fallback", parts(kernel1=b"\xff" * 0xF10000))
            refused("env CRC wrong", parts(**{"u-boot-env": b"\xff" * 0x10000}))
            refused("not the stock one", parts(), mtd='mtd0: 000c0000 00010000 "u-boot"\n')
            bad = uimage("US-24 2612151200 x", b"x")
            fake(root, parts())
            try:
                I.install(sw(), bad, t / "bk-us24", reboot=False)
                raise AssertionError("US-24 image not refused")
            except I.Refused:
                print("  ok  refused: an image for another board")
            try:
                I.write(sw(), 4, 0, b"\0" * I.BLOCK)
                raise AssertionError("write to kernel1 not refused")
            except AssertionError as e:
                assert "refusing to write kernel1" in str(e), e
            try:
                I.write(sw(), 3, 0xF00000 // I.BLOCK, b"\0" * I.BLOCK)
                raise AssertionError("write past kernel0 not refused")
            except AssertionError as e:
                assert "refusing to write kernel0" in str(e), e
            print("  ok  write(): only kernel0 and the env block")
            assert hashlib.sha256(flash(root)["kernel1"]).digest() == hashlib.sha256(parts()["kernel1"]).digest()
        finally:
            subprocess.run(["docker", "rm", "-f", cid], capture_output=True)
    print("install_from_stock_test: ok (busybox:1.37)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
