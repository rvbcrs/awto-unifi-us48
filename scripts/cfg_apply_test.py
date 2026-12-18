#!/usr/bin/env python3
"""Offline test of mainline/rootfs/overlay/usr/sbin/cfg-apply (no switch needed).

Fixtures are synthetic system.cfg files in the layout UniFi Network 10.0.162 sends to a US-24
(UnifiFW docs/MCAD_INFORM_PROTOCOL.md 13.3), with dummy secrets; the VLAN keys as it sends them for
vlan_caps 7 (section 15). ip/ethtool/bridge are shims that log their arguments; net devices (ge2..ge24
bridged, as S06us48-bridge on a US-24) and the PoE chips are a fake sysfs tree. Runs with the host sh, or with --busybox in the
busybox:1.37 image (the rootfs busybox version).

  python3 scripts/cfg_apply_test.py [--busybox]
"""
import re
import os, pathlib, shutil, subprocess, sys, tempfile

SCRIPT = pathlib.Path(__file__).resolve().parent.parent / "mainline/rootfs/overlay/usr/sbin/cfg-apply"
BUSYBOX = "--busybox" in sys.argv


def base_cfg(**over):
    lines = ["# unifi", "unifi.version=10.0.162", "unifi.key=0000", "system.timezone=CET-1CEST,M3.5.0,M10.5.0/3",
             "users.status=enabled", "users.1.name=admin", "users.1.password=$6$salt$hash", "resolv.status=enabled",
             "resolv.nameserver.1.status=disabled", "resolv.nameserver.2.status=disabled", "# switch",
             "switch.managementvlan=1", "switch.vlan.1.id=1", "switch.vlan.1.mode=untagged", "syslog.remote.ip=127.0.0.1"]
    for p in range(1, 27):
        lines += [f"switch.port.{p}.name=" + (f"Port {p}" if p <= 24 else f"SFP {p - 24}"), f"switch.port.{p}.opmode=switch"]
        if p <= 24:
            lines.append(f"switch.port.{p}.poe=auto")
    cfg = dict(l.split("=", 1) for l in lines if "=" in l)
    cfg.update(over)
    return "\n".join(f"{k}={v}" for k, v in cfg.items() if v is not None) + "\n"


