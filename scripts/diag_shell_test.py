#!/usr/bin/env python3
"""The read commands of the diagnose tool exit 0 on a switch where the nodes they read are missing (a dead unit, no
SFP netdevs, no driver). Console.sh turns a non-zero status into "command failed" and the run stops, so a broken
board would lose every check after it. Runs each command in the busybox:1.37 image (the rootfs busybox version, as
fw_update_test.py), which has none of the switch's /sys nodes."""
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from diag_parse import (CMD_FAN_GET, CMD_HWMON, CMD_LED_STATE, CMD_LOGO_STATE, CMD_MEMTESTER, CMD_PORTS,  # noqa: E402
                        CMD_REGS, CMD_SELFTEST, CMD_SER)

for name, cmd in (("ports", CMD_PORTS), ("regs", CMD_REGS), ("ser", CMD_SER), ("hwmon", CMD_HWMON),
                  ("selftest", CMD_SELFTEST), ("memtester", CMD_MEMTESTER), ("led-state", CMD_LED_STATE),
                  ("logo-state", CMD_LOGO_STATE), ("fan-get", CMD_FAN_GET)):
    r = subprocess.run(["docker", "run", "--rm", "busybox:1.37", "sh", "-c", cmd], capture_output=True, text=True)
    assert r.returncode == 0, (name, r.returncode, r.stdout[-300:], r.stderr[-300:])
    print(f"  ok  {name}")
from diag_parse import loopback_cmd  # noqa: E402
# no loopback_test node (an older image): one "none" line, status 0
r = subprocess.run(["docker", "run", "--rm", "busybox:1.37", "sh", "-c", loopback_cmd("ge2")], capture_output=True, text=True)
assert r.returncode == 0 and "lb ge2 none" in r.stdout, (r.returncode, r.stdout[-300:], r.stderr[-300:])
print("  ok  loopback (no node)")
# an admin-down port with the node (fake /sys/class/net on a tmpfs, an ip shim that logs; no pktblast, no ethtool):
# up before the test, down after it, the mode switched off, status 0
fake = ("mkdir -p /sys/class/net/ge2 /tmp/bin && echo 0x1002 > /sys/class/net/ge2/flags && echo 0 > /sys/class/net/ge2/loopback_test"
        " && printf '#!/bin/sh\\necho \"ip $*\" >> /tmp/ip.log\\n' > /tmp/bin/ip && chmod +x /tmp/bin/ip && export PATH=/tmp/bin:$PATH; "
        + loopback_cmd("ge2") + "\necho rc=$?; cat /tmp/ip.log; echo lt=$(cat /sys/class/net/ge2/loopback_test)")
r = subprocess.run(["docker", "run", "--rm", "--tmpfs", "/sys/class/net", "busybox:1.37", "sh", "-c", fake],
                   capture_output=True, text=True)
out = r.stdout
assert r.returncode == 0 and "rc=0" in out and "lb ge2 off=0" in out and "lt=0" in out, (out[-400:], r.stderr[-300:])
assert out.index("ip link set ge2 up") < out.index("ip link set ge2 down"), out[-400:]
print("  ok  loopback (admin-down port)")
print("diag_shell_test: ok (busybox:1.37)")
