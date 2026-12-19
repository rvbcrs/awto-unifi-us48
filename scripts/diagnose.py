#!/usr/bin/env python3
"""Diagnose a UniFi US-48-500W or US-24-250W over its Console port, with a local web page (UnifiFW docs/DIAGNOSE_TOOL.md).

Usage: python3 scripts/diagnose.py <serial-port> [--image FILE]... [--out DIR] [--reboot] [--no-browser] [--http-port N]
- serial port: macOS /dev/cu.usbserial-..., Linux /dev/ttyUSB0, Windows COM3
- --image: the diagnose image (us48-diag-<build>.bin); without one the run stops after U-Boot (level 1).
- --reboot: the switch runs this firmware: restart it from the console (Magic SysRq, then reboot) instead of asking
  for a power cycle.
- --out: where "Rapport opslaan" writes diag-<model>-<mac>-<time>.json and .html (default: the current folder).
Never writes flash: every command to U-Boot or the shell passes diag_checks.forbidden() first.
The page is served on 127.0.0.1 only. Needs Python 3.8+ with pyserial.
"""
import argparse
import json
import signal
import subprocess
import sys
import tempfile
import threading
import time
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from diag_checks import MODELS, PARTS, Check, build_report  # noqa: E402
from diag_run import Runner  # noqa: E402


def _js(v) -> str:
    """JSON for inside <script>: "</" cannot end the script element (console text is arbitrary)"""
    return json.dumps(v).replace("</", "<\\/")


def page(report: dict = None) -> str:
    conf = {"parts": PARTS, "models": {m.name: {"ports": m.ports, "sfp": m.sfp} for m in MODELS.values()}}
    script = f"<script>window.CONF = {_js(conf)};" + (f"\nwindow.REPORT = {_js(report)};" if report else "") + "</script>\n"
    return (HERE / "diagnose_ui.html").read_text().replace("</head>", script + "</head>", 1)


def tool_version() -> str:
    try:
        return subprocess.run(["git", "-C", str(HERE), "rev-parse", "--short", "HEAD"], capture_output=True, text=True,
                              timeout=5).stdout.strip() or "dev"
    except (OSError, subprocess.SubprocessError):
        return "dev"


def _skip(choices: list) -> str:
    return "overslaan" if "overslaan" in choices else choices[-1]  # the model question ends in "weet ik niet"


