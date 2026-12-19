#!/usr/bin/env python3
"""Offline checks for the diagnose tool (diag_checks, diag_parse, diag_run, diagnose): parsers against real console
output, verdicts, the forbidden-command filter, the runner on a scripted console, the local web server. No switch, no
serial port.  python3 scripts/diagnose_test.py"""
import sys
import time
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
assert pc["port-xe51"].status == "pass" and pc["port-xe49"].status == "fail" and "traffic-ge1" not in pc  # the runner tests traffic
hw = {c.id: c for c in hwmon_checks("lm75b 31000\n" + "bcm59111 45000\n" * 6, MODELS["eb62"])}
assert hw["poe-chips"].status == "fail" and "6" in hw["poe-chips"].text and hw["poe-temp"].status == "pass"
assert memtester_check("rc=0\nDone.\n").status == "pass" and memtester_check("rc=2\n  Stuck Address : FAILURE\n").status == "fail"
# memtester's exit bits: 1 could not start (no memory locked), 2 address lines, 4 other tests; 126/127 from the shell
assert [memtester_check(f"rc={n}\n").status for n in (127, 126, 1, 4, 6)] == ["skip", "skip", "warn", "fail", "fail"]
dm = dmesg_checks("[ 4.2] us48_cmic: unit 1: Failed port probe: Operation timed out\n[ 1.0] all fine\n")
assert len(dm) == 1 and dm[0].part == "unit1" and dm[0].status == "warn"
assert dmesg_checks("[ 0.0] OF: reserved mem: 0x6e000000..0x6e0fefff (1020 KiB) nomap non-reusable ramoops@6e000000\n"
                    "[ 3.4] pstore: Registered ramoops as persistent store backend\n") == []  # 48-1, 2026-12-19
assert len(dmesg_checks("[ 9.1] Internal error: Oops: 17 [#1] ARM\n")) == 1
assert ser_check("0/0\n").status == "pass" and ser_check("0/3\n").status == "warn" and ser_check("").status == "skip"
for c in (CMD_SELFTEST, CMD_REGS, CMD_PORTS, CMD_HWMON, CMD_MEMTESTER, CMD_DMESG, CMD_SER):
    assert forbidden(c) is None, c
st2 = {c.id: c for c in selftest_checks("PASS sfp-driver 4 sockets bound\nFAIL sfp-xe49 netdev missing\n")}  # 48-1, 2026-12-19
assert st2["selftest-sfp-driver"].part == "sfp" and st2["selftest-sfp-driver"].port is None and st2["selftest-sfp-xe49"].port == "xe49"
assert ser_check("off\n").status == "skip" and "uit" in ser_check("off\n").text  # ser_detect=0 on 48-1
assert ser_check("off\nkernel bad_magic=ab1814d0\n").status == "skip"  # console noise (48-1, 2026-12-19) is no SER count
assert ser_check("0/0\nus48-health up=121.93 boot=8 rst=0x00000002(soft)\n").status == "pass"
from diag_parse import fan_level, led_state  # noqa: E402
assert led_state("us48-health up=13.25 rst=0x00000002(soft)\nhw\n") == "hw" and led_state("x (y)\n") == ""
assert fan_level("kernel bad_magic=ab1814d0\n0\n") == "0" and fan_level("") == ""
print("ok linux parsers")

# ---- runner (task 4): the real Console on a scripted serial port --------------------------------------------------
import re  # noqa: E402
import struct  # noqa: E402
import tempfile  # noqa: E402
import zlib  # noqa: E402

from diag_run import Runner, Stop, check_diag_image  # noqa: E402
from install_from_stock import Refused  # noqa: E402
from install_serial import Console  # noqa: E402


def uimg(name: str, data: bytes = b"\0" * 100) -> bytes:
    h = bytearray(struct.pack(">7I", 0x27051956, 0, 0, len(data), 0, 0, zlib.crc32(data)) + b"\0" * 4 + name.encode().ljust(32, b"\0"))
    h[4:8] = struct.pack(">I", zlib.crc32(bytes(h)))
    return bytes(h) + data


