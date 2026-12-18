#!/usr/bin/env python3
"""Offline test of mainline/rootfs/overlay/usr/sbin/inform-status (no switch needed).

Builds a fake root (sysfs netdevs, bcm59111 chips, LM75 hwmon, us48_fan, /proc), a synthetic EEPROM image and shims for
ip/ethtool/bridge/lldpcli, runs inform-status with R=<root> in the busybox:1.37 image (the rootfs busybox) and checks the JSON.

  python3 scripts/inform_status_test.py
"""
import hashlib, json, pathlib, struct, subprocess, tempfile

SBIN = pathlib.Path(__file__).resolve().parent.parent / "mainline/rootfs/overlay/usr/sbin"
# ethtool -m of an SFF-8472 module with diagnostics (ethtool 7.2 sff-common layout, shortened)
SFP = """\tIdentifier                                : 0x03 (SFP)
\tTransceiver type                          : Ethernet: 1000BASE-SX
\tTransceiver type                          : FC: Multimode, 50um (M5)
\tVendor name                               : FS
\tVendor PN                                 : SFP1G-SX-85
\tVendor rev                                : A
\tVendor SN                                 : F2030013456
\tLaser bias current                        : 6.214 mA
\tLaser output power                        : 0.5823 mW / -2.35 dBm
\tReceiver signal OMA power                  : 0.0000 mW / -inf dBm
\tModule temperature                        : 34.25 degrees C / 93.65 degrees F
\tModule voltage                            : 3.2950 V
"""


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
        up = p in (1, 5, 11, 12, 25)
        w(d / "flags", "0x1003\n" if p != 2 else "0x1002\n")
        w(d / "carrier", f"{int(up)}\n")
        w(d / "speed", {1: "1000\n", 5: "100\n", 11: "1000\n", 12: "1000\n", 25: "1000\n"}.get(p, "-1\n"))
        w(d / "duplex", "full\n" if up else "unknown\n")
        w(d / "ifalias", {1: "Port 1\n", 3: 'te"st\\x\n'}.get(p, "\n"))
        for k in ("rx_bytes", "rx_packets", "multicast", "rx_dropped", "rx_errors", "tx_bytes", "tx_packets", "tx_dropped", "tx_errors"):
            w(d / "statistics" / k, f"{p * 100}\n")
        if p > 1 and p not in (11, 12):  # 11 and 12: bond lag1 is their bridge port
            w(d / "brport/state", "3\n" if up else "4\n" if p == 6 else "0\n")
            w(d / "brport/path_cost", "4\n")
    w(r / "sys/class/net/ge7/mtu", "9194\n")  # jumbo frames on (cfg-apply)
    # link aggregation: bond lag1 = ports 11 + 12, LACP distributing on 11 only (actor state 0x3f / 0x47)
    w(r / "sys/class/net/lag1/bonding/slaves", "ge12 ge11\n"), w(r / "sys/class/net/lag1/brport/state", "3\n")
    w(r / "sys/class/net/ge11/bonding_slave/ad_actor_oper_port_state", "63\n")
    w(r / "sys/class/net/ge12/bonding_slave/ad_actor_oper_port_state", "71\n")
    for p in (11, 12):
        (r / f"sys/class/net/ge{p}/master").symlink_to("../lag1")
    w(r / "run/errdisable/9", "loop: own keepalive from port 9\n")  # loopd took the port down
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
    (r / "tmp").mkdir(parents=True)
    w(r / "proc/uptime", "12345.67 100.00\n"), w(r / "proc/loadavg", "0.42 0.30 0.20 1/50 123\n")
    w(r / "proc/sys/kernel/hostname", "us24\n"), w(r / "proc/sys/kernel/osrelease", "7.4.0-rc6-norm+\n")
    w(r / "proc/meminfo", "MemTotal: 250000 kB\nMemFree: 1000 kB\nMemAvailable: 150000 kB\nBuffers: 2000 kB\n")
    w(t / "applied.cfg", "switch.port.3.poe=shutdown\nswitch.port.5.autoneg=disabled\nswitch.port.5.speed=100\nswitch.port.7.name=Cam\n"
      "switch.port.5.flowctrl=enabled\n")
    shim = t / "bin"
    w(shim / "ip", "#!/bin/sh\ncase $* in\n*route*) echo 'default via 192.168.1.1 dev br0 metric 5' ;;\n"
      "'neigh show 192.168.1.1 dev br0') echo '192.168.1.1 lladdr 74:83:c2:00:00:01 REACHABLE' ;;\n"
      "*addr*) echo '3: br0    inet 192.168.1.20/24 brd 192.168.1.255 scope global br0' ;;\nesac\n")
    # iproute2 order: mac, dev, vlan, used/updated (-s), flags, master, state. Only learned/static entries on front ports count.
    w(shim / "bridge", "#!/bin/sh\n[ \"$*\" = '-s fdb show' ] && printf '%s\\n' '33:33:00:00:00:01 dev br0 self permanent' "
      "'74:83:c2:00:00:01 dev ge5 vlan 1 used 12/30 extern_learn master br0 offload' "
      "'02:75:73:34:38:05 dev ge5 used 0/0 master br0 permanent' '01:00:5e:00:00:fb dev ge5 used 3/3 master br0 ' "
      "'aa:bb:cc:00:00:09 dev ge7 self ' 'aa:bb:cc:00:00:07 dev ge7 used 0/0 master br0 static' "
      "'aa:bb:cc:00:00:08 dev ge7 vlan 20 used 250/300 extern_learn master br0 offload' "
      "'aa:bb:cc:00:00:0a dev br0 used 1/1 master br0 ' 'aa:bb:cc:00:00:0b dev lag1 vlan 1 used 5/9 master br0 '\n")
    w(shim / "lldpcli", "#!/bin/sh\ncat <<'E'\nlldp.ge5.via=LLDP\nlldp.ge5.rid=1\nlldp.ge5.chassis.mac=74:83:c2:00:00:01\n"
      "lldp.ge5.chassis.name=gw\nlldp.ge5.chassis.mgmt-ip=192.168.1.1\nlldp.ge5.port.ifname=eth1\nlldp.ge5.port.descr=LAN\n"
      "lldp.ge5.via=LLDP\nlldp.ge5.chassis.local=ph\"one\nlldp.ge5.port.mac=00:11:22:33:44:55\nlldp.br0.via=LLDP\n"
      "lldp.br0.chassis.mac=00:00:00:00:00:09\nE\n")
    w(shim / "ethtool", '#!/bin/sh\ncase $1:$2 in\n-S:ge1) printf "NIC statistics:\\n     rx_multicast: 9\\n     rx_broadcast: 11\\n'
      '     tx_multicast: 22\\n     tx_broadcast: 33\\n     cpu_tx_broadcast: 99\\n" ;;\n-S:*) echo "NIC statistics:" ;;\n'
      '-m:xe25) cat <<"E"\n' + SFP + 'E\n;;\n-a:ge5) printf "Pause parameters for ge5:\\nAutonegotiate:\\ton\\nRX:\\t\\ton\\nTX:\\t\\ton\\n'
      'RX negotiated: on\\nTX negotiated: off\\n" ;;\n-a:*) echo called >> ' + str(t) + '/ethtool-a ;;\n*) exit 1 ;;\nesac\n')
    w(shim / "awk", '#!/bin/sh\necho x >> ' + str(t) + '/awk-calls\nexec busybox awk "$@"\n')  # counts the forks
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
    # storm control 0x8, LLDP-MED 0x10, STP 0x40, port security 0x200, loop protection (keepalive) 0x100000
    assert j["switch_caps"]["feature_caps"] == 0x1003fe and j["switch_caps"]["vlan_caps"] == 7, j["switch_caps"]
    acl = {k: j["switch_caps"].get(k) for k in ("max_global_acls", "max_custom_ip_acls", "max_custom_mac_acls")}
    assert acl == {"max_global_acls": 2, "max_custom_ip_acls": 6, "max_custom_mac_acls": 6}, j["switch_caps"]
    assert j["switch_caps"]["max_mirror_sessions"] == 1 and j["switch_caps"]["max_aggregate_sessions"] == 26, j["switch_caps"]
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
    # capabilities: only what this firmware does (fw_caps 0x400 = SHA-512 password hashes, 0x2000 = SNMP v1/v2c;
    # poe_caps 3 = 802.3af + 802.3at, no passive 24 V; bit meanings from UniFi Network 10.0.162 core.jar,
    # UnifiFW docs/MCAD_INFORM_PROTOCOL.md 18); informd answers v1 discovery requests
    assert j["fw_caps"] == 0x2400 and j["discovery_response"] is True, hex(j["fw_caps"])
    assert {pt[p]["poe_caps"] for p in range(1, 25)} == {3}
    # mac_table as stock mcad: mac, static, age, vlan only when set; own/permanent, self-only, bridge and multicast entries out
    assert pt[5]["mac_table"] == [dict(mac="74:83:c2:00:00:01", static=False, age=12, vlan=1)], pt[5]["mac_table"]
    assert pt[7]["mac_table"] == [dict(mac="aa:bb:cc:00:00:07", static=True, age=0),
                                  dict(mac="aa:bb:cc:00:00:08", static=False, age=250, vlan=20)], pt[7]["mac_table"]
    assert (pt[5]["mac_table_count"], pt[7]["mac_table_count"], pt[1]["mac_table_count"], pt[1]["mac_table"]) == (1, 2, 0, [])
    assert j["total_mac_in_used"] == 4
    # the bond's lowest port reports the aggregate (stock: aggregate_num_ports, lacp_state), and the bond's clients
    assert (pt[11]["lag_member"], pt[11]["aggregate_num_ports"], pt[12]["lag_member"]) == (True, 2, True), (pt[11], pt[12])
    assert pt[11]["lacp_state"] == [dict(member_port=11, active=True, speed=1000), dict(member_port=12, active=False, speed=1000)]
    assert "aggregate_num_ports" not in pt[12] and "lag_member" not in pt[10]
    assert pt[11]["mac_table"] == [dict(mac="aa:bb:cc:00:00:0b", static=False, age=5, vlan=1)] and pt[12]["mac_table"] == []
    assert (pt[11]["stp_state"], pt[12]["stp_state"]) == ("forwarding", "forwarding"), "the bond's bridge port state"
    # broadcast/multicast from the MAC counters (ethtool -S), the rest from stats64; path cost from the bridge port
    assert (p1["rx_multicast"], p1["rx_broadcast"], p1["tx_multicast"], p1["tx_broadcast"]) == (100, 11, 22, 33), p1
    assert (pt[3]["rx_broadcast"], pt[3]["tx_multicast"], pt[3]["tx_broadcast"]) == (0, 0, 0)
    assert (p1["stp_pathcost"], pt[5]["stp_pathcost"]) == (0, 4)
    assert pt[6]["stp_state"] == "discarding" and j["root_switch"] == "02:00:24:25:00:03"  # kernel BR_STATE_BLOCKING; no mstpd
    # flow control: negotiated pause (ethtool -a) only for ports with it on; jumbo = an MTU above 1500; loopd's err-disable
    assert (pt[5]["flowctrl_rx"], pt[5]["flowctrl_tx"], pt[4]["flowctrl_rx"]) == (True, False, False)
    assert not (t / "ethtool-a").exists(), "ethtool -a only where flow control is on"
    # a fork costs ~15 ms on the switch: an awk per port made a 52-port inform take ~2.5 s
    n = len((t / "awk-calls").read_text().split())
    assert n < 10, f"{n} awk runs: per-port work must not fork"
    assert (pt[7]["jumbo"], pt[8]["jumbo"]) == (True, False)
    assert (pt[9]["error_disabled"], pt[9]["enable"], pt[10]["error_disabled"]) == (True, True, False)
    assert j["poe_power_used"] == "6.40"
    # SFP module data as stock: strings; DDM values only when the module has them (temperature/voltage/current
    # "%d.%03d", power in dBm "%.2f" as the UI labels it; no light = -40.00)
    sfp = {k: v for k, v in pt[25].items() if k.startswith("sfp_")}
    assert sfp == dict(sfp_found=True, sfp_vendor="FS", sfp_part="SFP1G-SX-85", sfp_serial="F2030013456", sfp_rev="A",
                       sfp_compliance="1000BASE-SX", sfp_temperature="34.250", sfp_voltage="3.295", sfp_current="6.214",
                       sfp_txpower="-2.35", sfp_rxpower="-40.00"), sfp
    assert [k for k in pt[26] if k.startswith("sfp_")] == ["sfp_found"]
    assert j["lldp_table"] == [
        dict(local_port_idx=5, local_port_name="Port 5", chassis_id="74:83:c2:00:00:01", port_id="eth1", is_wired=True),
        dict(local_port_idx=5, local_port_name="Port 5", chassis_id='ph"one', port_id="00:11:22:33:44:55", is_wired=True)], j["lldp_table"]
    assert j["version"] == "7.6.11.17272", j["version"]
    # with mstpd (RSTP): bridge priority, root bridge and the port path costs from mstpctl
    w(shim / "mstpctl", "#!/bin/sh\ncase $* in\n'-f json showbridge br0') echo '{\"bridge\":\"br0\",\"enabled\":\"yes\","
      "\"bridge-id\":\"1.000.02:00:24:25:00:03\",\"designated-root\":\"0.000.74:83:C2:00:00:01\",\"root-port\":\"ge5 (#5)\"}' ;;\n"
      "'-f json showportdetail br0') echo '[{\"port\":\"ge5\",\"bridge\":\"br0\",\"state\":\"forwarding\","
      "\"external-port-cost\":\"200000\"},{\"port\":\"ge6\",\"state\":\"discarding\",\"external-port-cost\":\"20000\"}]' ;;\n"
      "*) exit 1 ;;\nesac\n")
    (shim / "mstpctl").chmod(0o755)
    j2 = json.loads(subprocess.run(cmd, capture_output=True, text=True).stdout)
    pt2 = {p["port_idx"]: p for p in j2["port_table"]}
    assert (j2["stp_priority"], j2["root_switch"]) == (4096, "74:83:c2:00:00:01"), (j2["stp_priority"], j2["root_switch"])
    # a port without link has cost 0, as stock (mstpd gives it the cost of an unknown speed)
    assert (pt2[5]["stp_pathcost"], pt2[6]["stp_pathcost"], pt2[7]["stp_pathcost"]) == (200000, 0, 0)
    # this switch is the root: br0's own MAC is a port MAC, the controller knows the device by its board MAC
    s2 = (shim / "mstpctl").read_text().replace("0.000.74:83:C2:00:00:01", "8.000.02:75:73:34:38:02").replace(
        "1.000.02:00:24:25:00:03", "8.000.02:75:73:34:38:02")
    w(shim / "mstpctl", s2)
    j3 = json.loads(subprocess.run(cmd, capture_output=True, text=True).stdout)
    assert (j3["stp_priority"], j3["root_switch"]) == (32768, "02:00:24:25:00:03"), (j3["stp_priority"], j3["root_switch"])
    (shim / "mstpctl").unlink()
    # the controller's target version learned by informd (fw-version), then a newer build in the update feed: the suffix
    # makes the version differ from the target, so the controller offers its ordinary "Update"
    w(r / "proc/mounts", "/dev/mtdblock6 /config jffs2 rw 0 0\n")
    w(r / "config/fw-version", "7.6.99.18000\n")
    w(r / "etc/fw-build", "2612151000\n")
    ver = lambda: json.loads(subprocess.run(cmd, capture_output=True, text=True).stdout)["version"]
    assert ver() == "7.6.99.18000"
    w(r / "run/fw-available", "2612151200\n")
    assert ver() == "7.6.99.18000-open.2612151000"
    # identity for informd's UDP 10001 discovery: cheap (no port scan), same version as the inform
    idt = subprocess.run(cmd + ["ident"], capture_output=True, text=True)
    assert idt.returncode == 0 and idt.stdout == ("mac=02:00:24:25:00:03\nsysid=0xeb31\nmodel=US24P250\nversion=7.6.99.18000-open.2612151000\n"
                                                  f"hash_id={d[24:32].hex()}\nrequired_version=4.0.72\n"), (idt.stdout, idt.stderr)
    # clear-counters (inform-cmd -> inform-status clear [N]): a base per port under /tmp, subtracted from then on; a counter
    # below its base (MAC re-init) is reported raw; the controller clears its own history at the same time
    run = lambda *a: subprocess.run(cmd + list(a), capture_output=True, text=True)
    st = lambda: {p["port_idx"]: p for p in json.loads(run().stdout)["port_table"]}
    c = run("clear", "1")
    assert c.returncode == 0 and c.stdout == "", (c.returncode, c.stdout[:200], c.stderr)
    pt = st()
    assert (pt[1]["rx_bytes"], pt[1]["tx_packets"], pt[1]["rx_broadcast"], pt[1]["tx_multicast"], pt[3]["rx_bytes"]) == (0, 0, 0, 0, 300)
    w(r / "sys/class/net/ge1/statistics/rx_bytes", "150\n")
    assert st()[1]["rx_bytes"] == 50
    w(r / "sys/class/net/ge1/statistics/rx_bytes", "7\n")
    assert st()[1]["rx_bytes"] == 7, "below the base: the counter was reset, reported raw"
    assert run("clear").returncode == 0
    pt = st()
    left = {n: (pt[n]["rx_bytes"], pt[n]["tx_errors"], pt[n]["tx_broadcast"]) for n in pt}
    assert set(left.values()) == {(0, 0, 0)}, {n: v for n, v in left.items() if v != (0, 0, 0)}
    assert run("clear", "x").returncode != 0 and run("clear", "0").returncode != 0
    print(f"inform_status_test: ok ({len(out.stdout)} bytes)")


if __name__ == "__main__":
    main()
