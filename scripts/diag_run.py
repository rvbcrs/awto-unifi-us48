"""Diagnose tool: the runner. Drives the console through the four levels of UnifiFW docs/DIAGNOSE_TOOL.md 5.2 and emits
events for the web UI. Never writes flash: every U-Boot and shell command passes forbidden() first."""
import time

from diag_checks import MODELS, Check, forbidden
from diag_parse import (CMD_DMESG, CMD_HWMON, CMD_MEMTESTER, CMD_PORTS, CMD_REGS, CMD_SELFTEST, CMD_SER, dmesg_checks,
                        eeprom_checks, hwmon_checks, memtester_check, mtest_check, port_checks, reg_checks, selftest_checks,
                        ser_check, sf_probe_check, uboot_boot_checks)
from install_from_stock import SLOT_B, Refused, uimage
from install_serial import LOAD, MIN_BUILD, PROMPT, SCRATCH, in_slot

AUTOBOOT = b"Hit any key to stop autoboot"
SLOTS = (("A", 0xE0000), ("B", 0xE0000 + SLOT_B), ("kernel1", 0xFE0000))
MODEL_CHOICES = {"US-48-500W": "eb62", "US-24-250W": "eb31"}


class Stop(Exception):
    """the run ends early; the message is the sentence for the screen"""


def check_diag_image(image: bytes, model) -> str:
    try:
        name = uimage(image)
    except Refused as e:
        raise Stop(f"diagnose-image ongeldig: {e}")
    board, build = (name.split() + ["", ""])[:2]
    if board != model.name:
        raise Stop(f"diagnose-image '{name}' is niet voor een {model.name}")
    if not build.isdigit() or int(build) < MIN_BUILD:
        raise Stop(f"diagnose-image '{name}': build ouder dan {MIN_BUILD}, die zou bij een RAM-start naar de flash schrijven")
    if len(image) > 0xFE0000:
        raise Stop(f"diagnose-image '{name}' is te groot ({len(image)} bytes, hooguit {0xFE0000})")
    return name


def _header_name(h: bytes) -> str:
    return h[32:64].split(b"\0")[0].decode(errors="replace") if h[:4] == b"\x27\x05\x19\x56" else "leeg of ongeldig"