EEPROM48 = bytes.fromhex("020000000001020000000002eb620777") + bytes.fromhex("00086207") + b"\xff" * 12
LINUX = {"cat /etc/fw-build": "2612190100\n", CMD_DMESG: "[ 4.2] us48_cmic: unit 1: Failed port probe: Operation timed out\n",
         CMD_SELFTEST: "PASS cpu 1 core\nPASS pcie unit 1 5.0 GT/s PCIe x1\nFAIL sfp-xe49 netdev missing\nFAIL summary 1 FAIL\n",
         CMD_REGS: "ok 0 rreg 16 0x02031800 ack 30e00200 : 0f00001e\nok 0 rreg 16 0x02044c00 ack 30e00200 : 80000000\n"
                   "ok 0 rreg 16 0x02079a00 ack 30e00200 : 00000060\n",
         CMD_SER: "off\n", CMD_PORTS: "".join(f"ge{i} 1 1 down\n" for i in range(1, 25)) + "xe51 - - down\nxe52 - - down\n",
         CMD_HWMON: "lm75b 31000\n" + "bcm59111 45000\n" * 12, CMD_MEMTESTER: "rc=0\nDone.\n"}


class ScriptSerial:
    """serial stand-in: U-Boot and the shell as the real ones answer; every line sent is recorded"""
    def __init__(self, boot: bytes = b"", at_prompt=False, eeprom=EEPROM48, slots=None, linux=LINUX, die_after=None, noise="", mtest=None):
        self.out, self.buf, self.sent, self.at_prompt = bytearray(boot), b"", [], at_prompt
        self.eeprom, self.linux, self.baudrate, self.timeout, self.reads, self.die_after = eeprom, linux, 115200, 0.2, 0, die_after
        self.slots = slots or {0xE0000: uimg("US-48 2612181913 7.4.0-rc6-norm")[:64], 0x7E0000: uimg("US-48 2612181913 7.4.0-rc6-norm")[:64],
                               0xFE0000: uimg("Ubiquiti 7.6.11.17272")[:64]}
        self.last_read, self.later, self.noise, self.mtest = None, [], noise, mtest  # noise: lines another process writes to /dev/console

    def read(self, n):
        self.reads += 1
        while self.later and self.later[0][0] <= time.time():
            self.out += self.later.pop(0)[1]
        if self.die_after is not None and self.reads > self.die_after:
            raise OSError(6, "Device not configured")
        d = bytes(self.out[:n])
        del self.out[:n]
        if not d:
            time.sleep(0.002)
        return d

    def send_break(self, t):
        self.sent.append("<BREAK>")

    def md(self, data):
        return "".join(f"{0x2000000 + i:08x}: " + " ".join(f"{b:02x}" for b in data[i:i + 16]) + "    ....\r\n"
                       for i in range(0, len(data), 16))

    def write(self, b):
        if b == b"\x03":
            self.sent.append("<CTRL-C>")
            self.out += b"\r\nu-boot> "
            return
        self.buf += b
        while (m := re.search(rb"[\r\n]", self.buf)):
            line, self.buf = self.buf[:m.start()].decode(), self.buf[m.end():]
            self.sent.append(line)
            self.answer(line)

    def answer(self, line):
        if line.startswith('echo "__B""EGIN__"; '):
            cmd = line[len('echo "__B""EGIN__"; '):].rsplit('; echo "__E""ND__ $?"', 1)[0]
            v = self.linux.get(cmd, "")
            if v is None:  # the console hangs on this command
                return
            if isinstance(v, bytes):  # raw console bytes without an end marker, e.g. a restart in the middle
                self.out += f"{line}\r\n".encode() + v
                return
            out, rc, *delay = v if isinstance(v, tuple) else (v, 0)  # (out, rc, seconds before the shell answers)
            reply = f"{line}\r\n__BEGIN__\r\n{self.noise}{out}{self.noise}__END__ {rc}\r\n# ".encode()
            if delay:
                self.later.append((time.time() + delay[0], reply))
            else:
                self.out += reply
            return
        if line.strip() == "" and line and not self.at_prompt:
            self.at_prompt = True  # the keys that stop the autoboot
        if not self.at_prompt:
            return
        out = ""
        if line.startswith("sf read"):
            self.last_read = int(line.split()[3], 16)
        elif line.startswith("md.b"):
            n = int(line.split()[2], 16)
            out = self.md(self.eeprom[:n] if self.last_read == 0x1FF0000 else self.slots.get(self.last_read, b"\xff" * 64)[:n])
        elif line == "version":
            out = "\r\nU-Boot usw-v1.1.6.122-gd2310f3e (Jun 03 2026 - 00:30:39)\r\n"
        elif line == "printenv":
            out = "bootcmd=sf probe; run bttry; run bta; run ubntappinit ubntboot\r\nforce_bootsel=1\r\n"
        elif line.startswith("mtest"):
            self.out += f"{line}\r\n".encode() + (self.mtest or b"Pattern 00000000  Writing...  Reading...\r\n")
            return
        elif line.startswith("bootm"):
            self.at_prompt = False
            self.out += b"## Booting kernel ...\r\nStarting kernel ...\r\nPlease press Enter to activate this console. \r\n"
            return
        self.out += f"{line}\r\n{out}u-boot> ".encode()


