"""Diagnose tool: the runner. Drives the console through the four levels of UnifiFW docs/DIAGNOSE_TOOL.md 5.2 and emits
events for the web UI. Never writes flash: every U-Boot and shell command passes forbidden() first."""
import re
import time

from diag_checks import MODELS, Check, forbidden
from diag_parse import (CMD_DMESG, CMD_FAN_GET, CMD_HWMON, CMD_LED_BLINK, CMD_LED_CLEAR, CMD_LED_STATE, CMD_LOGO_STATE,
                        CMD_MEMTESTER, CMD_PORTS, CMD_REGS, CMD_SELFTEST, CMD_SER, FAN, dmesg_checks, fan_level, led_state, eeprom_checks,
                        hwmon_checks, logo_restore, loopback_check, loopback_cmd, memtester_check, mtest_check, port_checks, reg_checks, selftest_checks,
                        ser_check, sf_probe_check, uboot_boot_checks)
from install_from_stock import SLOT_B, Refused, uimage
from install_serial import LOAD, MIN_BUILD, PROMPT, SCRATCH, in_slot

AUTOBOOT = b"Hit any key to stop autoboot"
SLOTS = (("A", 0xE0000), ("B", 0xE0000 + SLOT_B), ("kernel1", 0xFE0000))
MODEL_CHOICES = {"US-48-500W": "eb62", "US-24-250W": "eb31"}


class Stop(Exception):
    """the run ends early; the message is the sentence for the screen"""


def led_question(model, netdevs: list) -> str:
    """the port LED question names only ports with a netdev: a unit that is down cannot blink its LEDs"""
    if not netdevs or set(model.ports + model.sfp) <= set(netdevs):
        return "Knipperen alle groene poortleds?"
    nums, runs = sorted(int(re.sub(r"\D", "", n)) for n in netdevs), []
    for n in nums:
        if runs and n == runs[-1][1] + 1:
            runs[-1][1] = n
        else:
            runs.append([n, n])
    parts = [f"{a}–{b}" if a != b else f"{a}" for a, b in runs]
    return f"Knipperen de groene leds van poort {' en '.join([', '.join(parts[:-1]), parts[-1]] if len(parts) > 1 else parts)}?"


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
    if "-dbg" not in name:  # the release profile has no memtester and no us48-selftest
        raise Stop(f"'{name}' is geen diagnose-image: bouw het debug-profiel (build/README.md, Diagnose-image)")
    return name


def _header_name(h: bytes) -> str:
    return h[32:64].split(b"\0")[0].decode(errors="replace") if h[:4] == b"\x27\x05\x19\x56" else "leeg of ongeldig"


