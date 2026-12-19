"""Diagnose tool: parsers from console output to checks (UnifiFW docs/DIAGNOSE_TOOL.md 5.2, plan tasks 2 and 3).
Pure functions; the expected values come from real logs of the US-48 bench units."""
import re

from diag_checks import MODELS, Check, Model
from install_from_stock import UBOOT_OK


def uboot_boot_checks(text: str, model: "Model | None") -> list:
    """the lines U-Boot prints before "Hit any key to stop autoboot" """
    cs = []
    m = re.search(r"U-Boot (usw-v[\d.]+)", text)
    if not m:
        cs.append(Check("uboot-version", "start", "fail", "Geen U-Boot-banner gevonden"))
    else:
        ok = m[1].startswith(UBOOT_OK)
        cs.append(Check("uboot-version", "start", "pass" if ok else "warn",
                        f"U-Boot {m[1]}" + ("" if ok else " (niet getest met dit tool)"), {"version": m[1]}))
    dev, sku = re.search(r"DEV ID= *(\w+)", text), re.search(r"SKU ID = (0x\w+)", text)
    cs.append(Check("dev-sku", "soc", "pass" if dev and sku else "warn",
                    f"DEV ID {dev[1] if dev else '?'}, SKU {sku[1] if sku else '?'}",
                    {"dev_id": dev and dev[1], "sku": sku and sku[1]}))
    typ, mhz = re.search(r"DDR type: (\S+)", text), re.search(r"DDR speed = (\d+)MHz", text)
    good = bool(typ and mhz and typ[1] == "DDR3" and mhz[1] == "667")
    cs.append(Check("ddr-type", "ddr", "pass" if good else "warn",
                    f"{typ[1] if typ else '?'} op {mhz[1] if mhz else '?'} MHz" + ("" if good else " (verwacht DDR3 op 667 MHz)")))
    if re.search(r"Validate Shmoo parameters stored in flash \.+ OK", text):
        cs.append(Check("shmoo", "ddr", "pass", "DDR-kalibratie (shmoo) uit de flash is geldig"))
    elif "Writing Shmoo values" in text:
        cs.append(Check("shmoo", "ddr", "warn", "DDR-kalibratie (shmoo) opnieuw gemaakt en weggeschreven"))
    else:
        cs.append(Check("shmoo", "ddr", "fail", "DDR-kalibratie (shmoo) niet geldig"))
    m = re.search(r"Running simple memory test \.+ (\w+)", text)
    cs.append(Check("uboot-memtest", "ddr", ("pass" if m[1] == "OK" else "fail") if m else "warn",
                    f"Geheugentest van U-Boot: {m[1]}" if m else "Geheugentest van U-Boot niet gezien"))
    m = re.search(r"DRAM:\s+(\d+) MiB", text)
    good = bool(m and m[1] == "256")
    cs.append(Check("dram-size", "ddr", "pass" if good else "fail",
                    (f"{m[1]} MiB geheugen" if m else "Geheugengrootte niet gezien") + ("" if good else " (verwacht 256 MiB)")))
    m = re.search(r"arm_clk=(\d+)MHz", text)
    cs.append(Check("arm-clk", "soc", "pass" if m and m[1] == "400" else "warn",
                    f"CPU-klok {m[1]} MHz" if m else "CPU-klok niet gezien"))
    if model and model.unit1:
        lk = re.search(r"LINKSTA reg 0xbe val (0x[0-9a-f]+)", text)
        if "is not active" in text:
            cs.append(Check("pcie-uboot", "unit1", "fail", "PCIe-link naar unit 1 komt in U-Boot niet op",
                            {"linksta": lk and lk[1]}))
        elif "is active" in text:
            cs.append(Check("pcie-uboot", "unit1", "pass", "PCIe-link naar unit 1 komt in U-Boot op", {"linksta": lk and lk[1]}))
    return cs


