#!/bin/sh
# syswrapper.sh: the stock command the UniFi controller runs over SSH. Only what it uses for adoption is here.
#   set-adopt <url> <authkey>   stock: mca-ctrl -t connect -s <url> -k <authkey>. Here: URL and key into the informd
#                               state file, informd restarted; the next inform uses the key (GCM) and gets the config.
#   restore-default [reason]    the controller's forget (informd setdefault: "controller") or the reset button ("button"),
#                               as stock: the settings the controller and the owner made go (adoption, logins, management
#                               address, informd off, the controller's target version), the board's own files stay
#                               (update feed, A/B state, PLL divider, solo ports, SSH host keys); then reboot.
#   upgrade ...                 refused: this firmware never installs a stock image.
#   CFGD=<dir> stands in for /config (offline test: scripts/resetbtn_test.py).
D=/tmp
grep -q ' /config jffs2' /proc/mounts 2>/dev/null && D=/config
D=${CFGD:-$D}
S=$D/informd.state
case $1 in
set-adopt)
	case $2 in http://?*) ;; *) echo "set-adopt: only http:// inform URLs: $2" >&2; exit 1 ;; esac
	case $2 in *[!A-Za-z0-9._:/%-]*) echo "set-adopt: unexpected character in $2" >&2; exit 1 ;; esac
	case $3 in *[!0-9a-f]* | '') echo "set-adopt: authkey is not 32 hex digits" >&2; exit 1 ;; esac
	[ ${#3} = 32 ] || { echo "set-adopt: authkey is not 32 hex digits" >&2; exit 1; }
	rm -f /config/informd-off
	killall informd 2>/dev/null
	(umask 077 && printf 'url=%s\nauthkey=%s\ncfgversion=\ngcm=1\n' "$2" "$3" > "$S.tmp") && mv "$S.tmp" "$S" || exit 1
	logger -t syswrapper "set-adopt $2"
	/etc/rc.d/S30informd
	;;
restore-default)
	logger -t syswrapper "restore-default ${2:-unknown}"
	killall informd 2>/dev/null
	rm -f "$D/informd.state" "$D/ssh-users" "$D/us48-net.conf" "$D/us48-mgmt.conf" "$D/informd-off" "$D/fw-version"
	sync
	reboot
	;;
upgrade)
	logger -t syswrapper "upgrade refused"
	echo "upgrade: refused, this firmware never installs a stock image" >&2
	exit 1
	;;
*)
	echo "syswrapper.sh: $1: not supported" >&2
	exit 1
	;;
esac
