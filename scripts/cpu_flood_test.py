#!/usr/bin/env python3
"""cpu_flood_test: management reachability while a broadcast loop floods the CPU (#241 step 2, CPU protection).

Usage: cpu_flood_test.py [--cap PPS[,PPS...]] [--secs S]
- Board: bridge brfl {ge16, ge17, ge25}, STP off; ge24 (cable to ge25) in a netns sends one ARP broadcast: it
  circulates in the ge16/ge17 loop in the ASIC, every lap also floods a copy to the CPU; then ge25 leaves brfl so the
  storm stays on unit 0 (else its copies reach the CPU again via ge24). From brfl itself it dies: the source is the
  CPU's own static MAC. One frame circulates at wire speed (a storm meter would just kill it).
- --cap: `us48_cmic.cpu_flood_pps` per run (CPU queue 0 cap, docs/cpu-protect.md); the value found is restored.
- The board runs one detached script (it is its own deadman: link down + bridge deleted after --secs, a second
  independent `sleep` downs ge16 3 s later in case the first is starved); ssh may stall while it runs.
- Host: ping the management address every 10 ms for the flood window; loss and max RTT per rate.
- Board numbers: CPU idle/softirq share, ge16 MIB rx pps (loop rate), brfl rx pps (frames the stack got).
- Default: the current cap only, 3 s (host pings for secs - 0.5 from the board's t0). Log: tmp/logs/cpu_flood_test.log. Exit 0 = ran (a report, not a gate).
"""
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402

help_guard(__doc__, strict=True, known=("--cap", "--secs"))

import _board  # noqa: E402

LOG = Path(__file__).resolve().parent.parent / "tmp/logs/cpu_flood_test.log"
MGMT = _board.HOST.split("@")[-1]
P1, P2 = "ge16", "ge17"
INJ, ENT = "ge24", "ge25"	# cross-unit cable: injector netns -> loop bridge (a foreign source MAC)
# ssh back after the flood: board-side teardown runs at --secs; 15 s covers a starved sshd catching up, else FAIL
BACK_S = 15.0
OUT = "/tmp/flood.out"
CAP = "/sys/module/us48_cmic/parameters/cpu_flood_pps"
# board setup before the window: 1 s + carrier wait (40 x 0.2 s) + 1.5 s settle/inject = 10.5 s worst case, x1.25
SETUP_S = 13.0

BOARD_SH = r"""
D=$1 O=/tmp/flood.out H=/tmp/flood.hold
rm -f $O $O.arp $H; mkfifo $H
( sleep $((D + 8)); grep -q done $O || ip link set {p1} down ) &
snap() {{ echo "$1 $(cut -d ' ' -f 1 /proc/uptime) $(head -n 1 /proc/stat) MIB $(ethtool -S {p1} | grep -m 1 ' rx_packets:')" \
  "SW $(grep 'brfl:' /proc/net/dev) MG $(ethtool -S ge1 | grep -m 1 cpu_rx_packets) DQ $(grep 'unit 0' \
  /sys/module/us48_cmic/parameters/dma_irq_stats)" >> $O; }}
setsid unshare -n sh -c "read x <> $H" < /dev/null > /dev/null 2>&1 & echo $! > /tmp/flood.pid
sleep 0.2
NS="nsenter -t $(cat /tmp/flood.pid) -n"
ip link set {inj} down; ip link set {inj} netns $(cat /tmp/flood.pid)
$NS sh -c 'echo 1 > /proc/sys/net/ipv6/conf/{inj}/disable_ipv6'; $NS ip link set {inj} up; $NS ip addr add 10.48.42.2/24 dev {inj}
brctl addbr brfl; brctl stp brfl off; brctl setfd brfl 0
for p in {p1} {p2} {ent}; do brctl addif brfl $p; done
ip link set brfl up
sleep 1
for i in $(seq 40); do $NS ip link show {inj} | grep -q LOWER_UP && [ "$(cat /sys/class/net/{ent}/carrier)" = 1 ] && break
  sleep 0.2; done
sleep 1
for k in 1 2 3; do $NS arping -c 1 -w 1 -I {inj} 10.48.42.99 >> $O.arp 2>&1 & done
sleep 0.3
brctl delif brfl {ent}
sleep 0.2
rm -f $O.irq
snap t0
grep -E 'NET_RX|TASKLET|HI:|TIMER' /proc/softirqs | tr -s ' ' >> $O.irq; grep -iE 'us48|cmic|dma' /proc/interrupts | tr -s ' ' >> $O.irq
sleep $D
snap t1
for p in {ent} {p2}; do echo "$p $(ethtool -S $p | grep -E '^ +(rx|tx)_packets:' | tr -s ' ' | tr '\n' ' ')" >> $O.arp; done
$NS ip link show {inj} >> $O.arp
grep -E 'NET_RX|TASKLET|HI:|TIMER' /proc/softirqs | tr -s ' ' >> $O.irq; grep -iE 'us48|cmic|dma' /proc/interrupts | tr -s ' ' >> $O.irq
ip link set {p1} down
$NS ip link set {inj} netns 1; kill $(cat /tmp/flood.pid)
ip link set brfl down; brctl delbr brfl
for p in {p1} {p2} {ent} {inj}; do ip link set $p up; done
echo done >> $O
""".format(p1=P1, p2=P2, inj=INJ, ent=ENT)


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    with LOG.open("a") as f:
        f.write(line + "\n")


