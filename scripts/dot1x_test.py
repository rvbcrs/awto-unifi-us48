#!/usr/bin/env python3
"""Offline test of mainline/rootfs/overlay/usr/sbin/dot1x (802.1X on the bridge ports; no switch needed).

bridge/ip/hostapd/hostapd_cli/radauth/logger are shims that log their arguments; `bridge vlan show` prints a fake
iproute2 listing per port, `hostapd_cli list_sta` and radauth answer from files. Net devices are a fake sysfs tree.
Runs with the host sh, or with --busybox in the busybox:1.37 image (the rootfs busybox version).

  python3 scripts/dot1x_test.py [--busybox]
"""
import os, pathlib, signal, subprocess, sys, tempfile, time

SCRIPT = pathlib.Path(__file__).resolve().parent.parent / "mainline/rootfs/overlay/usr/sbin/dot1x"
BUSYBOX = "--busybox" in sys.argv


def main():
    t = pathlib.Path(tempfile.mkdtemp(prefix="dot1x-"))
    shim, net, log, d, h = t / "bin", t / "net", t / "cmd.log", t / "d", t / "hapd"
    shim.mkdir()

    def w(p, s, mode=0o755):
        p.write_text(s)
        p.chmod(mode)
    for tool in ("ip", "logger"):
        w(shim / tool, f'#!/bin/sh\necho "{tool} $*" >> {log}\n')
    # hostapd -B prints its state before it detaches: not into the output of cfg-apply
    w(shim / "hostapd", f'#!/bin/sh\necho "hostapd $*" >> {log}\necho "ge3: AP-ENABLED"\necho "ge3: note" >&2\n')
    w(shim / "flock", "#!/bin/sh\n")  # macOS has none; the busybox run uses the real one
    w(shim / "sleep", "#!/bin/sh\nexit 1\n")  # the link watch loop ends after its first pass
    w(shim / "bridge", f'#!/bin/sh\necho "bridge $*" >> {log}\n[ "$1 $2" = "vlan show" ] && cat {t}/vlan.$4\nexit 0\n')
    w(shim / "hostapd_cli", f'#!/bin/sh\necho "hostapd_cli $*" >> {log}\n[ "$5" = list_sta ] && cat {t}/sta.$4 2>/dev/null\nexit 0\n')
    w(shim / "radauth", f'#!/bin/sh\necho "radauth $RADAUTH_SECRET|$*" >> {log}\n[ -e "{t}/down.$3" ] && exit 2\n'
      f'r=$(cat "{t}/rad.$1" 2>/dev/null) || exit 2\necho "$r"\ncase $r in accept*) exit 0 ;; esac\nexit 1\n')
    for p in range(1, 9):
        i = net / f"ge{p}"
        (i / "brport").mkdir(parents=True)
        (i / "carrier").write_text("1\n")
        (i / "flags").write_text("0x1002\n" if p == 5 else "0x1003\n")  # ge5 administratively down
    (net / "br0/bridge").mkdir(parents=True)
    (net / "br0/bridge/vlan_filtering").write_text("1\n")
    (t / "uptime").write_text("1000.52 3000.10\n")
    conf = t / "conf"
    env = dict(NET=str(net), D1XD=str(d), D1XC=str(conf), HAPD_RUN=str(h), UPTIME=str(t / "uptime"), PATH=f"{shim}:/usr/bin:/bin")

    def run(*args, stdin=None, cli=False):
        """cli: run as hostapd_cli's action, a child of the process in cli.pid (stale events are dropped)"""
        if cli:
            cmd = ["sh", "-c", f'echo $$ > {d}/cli.pid; sh {SCRIPT} "$@"; r=$?; rm -f {d}/cli.pid; exit $r', "sh", *args]
        else:
            cmd = ["sh", str(SCRIPT), *args]
        if BUSYBOX:
            cmd = ["docker", "run", "--rm", "-i", "-v", f"{t}:{t}", "-v", f"{SCRIPT.parent}:{SCRIPT.parent}:ro",
                   *sum((["-e", f"{k}={v}"] for k, v in env.items()), []), "busybox:1.37", *cmd]
        log.write_text("")
        r = subprocess.run(cmd, env=None if BUSYBOX else env, capture_output=True, text=True, cwd=t, input=stdin)
        assert r.returncode == 0 and not r.stderr and not r.stdout, (args, r.returncode, r.stdout, r.stderr)
        time.sleep(0.3)  # the background loops of restart log too
        return log.read_text().splitlines()

    def vlans(i, *rows):  # fake `bridge vlan show dev <i>`: rows "vid [PVID] [Egress Untagged]"
        (t / f"vlan.{i}").write_text("port              vlan-id  \n" +
                                     "".join(f"{i if n == 0 else '':<18}{r}\n" for n, r in enumerate(rows)) + "\n")

    def index(out, line):
        assert line in out, (line, out)
        return out.index(line)
    b = "bridge link set dev"
    vlans("ge3", "1 PVID Egress Untagged", "30")
    vlans("ge4", "1 PVID Egress Untagged")

    # 1. restart: every 802.1X port locked (mac also MAB), hostapd on the auto/mac/multi ports with the RADIUS servers,
    #    hostapd_cli runs dot1x for the events, the ports that are up flap so supplicants start over (EAPOL-Start)
    conf.write_text("dynvlan 1\nguest 10\nvlans 1 10 20\nauth 192.168.1.5 1812 s3 cr$t\nauth 10.0.0.9 18120 other\n"
                    "acct 192.168.1.5 1813 s3 cr$t\nport 3 auto\nport 4 mac\nport 5 multi\nport 6 unauth\nport 30 auto\n")
    out = run("restart")
    for i, m in (("ge3", "off"), ("ge4", "on"), ("ge5", "off"), ("ge6", "off")):
        assert f"{b} {i} locked on mab {m}" in out, (i, out)
        assert (net / i / "brport/flush").read_text().strip() == "1", i
    assert (net / "br0/bridge/no_linklocal_learn").read_text().strip() == "1"
    hp = index(out, f"hostapd -B -P {d}/hostapd.pid -g {h}/global {d}/ge3.conf {d}/ge4.conf {d}/ge5.conf")
    cp = index(out, f"hostapd_cli -B -P {d}/cli.pid -p {h} -i global -a {SCRIPT}")
    assert index(out, f"{b} ge3 locked on mab off") < hp < cp < index(out, "ip link set ge3 down") < index(out, "ip link set ge3 up")
    assert "ip link set ge5 down" not in out and "ip link set ge4 up" in out and "bridge monitor fdb" in out, out
    assert any(l.startswith("logger") and "port 30" in l for l in out), out
    assert (d / "ge3.conf").read_text() == "\n".join([
        "interface=ge3", "driver=wired", "ieee8021x=1", "use_pae_group_addr=1", "eap_reauth_period=0", f"ctrl_interface={h}",
        "logger_syslog=-1", "logger_syslog_level=2", "logger_stdout=0",
        "auth_server_addr=192.168.1.5", "auth_server_port=1812", "auth_server_shared_secret=s3 cr$t",
        "auth_server_addr=10.0.0.9", "auth_server_port=18120", "auth_server_shared_secret=other",
        "acct_server_addr=192.168.1.5", "acct_server_port=1813", "acct_server_shared_secret=s3 cr$t",
        "dynamic_vlan=1", f"vlan_file={d}/vlans"]) + "\n"
    assert (d / "vlans").read_text() == "1 br0\n10 br0\n20 br0\n"
    assert (d / "ge4.conf").read_text().startswith("interface=ge4\n") and d.stat().st_mode & 0o777 == 0o700
    assert not any("s3 cr" in l for l in out), "secrets stay out of command lines"

    # 2. auto port: a supplicant authenticated with a RADIUS VLAN -> the port untagged in that VLAN only (tagged VLANs
    #    stay), unlocked; logoff -> locked again, its VLANs back. A stale event (not from the running hostapd_cli) is dropped.
    ev = ("global", "IFNAME=ge3")
    assert run(*ev, "<3>AP-STA-CONNECTED", "02:aa:00:00:00:20") == []
    out = run(*ev, "<3>AP-STA-CONNECTED", "02:aa:00:00:00:20", "vlanid=20", cli=True)
    ch = [l for l in out if not l.startswith(("logger", "bridge vlan show"))]
    assert ch == ["bridge vlan del dev ge3 vid 1", "bridge vlan add dev ge3 vid 20 pvid untagged", f"{b} ge3 locked off"], out
    assert (d / "vlan.ge3").read_text() == "1 pvid untagged\n30\n"
    vlans("ge3", "20 PVID Egress Untagged", "30")
    (net / "ge3/brport/flush").write_text("")
    out = run(*ev, "<3>AP-STA-DISCONNECTED", "02:aa:00:00:00:20", cli=True)
    ch = [l for l in out if not l.startswith(("logger", "bridge vlan show"))]
    assert ch == [f"{b} ge3 locked on", "bridge vlan del dev ge3 vid 20", "bridge vlan add dev ge3 vid 1 pvid untagged",
                  "bridge vlan add dev ge3 vid 30"], out
    assert (net / "ge3/brport/flush").read_text().strip() == "1" and not (d / "vlan.ge3").exists()

    # 3. auto port: failed authentication -> guest VLAN, open (once); authenticated later -> its own VLANs back
    vlans("ge3", "1 PVID Egress Untagged", "30")
    out = run(*ev, "<4>CTRL-EVENT-EAP-FAILURE2", "02:aa:00:00:00:20", cli=True)
    ch = [l for l in out if not l.startswith(("logger", "bridge vlan show"))]
    assert ch == ["bridge vlan del dev ge3 vid 1", "bridge vlan add dev ge3 vid 10 pvid untagged", f"{b} ge3 locked off"], out
    assert not [l for l in run(*ev, "<4>CTRL-EVENT-EAP-FAILURE2", "02:aa:00:00:00:20", cli=True) if l.startswith("bridge")]
    vlans("ge3", "10 PVID Egress Untagged", "30")
    out = run(*ev, "<3>AP-STA-CONNECTED", "02:aa:00:00:00:20", cli=True)
    ch = [l for l in out if not l.startswith(("logger", "bridge vlan show"))]
    assert ch == ["bridge vlan del dev ge3 vid 10", "bridge vlan add dev ge3 vid 1 pvid untagged", "bridge vlan add dev ge3 vid 30",
                  f"{b} ge3 locked off"], out
    vlans("ge3", "1 PVID Egress Untagged", "30")

    # 4. mac port: an 802.1X host gets a static entry in the port VLAN (passes the locked port), logoff removes it
    out = run("global", "IFNAME=ge4", "<3>AP-STA-CONNECTED", "02:aa:00:00:00:21", cli=True)
    assert "bridge fdb replace 02:aa:00:00:00:21 dev ge4 vlan 1 master static" in out and f"{b} ge4 locked off" not in out, out
    out = run("global", "IFNAME=ge4", "<3>AP-STA-DISCONNECTED", "02:aa:00:00:00:21", cli=True)
    assert "bridge fdb del 02:aa:00:00:00:21 dev ge4 vlan 1 master" in out, out

    # 5. MAB: a locked entry on a mac port -> RADIUS, each server in turn (the first does not answer); accepted -> static
    (t / "down.192.168.1.5:1812").write_text("")
    (t / "rad.02aa00000017").write_text("accept vlan=30\n")
    (t / "rad.02aa00000018").write_text("reject\n")
    out = run("mabloop", stdin="02:aa:00:00:00:17 dev ge4 vlan 1 master br0 locked\n"
              "02:aa:00:00:00:18 dev ge4 vlan 1 master br0 locked\n02:aa:00:00:00:19 dev ge3 vlan 1 master br0 locked\n"
              "Deleted 02:aa:00:00:00:17 dev ge4 vlan 1 master br0 locked\n02:aa:00:00:00:22 dev ge4 vlan 1 master br0 static\n")
    ra = [l for l in out if l.startswith("radauth")]
    assert ra == ["radauth s3 cr$t|02aa00000017 ge4 192.168.1.5:1812", "radauth other|02aa00000017 ge4 10.0.0.9:18120",
                  "radauth s3 cr$t|02aa00000018 ge4 192.168.1.5:1812", "radauth other|02aa00000018 ge4 10.0.0.9:18120"], out
    fd = [l for l in out if l.startswith("bridge fdb")]
    assert fd == ["bridge fdb replace 02:aa:00:00:00:17 dev ge4 vlan 1 master static"], out

    # 6. link watch: link down on a mac port -> its hosts removed, hostapd forgets them; an auto port up for 90 s
    #    without a supplicant -> guest VLAN (once)
    (d / "up.ge4").write_text("990\n")
    (net / "ge4/carrier").write_text("0\n")
    out = run("tick")
    assert f"hostapd_cli -p {h} -i ge4 deauthenticate ff:ff:ff:ff:ff:ff" in out, out
    assert "bridge fdb del 02:aa:00:00:00:17 dev ge4 vlan 1 master" in out and not (d / "up.ge4").exists(), out
    assert not [l for l in out if "ge3" in l] and (d / "up.ge3").read_text().strip() == "1000", out
    (t / "uptime").write_text("1095.00 3000.10\n")
    out = run("tick")
    assert f"hostapd_cli -p {h} -i ge3 list_sta" in out and f"{b} ge3 locked off" in out, out
    assert "bridge vlan add dev ge3 vid 10 pvid untagged" in out and not [l for l in out if "ge5" in l], out
    assert not [l for l in run("tick") if "ge3" in l]

    # 7. stop: daemons killed, every port unlocked with its VLANs back, the static entries gone
    pids = []
    if not BUSYBOX:
        for f in ("hostapd", "cli", "tick", "mab", "mon"):
            pids.append(subprocess.Popen(["/bin/sleep", "60"]))
            (d / f"{f}.pid").write_text(f"{pids[-1].pid}\n")
    vlans("ge3", "10 PVID Egress Untagged", "30")
    out = run("stop")
    for i in ("ge3", "ge4", "ge5", "ge6"):
        assert f"{b} {i} locked off mab off" in out, (i, out)
    assert "bridge vlan add dev ge3 vid 1 pvid untagged" in out and (net / "br0/bridge/no_linklocal_learn").read_text().strip() == "0"
    assert sorted(p.name for p in d.iterdir()) in ([], ["lock"]), list(d.iterdir())
    for p in pids:
        assert p.wait(timeout=5) == -signal.SIGTERM

    # 8. no RADIUS server: the ports stay locked, no hostapd; no configuration: nothing
    conf.write_text("dynvlan 0\nport 3 auto\nport 4 mac\n")
    out = run("restart")
    assert f"{b} ge3 locked on mab off" in out and not [l for l in out if l.startswith(("hostapd", "ip link"))], out
    run("stop")
    conf.unlink()
    assert not [l for l in run("restart") if not l.startswith("logger")]
    print(f"dot1x_test: ok ({'busybox:1.37' if BUSYBOX else 'host sh'})")


if __name__ == "__main__":
    main()