def runner(ser, images=(), answers=None, reboot=False):
    con = Console.__new__(Console)
    con.s, con.log = ser, tempfile.NamedTemporaryFile(prefix="diag-test-")
    con.loady = lambda data, baud: ser.sent.append(f"<LOADY {len(data)} {baud}>")
    ev = []
    r = Runner(con, ev.append, lambda i, q, ch: (answers or {}).get(i, "ja"), list(images), reboot)
    r.silence_s, r.boot_s, r.probe_s, r.mtest_s, r.cmd_timeout, r.loop_s = 0.3, 0.6, 0.05, 0.05, 1, 3
    r.gap_s = 0.1
    return r, ev


WARM = (T / "uboot-1.1.6.122-warm.txt").read_bytes().replace(b"\n", b"\r\n")
IMG48, IMG24 = uimg("US-48 2612190100 7.4.0-rc6-dbg"), uimg("US-24 2612190100 7.4.0-rc6-dbg")

r, ev = runner(ScriptSerial())  # silence: a board that stops before U-Boot
r.run()
assert {c.id: c.status for c in r.checks}["console-silent"] == "fail" and any(e["type"] == "stop" for e in ev)
assert [s for s in r.con.s.sent if s] == [], r.con.s.sent  # nothing but the probe Enter

r, ev = runner(ScriptSerial(b"\r\nUS48 login: "))  # a running switch answers the probe, the owner never cycles the power
r.run()
assert "console-silent" not in {c.id for c in r.checks} and "stroomcyclus" in next(e["text"] for e in ev if e["type"] == "stop")

ser = ScriptSerial(b"\r\nUS48 login: ")  # stock chatter after the notice, the power cycle comes later than boot_s after it
ser.later = [(time.time() + 0.15, b"br0: port 1(eth0) entered forwarding state\r\n"), (time.time() + 0.9, WARM)]
r, ev = runner(ser, [IMG48])
r.silence_s = 1.5
r.run()
assert {c.id: c.status for c in r.checks}["console"] == "pass", [c.id for c in r.checks]

r, ev = runner(ScriptSerial(at_prompt=True), [IMG48])  # already at the U-Boot prompt
r.run()
cid = {c.id: c.status for c in r.checks}
assert cid["console"] == "skip" and "sf probe" in r.con.s.sent and cid["eeprom-sysid"] == "pass"

e30 = EEPROM48[:12] + bytes.fromhex("eb30") + EEPROM48[14:]
r, ev = runner(ScriptSerial(WARM, eeprom=e30), [IMG48], {"model": "US-24-G1"})
r.run()
assert any(e == {"type": "level", "level": 2, "state": "skip"} for e in ev) and not any(s.startswith("<LOADY") for s in r.con.s.sent)
assert any(e["type"] == "ask" and e["id"] == "model" for e in ev)
cid = {c.id: c.status for c in r.checks}  # spec §5.2: an unknown model stops after level 1, not in the middle of it
assert {"uboot-version", "installed", "mtest", "ddr-type"} <= set(cid), cid
assert {"type": "level", "level": 1, "state": "done"} in ev and {"type": "level", "level": 1, "state": "fail"} not in ev

r, ev = runner(ScriptSerial(WARM), [IMG24])  # a US-48 with only a US-24 image
r.run()
assert not any(s.startswith("<LOADY") for s in r.con.s.sent) and any(e["type"] == "stop" for e in ev)

inslot = {0xE0000: IMG48[:64], 0x7E0000: uimg("US-48 2612181913 x")[:64], 0xFE0000: uimg("Ubiquiti 7.6.11.17272")[:64]}
r, ev = runner(ScriptSerial(WARM, slots=inslot), [IMG48])  # the image's build is in slot A
r.run()
assert not any(s.startswith("<LOADY") for s in r.con.s.sent) and "slot A" in next(e["text"] for e in ev if e["type"] == "stop")