class App:
    """one run at a time; every event is kept so a tab opened later sees the whole run"""

    def __init__(self, runner_factory, out: Path):
        self.factory, self.out = runner_factory, out
        self.cond = threading.Condition()
        self.events, self.pending, self.runner, self.thread = [], {}, None, None
        self.aborting = False

    def emit(self, ev: dict) -> None:
        with self.cond:
            if ev.get("type") == "ask":  # registered with the event: an answer can never arrive before its question
                self.pending[ev["id"]] = [ev["choices"], None]
            self.events.append(ev)
            self.cond.notify_all()

    def ask(self, qid: str, question: str, choices: list) -> str:
        with self.cond:
            p = self.pending.setdefault(qid, [choices, None])
            while p[1] is None:
                if self.aborting:
                    p[1] = _skip(choices)
                    break
                self.cond.wait()
            del self.pending[qid]
        self.emit({"type": "answered", "id": qid, "choice": p[1]})
        return p[1]

    def answer(self, qid: str, choice: str) -> bool:
        with self.cond:
            p = self.pending.get(qid)
            if not p or p[1] is not None or choice not in p[0]:
                return False
            p[1] = choice
            self.cond.notify_all()
        return True

    def abort(self, wait: float = 150) -> bool:
        """Ctrl-C or SIGTERM during a run: this and every later question gets "overslaan", so level 3's finally puts the
        LEDs and the fan back before the program ends. True when the run ended within `wait` seconds."""
        with self.cond:
            self.aborting = True
            for p in self.pending.values():
                if p[1] is None:
                    p[1] = _skip(p[0])
            self.cond.notify_all()
        if self.thread:
            self.thread.join(wait)
        return not self.running()

    def running(self) -> bool:
        return bool(self.thread and self.thread.is_alive())

    def start(self) -> bool:
        with self.cond:
            if self.running():
                return False
            self.emit({"type": "start"})
            self.thread = threading.Thread(target=self._run, daemon=True)
            self.thread.start()
        return True

    def _run(self) -> None:
        try:
            self.runner = self.factory(self.emit, self.ask)
            self.runner.run()
        except Exception as e:  # serial port missing or busy, or a bug: the page says so instead of waiting forever
            self.emit({"type": "stop", "text": f"Fout: {e}"})
            self.emit({"type": "done"})

    def console_log(self) -> str:
        log = getattr(getattr(self.runner, "con", None), "log", None)
        try:
            return Path(log.name).read_bytes().decode(errors="replace")
        except (AttributeError, OSError):
            return "".join(e["text"] for e in self.events if e.get("type") == "log")

    def report(self) -> dict:
        r = self.runner
        rep = build_report(r.device, r.checks, self.console_log(), {"version": tool_version(), "image": r.image_name})
        mac = (r.device.get("mac") or "unknown").replace(":", "")
        stem = self.out / f"diag-{r.device.get('model') or 'unknown'}-{mac}-{time.strftime('%Y%m%d-%H%M%S')}"
        self.out.mkdir(parents=True, exist_ok=True)
        stem.with_suffix(".json").write_text(json.dumps(rep, indent=1, ensure_ascii=False))
        stem.with_suffix(".html").write_text(page(rep))
        return {"json": str(stem.with_suffix(".json")), "html": str(stem.with_suffix(".html"))}

    def reboot(self) -> None:
        r = self.runner
        try:
            r.guard("reboot")
            r.con.sh("reboot", 10)  # not Runner.sh: a console that drops during the reboot is no finding
        except Exception:  # noqa: BLE001 the switch goes down while answering
            pass
        self.emit({"type": "notice", "text": "De switch herstart naar de firmware in de flash."})

    def serve(self, port: int = 0):
        app = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def reply(self, code, body=b"", ctype="application/json"):
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def local(self) -> bool:
                """a page from another site (Origin) or a foreign host name (DNS rebinding) may not drive the switch"""
                ok = {f"127.0.0.1:{bound}", f"localhost:{bound}"}
                origin = self.headers.get("Origin")
                return self.headers.get("Host") in ok and (origin is None or origin.split("//", 1)[-1] in ok)

            def do_GET(self):
                if not self.local():
                    return self.reply(403)
                if self.path == "/":
                    return self.reply(200, page().encode(), "text/html; charset=utf-8")
                if self.path != "/events":
                    return self.reply(404)
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-cache")
                self.end_headers()
                i = 0
                try:
                    while True:
                        with app.cond:
                            if i >= len(app.events):
                                app.cond.wait(15)
                            batch, i = app.events[i:], len(app.events)
                        data = "".join(f"data: {json.dumps(e, ensure_ascii=False)}\n\n" for e in batch) or ": idle\n\n"
                        self.wfile.write(data.encode())
                except (BrokenPipeError, ConnectionResetError):
                    pass

            def do_POST(self):
                if not self.local():
                    return self.reply(403)
                n = int(self.headers.get("Content-Length") or 0)
                try:
                    body = json.loads(self.rfile.read(n) or b"{}")
                except ValueError:
                    return self.reply(400)
                if self.path == "/start":
                    return self.reply(202 if app.start() else 409)
                if self.path == "/answer":
                    return self.reply(204 if app.answer(str(body.get("id")), str(body.get("choice"))) else 400)
                if self.path == "/report":
                    if not app.runner:
                        return self.reply(409)
                    return self.reply(200, json.dumps(app.report()).encode())
                if self.path == "/reboot":
                    if app.running() or not getattr(app.runner, "in_linux", False):
                        return self.reply(409)
                    threading.Thread(target=app.reboot, daemon=True).start()
                    return self.reply(202)
                return self.reply(404)

        try:
            httpd = ThreadingHTTPServer(("127.0.0.1", port), Handler)
        except OSError:  # the usual port is taken: any free one
            httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        bound = httpd.server_address[1]
        threading.Thread(target=httpd.serve_forever, daemon=True).start()
        return httpd, bound


