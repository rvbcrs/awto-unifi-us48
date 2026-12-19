"""Diagnose tool: check results, models, verdicts, the forbidden-command filter and the report (UnifiFW docs/DIAGNOSE_TOOL.md).
Pure data and functions; no I/O."""
import re
import time
from dataclasses import asdict, dataclass, field
from typing import Iterable

STATUSES = ("pass", "warn", "fail", "skip")
PARTS = [("start", "Start en voeding"), ("ddr", "Geheugen (DDR)"), ("flash", "Flash en EEPROM"), ("soc", "SoC en klokken"),
         ("unit0", "Switch-chip unit 0"), ("unit1", "Switch-chip unit 1"), ("ports", "Poorten"), ("poe", "PoE"),
         ("sfp", "SFP"), ("temp", "Temperatuur"), ("fan", "Fan"), ("leds", "Leds")]


@dataclass(frozen=True)
class Model:
    name: str
    sysid: str
    ports: tuple
    sfp: tuple
    poe_chips: int
    unit1: bool


MODELS = {
    "eb62": Model("US-48", "eb62", tuple(f"ge{i}" for i in range(1, 49)), ("xe49", "xe50", "xe51", "xe52"), 12, True),
    "eb31": Model("US-24", "eb31", tuple(f"ge{i}" for i in range(1, 25)), ("xe25", "xe26"), 6, False),
}
MODEL_BY_NAME = {m.name: m for m in MODELS.values()}


@dataclass
class Check:
    id: str
    part: str
    status: str
    text: str
    raw: dict = field(default_factory=dict)
    port: "str | None" = None

    def to_json(self) -> dict:
        return asdict(self)


def worst(statuses: Iterable[str]) -> str:
    s = set(statuses)
    return next((x for x in ("fail", "warn", "pass") if x in s), "skip")


def part_status(checks: list, part: str) -> str:
    return worst(c.status for c in checks if c.part == part)


def port_status(checks: list, port: str) -> str:
    return worst(c.status for c in checks if c.port == port)


# Spec section 2: nothing the tool sends may write flash. Each rule is checked against every part of a compound line.
_LEAD = r"^(?:(?:do|then|else)\s+)?"
_PART_RULES = [
    ("sf write/erase/update", _LEAD + r"sf\s+(?:write|erase|update)\b"),
    ("saveenv", _LEAD + r"(?:saveenv|env\s+save)\b"),
    ("U-Boot flash/env/net command", _LEAD + r"(?:mtdparts|chpart|go|urescue|reset|mw(?:\.[bwl])?|mm(?:\.[bwl])?|nm(?:\.[bwl])?"
                                             r"|cp(?:\.[bwl])?|tftpboot|tftp|dhcp|bootp|loadb)\b"),
    ("Linux flash tool", r"\b(?:flashcp|flash_erase|flash_eraseall|nandwrite|mtd_debug|fw-update|fw_setenv)\b"),
    ("mount", r"\bmount\b"),
    ("redirect to /dev/mtd", r">\s*/dev/mtd"),
    ("dd to /dev", r"\bdd\b.*\bof=/dev/"),
]
_LINE_RULES = [("schan write", r"\b\d+\s+(?:wreg|wmem|lookup|delete)\b")]


def forbidden(cmd: str) -> "str | None":
    for name, rx in _LINE_RULES:
        if re.search(rx, cmd):
            return name
    for part in re.split(r";|&&|\|\||\||\n", cmd):
        part = part.strip()
        for name, rx in _PART_RULES:
            if re.search(rx, part):
                return name
    return None


def build_report(device: dict, checks: list, console_log: str, tool: dict) -> dict:
    model = MODEL_BY_NAME.get(device.get("model"))
    return {
        "time": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "tool": tool,
        "device": device,
        "parts": [{"id": p, "label": label, "status": part_status(checks, p)} for p, label in PARTS],
        "ports": {p: port_status(checks, p) for p in (model.ports + model.sfp)} if model else {},
        "checks": [c.to_json() for c in checks],
        "console_log": console_log,
    }