# the board restarts during mtest: a key now could land in "Press Ctrl-C to run Shmoo", which writes the shmoo partition
reset = b"Pattern 00000000  Writing...\r\n\r\nU-Boot usw-v1.1.6.122-gd2310f3e (Jun 03 2026 - 00:30:39)\r\nPress Ctrl-C to run Shmoo ..... "
r, ev = runner(ScriptSerial(WARM, mtest=reset), [IMG48])
r.run()
assert "<CTRL-C>" not in r.con.s.sent and {c.id: c.status for c in r.checks}["mtest-reset"] == "fail"

r, ev = runner(ScriptSerial(WARM, die_after=3), [IMG48])  # USB cable pulled
r.run()
assert "verbinding met de console verloren" in next(e["text"] for e in ev if e["type"] == "stop")

try:
    check_diag_image(IMG48 + b"\0" * 0xFE0000, MODELS["eb62"])
    raise AssertionError("oversized image not refused")
except Stop:
    pass
try:  # a release image has no memtester and no us48-selftest: level 2 would only paint DDR red
    check_diag_image(uimg("US-48 2612190100 7.4.0-rc6-norm+"), MODELS["eb62"])
    raise AssertionError("release image not refused")
except Stop as e:
    assert "debug" in str(e), e

r, ev = runner(ScriptSerial(WARM), [IMG24, IMG48])  # full run, levels 0-2
r.run()
cid = {c.id: c.status for c in r.checks}
assert all(forbidden(s) is None for s in r.con.s.sent), [s for s in r.con.s.sent if forbidden(s)]
assert [e["level"] for e in ev if e["type"] == "level" and e["state"] == "done"][:3] == [0, 1, 2], ev
assert cid["pcie-uboot"] == "pass" and cid["pll-qgphy"] == "pass" and cid["port-ge25"] == "fail" and cid["memtester"] == "pass"
assert cid["mtest"] == "pass" and "<CTRL-C>" in r.con.s.sent and "<LOADY 164 460800>" in r.con.s.sent
assert next(e for e in ev if e["type"] == "device")["sysid"] == "eb62" and r.device["uboot"].startswith("usw-v1.1.6.122")
slow = dict(LINUX, **{c: (LINUX[c], 0, 1.5) for c in (CMD_PORTS, CMD_HWMON)})  # 48-1, 2026-12-19: ~2 s a port, 19 s hwmon, while fw-update reads the slots
r, ev = runner(ScriptSerial(WARM, linux=slow), [IMG48])
r.run()
cid = {c.id: c.status for c in r.checks}
assert "console-freeze" not in cid and cid["port-ge1"] == "pass" and cid["poe-chips"] == "pass" and cid["memtester"] == "pass", cid
# a watchdog reset while a command runs (48-1, 2026-12-19): stop at once with that finding, not "console frozen" later
boot = b"__BEGIN__\r\n[    1.0] x\r\n\r\nU-Boot usw-v1.1.6.122-gd2310f3e (Jun 03 2026 - 00:30:39)\r\n"
r, ev = runner(ScriptSerial(WARM, linux=dict(LINUX, **{CMD_DMESG: boot})), [IMG48])
r.run()
cid = {c.id: c.status for c in r.checks}
assert cid.get("switch-reset") == "fail" and "console-freeze" not in cid, cid
assert "herstartte" in next(e["text"] for e in ev if e["type"] == "stop")
# memtester takes minutes: the page says so before it starts
r, ev = runner(ScriptSerial(WARM), [IMG48])
r.run()
i = next(i for i, e in enumerate(ev) if e.get("id") == "memtester")
assert any(e["type"] == "notice" and "minuten" in e["text"] for e in ev[:i]), [e for e in ev if e["type"] == "notice"]
print("ok runner")

# ---- loopback traffic test per port (part 2): command, verdict, runner ----------------------------------------------
from diag_parse import LB_COUNTERS, loopback_check, loopback_cmd  # noqa: E402
assert LB_COUNTERS == ("tx_packets", "rx_packets", "rx_fcs_errors", "rx_code_errors", "rx_align_errors")
ok = ("b tx_packets=2 rx_packets=2 rx_fcs_errors=0 rx_code_errors=0 rx_align_errors=0\n"
      "a tx_packets=214 rx_packets=214 rx_fcs_errors=0 rx_code_errors=0 rx_align_errors=0\nlb ge2 off=0\n")  # 48-1 ge2, spike B