def eeprom_checks(data: bytes) -> tuple:
    """data: >= 0x14 bytes from flash 0x1ff0000 (layout as board-id: MAC0 @0, sysid @0x0c, vendor @0x0e, BOM @0x10)"""
    mac, sysid, vendor = data[0:6], data[12:14].hex(), data[14:16].hex()
    raw = {"sysid": sysid, "vendor": vendor, "bom": data[16:20].hex()}
    cs = [Check("eeprom-vendor", "flash", "pass" if vendor == "0777" else "fail",
                "EEPROM geldig (vendor 0x0777)" if vendor == "0777" else f"EEPROM ongeldig: vendor 0x{vendor}", raw)]
    blank = mac in (b"\0" * 6, b"\xff" * 6)
    cs.append(Check("eeprom-mac", "flash", "fail" if blank else "pass",
                    "EEPROM zonder MAC-adres" if blank else "MAC-adres aanwezig"))
    known = sysid in MODELS
    cs.append(Check("eeprom-sysid", "flash", "pass" if known else "warn",
                    f"Model {MODELS[sysid].name} (sysid {sysid})" if known else f"sysid {sysid} hoort bij geen bekend model"))
    return sysid, ":".join(f"{b:02x}" for b in mac), cs


def sf_probe_check(text: str) -> Check:
    bad = re.search(r"(?i)fail|error", text)
    return Check("sf-probe", "flash", "fail" if bad else "pass",
                 "SPI-flash antwoordt niet: " + text.strip()[:80] if bad else "SPI-flash antwoordt")


def mtest_check(text: str) -> Check:
    bad = re.search(r"Mem error|FAILURE", text)
    return Check("mtest", "ddr", "fail" if bad else "pass",
                 "Geheugenfout in U-Boot-mtest" if bad else "geen fouten in 1 MiB (0x3000000–0x3100000)",
                 {"lines": text.strip().splitlines()[-5:]})


# Level 2: fixed shell commands, sent as they are over the console of the RAM-booted image (plan task 3).
CMD_SELFTEST = "us48-selftest || :"
CMD_REGS = ('S=/sys/module/us48_cmic/parameters/schan; for a in 0x02031800 0x02044c00 0x02079a00; '
            'do echo "0 rreg 16 $a 1" > $S; cat $S; done; :')  # ": " ends 0: a missing node is a finding, not a failed command
CMD_PORTS = ('for n in /sys/class/net/ge* /sys/class/net/xe*; do [ -e "$n" ] && echo "${n##*/} '
             '$(cat $n/copper_ready 2>/dev/null || echo -) $(cat $n/block_ready 2>/dev/null || echo -) $(cat $n/operstate)"; done; :')
CMD_HWMON = 'for h in /sys/class/hwmon/hwmon*; do echo "$(cat $h/name) $(cat $h/temp1_input 2>/dev/null || echo -)"; done'
CMD_MEMTESTER = "memtester 64M 1 > /tmp/mt.log 2>&1; echo rc=$?; tail -n 15 /tmp/mt.log"
CMD_DMESG = "dmesg"
CMD_SER = "cat /sys/module/us48_cmic/parameters/ser_events; :"

_SELFTEST_PART = {"cpu": "soc", "clock": "soc", "i2c-tree": "soc", "mem": "ddr", "thermal": "temp", "fan": "fan",
                  "poe": "poe", "pcie": "unit1", "flash-id": "flash", "mtd": "flash", "module": "unit0",
                  "sfp-driver": "sfp"}


def selftest_checks(text: str) -> list:
    """us48-selftest lines "PASS|WARN|FAIL name detail" """
    cs = []
    for st, name, detail in re.findall(r"^(PASS|WARN|FAIL) (\S+) ?(.*)$", text, re.M):
        if name == "summary":
            continue
        status, port = st.lower(), None
        part = _SELFTEST_PART.get(name)
        if part is None:
            for prefix, p in (("sfp-i2c-", "sfp"), ("unit0-", "unit0"), ("sfp-", "sfp"), ("unit1-", "unit1")):
                if name.startswith(prefix):
                    part, port = p, (None if prefix == "sfp-i2c-" else name[len(prefix):])
                    break
            else:
                part = "soc"
        if name == "clock" and status == "warn" and "stock U-Boot clock" in detail:
            status, detail = "pass", "~400 MHz (stock U-Boot)"  # the tool always runs under stock U-Boot
        cs.append(Check(f"selftest-{name}", part, status, detail, {"line": f"{st} {name} {detail}"}, port))
    return cs


