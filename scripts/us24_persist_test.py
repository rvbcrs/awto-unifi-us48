#!/usr/bin/env python3
"""Offline test of mainline/rootfs/overlay/usr/sbin/us24-persist (no switch, no flash).

Fake root: device tree compatible, /proc/mtd, /sys/class/mtd offset/size, the cfg partition as a 1 MiB file with a
synthetic stock config (magic 12345678 + zlib, no real dump). flash_eraseall/mount/umount are shims. Runs in the
busybox:1.37 image (the rootfs busybox).

  python3 scripts/us24_persist_test.py
"""
import hashlib, pathlib, subprocess, tempfile, zlib

SBIN = pathlib.Path(__file__).resolve().parent.parent / "mainline/rootfs/overlay/usr/sbin"
OFF, SIZE = 0x1EF0000, 0x100000


def w(path, data, mode=None):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data if isinstance(data, bytes) else data.encode())
    if mode:
        path.chmod(mode)


def main():
    t = pathlib.Path(tempfile.mkdtemp(prefix="us24persist-"))
    r, shim = t / "root", t / "bin"
    w(r / "proc/device-tree/compatible", "ubnt,unifi-us-24-250w\0brcm,bcm53344\0brcm,hr2\0")
    w(r / "proc/mtd", 'dev:    size   erasesize  name\nmtd4: 00f10000 00001000 "kernel1"\nmtd5: 00100000 00001000 "cfg"\n'
      'mtd6: 00010000 00001000 "EEPROM"\n')
    w(r / "sys/class/mtd/mtd5/offset", f"{OFF}\n"), w(r / "sys/class/mtd/mtd5/size", f"{SIZE}\n")
    body = zlib.compress(b"switch.port.1.name=synthetic\n")
    stock = (bytes.fromhex("12345678") + len(body).to_bytes(4, "big") + bytes(16) + body).ljust(SIZE, b"\xff")
    part = r / "dev/mtd5"
    w(part, stock), w(r / "dev/kmsg", ""), w(r / "proc/mounts", "")
    log = t / "cmd.log"
    w(shim / "flash_eraseall", f'#!/bin/sh\necho "flash_eraseall $*" >> {log}\n'
      'eval "f=\\${$#}"; { printf "\\205\\031\\003\\040"; tr "\\000" "\\377" < /dev/zero | head -c 1048572; } > "$f"\n', 0o755)
    w(shim / "mount", f'#!/bin/sh\necho "mount $*" >> {log}\necho "$3 $4 jffs2 rw 0 0" >> {r}/proc/mounts\n', 0o755)
    w(shim / "umount", f'#!/bin/sh\necho "umount $*" >> {log}\n: > {r}/proc/mounts\n', 0o755)

    def run(*args):
        log.write_text("")
        p = subprocess.run(["docker", "run", "--rm", "-v", f"{t}:{t}", "-v", f"{SBIN}:/usr/local/sbin:ro", "-e", f"R={r}",
                            "-e", f"PATH={shim}:/usr/local/sbin:/bin:/usr/bin", "busybox:1.37", "sh", "-c",
                            'us24-persist "$@"; rc=$?; [ -e /tmp/cfg-backup.bin ] && sha256sum /tmp/cfg-backup.bin; exit $rc',
                            "-", *args], capture_output=True, text=True)
        return p.returncode, p.stdout, p.stderr, log.read_text()

    h = hashlib.sha256(stock).hexdigest()
    rc, out, err, cmds = run("status")
    assert rc == 0 and out.startswith("mtd5: stock\n") and f"sha256 {h}" in out, (rc, out, err)
    rc, out, err, cmds = run("mount")  # boot on a unit that still has its stock config: nothing happens
    assert rc == 1 and not cmds and "holds stock data" in (r / "dev/kmsg").read_text(), (rc, err, cmds)
    for args in (("format",), ("format", "0" * 64)):
        rc, out, err, cmds = run(*args)
        assert rc == 1 and not cmds and part.read_bytes() == stock, (args, rc, err, cmds)
    rc, out, err, cmds = run("backup")
    assert rc == 0 and f"sha256 {h}" in out and f"{h}  /tmp/cfg-backup.bin" in out, (rc, out, err)
    rc, out, err, cmds = run("format", h)
    assert rc == 0 and "/config ready" in out, (rc, out, err)
    assert cmds.splitlines() == [f"flash_eraseall -j -q {r}/dev/mtd5", f"mount -t jffs2 mtd5 {r}/config"], cmds
    assert part.read_bytes()[:2] == b"\x85\x19" and (r / "config/.awto-cfg").exists()
    rc, out, err, cmds = run("status")
    assert out == "mtd5: jffs2, mounted on /config\n", out
    rc, out, err, cmds = run("format", h)  # already mounted / no longer the backed-up content
    assert rc == 1 and not cmds, (rc, err)
    w(r / "proc/mounts", "")  # next boot
    rc, out, err, cmds = run("mount")
    assert rc == 0 and cmds == f"mount -t jffs2 mtd5 {r}/config\n" and "/config mounted" in (r / "dev/kmsg").read_text(), (rc, err, cmds)
    (r / "config/.awto-cfg").unlink(), w(r / "proc/mounts", "")  # jffs2 that is not ours
    rc, out, err, cmds = run("mount")
    assert rc == 1 and "umount" in cmds and "not ours" in err, (rc, err, cmds)
    w(r / "sys/class/mtd/mtd5/offset", f"{OFF - 0x10000}\n")  # a layout that differs from the stock one
    rc, out, err, cmds = run("status")
    assert rc == 1 and "not touched" in err, err
    w(r / "sys/class/mtd/mtd5/offset", f"{OFF}\n"), w(r / "proc/device-tree/compatible", "ubnt,unifi-us-48-500w\0")
    rc, out, err, cmds = run("format", h)
    assert rc == 1 and "not a US-24-250W" in err and not cmds, err
    print("us24_persist_test: ok (busybox:1.37)")


if __name__ == "__main__":
    main()