c = loopback_check(ok, "ge2")
assert (c.id, c.part, c.port, c.status) == ("traffic-ge2", "ports", "ge2", "pass") and c.raw["sent"] == 212, c
assert loopback_check(ok.replace("a tx_packets=214 rx_packets=214 rx_fcs_errors=0",
                              "a tx_packets=214 rx_packets=214 rx_fcs_errors=30"), "ge2").status == "fail"
assert loopback_check(ok.replace("a tx_packets=214 rx_packets=214 rx_fcs_errors=0 rx_code_errors=0",
                              "a tx_packets=214 rx_packets=214 rx_fcs_errors=0 rx_code_errors=4"), "ge2").status == "fail"
lost = loopback_check(ok.replace("rx_packets=214", "rx_packets=150"), "ge2")
assert lost.status == "fail" and "64 van 212" in lost.text, lost
assert loopback_check(ok.replace("rx_packets=214", "rx_packets=213"), "ge2").status == "warn"
assert loopback_check("lb ge2 none\n", "ge2").status == "skip"
assert loopback_check("lb ge2 err\n", "ge2").status == "fail"
assert loopback_check("", "ge2").status == "warn"  # no counter lines at all
assert loopback_check(ok.replace("tx_packets=214 rx_packets=214", "tx_packets=2 rx_packets=2"), "ge2").status == "fail"
assert loopback_check(ok.replace("tx_packets=214 rx_packets=214", "tx_packets=40 rx_packets=40"), "ge2").status == "warn"
left = loopback_check(ok.replace("off=0", "off=1"), "ge2")
assert left.status == "warn" and "herstart" in left.text, left
x = ("b tx_packets=0 rx_packets=0 rx_fcs_errors=0 rx_align_errors=0\n"  # xe has no rx_code_errors (48-1 xe51, spike B)
     "a tx_packets=266 rx_packets=266 rx_fcs_errors=0 rx_align_errors=0\nlb xe51 off=0\n")
assert loopback_check(x, "xe51").status == "pass"
for m in MODELS.values():
    for prt in m.ports + m.sfp:
        assert forbidden(loopback_cmd(prt)) is None, prt
        assert forbidden(f"echo 0 > /sys/class/net/{prt}/loopback_test 2>/dev/null; :") is None, prt

# runner: a test per port with a netdev, a skip for the others, a "run" event before each verdict
LB = dict(LINUX, **{CMD_PORTS: "ge1 1 1 down\nxe51 - - down\n", loopback_cmd("ge1"): ok.replace("ge2", "ge1"),
                    loopback_cmd("xe51"): x})
r, ev = runner(ScriptSerial(WARM, linux=LB), [IMG48])
r.run()
cid = {c.id: c for c in r.checks}
assert cid["traffic-ge1"].status == "pass" and cid["traffic-xe51"].status == "pass", {k: v.status for k, v in cid.items()}
assert cid["traffic-ge2"].status == "skip" and "geen netdev" in cid["traffic-ge2"].text
i = next(i for i, e in enumerate(ev) if e.get("id") == "traffic-ge1")
assert {"type": "port", "port": "ge1", "state": "run"} in ev[:i]
assert any(e["type"] == "notice" and "Verkeerstest" in e["text"] for e in ev[:i])
assert sum(1 for s in r.con.s.sent if "loopback_test" in s) == 2, [s for s in r.con.s.sent if "loopback_test" in s]
# review focus 1: the console hangs in the middle of a port test: the port is switched back before the run stops
r, ev = runner(ScriptSerial(WARM, linux=dict(LB, **{loopback_cmd("ge1"): None})), [IMG48])
r.lb_s = 0.5
r.run()
assert any("echo 0 > /sys/class/net/ge1/loopback_test" in s for s in r.con.s.sent), r.con.s.sent[-3:]
assert any(e["type"] == "stop" for e in ev)
print("ok loopback")

