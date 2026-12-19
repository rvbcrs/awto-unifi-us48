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
print("diag_shell_test: ok (busybox:1.37)")