def main():
    t = pathlib.Path(tempfile.mkdtemp(prefix="cfgapply-"))
    shim, net, pse, log = t / "bin", t / "net", t / "pse", t / "cmd.log"
    shim.mkdir()
    for tool in ("ip", "ethtool", "bridge", "killall", "hostname", "ping", "snmpd", "mgmt-net", "mstpctl", "lldpd-start"):
        (shim / tool).write_text(f'#!/bin/sh\necho "{tool} $*" >> {log}\n')
        (shim / tool).chmod(0o755)
    with (shim / "ip").open("a") as f:  # the netconsole lookups: a route through a gateway, its neighbour entry
        f.write('case "$*" in\n"route get 10.0.0.9") echo "10.0.0.9 via 192.168.1.1 dev ge1 src 192.168.1.20 uid 0" ;;\n'
                '"neigh show 192.168.1.1 dev ge1") echo "192.168.1.1 dev ge1 lladdr 74:ac:b9:00:00:01 REACHABLE" ;;\nesac\n')
    ncf = t / "netconsole"
    ncf.mkdir()
    (shim / "usleep").write_text("#!/bin/sh\n")  # PoE stagger: not needed here, and macOS has no usleep
    (shim / "usleep").chmod(0o755)
    (shim / "syslogd").write_text(f'#!/bin/sh\necho "syslogd TZ=$TZ $*" >> {log}\n')
    (shim / "syslogd").chmod(0o755)
    for i in [f"ge{p}" for p in range(1, 25)] + ["xe25", "xe26"]:
        (net / i).mkdir(parents=True)
        if i[2:] != "1" and i[0] == "g":
            (net / i / "brport").mkdir()
    (net / "br0/bridge").mkdir(parents=True)
    for chip in range(1, 7):
        d = pse / f"5-00{0x27 + chip:02x}"
        (d / "hwmon/hwmon0").mkdir(parents=True)
        (d / "hwmon/hwmon0/temp1_label").write_text(f"PoE-{chip:02d}\n")
        for n in range(1, 5):
            (d / f"port{n}_enable").write_text("0\n")
    ak = t / "authorized_keys"
    ak.write_text("ssh-ed25519 AAAAimage image@build\n")
    uf = t / "ssh-users"
    env = dict(NET=str(net), PSE=str(pse), RESOLV=str(t / "resolv.conf"), TZF=str(t / "TZ"), NCF=str(ncf), RBOFF=str(t / "resetbtn-off"), SNMPCONF=str(t / "snmpd.conf"), D1XC=str(t / "dot1x.conf"), AK=str(ak), UF=str(uf), SSH_USERS="true",
               MEDCONF=str(t / "lldpd-med.conf"), LLDPD_START="lldpd-start", KAF=str(t / "keepalive"), ERRDIS=str(t / "errdisable"),
               PATH=f"{shim}:/usr/bin:/bin")

    def run(cfg, *args, old=None):
        new = t / "system.cfg"
        new.write_text(cfg)
        if old is not None:
            (t / "old.cfg").write_text(old)
        cmd = ["sh", str(SCRIPT), *args, str(new)] + ([str(t / "old.cfg")] if old is not None else [])
        if BUSYBOX:
            cmd = ["docker", "run", "--rm", "-v", f"{t}:{t}", "-v", f"{SCRIPT.parent}:{SCRIPT.parent}:ro",
                   *sum((["-e", f"{k}={v}"] for k, v in env.items()), []), "busybox:1.37", *cmd]
        log.write_text("")
        r = subprocess.run(cmd, env=None if BUSYBOX else env, capture_output=True, text=True, cwd=t)
        return r.returncode, r.stdout.splitlines(), r.stderr, log.read_text().splitlines()

    base = base_cfg()
    # 1. dry run, first apply: names + PoE for every port, no link/admin changes, unhandled keys listed, nothing written
    rc, out, err, cmds = run(base, "-n")
    assert rc == 0 and not cmds, (rc, err, cmds)
    assert f"write {net}/ge1/ifalias 'Port 1'" in out and f"write {net}/xe25/ifalias 'SFP 1'" in out, out
    assert f"write {pse}/5-0028/port1_enable 1" in out and f"write {pse}/5-002d/port4_enable 1" in out, out
    assert not any("ethtool" in l or l.endswith((" up", " down")) for l in out), out
    assert len(out) == 26 + 24 + 1 + 3, len(out)
    assert out[-3:] == [f"write {t}/TZ CET-1CEST,M3.5.0,M10.5.0/3", "killall syslogd",
                        "env TZ=CET-1CEST,M3.5.0,M10.5.0/3 syslogd -L -t -O /tmp/messages -s 256"], out[-3:]
    assert "users 'admin:$6$salt$hash:0:0:Administrator:/:/bin/sh'" in out, out
    assert "syslog" not in err and "timezone" not in err, err
    assert "unifi" not in err and "vlan" not in err and not (t / "system.cfg.applied").exists(), err

    # 2. real first apply through the shims, state recorded, second apply is a no-op
    rc, out, err, cmds = run(base)
    assert rc == 0, err
    assert cmds == ["killall syslogd", "syslogd TZ=CET-1CEST,M3.5.0,M10.5.0/3 -L -t -O /tmp/messages -s 256"], cmds
    assert (t / "TZ").read_text() == "CET-1CEST,M3.5.0,M10.5.0/3\n" and (pse / "5-002b/port2_enable").read_text().strip() == "1" and (net / "xe26/ifalias").read_text() == "SFP 2\n"
    assert (t / "system.cfg.applied").read_text() == base
    assert uf.read_text() == "admin:$6$salt$hash:0:0:Administrator:/:/bin/sh\n", uf.read_text()
    rc, out, err, cmds = run(base)
    assert rc == 0 and not cmds and not err, (cmds, err)

    # 3. the two overrides seen live (port 3 name + PoE off, port 5 forced 100/full): only those change
    over = base_cfg(**{"switch.port.3.name": "test-3", "switch.port.3.poe": "shutdown", "switch.port.5.autoneg": "disabled",
                       "switch.port.5.duplex": "enabled", "switch.port.5.speed": "100"})
    rc, out, err, cmds = run(over, "-n", old=base)
    assert out == [f"write {net}/ge3/ifalias test-3", f"write {pse}/5-0028/port3_enable 0",
                   "ethtool -s ge5 autoneg off speed 100 duplex full"] and not err, (out, err)
    rc, out, err, cmds = run(base, "-n", old=over)  # and back
    assert out == [f"write {net}/ge3/ifalias 'Port 3'", f"write {pse}/5-0028/port3_enable 1", "ethtool -s ge5 autoneg on"], out

    # 4. hostile values stay data; refused values are reported, not applied
    evil = base_cfg(**{"switch.port.7.name": "$(touch PWNED);`touch PWNED`", "switch.port.8.poe": "passive24v",
                       "switch.port.9.autoneg": "disabled", "switch.port.9.speed": "1;reboot", "switch.port.9.duplex": "enabled",
                       "switch.port.10.status": "disabled", "switch.port.11.isolation": "enabled",
                       "switch.port.12.opmode": "aggregate", "switch.port.12.lag": "1;reboot", "resolv.nameserver.1.status": "enabled",
                       "resolv.nameserver.1.ip": "1.1.1.1", "resolv.nameserver.2.status": "enabled",
                       "resolv.nameserver.2.ip": "*;rm"})
    rc, out, err, cmds = run(evil, old=base)
    assert not (t / "PWNED").exists() and (net / "ge7/ifalias").read_text() == "$(touch PWNED);`touch PWNED`\n"
    assert (pse / "5-0029/port4_enable").read_text().strip() == "1", "passive24v must not touch the port"
    assert "port 8 poe=passive24v not applied" in err and "bad speed" in err and "bad nameserver *;rm" in err, err
    assert "ip link set ge10 down" in cmds and "bridge link set dev ge11 isolated on" in cmds, (cmds, err)
    assert "port 12: bad lag 1;reboot, ignored" in err and not any("lag" in c for c in cmds), (cmds, err)
    assert (t / "resolv.conf").read_text() == "nameserver 1.1.1.1\n"
    assert rc == 1, "a refused value is a failure"

    # 5. VLAN networks 10 and 20, every port "all": bridged ports carry both tagged, and the bridge filters (a VLAN-unaware
    #    bridge is one ASIC VLAN of its own, so the ASIC would drop every tagged frame)
    vl = {"switch.vlan.1.status": "enabled", "switch.vlan.2.id": "10", "switch.vlan.2.mode": "tagged",
          "switch.vlan.2.status": "enabled", "switch.vlan.3.id": "20", "switch.vlan.3.mode": "tagged",
          "switch.vlan.3.status": "enabled"}
    vlans = base_cfg(**vl)
    rc, out, err, cmds = run(vlans, "-n", old=base)
    assert out == [f"bridge vlan add dev ge{p} vid {v}" for p in range(2, 25) for v in (10, 20)] + \
        [f"write {net}/br0/bridge/vlan_filtering 1"], out
    assert err.count("not in a bridge") == 3 and "port 1: ge1 is not in a bridge" in err, err

    # 6. the three port profiles seen live (13.3 / 15): port 4 native vlan10 + block all, port 6 all but vlan10,
    #    port 9 native vlan20 + all tagged. The bridge filters with or without them (networks 10 and 20).
    prof = base_cfg(**vl, **{"switch.port.4.pvid": "10", "switch.vlan.1.port.4.mode": "exclude",
                             "switch.vlan.2.port.4.mode": "untagged", "switch.vlan.3.port.4.mode": "exclude",
                             "switch.vlan.1.port.6.mode": "untagged", "switch.vlan.2.port.6.mode": "exclude",
                             "switch.vlan.3.port.6.mode": "tagged", "switch.port.9.pvid": "20",
                             "switch.vlan.1.port.9.mode": "tagged", "switch.vlan.2.port.9.mode": "tagged",
                             "switch.vlan.3.port.9.mode": "untagged"})
    rc, out, err, cmds = run(prof, "-n", old=vlans)
    assert out == ["bridge vlan del dev ge4 vid 1", "bridge vlan add dev ge4 vid 10 pvid untagged",
                   "bridge vlan del dev ge4 vid 20", "bridge vlan del dev ge6 vid 10", "bridge vlan add dev ge9 vid 1",
                   "bridge vlan add dev ge9 vid 20 pvid untagged"], out
    assert not err, err
    rc, out, err, cmds = run(vlans, "-n", old=prof)
    assert out == ["bridge vlan add dev ge4 vid 1 pvid untagged", "bridge vlan add dev ge4 vid 10",
                   "bridge vlan add dev ge4 vid 20", "bridge vlan add dev ge6 vid 10", "bridge vlan add dev ge9 vid 1 pvid untagged",
                   "bridge vlan add dev ge9 vid 20"], out
    rc, out, err, cmds = run(prof, old=base)  # through the shims
    assert rc == 0 and "bridge vlan add dev ge4 vid 10 pvid untagged" in cmds and (net / "br0/bridge/vlan_filtering").read_text() == "1\n"

    # 7. bad VLAN ids and native VLANs are never passed on; a VLAN that goes away leaves every port
    bad = base_cfg(**{"switch.vlan.2.id": "4095", "switch.vlan.3.id": "1;reboot", "switch.vlan.4.id": "30",
                      "switch.vlan.4.mode": "tagged", "switch.vlan.4.status": "disabled", "switch.port.5.pvid": "$(touch PWNED)"})
    rc, out, err, cmds = run(bad, "-n", old=base)
    assert out == [] and not err and not (t / "PWNED").exists(), (out, err)
    rc, out, err, cmds = run(base, "-n", old=vlans)
    assert out == [f"bridge vlan del dev ge{p} vid {v}" for p in range(2, 25) for v in (10, 20)] + \
        [f"write {net}/br0/bridge/vlan_filtering 0"], out

    # 8. power-cycle (informd "power-cycle" command): off, wait, on; only a port with PoE on; port numbers only
    def cycle(*a):
        r = subprocess.run(["sh", str(SCRIPT), *a] if not BUSYBOX else
                           ["docker", "run", "--rm", "-v", f"{t}:{t}", "-v", f"{SCRIPT.parent}:{SCRIPT.parent}:ro",
                            *sum((["-e", f"{k}={v}"] for k, v in {**env, "CYCLE_S": "0"}.items()), []), "busybox:1.37", "sh", str(SCRIPT), *a],
                           env=None if BUSYBOX else {**env, "CYCLE_S": "0"}, capture_output=True, text=True, cwd=t)
        return r.returncode, r.stdout.splitlines(), r.stderr
    en = pse / "5-002a/port2_enable"  # front port 10
    en.write_text("1\n")
    assert cycle("-n", "-p", "10") == (0, [f"write {en} 0", f"write {en} 1"], "")
    assert cycle("-p", "10")[0] == 0 and en.read_text() == "1\n"
    en.write_text("0\n")
    rc, out, err = cycle("-p", "10")
    assert rc == 1 and "PoE is off" in err and en.read_text() == "0\n", err
    for bad in ("0", "1;reboot", "", "-1"):
        assert cycle("-p", bad)[0] == 2, bad
    assert cycle("-p", "25")[0] == 1  # SFP: no PoE chip
    # 9. NTP servers from the controller: ntpd restarted with the valid ones, stopped when none are left
    ntp = base_cfg(**{"ntpclient.status": "enabled", "ntpclient.1.status": "enabled", "ntpclient.1.server": "0.ubnt.pool.ntp.org",
                      "ntpclient.2.status": "enabled", "ntpclient.2.server": "x;reboot", "ntpclient.3.status": "enabled",
                      "ntpclient.3.server": "-q", "ntpclient.4.status": "disabled", "ntpclient.4.server": "10.0.0.1"})
    rc, out, err, cmds = run(ntp, "-n", old=base)
    assert out == ["killall ntpd", "ntpd -p 0.ubnt.pool.ntp.org"] and "bad NTP server x;reboot" in err and "bad NTP server -q" in err, (out, err)
    assert "ntpclient" not in err, err
    rc, out, err, cmds = run(base, "-n", old=ntp)
    assert out == ["killall ntpd"], out
    # 10. site SSH keys (owner's choice): image keys kept, controller keys validated, nothing but "type key comment" passes
    k1 = "AAAAC3NzaC1lZDI1NTE5AAAAIHx2eIH8cwKmoutLczTH7ylKIcWNL7r4xhCouhYXOB+h"
    ssh = base_cfg(**{"sshd.auth.key.1.status": "enabled", "sshd.auth.key.1.type": "ssh-ed25519", "sshd.auth.key.1.value": k1,
                      "sshd.auth.key.1.comment": 'me@lap" command="reboot',
                      "sshd.auth.key.2.status": "enabled", "sshd.auth.key.2.type": 'command="reboot" ssh-rsa', "sshd.auth.key.2.value": "AAAA",
                      "sshd.auth.key.3.status": "enabled", "sshd.auth.key.3.type": "ssh-rsa", "sshd.auth.key.3.value": "AAAA;rm -rf /",
                      "sshd.auth.key.4.status": "disabled", "sshd.auth.key.4.type": "ssh-ed25519", "sshd.auth.key.4.value": k1})
    rc, out, err, cmds = run(ssh, old=base)
    assert ak.read_text() == f"ssh-ed25519 AAAAimage image@build\nssh-ed25519 {k1} me@lap__command__reboot\n", ak.read_text()
    assert (t / "authorized_keys.image").read_text() == "ssh-ed25519 AAAAimage image@build\n"
    assert "SSH key 2: bad" in err and "SSH key 3: bad" in err and "SSH key 1" not in err and "sshd.auth.key" not in err, err
    rc, out, err, cmds = run(base, old=ssh)  # keys removed on the controller
    assert ak.read_text() == "ssh-ed25519 AAAAimage image@build\n", ak.read_text()
    # 11. a port without a netdev (unit 1 of a US-48 taken out at boot): named once, no command, not a failure
    gone = base_cfg(**{"switch.port.30.name": "nobody", "switch.port.30.opmode": "switch", "switch.port.30.status": "disabled",
                       "switch.port.31.name": "nobody too", "switch.port.31.opmode": "switch"})
    rc, out, err, cmds = run(gone, old=base)
    assert rc == 0 and "no netdev for port(s) 30 31:" in err and "cannot write" not in err and not cmds, (rc, err, cmds)
    # 12. device credentials (users.N): valid ones become password logins, hostile ones are dropped, a disabled
    #     password login leaves none; root and names starting with "_" never come from the controller
    us = base_cfg(**{"users.2.name": "nobody", "users.2.password": "x", "users.2.shell": "/bin/false", "users.2.status": "enabled",
                     "users.3.name": "root", "users.3.password": "$6$a$b", "users.4.name": "evil", "users.4.password": "$6$a$b:0:0::/:/bin/sh",
                     "users.5.name": "sh", "users.5.password": "$6$a$b", "users.5.shell": "/bin/bash;reboot"})
    rc, out, err, cmds = run(us, old=base)
    assert rc == 0 and uf.read_text() == ("admin:$6$salt$hash:0:0:Administrator:/:/bin/sh\n"
                                          "nobody:x:65534:65534:Administrator:/:/bin/false\n"), uf.read_text()
    assert all(f"user {i}: bad" in err for i in (3, 4, 5)) and "users." not in err, err
    rc, out, err, cmds = run(base_cfg(**{"sshd.auth.passwd": "disabled"}), old=us)
    assert rc == 0 and uf.read_text() == "", uf.read_text()
    # 13. timezone, remote syslog, level and hostname: /etc/TZ, syslogd restarted (own time stamps, -R, -l), hostname;
    #     the controller's own syslog (encrypt=enabled) goes out in plain text: it sends that only when the site allows it
    lg = base_cfg(**{"syslog.status": "enabled", "syslog.level": "7", "syslog.remote.encrypt": "enabled", "syslog.remote.key": "k",
                     "syslog.remote.ip": "10.0.0.9", "syslog.remote.port": "5514", "syslog.remote.status": "enabled",
                     "locale.timezone": "CET-1CEST,M3.5.0,M10.5.0/3", "resolv.host.1.name": "lab-sw-1"})
    rc, out, err, cmds = run(lg, "-n", old=base)
    assert out == [f"write {t}/TZ CET-1CEST,M3.5.0,M10.5.0/3", "killall syslogd",
                   "env TZ=CET-1CEST,M3.5.0,M10.5.0/3 syslogd -L -t -O /tmp/messages -s 256 -R 10.0.0.9:5514 -l 7", "hostname lab-sw-1"], out
    assert rc == 0 and not err, err
    rc, out, err, cmds = run(base_cfg(**{"system.timezone": None, "syslog.level": "7"}), "-n", old=lg)  # all gone again
    assert out == ["rm -f " + str(t / "TZ"), "killall syslogd", "env TZ=UTC0 syslogd -L -t -O /tmp/messages -s 256 -l 7"], out
    bad = base_cfg(**{"system.timezone": "$(reboot)", "syslog.level": "9;x", "syslog.remote.status": "enabled",
                      "syslog.remote.ip": "-f/etc/passwd", "syslog.remote.port": "1;x", "resolv.host.1.name": "a b;reboot"})
    rc, out, err, cmds = run(bad, "-n", old=base)
    assert out == ["rm -f " + str(t / "TZ"), "killall syslogd", "env TZ=UTC0 syslogd -L -t -O /tmp/messages -s 256"], out
    assert "bad timezone" in err and "bad syslog server" in err and "bad hostname" in err and rc == 1, (rc, err)
    # 14. netconsole (kernel log over UDP) as a configfs target from the management port, to the next hop's MAC
    nc = base_cfg(**{"netconsole.host": "10.0.0.9", "netconsole.port": "5514", "netconsole.status": "enabled"})
    d = ncf / "unifi"
    rc, out, err, cmds = run(nc, "-n", old=base)
    assert out == [f"mkdir {d}", f"write {d}/dev_name ge1", f"write {d}/remote_ip 10.0.0.9", f"write {d}/remote_port 5514",
                   f"write {d}/remote_mac 74:ac:b9:00:00:01", f"write {d}/enabled 1"] and not err, (out, err)
    rc, out, err, cmds = run(nc, old=base)
    assert rc == 0 and "ping -c 1 -W 1 192.168.1.1" in cmds, (rc, err, cmds)
    assert {f.name: f.read_text() for f in d.iterdir()} == {"dev_name": "ge1\n", "remote_ip": "10.0.0.9\n", "remote_port": "5514\n",
                                                           "remote_mac": "74:ac:b9:00:00:01\n", "enabled": "1\n"}
    rc, out, err, cmds = run(base, "-n", old=nc)  # off again: disabled, then removed
    assert out == [f"write {d}/enabled 0", f"rmdir {d}"], out
    rc, out, err, cmds = run(base_cfg(**{"netconsole.host": "1.2.3.4;reboot", "netconsole.port": "5514",
                                         "netconsole.status": "enabled"}), "-n", old=nc)
    assert out == [f"write {d}/enabled 0", f"rmdir {d}"] and "bad netconsole target" in err and rc == 1, (out, err)
    # 15. system.resetbtn=disabled (sent only when off): the flag resetbtn reads; gone again when the key goes
    rb = base_cfg(**{"system.resetbtn": "disabled"})
    rc, out, err, cmds = run(rb, old=base)
    assert rc == 0 and (t / "resetbtn-off").read_text() == "disabled\n" and not err, err
    rc, out, err, cmds = run(base, "-n", old=rb)
    assert out == [f"rm -f {t}/resetbtn-off"], out
    # 16. SNMP v1/v2c (switch.snmp.*, as UniFi Network sends it for switches): snmpd.conf, snmpd restarted; off: stopped
    sn = base_cfg(**{"switch.snmp.status": "enabled", "switch.snmp.version": "1_2c", "switch.snmp.location": "lab rack 2",
                     "switch.snmp.contact": "", "switch.snmp.community.public.name": "ro-42"})
    rc, out, err, cmds = run(sn, old=base)
    assert rc == 0 and not err and cmds == ["killall snmpd", f"snmpd -C -c {t}/snmpd.conf -Ls d -p /run/snmpd.pid"], (err, cmds)
    assert (t / "snmpd.conf").read_text() == ("agentAddress udp:161\nrocommunity ro-42\nsysServices 2\n"
                                             "sysLocation lab rack 2\n"), (t / "snmpd.conf").read_text()
    rc, out, err, cmds = run(base, "-n", old=sn)
    assert out == ["killall snmpd", f"rm -f {t}/snmpd.conf"], out
    bad = base_cfg(**{"switch.snmp.status": "enabled", "switch.snmp.community.public.name": "x\" rwcommunity y",
                      "switch.snmp.location": "a\\b"})
    rc, out, err, cmds = run(bad, "-n", old=base)
    assert out == ["killall snmpd", f"rm -f {t}/snmpd.conf"] and "bad SNMP community" in err and rc == 1, (out, err)
    # 17. management address as UniFi Network sends it (netconf.1, route.1 = default route, resolv.*): mgmt-net try
    #     (it switches over in the background and keeps the address only when the controller answers); DNS servers and
    #     search domain at once. The first apply after boot always offers it (mgmt-net knows what is committed).
    dh = base_cfg(**{"netconf.status": "enabled", "netconf.1.status": "enabled", "netconf.1.devname": "eth0",
                     "netconf.1.ip": "0.0.0.0", "netconf.1.autoip.status": "disabled", "netconf.1.promisc": "enabled",
                     "netconf.1.up": "enabled", "dhcpc.status": "enabled", "dhcpc.1.status": "enabled",
                     "dhcpc.1.devname": "eth0", "route.status": "enabled"})
    st = dh.replace("netconf.1.ip=0.0.0.0\n", "netconf.1.ip=192.168.1.30\nnetconf.1.netmask=255.255.255.0\n")
    st = st.replace("dhcpc.1.status=enabled\ndhcpc.1.devname=eth0\n", "").replace("resolv.nameserver.1.status=disabled\n", "")
    st += ("route.1.status=enabled\nroute.1.devname=eth0\nroute.1.ip=0.0.0.0\nroute.1.gateway=192.168.1.1\n"
           "resolv.nameserver.1.ip=1.1.1.1\nresolv.search=lab.lan\n")
    rc, out, err, cmds = run(st, "-n", old="")
    assert out[-1] == "mgmt-net try 192.168.1.30/24 192.168.1.1", out
    assert not any(w in err for w in ("netconf", "route", "dhcpc", "resolv")), err
    rc, out, err, cmds = run(st, old=dh)
    assert rc == 0 and not err and cmds == ["mgmt-net try 192.168.1.30/24 192.168.1.1"], (err, cmds)
    assert (t / "resolv.conf").read_text() == "nameserver 1.1.1.1\nsearch lab.lan\n", (t / "resolv.conf").read_text()
    rc, out, err, cmds = run(st, "-n", old=st)
    assert not any(l.startswith("mgmt-net") for l in out), out
    rc, out, err, cmds = run(dh, "-n", old=st)
    assert out == ["mgmt-net try dhcp"] and not err, (out, err)
    rc, out, err, cmds = run(dh, "-n", old="")
    assert out[-1] == "mgmt-net try dhcp", out
    # no addressing keys at all: no opinion; a management VLAN other than 1 is not applied (ge1 is a port of its own)
    rc, out, err, cmds = run(base, "-n", old="")
    assert not any(l.startswith("mgmt-net") for l in out), out
    rc, out, err, cmds = run(base_cfg(**{"switch.managementvlan": "10"}), "-n", old=base)
    assert "not applied: switch.managementvlan" in err, err
    # 18. storm control (feature bit 0x8): rate = packets/s at 64 bytes (512 bit) each, level = percent of the port's line
    #     rate (the driver knows it); ucast -> unknown unicast (DLF), mcast -> unknown multicast, bcast -> broadcast.
    #     0 = the meter floor (1 kbit/s asked, 64 kbit/s programmed), absent class = not metered.
    sc = base_cfg(**{"switch.port.5.stormctrl.status": "enabled", "switch.port.5.stormctrl.type": "rate",
                     "switch.port.5.stormctrl.bcast": "1000", "switch.port.5.stormctrl.mcast": "0",
                     "switch.port.6.stormctrl.status": "enabled", "switch.port.6.stormctrl.type": "level",
                     "switch.port.6.stormctrl.ucast": "10", "switch.port.25.stormctrl.status": "enabled",
                     "switch.port.25.stormctrl.type": "level", "switch.port.25.stormctrl.bcast": "1"})
    rc, out, err, cmds = run(sc, "-n", old=base)
    assert out == [f"write {net}/ge5/storm_ctl '512 1 0'", f"write {net}/ge6/storm_ctl '0 0 10%'",
                   f"write {net}/xe25/storm_ctl '1% 0 0'"] and not err, (out, err)
    rc, out, err, cmds = run(base, "-n", old=sc)
    assert out == [f"write {net}/ge5/storm_ctl off", f"write {net}/ge6/storm_ctl off", f"write {net}/xe25/storm_ctl off"], out
    bad = base_cfg(**{"switch.port.5.stormctrl.status": "enabled", "switch.port.5.stormctrl.type": "rate",
                      "switch.port.5.stormctrl.bcast": "1;reboot", "switch.port.5.stormctrl.ucast": "14880001",
                      "switch.port.6.stormctrl.status": "enabled", "switch.port.6.stormctrl.type": "level",
                      "switch.port.6.stormctrl.mcast": "101"})
    rc, out, err, cmds = run(bad, "-n", old=base)
    assert out == [f"write {net}/ge5/storm_ctl '0 0 0'", f"write {net}/ge6/storm_ctl '0 0 0'"], out
    assert err.count("bad storm control") == 3 and rc == 1, (rc, err)
    # 19. port security (bit 0x200): the listed MACs as static bridge FDB entries, then a learn limit of 0 that drops
    #     every other source; off: limit gone first, then the entries. Port 1 (ge1) is no bridge port.
    ps = base_cfg(**{"switch.port.7.port-security": "enabled", "switch.port.7.port-security.mac.1": "AA:BB:CC:00:00:01",
                     "switch.port.7.port-security.mac.2": "aa:bb:cc:00:00:02", "switch.port.8.port-security": "disabled",
                     "switch.port.1.port-security": "enabled", "switch.port.9.port-security": "enabled",
                     "switch.port.9.port-security.mac.1": "zz;reboot"})
    rc, out, err, cmds = run(ps, "-n", old=base)
    assert out == ["bridge fdb add aa:bb:cc:00:00:01 dev ge7 master static", "bridge fdb add aa:bb:cc:00:00:02 dev ge7 master static",
                   f"write {net}/ge7/learn_limit '0 drop'", f"write {net}/ge9/learn_limit '0 drop'"], out
    assert "port 1: ge1 is not in a bridge, port security not applied" in err and "port 9: bad port-security MAC zz;reboot" in err, err
    ps2 = ps.replace("mac.2=aa:bb:cc:00:00:02", "mac.2=aa:bb:cc:00:00:03")
    rc, out, err, cmds = run(ps2, "-n", old=ps)
    assert out == ["bridge fdb del aa:bb:cc:00:00:02 dev ge7 master", "bridge fdb add aa:bb:cc:00:00:03 dev ge7 master static"], out
    rc, out, err, cmds = run(base, "-n", old=ps2)
    assert out == [f"write {net}/ge7/learn_limit off", "bridge fdb del aa:bb:cc:00:00:01 dev ge7 master",
                   "bridge fdb del aa:bb:cc:00:00:03 dev ge7 master", f"write {net}/ge9/learn_limit off"], out
    # 20. STP (bit 0x40): the stock default (rstp, 32768, every port on) is the boot state; mstpd takes the rest
    stp = base_cfg(**{"switch.stp.status": "enabled", "switch.stp.version": "rstp", "switch.stp.priority": "32768",
                      **{f"switch.port.{p}.stp.port_mode": "enabled" for p in range(1, 27)}})
    rc, out, err, cmds = run(stp, "-n", old=base)
    assert out == [] and not err, (out, err)
    stp2 = stp.replace("version=rstp", "version=stp").replace("priority=32768", "priority=4096").replace(
        "switch.port.4.stp.port_mode=enabled", "switch.port.4.stp.port_mode=disabled")
    rc, out, err, cmds = run(stp2, "-n", old=stp)
    assert out == [f"write {net}/br0/bridge/stp_state 1", "mstpctl setforcevers br0 stp", "mstpctl settreeprio br0 0 1",
                   "mstpctl setportbpdufilter br0 ge4 yes", "mstpctl setportadminedge br0 ge4 yes"] and not err, (out, err)
    off = stp2.replace("switch.stp.status=enabled", "switch.stp.status=disabled")
    rc, out, err, cmds = run(off, "-n", old=stp2)
    assert out == [f"write {net}/br0/bridge/stp_state 0"], out
    rc, out, err, cmds = run(stp2, "-n", old=off)  # on again: mstpd starts from its defaults, the port setting goes again
    assert out == [f"write {net}/br0/bridge/stp_state 1", "mstpctl setforcevers br0 stp", "mstpctl settreeprio br0 0 1",
                   "mstpctl setportbpdufilter br0 ge4 yes", "mstpctl setportadminedge br0 ge4 yes"], out
    rc, out, err, cmds = run(stp, "-n", old=stp2)
    assert out == [f"write {net}/br0/bridge/stp_state 1", "mstpctl setforcevers br0 rstp", "mstpctl settreeprio br0 0 8",
                   "mstpctl setportbpdufilter br0 ge4 no", "mstpctl setportadminedge br0 ge4 no"], out
    rc, out, err, cmds = run(stp.replace("priority=32768", "priority=1234;x"), "-n", old=stp)
    assert out == [] and "bad STP priority" in err and rc == 1, (out, err)
    # 21. LLDP-MED (bit 0x10): lldpd runs with -M 4; a voice VLAN (switch.vlan.<i>.port.<N>.voice) becomes a network
    #     policy, applied by restarting lldpd with the policy file. LLDP-MED off on one port and the topology change
    #     notification (an SNMP trap) are not offered: reported, not applied.
    vo = base_cfg(**vl, **{"switch.vlan.2.port.5.voice": "enabled", "switch.port.5.lldpmed.opmode": "enabled",
                           "switch.port.5.lldpmed.topology_notify": "disabled", "switch.port.6.lldpmed.opmode": "disabled",
                           "switch.port.7.lldpmed.opmode": "enabled", "switch.port.7.lldpmed.topology_notify": "enabled"})
    rc, out, err, cmds = run(vo, "-n", old=vlans)
    assert out == [f"write {t}/lldpd-med.conf 'configure ports ge5 med policy application voice tagged vlan 10 priority voice dscp 46'",
                   "killall lldpd", "lldpd-start"], out
    assert "not applied: port 6: switch.port.N.lldpmed.opmode=disabled" in err, err
    assert "not applied: port 7: switch.port.N.lldpmed.topology_notify=enabled" in err and "voice" not in err, err
    rc, out, err, cmds = run(vlans, "-n", old=vo)
    assert out == [f"rm -f {t}/lldpd-med.conf", "killall lldpd", "lldpd-start"], out
    # 22. flow control (sent when the device has it on): pause negotiated with the link partner, else off
    fc = base_cfg(**{"switch.port.5.flowctrl": "enabled"})
    rc, out, err, cmds = run(fc, "-n", old=base)
    assert out == ["ethtool -A ge5 autoneg on rx on tx on"] and not err, (out, err)
    rc, out, err, cmds = run(base, "-n", old=fc)
    assert out == ["ethtool -A ge5 autoneg on rx off tx off"], out
    # the SFP+ ports have no pause control in the driver: reported, nothing run (off stays quiet)
    fx = base_cfg(**{"switch.port.25.flowctrl": "enabled"})
    rc, out, err, cmds = run(fx, "-n", old=base)
    assert out == [] and "not applied: port 25: flow control on an SFP+ port" in err, (out, err)
    rc, out, err, cmds = run(base, "-n", old=fx)
    assert out == [] and not err, (out, err)
    # 23. jumbo frames: switch.mtu is the largest frame; the bridged ports get it as their MTU (frame - 22 for
    #     header, tag and FCS); br0 stays at 1500 (the CPU path takes 2 KB frames); ge1 (management) keeps 1500
    jb = base_cfg(**{"switch.jumboframes": "enabled", "switch.mtu": "9216"})
    rc, out, err, cmds = run(jb, "-n", old=base)
    assert out == [f"ip link set ge{p} mtu 9194" for p in range(2, 25)] + ["ip link set br0 mtu 1500"] and not err, (out, err)
    rc, out, err, cmds = run(base, "-n", old=jb)
    assert out == [f"ip link set ge{p} mtu 1500" for p in range(2, 25)] + ["ip link set br0 mtu 1500"], out
    rc, out, err, cmds = run(base_cfg(**{"switch.jumboframes": "enabled", "switch.mtu": "99999"}), "-n", old=base)
    assert out == [] and "bad MTU 99999" in err and rc == 1, (out, err)
    # 24. loop protection (keepalive, bit 0x100000): the port list loopd reads; admin up again clears an error-disable
    ka = base_cfg(**{"switch.port.3.keepalive": "enabled", "switch.port.4.keepalive": "disabled", "switch.port.5.keepalive": "enabled"})
    rc, out, err, cmds = run(ka, "-n", old=base)
    assert out == [f"write {t}/keepalive '3 5'"] and not err, (out, err)
    rc, out, err, cmds = run(base, "-n", old=ka)
    assert out == [f"write {t}/keepalive ''"], out
    dn = base_cfg(**{"switch.port.10.status": "disabled"})
    rc, out, err, cmds = run(base, "-n", old=dn)
    assert out == ["ip link set ge10 up", f"rm -f {t}/errdisable/10"], out
    # 25. port isolation (bit 0x4; sent only when on): isolated ports never forward to each other (bridge flag, offloaded)
    iso = base_cfg(**{"switch.port.3.isolation": "enabled", "switch.port.5.isolation": "enabled"})
    rc, out, err, cmds = run(iso, "-n", old=base)
    assert out == ["bridge link set dev ge3 isolated on", "bridge link set dev ge5 isolated on"] and not err, (out, err)
    rc, out, err, cmds = run(base, "-n", old=iso)
    assert out == ["bridge link set dev ge3 isolated off", "bridge link set dev ge5 isolated off"], out
    rc, out, err, cmds = run(base_cfg(**{"switch.port.1.isolation": "enabled"}), "-n", old=base)
    assert out == [] and "port 1: ge1 is not in a bridge, isolation not applied" in err, (out, err)
    # 26. port mirroring (opmode=mirror + mirror_port, no bit; max_mirror_sessions 1): port 7 gets a copy of what port 3
    #     receives and sends: tc matchall + mirred mirror on both clsact hooks of ge3, offloaded by the driver
    add = lambda s, d: ["tc qdisc replace dev ge%d clsact" % s] + [
        f"tc filter add dev ge{s} {h} pref 1 protocol all matchall skip_sw action mirred egress mirror dev ge{d}"
        for h in ("ingress", "egress")]
    dele = lambda s: [f"tc filter del dev ge{s} {h} pref 1" for h in ("ingress", "egress")]
    mi = base_cfg(**{"switch.port.7.opmode": "mirror", "switch.port.7.mirror_port": "3"})
    rc, out, err, cmds = run(mi, "-n", old=base)
    assert out == add(3, 7) and not err, (out, err)
    rc, out, err, cmds = run(base, "-n", old=mi)
    assert out == dele(3) and not err, (out, err)
    mj = base_cfg(**{"switch.port.7.opmode": "mirror", "switch.port.7.mirror_port": "4"})
    rc, out, err, cmds = run(mj, "-n", old=mi)
    assert out == dele(3) + add(4, 7), out
    for bad in ("7", "x", "99"):
        rc, out, err, cmds = run(base_cfg(**{"switch.port.7.opmode": "mirror", "switch.port.7.mirror_port": bad}), "-n", old=base)
        assert out == [] and f"port 7: bad mirror port {bad}" in err, (bad, out, err)
    # 27. egress rate limit (bit 0x20; 64..9999999 kbit/s): tc tbf as the port's root qdisc, offloaded to the port's egress
    #     meter; burst = 10 ms at the rate, at least 16 KB
    eg = base_cfg(**{"switch.port.4.egress_rate_limit_kbps": "10000", "switch.port.5.egress_rate_limit_kbps": "1000000"})
    rc, out, err, cmds = run(eg, "-n", old=base)
    assert out == ["tc qdisc replace dev ge4 root tbf rate 10000kbit burst 16384 latency 10ms",
                   "tc qdisc replace dev ge5 root tbf rate 1000000kbit burst 1250000 latency 10ms"] and not err, (out, err)
    rc, out, err, cmds = run(base, "-n", old=eg)
    assert out == ["tc qdisc del dev ge4 root", "tc qdisc del dev ge5 root"] and not err, (out, err)
    for bad in ("x", "63", "10000000"):
        rc, out, err, cmds = run(base_cfg(**{"switch.port.4.egress_rate_limit_kbps": bad}), "-n", old=base)
        assert out == [] and f"port 4: bad egress rate limit {bad}" in err, (bad, out, err)
    # 28. link aggregation (opmode=aggregate + lag, max_aggregate_sessions 26): ports 9 and 10 into bond lag1 (802.3ad,
    #     options through sysfs: busybox ip takes none), made as a br0 port; the lowest port's VLAN, isolation and STP
    #     settings go to the bond, the other member's are not applied; leaving puts a port back into br0
    vl10 = {"switch.vlan.1.status": "enabled", "switch.vlan.2.id": "10", "switch.vlan.2.mode": "tagged", "switch.vlan.2.status": "enabled"}
    ag = base_cfg(**vl10, **{f"switch.port.{p}.{k}": v for p in (9, 10) for k, v in (("opmode", "aggregate"), ("lag", "1"))},
                  **{"switch.port.9.isolation": "enabled", "switch.port.10.isolation": "enabled"})
    mk = ["ip link add lag1 type bond", f"write {net}/lag1/bonding/mode 802.3ad", f"write {net}/lag1/bonding/xmit_hash_policy layer2+3",
          f"write {net}/lag1/bonding/miimon 100", "ip link set lag1 master br0", "ip link set lag1 up"]
    join = lambda p: [f"ip link set ge{p} nomaster", f"ip link set ge{p} down", f"ip link set ge{p} master lag1", f"ip link set ge{p} up"]
    rc, out, err, cmds = run(ag, "-n", old=base_cfg(**vl10))
    assert out == mk + join(9) + ["bridge link set dev lag1 isolated on"] + join(10) + \
        ["bridge vlan add dev lag1 vid 1 pvid untagged", "bridge vlan add dev lag1 vid 10"] and not err, (out, err)
    leave = lambda p: [f"ip link set ge{p} nomaster", f"ip link set ge{p} master br0", f"ip link set ge{p} up"]
    rc, out, err, cmds = run(base_cfg(**vl10), "-n", old=ag)
    assert out == leave(9) + leave(10) + [f"bridge vlan add dev ge{p} vid {v}" + (" pvid untagged" if v == 1 else "")
                                          for p in (9, 10) for v in (1, 10)] and not err, (out, err)
    a2 = base_cfg(**vl10, **{f"switch.port.{p}.{k}": v for p in (9, 10, 11) for k, v in (("opmode", "aggregate"), ("lag", "1"))},
                  **{"switch.port.9.isolation": "enabled", "switch.port.10.isolation": "enabled"})
    (net / "lag1/brport").mkdir(parents=True)  # lag1 as the first apply left it
    rc, out, err, cmds = run(a2, "-n", old=ag)  # a third port: joins, nothing else changes (lag1 exists: not made again)
    shutil.rmtree(net / "lag1")
    assert out == ["ip link set ge11 nomaster", "ip link set ge11 down", "ip link set ge11 master lag1", "ip link set ge11 up"], (out, err)
    for bad in ("0", "27", "x"):
        rc, out, err, cmds = run(base_cfg(**{"switch.port.9.opmode": "aggregate", "switch.port.9.lag": bad}), "-n", old=base)
        assert out == [] and f"port 9: bad lag {bad}" in err, (bad, out, err)
    # 29. IGMP snooping (bit 0x100; per network, the bridge snoops for all: on when one network has it): the bridge
    #     settings in centiseconds; querier on when a network names one; fast leave on every bridge port
    ig = {**vl10, "switch.vlan.2.igmp_snooping": "true", "switch.vlan.2.igmp_fastleave": "true", "switch.vlan.2.igmp_maxresponse": "10",
          "switch.vlan.2.igmp_mcrtrexpiretime": "180", "switch.vlan.2.igmp_groupmembership": "260", "switch.vlan.2.igmp_querier": "192.168.10.2",
          "switch.vlan.2.igmp_supression": "false", "switch.vlan.1.igmp_snooping": "false", "switch.vlan.1.igmp_querier": ""}
    br = f"{net}/br0/bridge"
    rc, out, err, cmds = run(base_cfg(**ig), "-n", old=base_cfg(**vl10))
    assert out == [f"write {br}/multicast_snooping 1", f"write {br}/multicast_querier 1", f"write {br}/multicast_query_response_interval 1000",
                   f"write {br}/multicast_membership_interval 26000", f"write {br}/multicast_querier_interval 18000"] + \
        [f"write {net}/ge{p}/brport/multicast_fast_leave 1" for p in range(2, 25)] and not err, (out, err)
    rc, out, err, cmds = run(base_cfg(**vl10), "-n", old=base_cfg(**ig))
    assert out == [f"write {br}/multicast_snooping 0"] and not err, (out, err)
    rc, out, err, cmds = run(base_cfg(**{**ig, "switch.vlan.2.igmp_maxresponse": "x"}), "-n", old=base_cfg(**vl10))
    assert out == [] and "bad IGMP snooping setting x" in err, (out, err)
    # Guard, QoS and ACL rules go on rule by rule, each on every port before the next (dels first, then the clsact qdiscs,
    # then the adds): the field processor sizes a rule by its port set, so ports with only part of the rules cost every
    # other rule several entries, and a full slice took port by port overflowed (UnifiFW docs/fp-offload.md).
    def rmaj(lines):  # port-major list as cfg-apply runs it: by kind (del, qdisc, add), then pref; ports keep their order
        key = lambda l: (0 if " del " in l else 1 if " qdisc " in l else 2, int(re.search(r" pref (\d+)", l).group(1)) if " pref " in l else 0)
        return sorted(lines, key=key)
    onport = lambda out, p: [l for l in out if f" dev ge{p} " in l]
    # 30. DHCP guard (bit 0x80; dhcp_snoop.status + dhcp_guard.N.server/vlan): on every bridge port, DHCP server replies
    #     (UDP 67 -> 68) in a guarded VLAN pass only from its listed servers (tc flower in the ASIC field processor). A
    #     VLAN-unaware bridge has VLAN 1 alone (tagged frames never pass), so its rules match no VLAN.
    gd = {**vl10, "switch.dhcp_snoop.status": "enabled", "switch.dhcp_guard.1.server": "192.168.1.1", "switch.dhcp_guard.1.vlan": "1",
          "switch.dhcp_guard.1.status": "enabled", "switch.dhcp_guard.2.server": "192.168.10.1", "switch.dhcp_guard.2.vlan": "10",
          "switch.dhcp_guard.2.status": "enabled", "switch.dhcp_guard.3.server": "192.168.10.5", "switch.dhcp_guard.3.vlan": "10",
          "switch.dhcp_guard.3.status": "enabled"}
    dh = "ip_proto udp src_port 67 dst_port 68 action"
    fa = lambda p, pref, v, rest: f"tc filter add dev ge{p} ingress protocol 802.1q pref {pref} flower skip_sw vlan_id {v} vlan_ethtype ip {rest}"
    rules = lambda p: [f"tc qdisc replace dev ge{p} clsact", fa(p, 100, 1, f"src_ip 192.168.1.1 {dh} pass"), fa(p, 101, 1, f"{dh} drop"),
                       fa(p, 102, 10, f"src_ip 192.168.10.1 {dh} pass"), fa(p, 103, 10, f"src_ip 192.168.10.5 {dh} pass"),
                       fa(p, 104, 10, f"{dh} drop")]
    rc, out, err, cmds = run(base_cfg(**gd), "-n", old=base_cfg(**vl10))
    assert out == rmaj(sum((rules(p) for p in range(2, 25)), [])) and not err, (out, err)
    rc, out, err, cmds = run(base_cfg(**vl10), "-n", old=base_cfg(**gd))
    assert out == rmaj([f"tc filter del dev ge{p} ingress pref {pref}" for p in range(2, 25) for pref in range(100, 105)]) and not err, (out, err)
    one = {k: v for k, v in gd.items() if not k.startswith("switch.dhcp_guard.3.")}
    rc, out, err, cmds = run(base_cfg(**one), "-n", old=base_cfg(**gd))
    assert out[:3] == [f"tc filter del dev ge{p} ingress pref 100" for p in (2, 3, 4)], out
    assert onport(out, 2)[:6] == [f"tc filter del dev ge2 ingress pref {pref}" for pref in range(100, 105)] + ["tc qdisc replace dev ge2 clsact"], out
    assert onport(out, 2)[6:10] == [fa(2, 100, 1, f"src_ip 192.168.1.1 {dh} pass"), fa(2, 101, 1, f"{dh} drop"),
                         fa(2, 102, 10, f"src_ip 192.168.10.1 {dh} pass"), fa(2, 103, 10, f"{dh} drop")] and len(out) == 23 * 10, out
    rc, out, err, cmds = run(base_cfg(**{**gd, "switch.dhcp_snoop.status": "disabled"}), "-n", old=base_cfg(**vl10))
    assert out == [] and not err, (out, err)
    plain = {k: v for k, v in gd.items() if k not in vl10}  # VLAN 1 alone: the bridge stays VLAN-unaware
    rc, out, err, cmds = run(base_cfg(**plain), "-n", old=base)
    assert onport(out, 2)[:3] == ["tc qdisc replace dev ge2 clsact", f"tc filter add dev ge2 ingress protocol ip pref 100 flower skip_sw src_ip 192.168.1.1 {dh} pass",
                       f"tc filter add dev ge2 ingress protocol ip pref 101 flower skip_sw {dh} drop"] and len(out) == 23 * 3 and not err, (out, err)
    bad = {**gd, "switch.dhcp_guard.2.server": "x;reboot", "switch.dhcp_guard.3.vlan": "0", "switch.dhcp_guard.4.server": "192.168.20.1",
           "switch.dhcp_guard.4.vlan": "20", "switch.dhcp_guard.4.server_mac": "aa:bb:cc:dd:ee:ff"}
    rc, out, err, cmds = run(base_cfg(**bad), "-n", old=base_cfg(**vl10))
    assert "bad DHCP guard server x;reboot" in err and "bad DHCP guard VLAN 0" in err and "not applied: switch.dhcp_guard.N.server_mac" in err, err
    assert onport(out, 2)[:3] == ["tc qdisc replace dev ge2 clsact", fa(2, 100, 1, f"src_ip 192.168.1.1 {dh} pass"), fa(2, 101, 1, f"{dh} drop")] and \
        onport(out, 2)[3:5] == [fa(2, 102, 20, f"src_ip 192.168.20.1 {dh} pass"), fa(2, 103, 20, f"{dh} drop")] and len(out) == 23 * 5, out
    # 31. Per-VLAN QoS (vlan_caps 0x1; switch.qos.<i>.match.vlan + .mark.queue): on every bridge port, IPv4 frames in the
    #     VLAN leave through egress queue <queue> (stock: class-map "match vlan" + "assign-queue"): tc flower with skbedit
    #     queue_mapping, which the driver turns into the field processor's new-COS action. A VLAN-unaware bridge has VLAN 1
    #     alone: its rule matches no VLAN.
    qs = {**vl10, "switch.qos.1.id": "1", "switch.qos.1.match.vlan": "1", "switch.qos.1.mark.queue": "2",
          "switch.qos.2.id": "2", "switch.qos.2.match.vlan": "10", "switch.qos.2.mark.queue": "4"}
    qa = lambda p, pref, v, q: f"tc filter add dev ge{p} ingress protocol 802.1q pref {pref} flower skip_sw vlan_id {v} vlan_ethtype ip action skbedit queue_mapping {q} skip_sw"
    rc, out, err, cmds = run(base_cfg(**qs), "-n", old=base_cfg(**vl10))
    assert out == rmaj(sum(([f"tc qdisc replace dev ge{p} clsact", qa(p, 200, 1, 2), qa(p, 201, 10, 4)] for p in range(2, 25)), [])) and not err, (out, err)
    rc, out, err, cmds = run(base_cfg(**vl10), "-n", old=base_cfg(**qs))
    assert out == rmaj([f"tc filter del dev ge{p} ingress pref {pref}" for p in range(2, 25) for pref in (200, 201)]) and not err, (out, err)
    rc, out, err, cmds = run(base_cfg(**{**qs, "switch.qos.2.mark.queue": "3"}), "-n", old=base_cfg(**qs))
    assert onport(out, 2)[:5] == ["tc filter del dev ge2 ingress pref 200", "tc filter del dev ge2 ingress pref 201", "tc qdisc replace dev ge2 clsact",
                       qa(2, 200, 1, 2), qa(2, 201, 10, 3)] and len(out) == 23 * 5 and not err, (out, err)
    plain = {k: v for k, v in qs.items() if k not in vl10}  # VLAN 1 alone: the bridge stays VLAN-unaware, the VLAN 10 entry is moot
    rc, out, err, cmds = run(base_cfg(**plain), "-n", old=base)
    assert onport(out, 2)[:2] == ["tc qdisc replace dev ge2 clsact", "tc filter add dev ge2 ingress protocol ip pref 200 flower skip_sw action skbedit queue_mapping 2 skip_sw"] \
        and len(out) == 23 * 2 and not err, (out, err)
    bad = {**qs, "switch.qos.1.mark.queue": "9", "switch.qos.2.match.vlan": "x", "switch.qos.3.match.vlan": "10", "switch.qos.3.mark.queue": "1",
           "switch.port.3.pq.1.level": "50"}
    rc, out, err, cmds = run(base_cfg(**bad), "-n", old=base_cfg(**vl10))
    assert "bad QoS queue 9" in err and "bad QoS VLAN x" in err and "not applied: switch.port.N.pq.N.level" in err, err
    assert onport(out, 2)[:2] == ["tc qdisc replace dev ge2 clsact", qa(2, 200, 10, 1)] and len(out) == 23 * 2, out
    # 32. ACLs (max_global_acls / max_custom_ip_acls / max_custom_mac_acls > 0), in stock ubntbox 7.1.26 order: the custom
    #     IP entries (seq = index), then network isolation (switch.acl.network.N: seq 4096 + 2N, IPv4 dropped in both
    #     directions between the two subnets, so a custom permit makes an exception), then the custom MAC entries, as tc
    #     flower rules on every bridge port (field processor; IP and MAC rules are separate lists in separate key slices).
    #     deny = drop; permit = a rule without action: it ends its list for the frame, without undoing a drop of the other list.
    ac = {**vl10, "switch.acl.network.1.name": "1_lan_and_iot", "switch.acl.network.1.source": "192.168.1.0/24",
          "switch.acl.network.1.destination": "192.168.10.0/24",
          "switch.acl.ip.1.name": "web-1", "switch.acl.ip.1.action": "permit", "switch.acl.ip.1.type": "tcp",
          "switch.acl.ip.1.src.ip": "192.168.10.0/24", "switch.acl.ip.1.src.port_range": "1-65535", "switch.acl.ip.1.dst.ip": "192.168.1.5/32",
          "switch.acl.ip.1.dst.port": "443",
          "switch.acl.ip.2.name": "all-1", "switch.acl.ip.2.action": "deny", "switch.acl.ip.2.type": "ip",
          "switch.acl.ip.2.src.ip": "any", "switch.acl.ip.2.dst.ip": "192.168.1.5/32",
          "switch.acl.mac.1.name": "cam-1", "switch.acl.mac.1.action": "deny", "switch.acl.mac.1.vlan": "10",
          "switch.acl.mac.1.src.mac": "aa:bb:cc:00:00:01", "switch.acl.mac.1.src.mask": "ff:ff:ff:ff:ff:ff",
          "switch.acl.mac.1.dst.mac": "any", "switch.acl.mac.1.dst.mask": "00:00:00:00:00:00",
          "switch.acl.mac.2.name": "oui-1", "switch.acl.mac.2.action": "permit", "switch.acl.mac.2.vlan": "any",
          "switch.acl.mac.2.src.mac": "any", "switch.acl.mac.2.src.mask": "00:00:00:00:00:00",
          "switch.acl.mac.2.dst.mac": "00:11:22:00:00:00", "switch.acl.mac.2.dst.mask": "ff:ff:ff:00:00:00"}
    ta = lambda p, pref, rest: f"tc filter add dev ge{p} ingress {rest.split('|')[0]} pref {pref} flower skip_sw {rest.split('|')[1]}".rstrip()
    arules = lambda p: [f"tc qdisc replace dev ge{p} clsact",
                        ta(p, 300, "protocol ip|ip_proto tcp src_ip 192.168.10.0/24 dst_ip 192.168.1.5/32 dst_port 443"),
                        ta(p, 301, "protocol ip|dst_ip 192.168.1.5/32 action drop"),
                        ta(p, 302, "protocol ip|src_ip 192.168.1.0/24 dst_ip 192.168.10.0/24 action drop"),
                        ta(p, 303, "protocol ip|src_ip 192.168.10.0/24 dst_ip 192.168.1.0/24 action drop"),
                        ta(p, 304, "protocol 802.1q|vlan_id 10 src_mac aa:bb:cc:00:00:01/ff:ff:ff:ff:ff:ff action drop"),
                        ta(p, 305, "protocol all|dst_mac 00:11:22:00:00:00/ff:ff:ff:00:00:00")]
    rc, out, err, cmds = run(base_cfg(**ac), "-n", old=base_cfg(**vl10))
    assert out == rmaj(sum((arules(p) for p in range(2, 25)), [])) and not err, (out, err)
    rc, out, err, cmds = run(base_cfg(**vl10), "-n", old=base_cfg(**ac))
    assert out == rmaj([f"tc filter del dev ge{p} ingress pref {pref}" for p in range(2, 25) for pref in range(300, 306)]) and not err, (out, err)
    plain = {k: v for k, v in ac.items() if k not in vl10}  # VLAN-unaware: the VLAN 10 MAC entry is moot
    rc, out, err, cmds = run(base_cfg(**plain), "-n", old=base)
    assert onport(out, 2)[:6] == arules(2)[:5] + [ta(2, 304, "protocol all|dst_mac 00:11:22:00:00:00/ff:ff:ff:00:00:00")] and len(out) == 23 * 6 and not err, (out, err)
    bad = {**ac, "switch.acl.ip.2.dst.ip": "1.2.3.4/33", "switch.acl.ip.3.action": "deny", "switch.acl.ip.3.type": "tcp",
           "switch.acl.ip.3.src.ip": "any", "switch.acl.ip.3.dst.ip": "any", "switch.acl.ip.3.dst.port_range": "10-20",
           "switch.acl.mac.1.action": "drop;reboot"}
    rc, out, err, cmds = run(base_cfg(**bad), "-n", old=base_cfg(**vl10))
    assert "bad ACL IP address 1.2.3.4/33" in err and "bad ACL port range 10-20" in err and "bad ACL action drop;reboot" in err, err
    assert onport(out, 2)[:5] == arules(2)[:2] + [ta(2, 301, "protocol ip|src_ip 192.168.1.0/24 dst_ip 192.168.10.0/24 action drop"),
                         ta(2, 302, "protocol ip|src_ip 192.168.10.0/24 dst_ip 192.168.1.0/24 action drop"),
                         ta(2, 303, "protocol all|dst_mac 00:11:22:00:00:00/ff:ff:ff:00:00:00")] and len(out) == 23 * 5, out
    # 33. Device isolation (switch.acl.device.N.name/.vlan/.gateway + switch.acl.device.whitelist.N.mac), after the custom
    #     MAC entries in stock ubntbox 7.1.26 order: per whitelisted MAC a permit to and from it (seq 1023 + 2N, 1024 + 2N),
    #     then permits for IPv6 solicited-node multicast, ff02::2 and ff02::1:2, and broadcast (seq 2048-2050), then per
    #     network a permit to and from its gateway and a drop of the rest of its VLAN.
    dv = {**vl10, "switch.acl.device.1.name": "1_guest", "switch.acl.device.1.vlan": "10",
          "switch.acl.device.1.gateway": "74:AC:B9:00:00:01", "switch.acl.device.whitelist.1.mac": "AA:BB:CC:DD:EE:FF"}
    drules = lambda p, f: [ta(p, f + i, r) for i, r in enumerate([
        "protocol all|dst_mac aa:bb:cc:dd:ee:ff/ff:ff:ff:ff:ff:ff", "protocol all|src_mac aa:bb:cc:dd:ee:ff/ff:ff:ff:ff:ff:ff",
        "protocol all|dst_mac 33:33:ff:00:00:00/ff:ff:ff:00:00:00", "protocol all|dst_mac 33:33:00:00:00:02/ff:ff:ff:fe:ff:ff",
        "protocol all|dst_mac ff:ff:ff:ff:ff:ff/ff:ff:ff:ff:ff:ff",
        "protocol all|dst_mac 74:ac:b9:00:00:01/ff:ff:ff:ff:ff:ff", "protocol all|src_mac 74:ac:b9:00:00:01/ff:ff:ff:ff:ff:ff",
        "protocol 802.1q|vlan_id 10 action drop"])]
    rc, out, err, cmds = run(base_cfg(**dv), "-n", old=base_cfg(**vl10))
    assert out == rmaj(sum(([f"tc qdisc replace dev ge{p} clsact"] + drules(p, 300) for p in range(2, 25)), [])) and not err, (out, err)
    rc, out, err, cmds = run(base_cfg(**ac, **{k: v for k, v in dv.items() if k not in vl10}), "-n", old=base_cfg(**vl10))
    assert onport(out, 2) == arules(2) + drules(2, 306) and len(out) == 23 * 15 and not err, (out, err)
    rc, out, err, cmds = run(base_cfg(**vl10), "-n", old=base_cfg(**dv))
    assert out == rmaj([f"tc filter del dev ge{p} ingress pref {pref}" for p in range(2, 25) for pref in range(300, 308)]) and not err, (out, err)
    # Without a gateway (or with a bad one) the VLAN is still dropped, as stock; a VLAN-unaware bridge has only VLAN 1,
    # so a network in VLAN 10 adds nothing there, and VLAN 1 drops everything not permitted.
    nogw = {**dv, "switch.acl.device.1.gateway": "zz"}
    rc, out, err, cmds = run(base_cfg(**nogw), "-n", old=base_cfg(**vl10))
    assert "bad ACL MAC zz" in err and onport(out, 2)[:7] == [f"tc qdisc replace dev ge2 clsact"] + drules(2, 300)[:5] + [ta(2, 305, "protocol 802.1q|vlan_id 10 action drop")], (out, err)
    plain = {k: v for k, v in dv.items() if k not in vl10}
    rc, out, err, cmds = run(base_cfg(**plain), "-n", old=base)
    assert out == [] and not err, (out, err)
    rc, out, err, cmds = run(base_cfg(**{**plain, "switch.acl.device.1.vlan": "1"}), "-n", old=base)
    assert onport(out, 2)[:9] == [f"tc qdisc replace dev ge2 clsact"] + drules(2, 300)[:7] + [ta(2, 307, "protocol all|action drop")] and not err, (out, err)
    rc, out, err, cmds = run(base_cfg(**{**dv, "switch.acl.device.1.vlan": "5000"}), "-n", old=base_cfg(**vl10))
    assert "bad ACL VLAN 5000" in err and out == [], (out, err)
    # 34. 802.1X (feature bit 0x2; switch.dot1x.*, switch.radius.*, switch.port.N.dot1x.mode): cfg-apply writes the
    #     configuration of /usr/sbin/dot1x (servers, options, the ports in a locked mode) and restarts it; force_authorized
    #     ports are left out. The VLANs of the networks go along for dynamic VLANs. idle_timeout is listed as not applied;
    #     bad servers, ports, secrets, VLANs and modes are reported and left out; dot1x off stops it.
    d1xc = t / "dot1x.conf"
    d1 = {**vl10, "switch.dot1x.status": "enabled", "switch.dot1x.dynvlan": "enabled", "switch.dot1x.guest_vlan": "10",
          "switch.radius.auth.1.ip": "192.168.1.5", "switch.radius.auth.1.port": "1812", "switch.radius.auth.1.secret": "s3 cr$t",
          "switch.radius.acct.1.ip": "192.168.1.5", "switch.radius.acct.1.port": "1813", "switch.radius.acct.1.secret": "s3 cr$t",
          "switch.port.3.dot1x.mode": "auto", "switch.port.4.dot1x.mode": "mac_based", "switch.port.4.dot1x.idle_timeout": "300",
          "switch.port.5.dot1x.mode": "multi_host", "switch.port.6.dot1x.mode": "force_unauthorized",
          "switch.port.7.dot1x.mode": "force_authorized"}
    conf = "\n".join(["dynvlan 1", "guest 10", "vlans 1 10", "auth 192.168.1.5 1812 s3 cr$t", "acct 192.168.1.5 1813 s3 cr$t",
                      "port 3 auto", "port 4 mac", "port 5 multi", "port 6 unauth"])
    rc, out, err, cmds = run(base_cfg(**d1), "-n", old=base_cfg(**vl10))
    assert f"write {d1xc} '{conf}'" in "\n".join(out) and out[-1] == "dot1x restart", (out, err)
    assert "not applied: switch.port.N.dot1x.idle_timeout" in err and "bad" not in err and "dot1x" not in err.replace("dot1x.idle", ""), err
    rc, out, err, cmds = run(base_cfg(**{**d1, "switch.port.5.dot1x.mode": "auto"}), "-n", old=base_cfg(**d1))
    assert out[-1] == "dot1x restart" and "port 5 auto" in "\n".join(out), out
    rc, out, err, cmds = run(base_cfg(**d1), "-n", old=base_cfg(**d1))
    assert not any("dot1x" in l for l in out), out
    rc, out, err, cmds = run(base_cfg(**vl10), "-n", old=base_cfg(**d1))
    assert out == ["dot1x stop", f"rm -f {d1xc}"] and not err, (out, err)
    # dynvlan off: no VLAN list; a second server; a VLAN-unaware bridge works the same (the VLANs matter only for dynvlan)
    two = {**d1, "switch.dot1x.dynvlan": "disabled", "switch.radius.auth.2.ip": "10.0.0.9", "switch.radius.auth.2.port": "18120",
           "switch.radius.auth.2.secret": "other"}
    rc, out, err, cmds = run(base_cfg(**two), "-n", old=base_cfg(**vl10))
    assert "\n".join(["dynvlan 0", "guest 10", "auth 192.168.1.5 1812 s3 cr$t", "auth 10.0.0.9 18120 other"]) in "\n".join(out), out
    bad = {**d1, "switch.radius.auth.1.ip": "1.2.3", "switch.radius.acct.1.port": "70000", "switch.radius.auth.2.ip": "10.0.0.9",
           "switch.radius.auth.2.secret": "", "switch.dot1x.guest_vlan": "5000", "switch.port.3.dot1x.mode": "open",
           "switch.port.9.opmode": "aggregate", "switch.port.9.lag": "1", "switch.port.9.dot1x.mode": "auto"}
    rc, out, err, cmds = run(base_cfg(**bad), "-n", old=base_cfg(**vl10))
    for e in ("bad RADIUS server 1.2.3", "bad RADIUS port 70000", "bad RADIUS secret of server 10.0.0.9", "bad 802.1X guest VLAN 5000",
              "bad 802.1X mode open", "802.1X on a bond member", "802.1X without a RADIUS server"):
        assert e in err, (e, err)
    txt = "\n".join(out)
    assert "port 3" not in txt and "port 9" not in txt and "guest" not in txt and "port 4 mac" in txt and "s3 cr" not in err, (txt, err)
    print(f"cfg_apply_test: ok ({'busybox:1.37' if BUSYBOX else 'host sh'})")


if __name__ == "__main__":
    main()
