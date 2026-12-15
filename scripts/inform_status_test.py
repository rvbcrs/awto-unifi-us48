#!/usr/bin/env python3
"""Offline test of mainline/rootfs/overlay/usr/sbin/inform-status (no switch needed).

Builds a fake root (sysfs netdevs, bcm59111 chips, LM75 hwmon, us48_fan, /proc), a synthetic EEPROM image and shims for
ip/ethtool/bridge/lldpcli, runs inform-status with R=<root> in the busybox:1.37 image (the rootfs busybox) and checks the JSON.

  python3 scripts/inform_status_test.py
"""
import hashlib, json, pathlib, struct, subprocess, tempfile

SBIN = pathlib.Path(__file__).resolve().parent.parent / "mainline/rootfs/overlay/usr/sbin"


def w(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def main():
    t = pathlib.Path(tempfile.mkdtemp(prefix="informstatus-"))
    r = t / "root"
    mac, seed = bytes.fromhex("020024250003"), bytes(range(8))
    ee = bytearray(b"\xff" * 0x10000)
    ee[0:6], ee[0x0C:0x14] = mac, struct.pack(">HHI", 0xEB31, 0x0777, 0x00086308)
    ee[0xA002:0xA004], ee[0xE040:0xE048] = b"\x00\x02", seed
    (t / "eeprom.bin").write_bytes(ee)

    for p in range(1, 27):
        d = r / f"sys/class/net/{'ge' if p <= 24 else 'xe'}{p}"
        up = p in (1, 5, 25)
        w(d / "flags", "0x1003\n" if p != 2 else "0x1002\n")
        w(d / "carrier", f"{int(up)}\n")
        w(d / "speed", {1: "1000\n", 5: "100\n", 25: "1000\n"}.get(p, "-1\n"))
        w(d / "duplex", "full\n" if up else "unknown\n")
        w(d / "ifalias", {1: "Port 1\n", 3: 'te"st\\x\n'}.get(p, "\n"))
        for k in ("rx_bytes", "rx_packets", "multicast", "rx_dropped", "rx_errors", "tx_bytes", "tx_packets", "tx_dropped", "tx_errors"):
            w(d / "statistics" / k, f"{p * 100}\n")
        if p > 1:
            w(d / "brport/state", "3\n" if up else "0\n")
    w(r / "sys/class/net/br0/bridge/priority", "32768\n")
    for chip in range(1, 7):
        d = r / f"sys/bus/i2c/drivers/bcm59111/5-00{0x27 + chip:02x}"
        w(d / "hwmon/hwmon0/temp1_label", f"PoE-{chip:02d}\n")
        for n in range(1, 5):
            w(d / f"port{n}_enable", "1\n")
            w(d / f"port{n}_status", "delivering class 4 voltage_uV 53000000 power_mW 6400 reserved_mW 30000\n"
              if (chip, n) == (1, 1) else "searching class 0 voltage_uV 0 power_mW 0 reserved_mW 0\n")
    w(r / "sys/class/hwmon/hwmon0/name", "lm75b\n"), w(r / "sys/class/hwmon/hwmon0/temp1_input", "41500\n")
    w(r / "sys/class/hwmon/hwmon1/name", "lm75b\n"), w(r / "sys/class/hwmon/hwmon1/temp1_input", "39000\n")
    w(r / "sys/class/hwmon/hwmon2/name", "bcm59111\n"), w(r / "sys/class/hwmon/hwmon2/temp1_input", "90000\n")
    w(r / "sys/bus/spi/drivers/us48_fan/spi1.0/wire_level", "1\n")
    w(r / "proc/uptime", "12345.67 100.00\n"), w(r / "proc/loadavg", "0.42 0.30 0.20 1/50 123\n")
    w(r / "proc/sys/kernel/hostname", "us24\n"), w(r / "proc/sys/kernel/osrelease", "7.4.0-rc6-norm+\n")
    w(r / "proc/meminfo", "MemTotal: 250000 kB\nMemFree: 1000 kB\nMemAvailable: 150000 kB\nBuffers: 2000 kB\n")
    w(t / "applied.cfg", "switch.port.3.poe=shutdown\nswitch.port.5.autoneg=disabled\nswitch.port.5.speed=100\nswitch.port.7.name=Cam\n")
    shim = t / "bin"
    w(shim / "ip", "#!/bin/sh\ncase $* in\n*route*) echo 'default via 192.168.1.1 dev br0 metric 5' ;;\n"
      "'neigh show 192.168.1.1 dev br0') echo '192.168.1.1 lladdr 74:83:c2:00:00:01 REACHABLE' ;;\n"
      "*addr*) echo '3: br0    inet 192.168.1.20/24 brd 192.168.1.255 scope global br0' ;;\nesac\n")
    w(shim / "bridge", "#!/bin/sh\n[ \"$*\" = 'fdb show br br0' ] && printf '%s\\n' '33:33:00:00:00:01 dev br0 self permanent' "
      "'74:83:c2:00:00:01 dev ge5 vlan 1 extern_learn master br0 offload'\n")
    w(shim / "lldpcli", "#!/bin/sh\ncat <<'E'\nlldp.ge5.via=LLDP\nlldp.ge5.rid=1\nlldp.ge5.chassis.mac=74:83:c2:00:00:01\n"
      "lldp.ge5.chassis.name=gw\nlldp.ge5.chassis.mgmt-ip=192.168.1.1\nlldp.ge5.port.ifname=eth1\nlldp.ge5.port.descr=LAN\n"
      "lldp.ge5.via=LLDP\nlldp.ge5.chassis.local=ph\"one\nlldp.ge5.port.mac=00:11:22:33:44:55\nlldp.br0.via=LLDP\n"
      "lldp.br0.chassis.mac=00:00:00:00:00:09\nE\n")
    w(shim / "ethtool", '#!/bin/sh\n[ "$2" = xe25 ]\n')
    for f in shim.iterdir():
        f.chmod(0o755)

    cmd = ["docker", "run", "--rm", "-v", f"{t}:{t}", "-v", f"{SBIN}:/usr/local/sbin:ro",
           "-e", f"R={r}", "-e", f"EEPROM={t}/eeprom.bin", "-e", f"CFG={t}/applied.cfg",
           "-e", f"PATH={shim}:/usr/local/sbin:/bin:/usr/bin", "busybox:1.37", "inform-status"]
    out = subprocess.run(cmd, capture_output=True, text=True)
    assert out.returncode == 0, out.stderr
    try:
        j = json.loads(out.stdout)
    except ValueError as e:
        raise SystemExit(f"{e}: ...{out.stdout[max(0, e.pos - 150):e.pos + 60]}")

    d = hashlib.sha256(mac + seed).digest()
    exp = dict(mac="02:00:24:25:00:03", serial="020024250003", sysid=0xEB31, model="US24P250", model_display="US-24-250W",
               board_rev=8, bomrev_id="00086308", bomrev="113-02147-08", required_version="4.0.72", manufacturer_id=2,
               hash_id=d[24:32].hex(), ip="192.168.1.20", netmask="255.255.255.0", uptime=12345, hostname="us24",
               kernel_version="7.4.0-rc6-norm+", general_temperature=41, fan_level=1, total_max_power=220, stp_priority=32768)
    for k, v in exp.items():
        assert j[k] == v, (k, j[k], v)
    assert j["switch_caps"]["feature_caps"] == 0 and j["switch_caps"]["vlan_caps"] == 6
    assert not {"default", "state", "locating", "inform_url", "inform_ip", "cfgversion"} & set(j), "informd adds these"
    assert j["sys_stats"]["mem_total"] == 250000 * 1024 and j["sys_stats"]["loadavg_1"] == "0.42"
    pt = {p["port_idx"]: p for p in j["port_table"]}
    assert sorted(pt) == list(range(1, 27))
    p1 = pt[1]
    assert (p1["up"], p1["speed"], p1["full_duplex"], p1["stp_state"], p1["poe_good"], p1["poe_power"], p1["poe_voltage"],
            p1["poe_current"], p1["poe_class"], p1["rx_bytes"]) == (True, 1000, True, "forwarding", True, "6.40", "53.00",
                                                                     "120.75", "Class 4", 100), p1
    assert (pt[2]["enable"], pt[2]["up"], pt[2]["speed"], pt[2]["stp_state"], pt[2]["poe_good"]) == (False, False, 0, "disabled", False)
    assert pt[3]["name"] == 'te"st\\x' and pt[3]["poe_mode"] == "off" and pt[4]["poe_mode"] == "auto"
    assert pt[5]["autoneg"] is False and pt[5]["speed"] == 100 and pt[6]["autoneg"] is True
    assert pt[7]["name"] == "Cam" and pt[8]["name"] == "Port 8"
    assert pt[25]["media"] == "SFP" and pt[25]["sfp_found"] is True and pt[26]["sfp_found"] is False and not pt[25]["port_poe"]
    assert all(pt[p]["port_poe"] for p in range(1, 25))
    assert [p for p in pt if pt[p]["is_uplink"]] == [5], "gateway MAC is in the FDB on ge5"
    assert j["lldp_table"] == [
        dict(local_port_idx=5, local_port_name="Port 5", chassis_id="74:83:c2:00:00:01", port_id="eth1", is_wired=True),
        dict(local_port_idx=5, local_port_name="Port 5", chassis_id='ph"one', port_id="00:11:22:33:44:55", is_wired=True)], j["lldp_table"]
    assert j["version"] == "7.6.11.17272", j["version"]
    # the controller's target version learned by informd (fw-version), then a newer build in the update feed: the suffix
    # makes the version differ from the target, so the controller offers its ordinary "Update"
    w(r / "proc/mounts", "/dev/mtdblock6 /config jffs2 rw 0 0\n")
    w(r / "config/fw-version", "7.6.99.18000\n")
    w(r / "etc/fw-build", "2612151000\n")
    ver = lambda: json.loads(subprocess.run(cmd, capture_output=True, text=True).stdout)["version"]
    assert ver() == "7.6.99.18000"
    w(r / "run/fw-available", "2612151200\n")
    assert ver() == "7.6.99.18000-open.2612151000"
    print(f"inform_status_test: ok ({len(out.stdout)} bytes)")


if __name__ == "__main__":
    main()