# ---- level 3 (task 5): LEDs and fan, always restored ----------------------------------------------------------------
from diag_parse import CMD_FAN_GET, CMD_LED_BLINK, CMD_LED_CLEAR, CMD_LED_STATE, CMD_LOGO_STATE, FAN, LEDS, logo_restore  # noqa: E402
WB, BB = "/sys/class/leds/white:status", "/sys/class/leds/blue:status"
assert logo_restore("white:status none 1\nblue:status none 0\n") == {
    "white:status": [f"echo none > {WB}/trigger", f"echo 1 > {WB}/brightness"],
    "blue:status": [f"echo none > {BB}/trigger", f"echo 0 > {BB}/brightness"]}
assert logo_restore("white:status timer 1\nblue:status ../x 0\njunk\n") == {"white:status": [f"echo timer > {WB}/trigger"]}
L3 = dict(LINUX, **{CMD_LED_STATE: "hw\n", CMD_LOGO_STATE: "white:status none 1\nblue:status none 0\n", CMD_FAN_GET: "0\n"})


def run3(linux, answers=None):
    r, ev = runner(ScriptSerial(WARM, linux=linux), [IMG48], answers)
    r.fan_wait_s = 0.01
    r.run()
    return r, ev, [x for x in r.con.s.sent if "__B" in x], {c.id: c.status for c in r.checks}


r, ev, sh, cid = run3(L3, {"leds-ports": "nee", "leds-status": "overslaan", "fan-audible": "ja"})
assert cid["leds-ports"] == "fail" and cid["leds-status"] == "skip" and cid["fan-audible"] == "pass", cid
first = lambda c: next(i for i, x in enumerate(sh) if c in x)  # noqa: E731
assert first(CMD_LED_CLEAR) > first(CMD_LED_BLINK)
for c in (f"echo 0 > {BB}/brightness", f"echo 1 > {WB}/brightness", f"echo 0 > {FAN}"):
    assert first(c) > first(f"echo 3 > {FAN}"), c
assert [e["level"] for e in ev if e["type"] == "level" and e["state"] == "done"] == [0, 1, 2, 3]
# the question names only the ports that have a netdev (48-1, 2026-12-19: unit 1 down, 25-50 cannot blink)
ask = lambda ev, i: next(e["question"] for e in ev if e["type"] == "ask" and e["id"] == i)  # noqa: E731
assert ask(ev, "leds-ports") == "Knipperen de groene leds van poort 1–24 en 51–52?", ask(ev, "leds-ports")
every = "".join(f"ge{i} 1 1 down\n" for i in range(1, 49)) + "".join(f"xe{i} - - down\n" for i in range(49, 53))
r, ev, sh, cid = run3(dict(L3, **{CMD_PORTS: every}))
assert ask(ev, "leds-ports") == "Knipperen alle groene poortleds?", ask(ev, "leds-ports")
# the console hangs on the LED step: the pattern is still released, untouched parts are not "restored"
r, ev, sh, cid = run3(dict(L3, **{CMD_LED_BLINK: None}))
assert cid["console-freeze"] == "fail" and any(e["type"] == "stop" for e in ev)
assert first(CMD_LED_CLEAR) > first(CMD_LED_BLINK) and not any(FAN in x and "echo" in x for x in sh)
# a write the switch refuses is a failed command, not a frozen console
r, ev, sh, cid = run3(dict(L3, **{CMD_LED_BLINK: ("sh: write error: Invalid argument\n", 1)}))
assert cid["command-failed"] == "fail" and "console-freeze" not in cid and any(CMD_LED_CLEAR in x for x in sh)
# error latched, no logo LEDs, no fan driver: three skips, nothing written
r, ev, sh, cid = run3(dict(L3, **{CMD_LED_STATE: "error (error latched)\n", CMD_LOGO_STATE: "", CMD_FAN_GET: ""}))
assert (cid["leds-ports"], cid["leds-status"], cid["fan-audible"]) == ("skip", "skip", "skip"), cid
assert not any(re.search(rf"> ({LEDS}|/sys/class/leds|{FAN})", x) for x in sh), sh
# us48-health writes to /dev/console in the background (48-1, 2026-12-19): its lines land inside command output
NOISE = ("kernel bad_magic=ab1814d0\n"
         "us48-health up=121.93 boot=8 cause=reboot rst=0x00000002(soft) cru=0x00000000 prev=clean rec=ram\n")
