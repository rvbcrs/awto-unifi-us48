#!/usr/bin/env python3
"""Offline checks for the diagnose tool (diag_checks, diag_parse, diag_run, diagnose): parsers against real console
output, verdicts, the forbidden-command filter, the runner on a scripted console, the local web server. No switch, no
serial port.  python3 scripts/diagnose_test.py"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from diag_checks import MODELS, PARTS, Check, build_report, forbidden, part_status, port_status, worst  # noqa: E402

assert worst([]) == "skip" and worst(["skip"]) == "skip" and worst(["pass", "skip"]) == "pass"
assert worst(["pass", "warn"]) == "warn" and worst(["warn", "fail", "pass"]) == "fail"
cs = [Check("a", "unit1", "fail", "x"), Check("b", "unit1", "pass", "y"), Check("c", "ports", "pass", "z", port="ge3")]
assert part_status(cs, "unit1") == "fail" and part_status(cs, "poe") == "skip" and port_status(cs, "ge3") == "pass"
assert MODELS["eb62"].ports[0] == "ge1" and MODELS["eb62"].ports[-1] == "ge48" and MODELS["eb31"].sfp == ("xe25", "xe26")
assert [p for p, _ in PARTS][:3] == ["start", "ddr", "flash"] and len(PARTS) == 12
for bad in ("sf write 0x2000000 0xe0000 0x10", "sf erase 0xed0000 0x10000", "saveenv", "go ${ubntaddr} uclearcfg",
            "reset", "mw 0x18000000 1", "flashcp x /dev/mtd3", "echo 1 > /dev/mtd3", "dd if=/x of=/dev/mtd4",
            "fw-update poll", "mount -t jffs2 /dev/mtd6 /config",
            "echo '0 wreg 16 0x2031800 1 0' > /sys/module/us48_cmic/parameters/schan",
            'S=/sys/module/us48_cmic/parameters/schan; echo "0 wmem 16 0x0 1 0" > $S',
            "cat /x; flash_eraseall -j /dev/mtd6"):
    assert forbidden(bad), bad
for ok in ("version", "printenv", "sf probe", "sf read 0x2000000 0x1ff0000 0x20", "md.b 0x2000000 0x20",
           "crc32 0x1000000 0x400", "mtest 0x3000000 0x3100000", "loady 0x1000000 460800", "bootm 0x1000000",
           "us48-selftest || :", "dmesg", "echo '0 rreg 16 0x02031800 1' > /sys/module/us48_cmic/parameters/schan",
           "echo timer > /sys/class/leds/ge1:green:lan/trigger", "echo 3 > /sys/module/us48_fan/parameters/level", "reboot"):
    assert forbidden(ok) is None, ok
r = build_report({"model": "US-24", "sysid": "eb31"}, cs, "log", {"version": "1"})
assert [p["id"] for p in r["parts"]][:2] == ["start", "ddr"] and r["ports"]["ge3"] == "pass" and r["ports"]["xe26"] == "skip"
print("ok checks")

from diag_parse import eeprom_checks, mtest_check, sf_probe_check, uboot_boot_checks  # noqa: E402
T = Path(__file__).resolve().parent / "testdata/diag"
warm = {c.id: c for c in uboot_boot_checks((T / "uboot-1.1.6.122-warm.txt").read_text(), MODELS["eb62"])}
assert warm["uboot-version"].status == "pass" and warm["shmoo"].status == "pass" and warm["dram-size"].status == "pass"
assert warm["pcie-uboot"].status == "pass" and warm["arm-clk"].status == "pass" and warm["ddr-type"].status == "pass"
assert warm["uboot-memtest"].status == "pass" and warm["dev-sku"].status == "pass"
cold = {c.id: c for c in uboot_boot_checks((T / "uboot-1.1.4.115-cold.txt").read_text(), MODELS["eb62"])}
assert cold["pcie-uboot"].status == "fail" and cold["uboot-version"].status == "pass"
assert "pcie-uboot" not in {c.id for c in uboot_boot_checks((T / "uboot-1.1.4.115-cold.txt").read_text(), MODELS["eb31"])}
assert {c.id: c.status for c in uboot_boot_checks("U-Boot usw-v1.1.9.1\nDRAM:  128 MiB\n", None)}["dram-size"] == "fail"
e = bytes.fromhex("020000000001020000000002eb620777") + bytes.fromhex("00086207")
sysid, mac, ecs = eeprom_checks(e)
assert sysid == "eb62" and mac == "02:00:00:00:00:01" and all(c.status == "pass" for c in ecs)
sysid, _, ecs = eeprom_checks(bytes.fromhex("020000000001020000000002eb300777") + b"\0" * 4)
assert sysid == "eb30" and {c.id: c.status for c in ecs}["eeprom-sysid"] == "warn"
assert {c.id: c.status for c in eeprom_checks(b"\xff" * 20)[2]} == {"eeprom-vendor": "fail", "eeprom-mac": "fail",
                                                                     "eeprom-sysid": "warn"}
assert sf_probe_check("").status == "pass" and sf_probe_check("Failed to initialize SPI flash at 0:0\n").status == "fail"
assert mtest_check("Pattern 00000000  Writing...  Reading...\n").status == "pass"
assert mtest_check("Mem error @ 0x03000010: found 00000000, expected 00000001\n").status == "fail"
print("ok uboot parsers")

from diag_parse import (CMD_DMESG, CMD_HWMON, CMD_MEMTESTER, CMD_PORTS, CMD_REGS, CMD_SELFTEST, CMD_SER,  # noqa: E402
                        dmesg_checks, hwmon_checks, memtester_check, port_checks, reg_checks, selftest_checks, ser_check)
st = {c.id: c for c in selftest_checks("PASS cpu 1 core\nWARN clock ~400 MHz (BogoMIPS 400): stock U-Boot clock, awto-uboot sets 1000\n"
                                       "FAIL pcie unit 1 endpoint 14e4:8346 not enumerated\nPASS unit0-ge1 copper_ready 1\n"
                                       "FAIL summary 1 FAIL\n")}
assert st["selftest-clock"].status == "pass" and st["selftest-pcie"].part == "unit1" and st["selftest-pcie"].status == "fail"
assert st["selftest-unit0-ge1"].port == "ge1" and "selftest-summary" not in st
rg = {c.id: c for c in reg_checks("ok 0 rreg 16 0x02031800 ack 30e00200 : 0f00001e\nok 0 rreg 16 0x02044c00 ack 30e00200 : 80000000\n"
                                  "ok 0 rreg 16 0x02079a00 ack 30e00200 : 00000060\n")}
assert rg["pll-qgphy"].status == "pass" and rg["pll-xg"].status == "pass"
assert {c.id: c.status for c in reg_checks("ok 0 rreg 16 0x02031800 ack 30e00200 : 0f000000\n")}["pll-qgphy"] == "fail"  # board 5
pc = {c.id: c for c in port_checks("ge1 1 1 up\nge2 1 1 down\nge3 0 1 down\nxe51 - - down\n", MODELS["eb62"])}
assert pc["port-ge1"].status == "pass" and pc["port-ge3"].status == "fail" and pc["port-ge25"].status == "fail"
assert pc["port-xe51"].status == "pass" and pc["port-xe49"].status == "fail" and pc["traffic-ge1"].status == "skip"
hw = {c.id: c for c in hwmon_checks("lm75b 31000\n" + "bcm59111 45000\n" * 6, MODELS["eb62"])}
assert hw["poe-chips"].status == "fail" and "6" in hw["poe-chips"].text and hw["poe-temp"].status == "pass"
assert memtester_check("rc=0\nDone.\n").status == "pass" and memtester_check("rc=2\n  Stuck Address : FAILURE\n").status == "fail"
dm = dmesg_checks("[ 4.2] us48_cmic: unit 1: Failed port probe: Operation timed out\n[ 1.0] all fine\n")
assert len(dm) == 1 and dm[0].part == "unit1" and dm[0].status == "warn"
assert ser_check("0/0\n").status == "pass" and ser_check("0/3\n").status == "warn" and ser_check("").status == "skip"
for c in (CMD_SELFTEST, CMD_REGS, CMD_PORTS, CMD_HWMON, CMD_MEMTESTER, CMD_DMESG, CMD_SER):
    assert forbidden(c) is None, c
st2 = {c.id: c for c in selftest_checks("PASS sfp-driver 4 sockets bound\nFAIL sfp-xe49 netdev missing\n")}  # 48-1, 2026-12-19
assert st2["selftest-sfp-driver"].part == "sfp" and st2["selftest-sfp-driver"].port is None and st2["selftest-sfp-xe49"].port == "xe49"
assert ser_check("off\n").status == "skip" and "uit" in ser_check("off\n").text  # ser_detect=0 on 48-1
print("ok linux parsers")
