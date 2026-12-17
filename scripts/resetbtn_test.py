#!/usr/bin/env python3
"""Offline test of the reset button (mainline/rootfs/overlay/usr/sbin/resetbtn) and of syswrapper.sh restore-default
(no switch needed). Runs both in the busybox:1.37 image (the rootfs busybox version): resetbtn reads 16-byte input
events (32-bit ARM struct input_event) from a file in place of /dev/input/event0; syswrapper.sh works on a temporary
/config with a shim for reboot.

  python3 scripts/resetbtn_test.py
"""
import pathlib, struct, subprocess, tempfile

OV = pathlib.Path(__file__).resolve().parent.parent / "mainline/rootfs/overlay"
KEY_RESTART, EV_KEY, EV_SYN = 408, 1, 0


def ev(sec, typ, code, val):
    return struct.pack("<IIHHi", sec, 0, typ, code, val)


def press(t0, held, code=KEY_RESTART):
    return ev(t0, EV_KEY, code, 1) + ev(t0, EV_SYN, 0, 0) + ev(t0 + held, EV_KEY, code, 0) + ev(t0 + held, EV_SYN, 0, 0)


def run(t, sh, **env):
    shim = ("mkdir -p /shim; for c in syswrapper.sh inform-cmd logger reboot killall; do "
            "printf '#!/bin/sh\\necho \"%s $*\" >> /t/log\\n' $c > /shim/$c; chmod +x /shim/$c; done; : > /t/log; ")
    r = subprocess.run(["docker", "run", "--rm", "-v", f"{t}:/t", "-v", f"{OV}:/ov:ro",
                        *sum((["-e", f"{k}={v}"] for k, v in env.items()), []), "busybox:1.37",
                        "sh", "-c", shim + "PATH=/shim:$PATH " + sh], capture_output=True, text=True, timeout=60)
    return r.returncode, (t / "log").read_text().splitlines(), r.stderr


def main():
    t = pathlib.Path(tempfile.mkdtemp(prefix="resetbtn-"))
    btn = lambda events, up="100.5 90.0", off=False: (
        (t / "ev").write_bytes(events), (t / "up").write_text(up + "\n"),
        (t / "off").touch() if off else (t / "off").unlink(missing_ok=True),
        run(t, "sh /ov/usr/sbin/resetbtn", EV="/t/ev", UPT="/t/up", OFF="/t/off"))[-1]
    # held 6 s: restore defaults (reboot follows from syswrapper.sh)
    rc, log, err = btn(press(1_700_000_000, 6))
    assert log == ["logger -t resetbtn held 6s: restore defaults", "syswrapper.sh restore-default button"], (log, err)
    # a short press, and another key, do nothing
    rc, log, err = btn(press(1_700_000_000, 2) + press(1_700_000_100, 9, code=116))
    assert log == [] and rc == 0, (log, err)
    # disabled by the controller (system.resetbtn): only within the first 60 s after boot
    rc, log, err = btn(press(1_700_000_000, 7), off=True)
    assert log == ["logger -t resetbtn held 7s: disabled by the controller (system.resetbtn)", "inform-cmd locate off"], (log, err)
    rc, log, err = btn(press(1_700_000_000, 7), up="42.0 40.0", off=True)
    assert log[-1] == "syswrapper.sh restore-default button", (log, err)
    # restore-default: the controller's and the owner's settings go, the board's own files stay, then reboot
    cfg = t / "config"
    cfg.mkdir()
    gone = ["informd.state", "ssh-users", "us48-net.conf", "us48-mgmt.conf", "informd-off", "fw-version"]
    kept = [".awto-cfg", "fw-feed", "fw-pending", "us48-core-mdiv", "us48-ports-solo", "dropbear_rsa_host_key"]
    for f in gone + kept:
        (cfg / f).write_text("x\n")
    rc, log, err = run(t, "sh /ov/usr/bin/syswrapper.sh restore-default controller", CFGD="/t/config")
    assert rc == 0 and sorted(p.name for p in cfg.iterdir()) == sorted(kept), (rc, err, sorted(p.name for p in cfg.iterdir()))
    assert log == ["logger -t syswrapper restore-default controller", "killall informd", "reboot "], log
    print("resetbtn_test: ok")


if __name__ == "__main__":
    main()
