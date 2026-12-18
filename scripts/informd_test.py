#!/usr/bin/env python3
"""Offline test of tools/informd.c against a fake controller (no switch needed).

Builds informd with the host C compiler and runs one inform round (informd -1) against a local fake controller.

The fake controller closes a connection that stays idle for IDLE seconds, as UniFi Network 10.0.162 does after about 5 s
(measured 2026-12-18). inform-status on a US-48 can take longer than that, so informd must run the status command before
it connects. The fake status command here sleeps longer than IDLE.

  python3 scripts/informd_test.py
"""
import pathlib, socket, subprocess, tempfile, threading

SRC = pathlib.Path(__file__).resolve().parent.parent / "tools/informd.c"
IDLE = 1.0


def controller(srv, seen):
    """Answer 404 (not adopted) to a request that starts within IDLE seconds; close idle connections."""
    while True:
        try:
            c, _ = srv.accept()
        except OSError:
            return
        c.settimeout(IDLE)
        try:
            data = c.recv(65536)
        except socket.timeout:
            data = b""
        if data.startswith(b"POST "):
            seen.append(data)
            c.settimeout(5)
            try:	# rest of the body; the answer does not depend on it
                while b"\r\n\r\n" not in data:
                    data += c.recv(65536)
            except socket.timeout:
                pass
            c.sendall(b"HTTP/1.1 404 \r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
        c.close()


def main():
    t = pathlib.Path(tempfile.mkdtemp(prefix="informd-"))
    exe = t / "informd"
    subprocess.run(["cc", "-O2", "-w", "-o", str(exe), str(SRC)], check=True)
    status = t / "status"
    status.write_text(f'#!/bin/sh\nsleep {IDLE * 2}\necho \'{{"mac":"02:00:00:00:00:01"}}\'\n')
    status.chmod(0o755)
    srv = socket.socket()
    srv.bind(("127.0.0.1", 0))
    srv.listen(4)
    seen = []
    threading.Thread(target=controller, args=(srv, seen), daemon=True).start()
    url = f"http://127.0.0.1:{srv.getsockname()[1]}/inform"
    out = subprocess.run([str(exe), "-1", "-u", url, "-s", str(t / "state"), "-c", str(status), "-a", "/usr/bin/true",
                          "-r", "/usr/bin/true"], capture_output=True, text=True, timeout=30)
    srv.close()
    log = out.stdout + out.stderr
    assert seen, f"no request reached the controller:\n{log}"
    assert "inform #1: HTTP 404 not adopted" in log, f"informd did not get the answer:\n{log}"
    print("informd_test: ok")


if __name__ == "__main__":
    main()
