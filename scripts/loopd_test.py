#!/usr/bin/env python3
"""Test of tools/loopd.c (loop protection, UniFi "keepalive") with veth pairs as cables, in a Linux container.

  ge3 <-> ge4   a loop cable between two front ports, both watched: one of them is error-disabled and taken down
  ge5 <-> ge6   only port 5 watched, ge6 has no loopd frames of its own: the frame from 5 comes in on 6 -> port 5 goes
  ge7 <-> ge8   nothing watched: nothing happens
  ge9 <-> pc9   a host on port 9 (watched, no loop): nothing happens
  ge10 <-> ge11 both watched, both in a bridge with (kernel) STP, which blocks one of them: STP holds this loop, so loopd
                sends nothing on the blocked port and ignores what comes in there (the switch traps our frame to the
                CPU on a blocked port too)

Builds loopd with the image's compiler (musl), runs its selftest, then the cables.

  python3 scripts/loopd_test.py
"""
import pathlib, subprocess

ROOT = pathlib.Path(__file__).resolve().parent.parent

SH = r"""
set -e
apk add -q gcc musl-dev linux-headers iproute2 > /dev/null
gcc -std=c11 -Wall -Wextra -Werror -O2 -o /tmp/loopd /src/tools/loopd.c
/tmp/loopd -T
for a in 3:4 5:6 7:8 10:11; do ip link add ge${a%:*} type veth peer name ge${a#*:}; done
ip link add ge9 type veth peer name pc9
ip link add brt type bridge hello_time 100 forward_delay 200 stp_state 1	# kernel STP, the minimum timers
for i in ge10 ge11; do ip link set $i master brt; done
for i in ge3 ge4 ge5 ge6 ge7 ge8 ge9 pc9 ge10 ge11 brt; do ip link set $i up; done
st() { echo $(cat /sys/class/net/ge10/brport/state /sys/class/net/ge11/brport/state); }
for i in $(seq 30); do case "$(st)" in "3 4"|"4 3") break ;; esac; sleep 0.5; done
st >&2
echo "3 4 5 9 10 11" > /tmp/ka
/tmp/loopd -f /tmp/ka -d /tmp/errdis &
sleep 3
kill $!
ls /tmp/errdis 2>/dev/null | sort | tr '\n' ' '; echo
for i in ge3 ge4 ge5 ge6 ge9 ge10 ge11; do printf '%s %s\n' $i "$(cat /sys/class/net/$i/flags)"; done
"""


def main():
    r = subprocess.run(["docker", "run", "--rm", "--cap-add", "NET_ADMIN", "--cap-add", "NET_RAW", "-v", f"{ROOT}:/src:ro",
                        "alpine:3.22", "sh", "-c", SH], capture_output=True, text=True)
    assert r.returncode == 0, (r.stdout, r.stderr)
    lines = r.stdout.splitlines()
    assert lines[0] == "loopd selftest: ok", lines
    dis = lines[1].split()
    flags = dict(l.split() for l in lines[2:])
    up = lambda i: int(flags[i], 16) & 1
    # ge3/ge4: exactly one taken down (the one that saw the other's frame first), and it is the marked one
    assert len(set(dis) & {"3", "4"}) == 1, dis
    d = "ge" + (set(dis) & {"3", "4"}).pop()
    o = "ge4" if d == "ge3" else "ge3"
    assert not up(d) and up(o), (d, flags)
    # ge5 <-> ge6: 6 is not watched, so the sending port 5 goes
    assert "5" in dis and not up("ge5") and up("ge6"), (dis, flags)
    assert "9" not in dis and up("ge9") and not set(dis) - {"3", "4", "5"}, (dis, flags)
    assert up("ge10") and up("ge11"), flags  # the STP-blocked loop is left alone
    print("loopd_test: ok")


if __name__ == "__main__":
    main()
