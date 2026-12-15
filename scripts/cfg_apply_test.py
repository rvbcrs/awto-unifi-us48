#!/usr/bin/env python3
"""Offline test of mainline/rootfs/overlay/usr/sbin/cfg-apply (no switch needed).

Fixtures are synthetic system.cfg files in the layout UniFi Network 10.0.162 sends to a US-24
(UnifiFW docs/MCAD_INFORM_PROTOCOL.md 13.3), with dummy secrets; the VLAN keys as it sends them for
vlan_caps 7 (section 15). ip/ethtool/bridge are shims that log their arguments; net devices (ge2..ge24
bridged, as S06us48-bridge on a US-24) and the PoE chips are a fake sysfs tree. Runs with the host sh, or with --busybox in the
busybox:1.37 image (the rootfs busybox version).

  python3 scripts/cfg_apply_test.py [--busybox]
"""
import os, pathlib, subprocess, sys, tempfile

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
    for tool in ("ip", "ethtool", "bridge"):
        (shim / tool).write_text(f'#!/bin/sh\necho "{tool} $*" >> {log}\n')
        (shim / tool).chmod(0o755)
    (shim / "usleep").write_text("#!/bin/sh\n")  # PoE stagger: not needed here, and macOS has no usleep
    (shim / "usleep").chmod(0o755)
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
    env = dict(NET=str(net), PSE=str(pse), RESOLV=str(t / "resolv.conf"), AK=str(ak), UF=str(uf), SSH_USERS="true",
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
    assert len(out) == 26 + 24 + 1, len(out)
    assert "users 'admin:$6$salt$hash:0:0:Administrator:/:/bin/sh'" in out, out
    for k in ("syslog.remote.ip", "system.timezone"):
        assert f"not applied: {k}" in err, (k, err)
    assert "unifi" not in err and "vlan" not in err and not (t / "system.cfg.applied").exists(), err

    # 2. real first apply through the shims, state recorded, second apply is a no-op
    rc, out, err, cmds = run(base)
    assert rc == 0, err
    assert not cmds and (pse / "5-002b/port2_enable").read_text().strip() == "1" and (net / "xe26/ifalias").read_text() == "SFP 2\n"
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
                       "switch.port.12.opmode": "aggregate", "resolv.nameserver.1.status": "enabled",
                       "resolv.nameserver.1.ip": "1.1.1.1", "resolv.nameserver.2.status": "enabled",
                       "resolv.nameserver.2.ip": "*;rm"})
    rc, out, err, cmds = run(evil, old=base)
    assert not (t / "PWNED").exists() and (net / "ge7/ifalias").read_text() == "$(touch PWNED);`touch PWNED`\n"
    assert (pse / "5-0029/port4_enable").read_text().strip() == "1", "passive24v must not touch the port"
    assert "port 8 poe=passive24v not applied" in err and "bad speed" in err and "bad nameserver *;rm" in err, err
    assert "ip link set ge10 down" in cmds and "not applied: switch.port.N.isolation" in err, (cmds, err)  # no HW offload
    assert "not applied: port 12: switch.port.N.opmode=aggregate" in err, err
    assert (t / "resolv.conf").read_text() == "nameserver 1.1.1.1\n"
    assert rc == 1, "a refused value is a failure"

    # 5. VLAN networks 10 and 20, every port "all": bridged ports carry both tagged, the bridge stays VLAN-unaware
    vl = {"switch.vlan.1.status": "enabled", "switch.vlan.2.id": "10", "switch.vlan.2.mode": "tagged",
          "switch.vlan.2.status": "enabled", "switch.vlan.3.id": "20", "switch.vlan.3.mode": "tagged",
          "switch.vlan.3.status": "enabled"}
    vlans = base_cfg(**vl)
    rc, out, err, cmds = run(vlans, "-n", old=base)
    assert out == [f"bridge vlan add dev ge{p} vid {v}" for p in range(2, 25) for v in (10, 20)], out
    assert err.count("not in a bridge") == 3 and "port 1: ge1 is not in a bridge" in err, err

    # 6. the three port profiles seen live (13.3 / 15): port 4 native vlan10 + block all, port 6 all but vlan10,
    #    port 9 native vlan20 + all tagged. Filtering goes on with them, and off again when they go.
    prof = base_cfg(**vl, **{"switch.port.4.pvid": "10", "switch.vlan.1.port.4.mode": "exclude",
                             "switch.vlan.2.port.4.mode": "untagged", "switch.vlan.3.port.4.mode": "exclude",
                             "switch.vlan.1.port.6.mode": "untagged", "switch.vlan.2.port.6.mode": "exclude",
                             "switch.vlan.3.port.6.mode": "tagged", "switch.port.9.pvid": "20",
                             "switch.vlan.1.port.9.mode": "tagged", "switch.vlan.2.port.9.mode": "tagged",
                             "switch.vlan.3.port.9.mode": "untagged"})
    rc, out, err, cmds = run(prof, "-n", old=vlans)
    assert out == ["bridge vlan del dev ge4 vid 1", "bridge vlan add dev ge4 vid 10 pvid untagged",
                   "bridge vlan del dev ge4 vid 20", "bridge vlan del dev ge6 vid 10", "bridge vlan add dev ge9 vid 1",
                   "bridge vlan add dev ge9 vid 20 pvid untagged", f"write {net}/br0/bridge/vlan_filtering 1"], out
    assert not err, err
    rc, out, err, cmds = run(vlans, "-n", old=prof)
    assert out == ["bridge vlan add dev ge4 vid 1 pvid untagged", "bridge vlan add dev ge4 vid 10",
                   "bridge vlan add dev ge4 vid 20", "bridge vlan add dev ge6 vid 10", "bridge vlan add dev ge9 vid 1 pvid untagged",
                   "bridge vlan add dev ge9 vid 20", f"write {net}/br0/bridge/vlan_filtering 0"], out
    rc, out, err, cmds = run(prof, old=vlans)  # through the shims
    assert rc == 0 and "bridge vlan add dev ge4 vid 10 pvid untagged" in cmds and (net / "br0/bridge/vlan_filtering").read_text() == "1\n"

    # 7. bad VLAN ids and native VLANs are never passed on; a VLAN that goes away leaves every port
    bad = base_cfg(**{"switch.vlan.2.id": "4095", "switch.vlan.3.id": "1;reboot", "switch.vlan.4.id": "30",
                      "switch.vlan.4.mode": "tagged", "switch.vlan.4.status": "disabled", "switch.port.5.pvid": "$(touch PWNED)"})
    rc, out, err, cmds = run(bad, "-n", old=base)
    assert out == [] and not err and not (t / "PWNED").exists(), (out, err)
    rc, out, err, cmds = run(base, "-n", old=vlans)
    assert out == [f"bridge vlan del dev ge{p} vid {v}" for p in range(2, 25) for v in (10, 20)], out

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
    print(f"cfg_apply_test: ok ({'busybox:1.37' if BUSYBOX else 'host sh'})")


if __name__ == "__main__":
    main()