def parse(line: str) -> dict:
    f = line.split()
    cpu = [int(x) for x in f[3:13]]	# user nice system idle iowait irq softirq steal guest guest_nice
    mib = int(line.split(" rx_packets:")[1].split()[0])
    sw = int(line.split("brfl:")[1].split()[1])
    mg = int(line.split("cpu_rx_packets:")[1].split()[0])
    holes = int(line.split("rx_holes")[1].split()[0])
    return {"t": float(f[1]), "cpu": cpu, "mib": mib, "sw": sw, "mg": mg, "holes": holes}


def run(cap: int, secs: int) -> None:
    _board.ssh(f"echo {cap} > {CAP}")
    rc, out = _board.ssh(f"cat > /tmp/flood.sh << 'EOF'\n{BOARD_SH}\nEOF\nsetsid nohup sh /tmp/flood.sh {secs} "
                         "> /dev/null 2>&1 < /dev/null &")
    if rc:
        raise RuntimeError(f"start rc {rc}: {out[-300:]}")
    t0 = time.monotonic()	# board setup: netns, bridge, copper carrier (~3 s) then t0 = storm running
    while "t0 " not in _board.ssh(f"cat {OUT} 2>/dev/null", call_s=5)[1]:
        if time.monotonic() - t0 > SETUP_S:
            log(f"FAIL cap {cap}: no flood start within {SETUP_S} s")
            return
        time.sleep(0.2)
    n = int((secs - 0.5) / 0.01)	# inside the window: ends before the board's t1 + teardown
    p = subprocess.run(["ping", "-i", "0.01", "-c", str(n), "-W", "1", "-q", MGMT], capture_output=True, text=True)
    loss = p.stdout.split("received, ")[1].split("%")[0] if "received, " in p.stdout else "?"
    rtt = p.stdout.rsplit("=", 1)[1].split("/")[2] if "rtt" in p.stdout else "?"
    t0 = time.monotonic()
    out = ""
    while time.monotonic() - t0 < BACK_S:
        rc, out = _board.ssh("cat /tmp/flood.out", call_s=5)
        if rc == 0 and "done" in out:
            break
        time.sleep(0.5)
    else:
        log(f"FAIL cap {cap}: board result not back within {BACK_S} s: {out[-200:]!r}")
        return
    a, b = (parse(ln) for ln in out.splitlines() if ln.startswith(("t0", "t1")))
    dt = b["t"] - a["t"]
    d = [y - x for x, y in zip(a["cpu"], b["cpu"])]
    tot = sum(d) or 1
    log(f"cap {cap} pps: mgmt ping loss {loss} % max rtt {rtt} ms | loop {(b['mib'] - a['mib']) / dt:,.0f} pps"
        f" | CPU got {(b['sw'] - a['sw']) / dt:,.0f} pps | idle {100 * d[3] / tot:.0f} % softirq {100 * d[6] / tot:.0f} %"
        f" sys {100 * d[2] / tot:.0f} % | ge1 rx {b['mg'] - a['mg']} rx_holes +{b['holes'] - a['holes']}")


def main() -> int:
    a = sys.argv
    old = int(_board.ssh(f"cat {CAP}")[1].strip())
    caps = [int(x) for x in a[a.index("--cap") + 1].split(",")] if "--cap" in a else [old]
    secs = int(a[a.index("--secs") + 1]) if "--secs" in a else 3
    try:
        for c in caps:
            run(c, secs)
    finally:
        _board.ssh(f"echo {old} > {CAP}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