def reg_checks(text: str) -> list:
    """schan replies "ok 0 rreg 16 0x02031800 ack 30e00200 : 0f00001e" (TOP block, unit 0)"""
    vals, bad = {}, []
    for line in text.splitlines():
        m = re.match(r"ok \d+ rreg \d+ (0x[0-9a-f]+) ack \w+ : ([0-9a-f]+)", line.strip())
        if m:
            vals[int(m[1], 16)] = int(m[2], 16)
        elif line.strip():
            bad.append(line.strip())
    cs = []
    if 0x02031800 in vals:
        v = vals[0x02031800]
        ok = v & 0x1e == 0x1e
        raw = {"TOP_MISC_STATUS": f"{v:08x}"}
        if 0x02079a00 in vals:
            raw["TOP_MISC_CONTROL_3"] = f"{vals[0x02079a00]:08x}"
        cs.append(Check("pll-qgphy", "soc", "pass" if ok else "fail",
                        "GPHY-PLL's vergrendeld" if ok else "GPHY-PLL's niet vergrendeld", raw))
    if 0x02044c00 in vals:
        v = vals[0x02044c00]
        ok = bool(v & 0x80000000)
        cs.append(Check("pll-xg", "soc", "pass" if ok else "fail", "XG-PLL vergrendeld" if ok else "XG-PLL niet vergrendeld",
                        {"TOP_XG_PLL1_STATUS": f"{v:08x}"}))
    missing = [f"{a:#010x}" for a in (0x02031800, 0x02044c00, 0x02079a00) if a not in vals]
    if missing:  # other lines alone are no finding: us48-health writes to /dev/console (48-1, 2026-12-19)
        cs.append(Check("regs-read", "soc", "warn", "Registers niet (volledig) leesbaar", {"missing": missing, "lines": bad[:10]}))
    return cs


def port_checks(text: str, model: Model) -> list:
    """lines "<netdev> <copper_ready|-> <block_ready|-> <operstate>" """
    seen = {}
    for line in text.splitlines():
        f = line.split()
        if len(f) >= 4:
            seen[f[0]] = f[1:4]
    cs = []
    for p in model.ports + model.sfp:
        if p not in seen:
            cs.append(Check(f"port-{p}", "ports", "fail", "geen netdev", port=p))
        else:
            copper, block, oper = seen[p]
            raw = {"copper_ready": copper, "block_ready": block, "operstate": oper}
            if p.startswith("xe"):
                cs.append(Check(f"port-{p}", "ports", "pass", "poort klaar", raw, p))
            elif copper == "0" or block == "0":
                cs.append(Check(f"port-{p}", "ports", "fail", "PHY niet klaar", raw, p))
            elif copper == "1":
                cs.append(Check(f"port-{p}", "ports", "pass", "poort klaar", raw, p))
            else:
                cs.append(Check(f"port-{p}", "ports", "warn", "status van de PHY onbekend", raw, p))
    return cs


def hwmon_checks(text: str, model: Model) -> list:
    """lines "<hwmon name> <temp1_input in m°C|->" """
    temps = [t for name, t in (ln.split()[:2] for ln in text.splitlines() if len(ln.split()) >= 2) if name == "bcm59111"]
    n = len(temps)
    cs = [Check("poe-chips", "poe", "pass" if n == model.poe_chips else "fail",
                f"{n} van {model.poe_chips} PoE-chips antwoorden", {"count": n})]
    if n:
        bad = [t for t in temps if not t.lstrip("-").isdigit() or not 0 <= int(t) <= 100000]
        cs.append(Check("poe-temp", "poe", "warn" if bad else "pass",
                        "temperatuur van een PoE-chip onleesbaar of buiten 0–100 °C" if bad else "temperatuur PoE-chips normaal",
                        {"temps_mC": temps}))
    return cs


