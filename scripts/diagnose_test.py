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