class Runner:
    def __init__(self, con, emit, ask, images: list, reboot: bool = False):
        self.con, self.emit, self._ask, self.images, self.reboot = con, emit, ask, images, reboot
        self.checks, self.model, self.level_now, self.part, self.in_linux, self.slots = [], None, 0, "start", False, {}
        self.netdevs = []  # ports with a netdev, from level 2
        self.device = {"model": None, "sysid": None, "mac": None, "uboot": None, "model_chosen": False}
        self.image_name = None
        # timings in seconds (tests shorten them); silence: the owner needs time to pull and replug the power
        self.silence_s, self.boot_s, self.probe_s, self.mtest_s, self.cmd_timeout = 60, 180, 2, 20, 30
        self.gap_s = 2  # output after this much quiet is a (new) start, e.g. the power cycle
        self.loop_s = 180  # per-device loops (ports, hwmon). 48-1, 2026-12-19: ~2 s a port while fw-update reads the slots after boot
        self.shell_s, self.memtester_s, self.fan_wait_s = 300, 1800, 10  # memtester: 48-1 under load reached Bit Flip after 1000 s
        self.lb_s = 60  # one port's loopback test: ~6 s, more on a loaded debug image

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

    def freeze(self, what: str, e: Exception = None) -> None:
        if e and "the switch restarted" in str(e):  # Console.sh saw the U-Boot banner: watchdog, power or memory
            self.add(Check("switch-reset", self.part, "fail", f"De switch herstartte tijdens: {what} (watchdog, voeding of geheugen)",
                           {"error": str(e)}))
            raise Stop(f"de switch herstartte tijdens: {what}")
        if e and "failed on the switch" in str(e):  # Console.sh: the command ran and returned non-zero
            self.add(Check("command-failed", self.part, "fail", f"Commando mislukt op de switch: {what}", {"error": str(e)}))
            raise Stop(f"commando mislukt op de switch: {what}")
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
        except Refused as e:
            self.freeze(cmd.split(";")[0][:60], e)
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
            if self.model is None:  # spec §5.2: an unknown model stops after level 1
                for n in (2, 3):
                    self.emit({"type": "level", "level": n, "state": "skip"})
                self.emit({"type": "stop", "text": self.why_no_model})
            else:
                self.level2()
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
        # A console that answered the probe belongs to a running switch: silence or chatter afterwards says the power
        # cycle has not come yet, not that the board stops before U-Boot. The boot clock starts at the first output
        # after a quiet gap (the power cycle), not at the notice: the owner may take a while.
        alive = bool(probe.strip())
        buf, cur, start, last, t0 = probe, probe, time.time(), None, time.time()
        if probe:
            self.emit({"type": "log", "text": probe.decode(errors="replace")})
        while AUTOBOOT not in buf:
            d, now = self.con.read(), time.time()
            if d:
                if last is None or now - last > self.gap_s:
                    cur, t0 = b"", now
                buf, cur, last = buf + d, cur + d, now
                self.emit({"type": "log", "text": d.decode(errors="replace")})
            tail = cur.decode(errors="replace").strip().splitlines()[-5:]
            if b"U-Boot usw" in cur:
                if now - t0 > self.boot_s:
                    self.add(Check("uboot-freeze", "start", "fail", f"U-Boot stopt na: {tail[-1] if tail else '?'}", {"last": tail}))
                    raise Stop("U-Boot kwam niet tot de autoboot")
            elif last is not None and now - last <= self.gap_s:
                if now - t0 > self.boot_s:  # a stream that never shows a U-Boot banner
                    self.add(Check("console-garbage", "start", "fail", "Console-uitvoer zonder U-Boot-banner (baudrate of kabel?)",
                                   {"last": tail}))
                    raise Stop("U-Boot kwam niet tot de autoboot")
            elif now - start > self.silence_s:
                if alive:
                    raise Stop("geen stroomcyclus gezien: zet de switch uit en weer aan en start opnieuw")
                if last is None:
                    self.add(Check("console-silent", "start", "fail",
                                   "Geen console-uitvoer: de switch stopt vóór U-Boot (voeding, SoC of flash)"))
                    raise Stop("geen console-uitvoer na de stroomcyclus")
                self.add(Check("console-garbage", "start", "fail", "Console-uitvoer zonder U-Boot-banner (baudrate of kabel?)",
                               {"last": tail}))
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
            self.device["model_chosen"] = True
            if got in MODEL_CHOICES:
                model = MODELS[MODEL_CHOICES[got]]
            else:
                self.why_no_model = f"model '{got}': het tool stopt na niveau 1 (geen diagnose-image voor dit model)"
        self.model = model
        self.device["model"] = model.name if model else None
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
        if b"U-Boot usw" in out or b"to run Shmoo" in out:  # restarted: a key now could start a shmoo run, which writes flash
            tail = out.decode(errors="replace").strip().splitlines()[-5:]
            self.add(Check("mtest-reset", "ddr", "fail", "De switch herstartte tijdens de geheugentest (geheugen of voeding)",
                           {"last": tail}))
            raise Stop("de switch herstartte tijdens mtest")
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
        if build not in self.sh("cat /etc/fw-build").split():
            raise Stop("de switch draait niet het diagnose-image uit RAM")
        self.part = "soc"
        self.add(*dmesg_checks(self.sh(CMD_DMESG)))
        self.add(*selftest_checks(self.sh(CMD_SELFTEST, 120)))
        self.add(*reg_checks(self.sh(CMD_REGS)))
        self.part = "unit0"
        self.add(ser_check(self.sh(CMD_SER)))
        self.part = "ports"
        out = self.sh(CMD_PORTS, self.loop_s)
        self.netdevs = re.findall(r"^((?:ge|xe)\d+) ", out, re.M)  # console noise ("kernel bad_magic=...") is not a port
        self.add(*port_checks(out, model))
        n = sum(p in self.netdevs for p in model.ports + model.sfp)
        self.emit({"type": "notice", "text": f"Verkeerstest per poort (loopback, zonder kabel): ongeveer 6 s per poort, {n} poorten."})
        self.loopback()
        self.part = "poe"
        self.add(*hwmon_checks(self.sh(CMD_HWMON, self.loop_s), model))
        self.part = "ddr"
        self.emit({"type": "notice", "text": "Geheugentest (memtester, 64 MiB): dit duurt 5 tot 15 minuten."})
        self.add(memtester_check(self.sh(CMD_MEMTESTER, self.memtester_s)))
        self.level(2, "done")

    def loopback(self) -> None:
        """per port with a netdev: the driver's loopback test mode, pktblast, the MAC counters (part 2). A port whose
        command does not finish is switched back in `finally` before the run stops."""
        for p in self.model.ports + self.model.sfp:
            if p not in self.netdevs:
                self.add(Check(f"traffic-{p}", "ports", "skip", "geen netdev, geen verkeerstest", port=p))
                continue
            self.emit({"type": "port", "port": p, "state": "run"})
            done = False
            try:
                out = self.sh(loopback_cmd(p), self.lb_s)
                done = True
            finally:
                if not done:
                    self.undo([f"echo 0 > /sys/class/net/{p}/loopback_test 2>/dev/null; :"], "ports")
            self.add(loopback_check(out, p))

    def level3(self) -> None:
        """look and listen: every change is undone in `finally`, in reverse order, also after Stop or a lost console"""
        self.level(3, "run")
        undo = []
        try:
            self.part = "leds"
            state = led_state(self.sh(CMD_LED_STATE))
            if not state or "(" in state:  # no LED driver, a manual pattern or a latched error: leave the panel alone
                self.add(Check("leds-ports", "leds", "skip", f"poortleds niet getest (ledstatus: {state or 'geen ledsturing'})"))
            else:
                undo.append(CMD_LED_CLEAR)
                self.sh(CMD_LED_BLINK)
                self.answer("leds-ports", "leds", led_question(self.model, self.netdevs))
            logo = logo_restore(self.sh(CMD_LOGO_STATE))
            if "blue:status" not in logo:
                self.add(Check("leds-status", "leds", "skip", "geen blauwe statusled gevonden"))
            else:
                if "white:status" in logo:  # white off, or the blue blink drowns in it
                    undo.append("; ".join(logo["white:status"]))
                    self.sh("echo none > /sys/class/leds/white:status/trigger; echo 0 > /sys/class/leds/white:status/brightness")
                undo.append("; ".join(logo["blue:status"]))
                self.sh("echo timer > /sys/class/leds/blue:status/trigger")
                self.answer("leds-status", "leds", "Knippert de blauwe statusled voorop?")
            self.part = "fan"
            level = fan_level(self.sh(CMD_FAN_GET))
            if not level.isdigit():
                self.add(Check("fan-audible", "fan", "skip", "geen fansturing in dit image"))
            else:
                undo.append(f"echo {level} > {FAN}")
                self.sh(f"echo 3 > {FAN}")
                time.sleep(self.fan_wait_s)
                self.answer("fan-audible", "fan", "Draait de fan nu hoorbaar harder?")
        finally:
            self.undo(undo)
        self.level(3, "done")

    def answer(self, qid: str, part: str, question: str) -> None:
        got = self.ask(qid, question, ["ja", "nee", "overslaan"])
        status = {"ja": "pass", "nee": "fail"}.get(got, "skip")
        self.add(Check(qid, part, status, f"{question} {got}"))

    def undo(self, cmds: list, part: str = "leds") -> None:
        failed = []
        for cmd in reversed(cmds):
            try:
                self.guard(cmd)
                self.con.sh(cmd, self.cmd_timeout)
            except OSError:  # console gone: the rest cannot be sent either
                failed += [cmd]
                break
            except (Refused, Stop) as e:
                failed += [f"{cmd} ({e})"]
        if failed:
            self.add(Check("restore", part, "warn", "Terugzetten mislukt; een herstart zet alles terug", {"failed": failed}))