r, ev = runner(ScriptSerial(WARM, linux=L3, noise=NOISE), [IMG48])
r.fan_wait_s = 0.01
r.run()
cid = {c.id: c.status for c in r.checks}
assert not any(e["type"] == "stop" for e in ev), [e for e in ev if e["type"] == "stop"]
assert cid["ser"] == "skip" and "regs-read" not in cid and cid["leds-ports"] == "pass" and cid["fan-audible"] == "pass", cid
assert r.netdevs[:1] == ["ge1"] and cid["memtester"] == "pass"
print("ok level 3")

# ---- server, screen and report (task 6) -----------------------------------------------------------------------------
import json  # noqa: E402
import urllib.error  # noqa: E402
import urllib.request  # noqa: E402
from diagnose import App  # noqa: E402


class FakeRunner(Runner):
    """a fixed run: one check, one question, then done"""
    def run(self):
        self.device.update(model="US-48", mac="02:00:00:00:00:01", sysid="eb62")
        self.level(0, "run")
        self.add(Check("console", "start", "pass", "console werkt </script><b>"))
        self.got = self.ask("leds-ports", "Knipperen alle groene poortleds?", ["ja", "nee", "overslaan"])
        self.emit({"type": "done"})
        return self.checks


made = []
app = App(lambda emit, ask: made.append(FakeRunner(None, emit, ask, [])) or made[-1], Path(tempfile.mkdtemp()))
httpd, hport = app.serve(0)
base = f"http://127.0.0.1:{hport}"


def post(path, body=None, headers=None):
    req = urllib.request.Request(base + path, json.dumps(body or {}).encode(), {"Content-Type": "application/json", **(headers or {})})
    try:
        with urllib.request.urlopen(req, timeout=5) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def sse(resp, n):
    got = []
    while len(got) < n:
        line = resp.readline()
        assert line, "stream ended"
        if line.startswith(b"data: "):
            got.append(json.loads(line[6:]))
    return got


assert b"window.CONF" in urllib.request.urlopen(base + "/", timeout=5).read()
assert post("/start")[0] == 202
s1 = urllib.request.urlopen(base + "/events", timeout=5)
ev1 = sse(s1, 4)
assert [e["type"] for e in ev1] == ["start", "level", "check", "ask"], ev1
assert post("/start")[0] == 409
assert post("/answer", {"id": "nope", "choice": "ja"})[0] == 400
assert post("/answer", {"id": "leds-ports", "choice": "misschien"})[0] == 400
assert post("/reboot")[0] == 409  # not in Linux
assert post("/start", headers={"Origin": "http://evil.example"})[0] == 403
s2 = urllib.request.urlopen(base + "/events", timeout=5)  # a tab opened halfway gets the run so far
assert sse(s2, 4) == ev1
assert post("/answer", {"id": "leds-ports", "choice": "nee"})[0] == 204
assert [e["type"] for e in sse(s1, 2)] == ["answered", "done"]
assert made[0].got == "nee"
code, body = post("/report")
paths = json.loads(body)
assert code == 200 and Path(paths["json"]).name.startswith("diag-US-48-020000000001-"), paths
rep = json.loads(Path(paths["json"]).read_text())
assert rep["parts"] and rep["checks"] and rep["tool"]["version"]
html = Path(paths["html"]).read_text()
assert "window.REPORT" in html and "</script><b>" not in html
assert post("/start")[0] == 202  # a finished run can be started again
s1.close(), s2.close()
httpd.shutdown()
class UndoRunner(Runner):
    """two questions, then the restore that level 3 runs in its finally"""
    def run(self):
        try:
            self.got = [self.ask("leds-ports", "Knipperen alle groene poortleds?", ["ja", "nee", "overslaan"]),
                        self.ask("fan-audible", "Draait de fan nu hoorbaar harder?", ["ja", "nee", "overslaan"])]
        finally:
            self.restored = True
        self.emit({"type": "done"})


# Ctrl-C or SIGTERM while a question is open: the questions are answered "overslaan" and the restore runs
ur = []
app2 = App(lambda emit, ask: ur.append(UndoRunner(None, emit, ask, [])) or ur[-1], Path(tempfile.mkdtemp()))
app2.start()
for _ in range(200):
    if app2.pending:
        break
    time.sleep(0.01)
assert app2.abort(5) and ur[0].restored and ur[0].got == ["overslaan", "overslaan"], ur[0].__dict__.get("got")
print("ok server")