class Demo(Runner):
    """--demo: a made-up US-48 with a dead unit 1 (ports 25-48), to look at the page without a switch"""

    def run(self):
        def pace(t=0.4):
            time.sleep(t)

        self.level(0, "run")
        self.emit({"type": "log", "text": "U-Boot usw-v1.1.6.122 (demo)\nDEV ID= 0000db56\nDRAM:  256 MiB\n"})
        pace()
        self.add(Check("console", "start", "pass", "console en U-Boot werken"))
        self.level(0, "done")
        self.level(1, "run")
        self.device.update(model="US-48", sysid="eb62", mac="02:00:00:00:00:01", uboot="usw-v1.1.6.122")
        self.emit({"type": "device", **self.device})
        for cid, part, text in (("sf-probe", "flash", "SPI-flash gevonden"), ("eeprom-sysid", "flash", "sysid eb62"),
                                ("shmoo", "ddr", "shmoo-parameters geldig"), ("dram-size", "ddr", "256 MiB"),
                                ("mtest", "ddr", "mtest 1 MiB zonder fouten")):
            pace(0.2)
            self.add(Check(cid, part, "pass", text))
        self.add(Check("pcie-uboot", "unit1", "fail", "PCIe-link naar unit 1 niet actief (LINKSTA 0x1001)"))
        self.level(1, "done")
        self.level(2, "run")
        self.in_linux = True
        self.emit({"type": "log", "text": "## Booting kernel from Legacy Image at 01000000 ...\n"})
        for i in range(1, 49):
            pace(0.05)
            ok = i <= 24
            self.add(Check(f"port-ge{i}", "ports", "pass" if ok else "fail", "netdev aanwezig" if ok else "geen netdev (unit 1)",
                           port=f"ge{i}"))
        for p, st in (("xe49", "fail"), ("xe50", "fail"), ("xe51", "pass"), ("xe52", "pass")):
            self.add(Check(f"port-{p}", "sfp", st, "netdev aanwezig" if st == "pass" else "geen netdev", port=p))
        self.emit({"type": "notice", "text": "Verkeerstest per poort (loopback, zonder kabel): ongeveer 6 s per poort, 26 poorten."})
        alive = {f"ge{i}" for i in range(1, 25)} | {"xe51", "xe52"}
        for p in [f"ge{i}" for i in range(1, 49)] + ["xe49", "xe50", "xe51", "xe52"]:
            if p not in alive:
                self.add(Check(f"traffic-{p}", "ports", "skip", "geen netdev, geen verkeerstest", port=p))
                continue
            self.emit({"type": "port", "port": p, "state": "run"})
            pace(0.15)
            self.add(Check(f"traffic-{p}", "ports", "pass", "212 van 212 frames foutloos terug", port=p))
        self.add(Check("unit1-pcie", "unit1", "fail", "unit 1 niet gevonden op de PCIe-bus"))
        self.add(Check("pll-qgphy", "soc", "pass", "QGPHY-PLL in lock"))
        self.add(Check("poe-chips", "poe", "warn", "6 van 12 PoE-chips gevonden"))
        self.add(Check("temp", "temp", "pass", "42 °C"))
        self.add(Check("memtester", "ddr", "pass", "memtester 64 MiB zonder fouten"))
        self.level(2, "done")
        self.level(3, "run")
        self.answer("leds-ports", "leds", "Knipperen alle groene poortleds?")
        self.answer("fan-audible", "fan", "Draait de fan nu hoorbaar harder?")
        self.level(3, "done")
        self.emit({"type": "done"})
        return self.checks


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("port", nargs="?", help="serial port of the console cable")
    ap.add_argument("--image", action="append", type=Path, default=[], help="diagnose image (repeatable)")
    ap.add_argument("--out", type=Path, default=Path.cwd(), help="folder for the reports")
    ap.add_argument("--reboot", action="store_true", help="restart a switch that runs this firmware from the console")
    ap.add_argument("--no-browser", action="store_true", help="do not open the page")
    ap.add_argument("--http-port", type=int, default=8048, help="port of the local page (default 8048)")
    ap.add_argument("--demo", action="store_true", help=argparse.SUPPRESS)
    a = ap.parse_args(argv)
    if not a.port and not a.demo:
        ap.error("the serial port is missing (macOS /dev/cu.usbserial-..., Linux /dev/ttyUSB0, Windows COM3)")
    try:
        images = [p.read_bytes() for p in a.image]
    except OSError as e:
        ap.error(f"image not readable: {e}")

    def factory(emit, ask):
        if a.demo:
            return Demo(None, emit, ask, [])
        from install_serial import Console
        log = tempfile.NamedTemporaryFile(prefix="diag-console-", suffix=".log", delete=False).name
        return Runner(Console(a.port, Path(log)), emit, ask, images, a.reboot)

    app = App(factory, a.out)
    httpd, port = app.serve(a.http_port)
    url = f"http://127.0.0.1:{port}/"
    print(f"Diagnose: {url}  (Ctrl-C stops)", flush=True)
    if not a.no_browser:
        webbrowser.open(url)
    def interrupt(*_):
        raise KeyboardInterrupt
    for sig in ("SIGTERM", "SIGHUP"):  # a closed terminal or a kill: the same clean stop as Ctrl-C
        if hasattr(signal, sig):
            signal.signal(getattr(signal, sig), interrupt)
    try:
        threading.Event().wait()
    except KeyboardInterrupt:
        if app.running():
            print("\nStopping: putting the LEDs and the fan back ...", flush=True)
            if not app.abort():
                print("The switch did not answer: LEDs or fan may still be in a test state; a restart of the switch resets them.")
    httpd.shutdown()
    return 0


if __name__ == "__main__":
    sys.exit(main())
