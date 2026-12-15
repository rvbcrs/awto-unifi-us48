#!/bin/sh
# Boot sequence: base mounts, syslogd, then /etc/rc.d/S* in order (plain scripts, argument "start").
mount -t proc proc /proc
mount -t sysfs sysfs /sys
grep -q debugfs /proc/filesystems && mount -t debugfs debugfs /sys/kernel/debug
mount -t devtmpfs devtmpfs /dev
mkdir -p /dev/pts
mount -t devpts devpts /dev/pts
mount -t tmpfs tmpfs /tmp
mount -t tmpfs tmpfs /run
ip link set lo up	# nothing else does: 127.0.0.1 is needed for local listeners (an ssh -R forward, for one)
# Board from the device tree. The rc.d scripts, module set and flash layout below are US-48-500W only;
# any other board gets the base system and a console shell, and nothing here touches its hardware or flash
# (US-24: /config is mounted if the owner set it up with us24-persist; mounting never formats).
BOARD=$(tr '\0' '\n' < /proc/device-tree/compatible | head -n 1)
case "$BOARD" in
ubnt,unifi-us-48-500w) hostname us48 ;;
*)
	hostname "${BOARD##*unifi-}"
	echo "rc: board $BOARD: no rc.d scripts, no drivers loaded, flash untouched" > /dev/kmsg
	syslogd -L -O /tmp/messages -s 256
	# a boot loader that left the SP805 running: feed it, or the board resets 60 s after boot
	grep -q active /sys/class/watchdog/watchdog0/state 2>/dev/null && watchdog -T 30 -t 5 /dev/watchdog
	# US-24: /config on the stock cfg partition, only once the owner formatted it (us24-persist); never formats here
	[ "$BOARD" = ubnt,unifi-us-24-250w ] && us24-persist mount 2>/dev/kmsg
	(board-inventory 2>&1 | tee /tmp/inventory > /dev/console
	 [ "$BOARD" = ubnt,unifi-us-24-250w ] && echo "rc: drivers are loaded by hand: us24-bringup (RAM only, see the script head)" > /dev/console) &
	exit 0
	;;
esac
# /config = awto-cfg (1 MiB jffs2, #199). No marker after mount (blank, old scratch, or mount fails) -> erase + remount.
mkdir -p /config
M=$(grep '"awto-cfg"' /proc/mtd | cut -d: -f1)
# RAM-test image (built with US48_RAMTEST=1, marker /etc/ramtest): for a unit that is not installed for this firmware,
# where this region is part of the stock kernel0 slot. /config stays in RAM; the partition is neither mounted nor formatted.
[ -e /etc/ramtest ] && { M=; echo "rc: RAM-test image, awto-cfg untouched, /config in RAM" > /dev/kmsg; }
# A RAM boot (U-Boot loady + bootm: scripts/install_serial.py, ramboot) runs a build that is in neither slot: on a switch
# that still has stock firmware the awto-cfg region is part of the stock kernel0 slot, so nothing is mounted or
# formatted before the installer has a backup. Slot headers only: uImage name "<board> <build> ..." at byte 32.
B=$(cat /etc/fw-build 2>/dev/null) inslot=
for s in kernel0 kernel0b; do
	d=$(grep "\"$s\"" /proc/mtd | cut -d: -f1)
	[ -n "$d" ] && dd if=/dev/$d bs=64 count=1 2>/dev/null | tail -c 32 | tr -d '\000' | grep -q "^[^ ]* $B " && inslot=1
done
[ -n "$M" ] && [ -z "$inslot" ] && { M=; echo "rc: RAM boot (build $B is in neither slot): awto-cfg untouched, /config in RAM" > /dev/kmsg; }
if [ -n "$M" ]; then
	mount -t jffs2 $M /config 2>/dev/null
	if [ ! -e /config/.awto-cfg ]; then
		umount /config 2>/dev/null
		echo "rc: formatting /config ($M)" > /dev/kmsg
		flash_eraseall -j -q /dev/$M && mount -t jffs2 $M /config && touch /config/.awto-cfg
	fi
fi
grep -q ' /config jffs2' /proc/mounts || echo "rc: /config not mounted, settings will not persist" > /dev/kmsg
# SP805 armed by awto-uboot (~46 s): the kernel driver feeds it (WATCHDOG_HANDLE_BOOT_ENABLED) until something opens /dev/watchdog
# -L: BusyBox 1.37.0 built with FEATURE_REMOTE_LOG drops every received message without it (seen on hardware, 2026-12-14)
syslogd -L -O /tmp/messages -s 256	# no SysV IPC in the kernel, so no logread; before the rc.d scripts so their logger lines land
for s in /etc/rc.d/S*; do
	[ -x "$s" ] && "$s" start
done
