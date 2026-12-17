#!/usr/bin/env python3
"""Offline test of the management address switch-over (mainline/rootfs/overlay/usr/sbin/mgmt-net): boot set-up, a
change kept when the controller answers, rolled back when it does not, a failed target not retried, bad targets
refused. Runs in the busybox:1.37 image (the rootfs busybox version) with shims for ip, udhcpc and logger; the
controller's answer is the mtime of /run/informd.http, set by hand here.

  python3 scripts/mgmt_net_test.py
"""
import pathlib, subprocess, tempfile

OV = pathlib.Path(__file__).resolve().parent.parent / "mainline/rootfs/overlay"


def run(t, sh, **env):
    shim = ("mkdir -p /shim; for c in ip udhcpc logger; do "
            "printf '#!/bin/sh\\necho \"%s $*\" >> /t/log\\n' $c > /shim/$c; chmod +x /shim/$c; done; : > /t/log; ")
    env = dict(E="/t/etc", D="/t/config", RUN="/t/run", T="/t/tmp", **env)
    # the switch-over runs in the background, udhcpc too (as at boot: S04 must not wait for a lease)
    wait = "; rc=$?; sleep 0.5; while [ -e /t/run/mgmt-net.pid ]; do sleep 0.2; done; exit $rc"
    r = subprocess.run(["docker", "run", "--rm", "-v", f"{t}:/t", "-v", f"{OV}:/ov:ro",
                        *sum((["-e", f"{k}={v}"] for k, v in env.items()), []), "busybox:1.37",
                        "sh", "-c", shim + "export PATH=/shim:$PATH; " + sh + wait], capture_output=True, text=True, timeout=60)
    return r.returncode, (t / "log").read_text().splitlines(), r.stderr


def main():
    t = pathlib.Path(tempfile.mkdtemp(prefix="mgmtnet-"))
    for d in ("etc", "config", "run", "tmp"):
        (t / d).mkdir()
    mc, failed, answer = t / "config/us48-mgmt.conf", t / "tmp/mgmt-net.failed", "/t/run/informd.http"
    up_static = ["ip addr add 192.168.1.30/24 dev ge1", "ip route add 192.168.1.0/24 dev ge1 table 207",
                 "ip rule add from 192.168.1.30 lookup 207", "ip route add default via 192.168.1.1 dev ge1"]
    down = ["ip rule del lookup 207", "ip -4 addr flush dev ge1"]

    # boot: the unit's own setting (image default DHCP, here a static one without gateway), the controller's wins
    rc, log, err = run(t, "sh /ov/usr/sbin/mgmt-net up")
    assert rc == 0 and len(log) == 1 and log[0].startswith("udhcpc -i ge1 -b -S -p /t/run/udhcpc.ge1.pid -x hostname:"), (log, err)
    assert log[0].endswith(" -O 43"), log
    (t / "config/us48-net.conf").write_text("MGMT_IP=10.0.0.5/16\nBR_IP=\n")
    rc, log, err = run(t, "sh /ov/usr/sbin/mgmt-net up")
    assert log == ["ip addr add 10.0.0.5/16 dev ge1", "ip route add 10.0.0.0/16 dev ge1 table 207",
                   "ip rule add from 10.0.0.5 lookup 207"], (log, err)
    (t / "config/us48-net.conf").unlink()
    mc.write_text("MGMT_IP=192.168.1.30/24\nMGMT_GW=192.168.1.1\n")
    rc, log, err = run(t, "sh /ov/usr/sbin/mgmt-net up")
    assert log == up_static, (log, err)
    mc.unlink()

    # DHCP -> static, the controller answers after the switch: udhcpc stopped, address kept and committed
    pre = f"sleep 300 & P=$!; echo $P > /t/run/udhcpc.ge1.pid; touch -d '2099-01-01 00:00:00' {answer}; "
    chk = "; r=$?; while [ -e /t/run/mgmt-net.pid ]; do sleep 0.2; done; grep -q 'State:.*[RS]' /proc/$P/status 2>/dev/null && echo udhcpc-alive >&2; (exit $r)"  # killed = zombie
    rc, log, err = run(t, pre + "sh /ov/usr/sbin/mgmt-net try 192.168.1.30/24 192.168.1.1" + chk)
    assert rc == 0 and "udhcpc-alive" not in err, (rc, err)
    assert log[:6] == down + up_static and len(log) == 8, log
    assert log[6].startswith("logger -t mgmt-net 192.168.1.30/24 192.168.1.1: waiting up to 180 s"), log
    assert log[7] == "logger -t mgmt-net 192.168.1.30/24 192.168.1.1: the controller answered, kept", log
    assert mc.read_text() == "MGMT_IP=192.168.1.30/24\nMGMT_GW=192.168.1.1\n", mc.read_text()
    # the committed target again (each config push, each boot): nothing happens
    rc, log, err = run(t, "sh /ov/usr/sbin/mgmt-net try 192.168.1.30/24 192.168.1.1")
    assert rc == 0 and log == [] and not err, (log, err)

    # static -> another static, no answer within WAIT: back to the committed address, the target remembered
    rc, log, err = run(t, f"touch -d '2020-01-01 00:00:00' {answer}; sh /ov/usr/sbin/mgmt-net try 10.9.9.9/24 10.9.9.1", WAIT="0")
    assert log[:6] == down + ["ip addr add 10.9.9.9/24 dev ge1", "ip route add 10.9.9.0/24 dev ge1 table 207",
                              "ip rule add from 10.9.9.9 lookup 207", "ip route add default via 10.9.9.1 dev ge1"], log
    assert log[7] == "logger -t mgmt-net 10.9.9.9/24 10.9.9.1: no answer from the controller after 0 s, back to 192.168.1.30/24 192.168.1.1", log
    assert log[8:] == down + up_static, log
    assert failed.read_text() == "10.9.9.9/24 10.9.9.1\n" and mc.read_text().startswith("MGMT_IP=192.168.1.30/24"), failed.read_text()
    rc, log, err = run(t, "sh /ov/usr/sbin/mgmt-net try 10.9.9.9/24 10.9.9.1")
    assert rc == 0 and log == [] and "no answer from the controller there before" in err, (log, err)

    # static -> DHCP (the unit's own setting), answered: the controller's file goes, the failed target is forgotten
    rc, log, err = run(t, f"touch -d '2099-01-01 00:00:00' {answer}; sh /ov/usr/sbin/mgmt-net try dhcp")
    assert log[:2] == down and log[2].startswith("udhcpc -i ge1 ") and log[-1].endswith("the controller answered, kept"), log
    assert not mc.exists() and not failed.exists()

    # bad targets: refused before anything changes (the file is sourced at boot)
    for bad in ("'1.2.3.4/24;reboot'", "1.2.3.4", "1.2.3.4/33", "1.2.3.4/24 x", "1.2.3.4/24 1.1.1.1 extra", "''"):
        rc, log, err = run(t, "sh /ov/usr/sbin/mgmt-net try " + bad)
        assert rc == 2 and log == [] and "bad target" in err, (bad, rc, log, err)
    print("mgmt_net_test: ok")


if __name__ == "__main__":
    main()
