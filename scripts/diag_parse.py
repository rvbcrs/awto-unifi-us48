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