def memtester_check(text: str) -> Check:
    """memtester's exit status: 0 good, bit 0 could not start, bit 1 address lines, bit 2 other tests; 126/127 from the shell"""
    m = re.search(r"rc=(\d+)", text)
    rc = int(m[1]) if m else None
    raw = {"tail": text.strip().splitlines()[-15:]}
    if rc == 0:
        return Check("memtester", "ddr", "pass", "memtester 64 MiB zonder fouten", raw)
    if rc in (126, 127) or rc is None:
        return Check("memtester", "ddr", "skip", "memtester ontbreekt of gaf geen uitslag (geen diagnose-image?)", raw)
    if rc & 6:
        return Check("memtester", "ddr", "fail", "memtester vond fouten", raw)
    return Check("memtester", "ddr", "warn", "memtester kon niet starten (te weinig vrij geheugen?)", raw)


def dmesg_checks(text: str) -> list:
    cs = []
    for line in text.splitlines():
        if re.search(r"(?i)failed port probe|timed out|timeout|\boops\b|call trace|kernel bug", line):
            part = "unit1" if re.search(r"(?i)unit 1", line) else "unit0" if "us48_cmic" in line else "soc"
            cs.append(Check(f"kernel-{len(cs) + 1}", part, "warn", line.strip()))
            if len(cs) == 20:
                break
    return cs


def ser_check(text: str) -> Check:
    lines = [ln.strip() for ln in text.splitlines()]  # only the driver's own lines: console noise carries digits too
    if "off" in lines:
        return Check("ser", "unit0", "skip", "SER-detectie staat uit in de driver", {"text": "off"})
    nums = [int(n) for ln in lines if re.fullmatch(r"\d+(?:/\d+)*", ln) for n in ln.split("/")]
    if not nums:
        return Check("ser", "unit0", "skip", "SER-tellers niet leesbaar", {"text": text.strip()})
    if any(nums):
        return Check("ser", "unit0", "warn", "pariteits- of ECC-fouten in de switch-tabellen", {"text": text.strip()})
    return Check("ser", "unit0", "pass", "geen pariteits- of ECC-fouten in de switch-tabellen", {"text": text.strip()})


# ---- level 3: LEDs and fan (the runner writes these, and puts back what it found) ----
def led_state(text: str) -> str:
    """the us48-leds state line ("hw", "booting (manual)", ...), "" without one; other lines are console noise"""
    return next((ln.strip() for ln in text.splitlines()
                 if re.match(r"(hw|booting|error|panic|fallback|custom)\b", ln.strip())), "")


def fan_level(text: str) -> str:
    """the fan level 0-3, "" without one"""
    return next((ln.strip() for ln in text.splitlines() if re.fullmatch(r"[0-3]", ln.strip())), "")

LEDS = "/sys/devices/platform/us48-leds"  # docs/leds.md: pattern booting = every port green slow blink, clear = back to auto
FAN = "/sys/module/us48_fan/parameters/level"
CMD_LED_STATE = f"cat {LEDS}/state 2>/dev/null || :"
CMD_LED_BLINK = f"echo booting > {LEDS}/pattern"
CMD_LED_CLEAR = f"echo 1 > {LEDS}/clear"
CMD_LOGO_STATE = ("for l in white:status blue:status; do d=/sys/class/leds/$l; [ -d $d ] && "
                  r"echo $l $(sed 's/.*\[\(.*\)\].*/\1/' $d/trigger) $(cat $d/brightness); done; :")
CMD_FAN_GET = f"cat {FAN} 2>/dev/null || :"


def logo_restore(text: str) -> dict:
    """`<led> <trigger> <brightness>` lines -> per logo LED the commands that put it back; garbage lines are dropped"""
    out = {}
    for m in re.finditer(r"^(white:status|blue:status) ([a-z][\w-]*) (\d+)$", text, re.M):
        d = f"/sys/class/leds/{m[1]}"
        out[m[1]] = [f"echo {m[2]} > {d}/trigger"] + ([f"echo {m[3]} > {d}/brightness"] if m[2] == "none" else [])
    return out


