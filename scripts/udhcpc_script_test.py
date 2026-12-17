#!/usr/bin/env python3
"""Offline test of mainline/rootfs/overlay/usr/share/udhcpc/default.script (no switch needed): DHCP option 43.

Runs the script in the busybox:1.37 image (the rootfs busybox version) with ip/logger shims and the variables udhcpc
sets: opt43 is the option as hex (busybox exports options it has no name for as optNN).

  python3 scripts/udhcpc_script_test.py
"""
import pathlib, subprocess

SCRIPT = pathlib.Path(__file__).resolve().parent.parent / "mainline/rootfs/overlay/usr/share/udhcpc/default.script"


def run(opt43):
    sh = ("mkdir -p /shim /run && for t in ip logger; do printf '#!/bin/sh\\n' > /shim/$t; chmod +x /shim/$t; done; "
          "PATH=/shim:$PATH interface=ge1 ip=192.168.1.50 mask=24 opt43=\"$1\" sh /s/default.script bound; "
          "cat /run/informd.dhcp-url 2>/dev/null || echo none")
    r = subprocess.run(["docker", "run", "--rm", "-v", f"{SCRIPT}:/s/default.script:ro", "busybox:1.37",
                        "sh", "-c", sh, "-", opt43], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return r.stdout.strip()


def main():
    # UniFi layout: sub-option 1, length 4, the controller's IPv4; busybox writes upper-case hex
    assert run("0104C0A80114") == "http://192.168.1.20:8080/inform", run("0104C0A80114")
    assert run("0104c0a80114") == "http://192.168.1.20:8080/inform"
    assert run("") == "none" and run("0104C0A801") == "none" and run("0204C0A80114") == "none"
    assert run("0104C0A8011G") == "none" and run("0104C0A80114;reboot") == "none"
    print("udhcpc_script_test: ok")


if __name__ == "__main__":
    main()