class Runner:
    def __init__(self, con, emit, ask, images: list, reboot: bool = False):
        self.con, self.emit, self._ask, self.images, self.reboot = con, emit, ask, images, reboot
        self.checks, self.model, self.level_now, self.part, self.in_linux, self.slots = [], None, 0, "start", False, {}
        self.device = {"model": None, "sysid": None, "mac": None, "uboot": None, "model_chosen": False}
        self.image_name = None
        # timings in seconds (tests shorten them); silence: the owner needs time to pull and replug the power
        self.silence_s, self.boot_s, self.probe_s, self.mtest_s, self.cmd_timeout = 60, 180, 2, 20, 30
        self.shell_s, self.memtester_s = 300, 900

    # ---- plumbing ----
    def add(self, *cs: Check) -> None:
        for c in cs:
            self.checks.append(c)
            self.emit({"type": "check", **c.to_json()})

    def level(self, n: int, state: str) -> None:
        self.level_now = n
        self.emit({"type": "level", "level": n, "state": state})

    def ask(self, qid: str, question: str, choices: list) -> str:
        self.emit({"type": "ask", "id": qid, "question": question, "choices": choices})
        return self._ask(qid, question, choices)

    def guard(self, cmd: str) -> None:
        rule = forbidden(cmd)
        if rule:
            raise Stop(f"commando geweigerd ({rule}): {cmd}")

    def freeze(self, what: str) -> None:
        self.add(Check("console-freeze", self.part, "fail", f"De console reageert niet meer bij: {what}"))
        raise Stop(f"de console reageert niet meer bij: {what}")

    def uboot(self, cmd: str, timeout: float = None) -> str:
        self.guard(cmd)
        try:
            out = self.con.uboot(cmd, timeout or self.cmd_timeout)
        except Refused:
            self.freeze(cmd)
        self.emit({"type": "log", "text": f"u-boot> {cmd}\n{out}"})
        return out

    def sh(self, cmd: str, timeout: float = None) -> str:
        self.guard(cmd)
        try:
            out = self.con.sh(cmd, timeout or self.cmd_timeout)
        except Refused:
            self.freeze(cmd.split(";")[0][:60])
        self.emit({"type": "log", "text": f"# {cmd[:80]}\n" + "\n".join(out.splitlines()[-20:])})
        return out

    def read_for(self, seconds: float, until: bytes) -> bytes:
        buf, end = b"", time.time() + seconds
        while time.time() < end and until not in buf:
            buf += self.con.read()
        return buf

    # ---- run ----
    def run(self) -> list:
        try:
            boot = self.level0()
            self.level1(boot)
            self.level2()
            if hasattr(self, "level3"):
                self.level3()
        except Stop as e:
            self.stopped(str(e))
        except OSError as e:  # pyserial's SerialException is an OSError: cable pulled, port gone
            self.stopped(f"verbinding met de console verloren ({e})")
        self.emit({"type": "done"})
        return self.checks

    def stopped(self, text: str) -> None:
        self.emit({"type": "level", "level": self.level_now, "state": "fail"})
        for n in range(self.level_now + 1, 4):
            self.emit({"type": "level", "level": n, "state": "skip"})
        self.emit({"type": "stop", "text": text})

    def level0(self):
        """console and U-Boot banner; returns the boot text, None when the switch already sat at the U-Boot prompt"""
        self.level(0, "run")
        self.part = "start"
        s = self.con.s
        s.write(b"\r")
        probe = self.read_for(self.probe_s, PROMPT)  # bytes read here are kept: U-Boot may already be printing
        if PROMPT in probe:
            self.add(Check("console", "start", "skip", "switch stond al aan de U-Boot-prompt; voor de bootcontroles een stroomcyclus"))
            self.level(0, "skip")
            return None
        if self.reboot:  # Magic SysRq for stock (no login needed), then reboot for this firmware's root console
            for k in b"sub":
                s.send_break(0.5)
                time.sleep(0.2)
                s.write(bytes([k]))
                time.sleep(1.0)
            s.write(b"\rreboot\r")
        else:
            self.emit({"type": "notice", "text": "Zet de switch uit en weer aan: stekker eruit, stekker erin."})
        buf, fresh, start = probe, False, time.time()
        if probe:
            self.emit({"type": "log", "text": probe.decode(errors="replace")})
        while AUTOBOOT not in buf:
            d = self.con.read()
            if d:
                buf, fresh = buf + d, True
                self.emit({"type": "log", "text": d.decode(errors="replace")})
                continue
            el = time.time() - start
            if not fresh and el > self.silence_s:  # nothing new since the power cycle was asked for
                self.add(Check("console-silent", "start", "fail",
                               "Geen console-uitvoer: de switch stopt vóór U-Boot (voeding, SoC of flash)"))
                raise Stop("geen console-uitvoer na de stroomcyclus")
            if buf and el > self.boot_s:
                last = buf.decode(errors="replace").strip().splitlines()[-5:]
                if b"U-Boot usw" not in buf:
                    self.add(Check("console-garbage", "start", "fail", "Console-uitvoer zonder U-Boot-banner (baudrate of kabel?)",
                                   {"last": last}))
                else:
                    self.add(Check("uboot-freeze", "start", "fail", f"U-Boot stopt na: {last[-1] if last else '?'}", {"last": last}))
                raise Stop("U-Boot kwam niet tot de autoboot")
        try:
            self.con.stop_autoboot()
        except Refused:
            self.freeze("stoppen van de autoboot")
        self.add(Check("console", "start", "pass", "console en U-Boot werken"))
        self.level(0, "done")
        return buf.decode(errors="replace")

    def level1(self, boot) -> None:
        self.level(1, "run")
        self.part = "flash"
        self.sf_probe = self.uboot("sf probe")
        self.add(sf_probe_check(self.sf_probe))
        self.guard(f"sf read {SCRATCH:#x} 0x1ff0000 0x20")
        try:
            sysid, mac, cs = eeprom_checks(self.con.flash(0x1FF0000, 0x20))
        except Refused:
            self.freeze("lezen van de EEPROM")
        self.add(*cs)
        self.device.update(sysid=sysid, mac=mac)
        model = MODELS.get(sysid)
        if model is None:
            got = self.ask("model", f"Welk model is dit? (sysid {sysid} hoort bij geen bekend model)",
                           ["US-48-500W", "US-24-250W", "US-24-G1", "weet ik niet"])
            if got not in MODEL_CHOICES:
                self.device.update(model_chosen=True)
                self.emit({"type": "device", **self.device})
                raise Stop(f"model '{got}': het tool stopt na niveau 1 (geen diagnose-image voor dit model)")
            model = MODELS[MODEL_CHOICES[got]]
            self.device["model_chosen"] = True
        self.model = model
        self.device["model"] = model.name
        if boot is None:
            self.add(Check("boot-checks", "start", "skip", "bootcontroles overgeslagen: switch stond al aan de U-Boot-prompt"))
        else:
            self.add(*uboot_boot_checks(boot, model))
        self.part = "start"
        ver = self.uboot("version")
        self.device["uboot"] = next((w for w in ver.split() if w.startswith("usw-v")), None)
        env = self.uboot("printenv")
        for name, off in SLOTS:
            self.guard(f"sf read {SCRATCH:#x} {off:#x} 0x40")
            try:
                self.slots[name] = self.con.flash(off, 64)
            except Refused:
                self.freeze(f"lezen van slot {name}")
        names = {k: _header_name(v) for k, v in self.slots.items()}
        self.add(Check("installed", "start", "pass",
                       f"slot A: {names['A']}; slot B: {names['B']}; kernel1: {names['kernel1']}", {**names, "env": env[-2000:]}))
        self.emit({"type": "device", **self.device})
        self.part = "ddr"
        cmd = "mtest 0x3000000 0x3100000"
        self.guard(cmd)
        self.con.s.write(cmd.encode() + b"\n")
        out = self.read_for(self.mtest_s, b"\0never")
        self.con.s.write(b"\x03")
        try:
            out += self.con.expect([PROMPT], 10, "prompt after mtest")
        except Refused:
            self.freeze("mtest")
        self.add(mtest_check(out.decode(errors="replace")))
        self.level(1, "done")

    def level2(self) -> None:
        self.level(2, "run")
        self.part = "start"
        model = self.model
        mine = []
        for img in self.images:
            try:
                if uimage(img).split()[0] == model.name:
                    mine.append(img)
            except Refused:
                pass
        if not mine:
            raise Stop(f"geen diagnose-image voor een {model.name} (geef het mee met --image)")
        image = mine[0]
        name = check_diag_image(image, model)
        build = name.split()[1]
        for slot in ("A", "B"):
            if in_slot(self.slots[slot], build):
                raise Stop(f"build {build} staat al in slot {slot}: vanuit RAM zou die /config mounten. Gebruik een nieuwere build")
        self.image_name = name
        try:
            self.con.loady(image, 460800)
        except Refused:
            self.emit({"type": "log", "text": "laden op 460800 baud mislukt, opnieuw op 115200"})
            try:
                self.con.loady(image, 115200)
            except Refused as e:
                raise Stop(f"laden van het diagnose-image in RAM mislukt: {e}")
        self.guard(f"bootm {LOAD:#x}")
        self.con.s.write(f"bootm {LOAD:#x}\n".encode())
        try:
            self.con.shell_up(self.shell_s)
        except Refused:
            self.add(Check("linux-boot", "start", "fail", f"het diagnose-image start niet (geen shell binnen {self.shell_s} s)"))
            raise Stop("het diagnose-image start niet")
        self.in_linux = True
        if self.sh("cat /etc/fw-build").strip() != build:
            raise Stop("de switch draait niet het diagnose-image uit RAM")
        self.part = "soc"
        self.add(*dmesg_checks(self.sh(CMD_DMESG)))
        self.add(*selftest_checks(self.sh(CMD_SELFTEST, 120)))
        self.add(*reg_checks(self.sh(CMD_REGS)))
        self.part = "unit0"
        self.add(ser_check(self.sh(CMD_SER)))
        self.part = "ports"
        self.add(*port_checks(self.sh(CMD_PORTS), model))
        self.part = "poe"
        self.add(*hwmon_checks(self.sh(CMD_HWMON), model))
        self.part = "ddr"
        self.add(memtester_check(self.sh(CMD_MEMTESTER, self.memtester_s)))
        self.level(2, "done")