# Loopback traffic test per port (part 2): the driver's loopback_test mode, pktblast, the MAC MIB via ethtool -S.
LB_COUNTERS = ("tx_packets", "rx_packets", "rx_fcs_errors", "rx_code_errors", "rx_align_errors")
LB_ERRORS = LB_COUNTERS[2:]
LB_MIN = 50  # frames: the debug image sends 100-270 in the two bursts (KASAN; 48-1, 2026-12-19)


def loopback_cmd(port: str) -> str:
    """one port: up if it was admin down, mode on, counters, 2 x 500 ms pktblast (60 B, 1514 B), counters while the mode
    is still on, mode off, admin state back. Lines: "lb P none|err", "b k=v ...", "a k=v ...", "lb P off=<rc>". Status 0."""
    pat = "|".join(LB_COUNTERS)
    lbc = ("lbc() { ethtool -S $P 2>/dev/null | awk '/^ *(" + pat + "):/ {sub(\":\", \"\", $1); printf \" %s=%s\", $1, $2}'; }")
    return (f"P={port}; D=/sys/class/net/$P; {lbc}; "
            'if [ ! -e $D/loopback_test ]; then echo "lb $P none"; else '
            "f=$(cat $D/flags 2>/dev/null); up=$(( ${f:-0} & 1 )); [ $up = 1 ] || { ip link set $P up; sleep 2; }; "
            'if echo 1 > $D/loopback_test; then sleep 1; echo "b$(lbc)"; '
            "pktblast $P 60 500 >/dev/null 2>&1; pktblast $P 1514 500 >/dev/null 2>&1; sleep 2; "
            'echo "a$(lbc)"; echo 0 > $D/loopback_test; echo "lb $P off=$?"; else echo "lb $P err"; fi; '
            "[ $up = 1 ] || ip link set $P down; fi; :")


def _lb_counters(text: str, tag: str) -> dict:
    m = re.search(rf"^{tag}((?: \w+=\d+)*)\s*$", text, re.M)
    return {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", m.group(1))} if m else {}


def loopback_check(text: str, port: str) -> Check:
    """the output of loopback_cmd(port) -> traffic-<port>: every frame sent must come back, without FCS/code errors"""
    cid, q = f"traffic-{port}", re.escape(port)
    if re.search(rf"^lb {q} none\b", text, re.M):
        return Check(cid, "ports", "skip", "dit image heeft geen loopback-testmodus", port=port)
    if re.search(rf"^lb {q} err\b", text, re.M):
        return Check(cid, "ports", "fail", "loopback-testmodus ging niet aan", {"tail": text[-300:]}, port)
    b, a = _lb_counters(text, "b"), _lb_counters(text, "a")
    off = re.search(rf"^lb {q} off=(\d+)", text, re.M)
    raw = {"before": b, "after": a, "off": int(off.group(1)) if off else None}
    if "tx_packets" not in b or "tx_packets" not in a:
        status, msg = "warn", "geen tellers gelezen"
    else:
        sent, back = a["tx_packets"] - b["tx_packets"], a.get("rx_packets", 0) - b.get("rx_packets", 0)
        errors = sum(a.get(k, 0) - b.get(k, 0) for k in LB_ERRORS)  # xe has no rx_code_errors: missing counts as 0
        raw.update(sent=sent, back=back, errors=errors)
        if sent == 0:
            status, msg = "fail", "niets verstuurd"
        elif errors > 0:
            status, msg = "fail", f"{errors} frames met FCS- of codefout ({back} van {sent} terug)"
        elif sent - back > 2:
            status, msg = "fail", f"{sent - back} van {sent} frames kwamen niet terug"
        elif sent - back > 0:  # a frame of the switch's own (LLDP, STP) can fall between the two counter reads
            status, msg = "warn", f"{sent - back} van {sent} frames kwamen niet terug, mogelijk achtergrondverkeer"
        elif sent < LB_MIN:
            status, msg = "warn", f"te weinig frames om te oordelen ({sent})"
        else:
            status, msg = "pass", f"{back} van {sent} frames foutloos terug"
    if raw["off"] != 0:
        status = "warn" if status == "pass" else status
        msg += "; testmodus bleef aan, een herstart zet hem uit"
    return Check(cid, "ports", status, msg, raw, port)
