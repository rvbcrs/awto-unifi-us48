#!/usr/bin/env python3
"""Offline test of mainline/rootfs/overlay/usr/sbin/inform-cmd (no switch needed).

Fake sysfs system LED and us48-leds pattern file; runs inform-cmd with R=<root> in the busybox:1.37 image and checks what
it wrote.

  python3 scripts/inform_cmd_test.py
"""
import pathlib, subprocess, tempfile

SBIN = pathlib.Path(__file__).resolve().parent.parent / "mainline/rootfs/overlay/usr/sbin"


def w(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def main():
    t = pathlib.Path(tempfile.mkdtemp(prefix="informcmd-"))
    r = t / "root"
    L = r / "sys/class/leds"
    (r / "tmp").mkdir(parents=True)
    # sysfs makes delay_on/off when the timer trigger is set; the fake has them from the start
    w(L / "white:status/delay_on", "0\n"), w(L / "white:status/delay_off", "0\n")
    w(L / "white:status/trigger", "none [timer] netdev\n"), w(L / "white:status/brightness", "1\n")
    P = r / "sys/devices/platform/us48-leds/pattern"
    w(P, "hw\n")
    shim = t / "bin"
    w(shim / "inform-status", f'#!/bin/sh\necho "$*" > {t}/status-args\n')
    (shim / "inform-status").chmod(0o755)
    w(shim / "ip", f'#!/bin/sh\necho "ip $*" >> {t}/ip.log\n')
    (shim / "ip").chmod(0o755)
    w(r / "sys/class/net/ge9/flags", "0x1002\n"), w(r / "sys/class/net/xe25/flags", "0x1002\n")
    rd = lambda p: p.read_text().strip()

    def run(*a, ok=True):
        out = subprocess.run(["docker", "run", "--rm", "-v", f"{t}:{t}", "-v", f"{SBIN}:/usr/local/sbin:ro", "-e", f"R={r}",
                              "-e", f"PATH={shim}:/usr/local/sbin:/bin:/usr/bin", "busybox:1.37", "inform-cmd", *a],
                             capture_output=True, text=True)
        assert (out.returncode == 0) == ok, (a, out.returncode, out.stderr)
        return out

    # device locate: system LED fast blink, then steady again
    run("locate", "on")
    assert (rd(L / "white:status/trigger"), rd(L / "white:status/delay_on"), rd(L / "white:status/delay_off")) == ("timer", "100", "100")
    run("locate", "off")
    assert (rd(L / "white:status/trigger"), rd(L / "white:status/brightness")) == ("none", "1")

    # led_enabled false/true: all port LEDs off and the system LED dark; a locate end keeps it dark
    run("leds", "off")
    assert (rd(P), rd(L / "white:status/brightness")) == ("off", "0")
    run("locate", "on"), run("locate", "off")
    assert rd(L / "white:status/brightness") == "0"
    run("leds", "on")
    assert (rd(P), rd(L / "white:status/trigger"), rd(L / "white:status/brightness")) == ("auto", "none", "1")

    # clear-counters: inform-status keeps the base
    run("clear-counters", "7")
    assert rd(t / "status-args") == "clear 7"
    run("clear-counters")
    assert rd(t / "status-args") == "clear"
    # port-recovery (loop protection): the error-disable mark goes, the port comes up again; port numbers only
    w(r / "run/errdisable/9", "loop\n")
    run("port-recovery", "9")
    assert not (r / "run/errdisable/9").exists() and rd(t / "ip.log") == "ip link set ge9 up"
    run("port-recovery", "25")
    assert rd(t / "ip.log").splitlines()[-1] == "ip link set xe25 up"
    for bad in ("0", "9;reboot", "", "../9"):
        run("port-recovery", bad, ok=False)
    run("bogus", ok=False)
    print("inform_cmd_test: ok")


if __name__ == "__main__":
    main()
