#!/usr/bin/env python3
"""build_rootfs — minimal initramfs rootfs for the mainline image (busybox + dropbear, static musl, no OpenWrt).

- Toolchain: musl-cross-make (clone in /mnt/1tnvme/git-mirrors/richfelker) builds gcc + musl, soft-float EABI,
  Cortex-A9, once into /mnt/1tnvme/toolchains/ (symlink tmp/musl-arm, or $US48_MUSL_TC). Kernel + modules use the
  Fedora `arm-linux-gnu-gcc` (build_mainline.py). Fedora's cross gcc is hard-float only (VFP libgcc): unusable here.
- Sources: busybox/dropbear/nftables (+libmnl, libnftnl)/iproute2/ethtool tarballs in /mnt/1tnvme/toolchains/dl (sha256 pinned below); mcm fetches its own.
- Our files: mainline/rootfs/{busybox.config,authorized_keys,overlay/}; overlay is copied over the stage as is.
- Stage: tmp/mainline/rootfs (build_mainline.py adds modules + firmware, then packs it as the initramfs).
- Log: tmp/logs/build_rootfs.log.

- nft (nftables 1.1.7, static, mini-gmp): debug profile only (route/NAT/firewall tests; the kernel's nf_tables is
  debug only too); cached in tmp/rootfs/tools-bin/nft.
- bridge + tc (iproute2 7.3.0, static) likewise, /usr/sbin/{bridge,tc}; cached in tmp/rootfs/tools-bin/.
- lldpd (1.0.23, static, #198) /usr/sbin/lldpd + lldpcli; S07us48-lldpd starts it.
- sfpwatch (awto-sfp-core sfpwatch/, POSIX sh) /usr/sbin/sfpwatch + generated /etc/sfpwatch.conf; S08us48-sfpwatch starts it (#139).
- ethtool (7.2, static, netlink via libmnl, no NIC register decoders) likewise, /usr/sbin/ethtool (SFP `ethtool -m`, #21);
  cached in tmp/rootfs/tools-bin/ethtool.
- snmpd (net-snmp 5.9.5.2, static mini agent: MIB-II system + IF-MIB, v1/v2c read-only, no MIB files, no OpenSSL; #36)
  /usr/sbin/snmpd; cfg-apply starts it from the controller's switch.snmp.*; cached in tmp/rootfs/tools-bin/snmpd.
- mstpd + mstpctl (mstpd 0.2.0, static, built without autotools): RSTP for br0 in user space, /sbin/bridge-stp starts it
  when the kernel bridge turns STP on; cfg-apply sets version, priority and per-port STP from switch.stp.*; cached in
  tmp/rootfs/tools-bin/.
- loopd (tools/loopd.c): loop protection (UniFi "keepalive"), S32loopd starts it; selftest loopd -T.
- hostapd + hostapd_cli (2.12, static, wired driver, RADIUS client, no EAP server) and radauth (tools/radauth.c, MAB):
  802.1X (UniFi switch.dot1x.*), /usr/sbin/dot1x runs them; cached in tmp/rootfs/tools-bin/; selftest radauth -T.

- --tools (#84, debug image only): static test tools into <stage>/usr/bin: memtester, cyclictest (rt-tests, with the
  tools/numa-stub libnuma stand-in), tinymembench, plus tools/us48bench.c, tools/rngtest.c, tools/pktblast.c (#203). Built tools are cached in
  tmp/rootfs/tools-bin; delete a file there to rebuild it. Normal profile has none (keeps the 13 MiB slot).

Usage: build_rootfs.py [--toolchain-only] [--stage DIR] [--regen-busybox-config] [--jobs N] [--tools]
"""

import argparse
import hashlib
import os
import re
import select
import shutil
import subprocess
import sys
import time
import urllib.request
from pathlib import Path


def repo_root() -> Path:
    env = os.environ.get("AWTO_UNIFI_US48_REPO")
    if env:
        return Path(env)
    r = subprocess.run(["git", "rev-parse", "--show-toplevel"], capture_output=True, text=True,
                       cwd=Path(__file__).resolve().parent)
    if r.returncode == 0 and r.stdout.strip():
        return Path(r.stdout.strip())
    return Path(__file__).resolve().parent.parent


ROOT = repo_root()
SRC = ROOT / "mainline/rootfs"
WORK = ROOT / "tmp/rootfs"
LOG = ROOT / "tmp/logs/build_rootfs.log"
TC = Path(os.environ.get("US48_MUSL_TC", ROOT / "tmp/musl-arm"))  # symlink -> /mnt/1tnvme/toolchains/musl-<ver>-arm
TC_STORE = Path("/mnt/1tnvme/toolchains")
MCM_STORE = Path("/mnt/1tnvme/git-mirrors/richfelker/musl-cross-make")
MCM_TARGET = "arm-linux-musleabi"
MCM_GCC = "14.3.0"  # in mcm's hashes/; 9.4.0 default does not build with a current host gcc
CROSS = str(TC / "bin" / (MCM_TARGET + "-"))
ARCH_FLAGS = ["-mcpu=cortex-a9", "-mfloat-abi=soft", "-Os"]  # HR2 A9: no VFP
STALL_S = 60.0     # host-process rule: no output line for 60 s = hung
TOOLCHAIN_STALL_S = 300.0  # gcc/binutils configure + patching are silent for minutes under load
TOOLCHAIN_OVERALL_S = 3600.0  # gcc + binutils + musl build, a guess until measured (no 60 s stall expected)
OVERALL_S = 900.0  # backstop per command; no measured cold worst case yet (musl ~1 min, busybox ~2 min expected)

BUSYBOX = ("busybox-1.37.0", "https://busybox.net/downloads/busybox-1.37.0.tar.bz2",
           "3311dff32e746499f4df0d5df04d7eb396382d7e108bb9250e7b519b837043a4")
DROPBEAR = ("dropbear-2026.94", "https://matt.ucc.asn.au/dropbear/releases/dropbear-2026.94.tar.bz2",
            "e098034a843699200c8c977a991fff73159735bf795d5f72ef672c41a6b1ae81")

# nft (route/NAT/firewall tests, docs/route-nat-fw.md): static, mini-gmp, no readline/json/python
LIBMNL = ("libmnl-1.0.5", "https://www.netfilter.org/pub/libmnl/libmnl-1.0.5.tar.bz2",
          "274b9b919ef3152bfb3da3a13c950dd60d6e2bcd54230ffeca298d03b40d0525")
LIBNFTNL = ("libnftnl-1.3.2", "https://www.netfilter.org/pub/libnftnl/libnftnl-1.3.2.tar.xz",
            "c97abc3409f8fa396b4462b2bb7f147a3a47a4ddc97cfa0b2f18890c9cfde8b0")
NFTABLES = ("nftables-1.1.7", "https://www.netfilter.org/pub/nftables/nftables-1.1.7.tar.xz",
            "a6fbf060d8d4fff001517a2b94f356bb4366bfbf0ba366366f9d27cc38caa58f")
# iproute2 `bridge` (switchdev FDB tests, docs/switchdev.md): static, no libmnl/libelf/libcap/selinux
IPROUTE2 = ("iproute2-7.3.0", "https://mirrors.edge.kernel.org/pub/linux/utils/net/iproute2/iproute2-7.3.0.tar.xz",
            "5c1789d290bba048a6135ed1ab81b0402dd0fb528d1f1421765c42b1fc3d6289")
# ethtool (SFP module EEPROM/DDM, link settings, #21): static, libmnl for the netlink interface; release 2026-10-19
ETHTOOL = ("ethtool-7.2", "https://mirrors.edge.kernel.org/pub/software/network/ethtool/ethtool-7.2.tar.xz",
           "44256ddf4631ed08d816b7b8725f4b2e0f05e96b8c7ca64ee5c81449da2b6507")
MEMTESTER = ("memtester-4.7.1", "https://pyropus.ca/software/memtester/old-versions/memtester-4.7.1.tar.gz",
             "e427de663f7bd22d1ebee8af12506a852c010bd4fcbca1e0e6b02972d298b5bb")
RTTESTS = ("rt-tests-2.11", "https://www.kernel.org/pub/linux/utils/rt-tests/rt-tests-2.11.tar.gz",
           "3d6e6fafaa7e9c72963c634b2999997d2c48c4aa080ca4ea35b52e825a4c64b2")
TINYMEMBENCH = ("tinymembench-a2cf6d7e382e3aea1eb39173174d9fa28cad15f3",  # ssvb/tinymembench master, no releases
                "https://codeload.github.com/ssvb/tinymembench/tar.gz/a2cf6d7e382e3aea1eb39173174d9fa28cad15f3",
                "e9553d6e273c24ff62d9a63f06c4d68ad697f22e35d25102c3740f96e1d25d32")
# lldpd (#198): static, embedded libevent, no readline/snmp/xml; 1 s tx / hold 4 from awto-sfp-core peerwatch/peerwatch.conf
LLDPD = ("lldpd-1.0.23", "https://github.com/lldpd/lldpd/releases/download/1.0.23/lldpd-1.0.23.tar.gz",
         "e30284aa015d518345b67e7d1eae3aa22de7bad10550e760010a104fd77675aa")
# net-snmp (#36): the controller's SNMP v1/v2c (switch.snmp.*); sha256 checked against SourceForge's md5 767407e1...
NETSNMP = ("net-snmp-5.9.5.2", "https://downloads.sourceforge.net/project/net-snmp/net-snmp/5.9.5.2/net-snmp-5.9.5.2.tar.gz",
           "16707719f833184a4b72835dac359ae188123b06b5e42817c00790d7dc1384bf")
# mstpd: RSTP (UniFi switch.stp.*); GitHub tag archive, the project publishes no release tarball
MSTPD = ("mstpd-0.2.0", "https://github.com/mstpd/mstpd/archive/refs/tags/0.2.0.tar.gz",
         "37cbc03ab14763a2d477d2230508ab98c2acec43fa869b985c264d44e125c386")
# hostapd (802.1X authenticator, UniFi switch.dot1x.*): internal crypto (RADIUS needs MD5; the default is OpenSSL)
HOSTAPD = ("hostapd-2.12", "https://w1.fi/releases/hostapd-2.12.tar.gz",
           "f43502561c28ba47ab77e18e1a973d07361c68cc8b14178e619bd5796b70eabd")
HOSTAPD_CONFIG = ("CONFIG_DRIVER_WIRED=y\nCONFIG_CTRL_IFACE=y\nCONFIG_TLS=internal\nCONFIG_INTERNAL_LIBTOMMATH=y\n"
                  "CONFIG_NO_RANDOM_POOL=y\nCONFIG_IPV6=y\n")
SFP_CORE = Path(os.environ.get("AWTO_SFP_CORE_REPO", ROOT.parent / "awto-sfp-core"))
TOOLS_BIN = WORK / "tools-bin"

# busybox: defconfig + these (symbol -> y/n/value); applied by --regen-busybox-config, result is committed
BUSYBOX_OPTS = {
    "STATIC": "y", "PIE": "n", "BUILD_LIBBUSYBOX": "n", "FEATURE_SHARED_BUSYBOX": "n",
    "EXTRA_COMPAT": "n", "DEBUG": "n", "SELINUX": "n", "FEATURE_PREFER_APPLETS": "n",
    "TC": "n",  # needs linux/pkt_sched.h CBQ, gone from 6.8+ uapi
    "I2CGET": "y", "I2CSET": "y", "I2CDUMP": "y", "I2CDETECT": "y", "I2CTRANSFER": "y",
    "DEVMEM": "y", "SYSLOGD": "y", "LOGREAD": "n", "FEATURE_IPC_SYSLOG": "n",  # no SysV IPC in the kernel: syslogd writes /tmp/messages
     "LOGGER": "y",
    "FEATURE_SYSLOGD_CFG": "n", "KLOGD": "n", "TASKSET": "y", "FEATURE_TASKSET_FANCY": "y",
    "NC": "y", "TIMEOUT": "y", "LSPCI": "y", "MICROCOM": "n", "IFCONFIG": "y", "IP": "y", "IPADDR": "y",
    "IPLINK": "y", "IPROUTE": "y", "FEATURE_IP_ADDRESS": "y", "FEATURE_IP_LINK": "y", "FEATURE_IP_ROUTE": "y",
    "RX": "y", "WATCHDOG": "y", "SHA1_HWACCEL": "n", "SHA256_HWACCEL": "n", "INSMOD": "y", "RMMOD": "y", "LSMOD": "y", "MODPROBE": "y", "DEPMOD": "n", "MODINFO": "n",
    "HWCLOCK": "n", "UDHCPD": "n", "DHCPRELAY": "n", "DUMPLEASES": "n",
    "INETD": "n", "TELNETD": "n", "TELNET": "n", "FTPD": "n", "HTTPD": "n",
    "SH_IS_ASH": "y", "ASH": "y", "ASH_JOB_CONTROL": "y", "FEATURE_EDITING": "y",
    "INIT": "y", "FEATURE_USE_INITTAB": "y", "FEATURE_INIT_SYSLOG": "n", "HALT": "y", "POWEROFF": "y", "REBOOT": "y",
    "FEATURE_SYSTEMD": "n", "FEATURE_INSTALLER": "n", "PING": "y", "TRACEROUTE": "n",
    "FLASH_ERASEALL": "y",  # first-boot format of /config (awto-cfg, #199)
    # firmware updates from the controller (usr/sbin/fw-update): download, then write a slot with read-back
    "WGET": "y", "FEATURE_WGET_HTTPS": "y", "FEATURE_WGET_TIMEOUT": "y", "FLASHCP": "y",
    # UniFi adoption on an ordinary LAN: DHCP address (S04us48-net MGMT_IP=dhcp, /usr/share/udhcpc/default.script) and the
    # controller's NTP servers (cfg-apply ntpclient.*); no DHCP or NTP server
    "UDHCPC": "y", "FEATURE_UDHCPC_ARPING": "y", "FEATURE_UDHCPC_SANITIZEOPT": "y",
    "UDHCPC_DEFAULT_SCRIPT": '"/usr/share/udhcpc/default.script"', "NTPD": "y", "FEATURE_NTPD_SERVER": "n",
}
# Applets a switch has no use for (no disks, keyboard, framebuffer, packages, mail or printers; init is busybox init,
# daemons are started by the rc scripts): off, so the image fits the update slot. Checked against every command the
# overlay scripts run and the bench scripts send over SSH.
BUSYBOX_OPTS |= dict.fromkeys((
    "DPKG", "DPKG_DEB", "RPM", "RPM2CPIO", "CPIO", "UNZIP", "BZIP2", "BUNZIP2", "BZCAT", "LZMA", "UNLZMA", "LZCAT", "XZ",
    "UNXZ", "XZCAT", "LZOP", "UNLZOP", "LZOPCAT", "FEATURE_SEAMLESS_BZ2", "FEATURE_SEAMLESS_LZMA", "FEATURE_SEAMLESS_XZ",
    "FEATURE_SEAMLESS_Z",
    "SENDMAIL", "POPMAILDIR", "REFORMIME", "MAKEMIME", "LPD", "LPR", "LPQ",
    "CONSPY", "CHVT", "DEALLOCVT", "DUMPKMAP", "FGCONSOLE", "KBD_MODE", "LOADFONT", "LOADKMAP", "OPENVT", "SETCONSOLE",
    "SETFONT", "SETKEYCODES", "SETLOGCONS", "SHOWKEY", "FBSET", "FBSPLASH", "VLOCK", "CTTYHACK", "GETTY", "SULOGIN", "SU",
    "FDISK", "MKDOSFS", "MKFS_VFAT", "MKE2FS", "MKFS_EXT2", "MKFS_MINIX", "FSCK", "FSCK_MINIX", "MKSWAP", "SWAPON",
    "SWAPOFF", "HDPARM", "BLKDISCARD", "EJECT", "FATATTR", "FDFORMAT", "FDFLUSH", "FSTRIM", "FSFREEZE", "PARTPROBE",
    "RAIDAUTORUN", "READAHEAD", "FREERAMDISK", "RESUME", "VOLNAME", "NBDCLIENT", "LOSETUP", "BLKID", "FINDFS", "CHATTR",
    "LSATTR", "SETFATTR", "GETFATTR", "BLOCKDEV", "MT", "SETSERIAL",
    "UBIATTACH", "UBIDETACH", "UBIMKVOL", "UBIRMVOL", "UBIRSVOL", "UBIUPDATEVOL", "UBIRENAME", "NANDDUMP", "NANDWRITE",
    "BOOTCHARTD", "ACPID", "RTCWAKE", "RDEV", "READPROFILE", "RUN_INIT", "SWITCH_ROOT", "PIVOT_ROOT", "MAKEDEVS",
    "CHPST", "ENVDIR", "ENVUIDGID", "RUNSV", "RUNSVDIR", "SETUIDGID", "SOFTLIMIT", "SV", "SVC", "SVLOGD", "SVOK",
    "CROND", "CRONTAB", "START_STOP_DAEMON", "KILLALL5", "RUNLEVEL", "MDEV", "UEVENT", "SEEDRNG",
    "DNSD", "FAKEIDENTD", "TFTPD", "TCPSVD", "UDPSVD", "FTPGET", "FTPPUT", "IFUP", "IFDOWN", "ZCIP", "SLATTACH", "CHAT",
    "IFPLUGD", "ETHER_WAKE", "NAMEIF", "IFENSLAVE", "TUNCTL", "IPTUNNEL", "WHOIS", "PSCAN", "SSL_CLIENT", "UDHCPC6",
    "TRACEROUTE6", "DNSDOMAINNAME", "VCONFIG",
    "ADD_SHELL", "REMOVE_SHELL", "ADDGROUP", "ADDUSER", "DELGROUP", "DELUSER",
    "CAL", "BEEP", "HEXEDIT", "SMEMCAP", "POWERTOP", "NMETER", "SHRED", "SHUF", "TSORT", "EXPAND", "UNEXPAND", "FOLD",
    "DOS2UNIX", "UNIX2DOS", "UUENCODE", "UUDECODE", "BASE32", "SHA3SUM", "TTYSIZE", "RESIZE", "ASCII", "MIM", "HOSTID",
    "LOGNAME", "MESG", "RDATE", "SCRIPTREPLAY", "LINUX32", "LINUX64", "SETARCH", "PIPE_PROGRESS", "IPCRM", "IPCS",
    "LSUSB", "LSSCSI", "HUSH", "MAN",
    # off in the committed config since #15/#199 (a plain defconfig turns them on)
    "FEATURE_NTPD_CONF", "FEATURE_NTP_AUTH", "FEATURE_UDHCP_8021Q", "FEATURE_UDHCP_RFC3397", "FEATURE_WGET_AUTHENTICATION",
    "FEATURE_WGET_FTP", "FEATURE_WGET_LONG_OPTIONS", "FEATURE_WGET_OPENSSL", "FEATURE_WGET_STATUSBAR",
), "n")


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")


def run(cmd, cwd=None, env=None, check=True, overall_s=None, stall_s=None) -> int:
    """Run with output to the log; killed after STALL_S without an output line or OVERALL_S in total."""
    log("$ " + " ".join(map(str, cmd)))
    t0 = last = time.monotonic()
    p = subprocess.Popen(cmd, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT)
    tail = b""
    with LOG.open("ab") as f:
        while True:
            r, _, _ = select.select([p.stdout], [], [], 1.0)
            now = time.monotonic()
            if r:
                line = p.stdout.readline()
                if not line:
                    break
                last = now
                f.write(line)
                tail = line
                continue
            if p.poll() is not None:
                break
            if now - last > (stall_s or STALL_S) or now - t0 > (overall_s or OVERALL_S):
                p.kill()
                why = f"silent {now - last:.0f} s (limit {stall_s or STALL_S:.0f})" if now - last > (stall_s or STALL_S) else \
                    f"over {now - t0:.0f} s (limit {overall_s or OVERALL_S:.0f})"
                log(f"abort: {cmd[0]} {why}, loadavg {os.getloadavg()}, last line {tail[-200:]!r}")
                sys.exit(5)
    rc = p.wait()
    if check and rc:
        log(f"FAILED rc={rc}: {cmd[0]} (see {LOG.relative_to(ROOT)}, last line {tail[-200:]!r})")
        sys.exit(rc)
    return rc


def fetch(spec) -> Path:
    name, url, sha = spec
    dl = TC_STORE / "dl"
    dl.mkdir(parents=True, exist_ok=True)
    f = dl / url.rsplit("/", 1)[1]
    if not f.exists():
        log(f"download {url}")
        with urllib.request.urlopen(url, timeout=60) as r:  # 60 s: no data = server dead
            f.write_bytes(r.read())
    if hashlib.sha256(f.read_bytes()).hexdigest() != sha:
        log(f"abort: sha256 of {f} != {sha}")
        sys.exit(6)
    return f


def unpack(spec, dst: Path) -> Path:
    """Fresh source dir WORK/<name> from the tarball."""
    f = fetch(spec)
    d = dst / spec[0]
    if d.exists():
        shutil.rmtree(d)
    dst.mkdir(parents=True, exist_ok=True)
    run(["tar", "-xf", str(f), "-C", str(dst)])
    return d


def cc_cmd() -> list:
    return [f"{CROSS}gcc", "-static", *ARCH_FLAGS]


def ensure_toolchain(jobs: int) -> None:
    """gcc + musl cross toolchain via musl-cross-make into TC, once (about 20 min)."""
    if Path(f"{CROSS}gcc").exists():
        return
    real = TC_STORE / f"musl-{MCM_GCC}-arm-cortex-a9-soft"
    if TC.is_symlink() or not TC.exists():
        TC.parent.mkdir(parents=True, exist_ok=True)
        if TC.is_symlink():
            TC.unlink()
        TC.symlink_to(real)
    work = WORK / "mcm"  # build in a copy: the store stays clean
    if work.exists():
        shutil.rmtree(work)
    run(["git", "clone", "-q", str(MCM_STORE), str(work)])
    cache = TC_STORE / "dl/mcm"  # tarballs: seeded into the copy's sources/ (mcm only downloads into its own), kept after
    cache.mkdir(parents=True, exist_ok=True)
    shutil.copytree(cache, work / "sources", dirs_exist_ok=True)
    run(["make", f"-j{jobs}", f"TARGET={MCM_TARGET}", f"GCC_VER={MCM_GCC}", "DL_CMD=curl -fsSL -o",
         f"OUTPUT={real}", "GCC_CONFIG=--enable-languages=c --with-cpu=cortex-a9 --with-float=soft "
         "--disable-libsanitizer --disable-libquadmath --disable-libgomp --disable-libatomic",
         "install"], cwd=work, overall_s=TOOLCHAIN_OVERALL_S, stall_s=TOOLCHAIN_STALL_S,
        env=dict(os.environ, CC="gcc -std=gnu17", CXX="g++ -std=gnu++17"))  # gcc 14 sources vs host gcc 16 defaults (C++20 char8_t, C23)
    shutil.copytree(work / "sources", cache, dirs_exist_ok=True)
    shutil.rmtree(work)
    log(f"toolchain installed in {real}")


def busybox_config(src: Path, regen: bool) -> None:
    cfg = SRC / "busybox.config"
    env = dict(os.environ)
    if regen:
        run(["make", "defconfig"], cwd=src, env=env)
        lines = (src / ".config").read_text().splitlines()
        out = []
        for l in lines:
            key = l.split("=")[0].removeprefix("# ").split(" ")[0]
            if key.startswith("CONFIG_") and key[7:] in BUSYBOX_OPTS:
                continue
            out.append(l)
        for k, v in BUSYBOX_OPTS.items():
            out.append(f"CONFIG_{k}=y" if v == "y" else f"# CONFIG_{k} is not set" if v == "n" else f'CONFIG_{k}={v}')
        (src / ".config").write_text("\n".join(out) + "\n")
        run(["make", "oldconfig"], cwd=src, env=env)  # stdin=DEVNULL: any unanswered new symbol aborts here
        cfg.write_text((src / ".config").read_text())
        log(f"wrote {cfg.relative_to(ROOT)}")
    else:
        shutil.copy2(cfg, src / ".config")
        run(["make", "oldconfig"], cwd=src, env=env)


def build_busybox(jobs: int, stage: Path, regen: bool = False) -> None:
    src = unpack(BUSYBOX, WORK / "src")
    busybox_config(src, regen)
    cc = " ".join(cc_cmd())
    run(["make", f"-j{jobs}", f"CC={cc}", f"HOSTCC=gcc", f"AR={CROSS}ar", f"STRIP={CROSS}strip",
         f"CONFIG_PREFIX={stage}", f"CROSS_COMPILE={CROSS}", "busybox", "install"], cwd=src)
    # applet links: bin/sbin/usr/bin/usr/sbin all point at /bin/busybox (CONFIG_PREFIX install)
    run([f"{CROSS}strip", str(stage / "bin/busybox")])


def build_dropbear(jobs: int, stage: Path) -> None:
    src = unpack(DROPBEAR, WORK / "src")
    # The UniFi controller adopts over SSH with sshj limited to the "ssh-rsa" host key algorithm (SHA-1 signatures;
    # UniFi Network 10.0.162 core.jar devmgr: setKeyAlgorithms(SSHRSA)). Dropbear has that off by default.
    (src / "localoptions.h").write_text("#define DROPBEAR_RSA_SHA1 1\n")
    cc = " ".join(cc_cmd())
    run(["./configure", "--host=arm-linux-gnueabi", "--disable-zlib", "--disable-pam", "--disable-lastlog",
         "--disable-utmp", "--disable-utmpx", "--disable-wtmp", "--disable-wtmpx", "--disable-loginfunc",
         "--disable-pututline", "--disable-pututxline", "--enable-static", f"CC={cc}"], cwd=src)
    # scp: the bench tools copy files in with `scp -O`; no dbclient (nothing on the switch opens SSH connections)
    run(["make", f"-j{jobs}", "PROGRAMS=dropbear dropbearkey scp", "MULTI=1", "STATIC=1"], cwd=src)
    run([f"{CROSS}strip", str(src / "dropbearmulti")])
    dst = stage / "usr/sbin"
    dst.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src / "dropbearmulti", dst / "dropbearmulti")
    for name, d in (("dropbear", "usr/sbin"), ("dropbearkey", "usr/bin"), ("scp", "usr/bin")):
        link = stage / d / name
        link.parent.mkdir(parents=True, exist_ok=True)
        link.unlink(missing_ok=True)
        link.symlink_to("/usr/sbin/dropbearmulti")  # dropbearmulti dispatches on argv[0]


def build_nft(jobs: int, stage: Path) -> None:
    """nft (nftables) static against musl: libmnl + libnftnl + mini-gmp; built once into TOOLS_BIN (delete to rebuild)."""
    TOOLS_BIN.mkdir(parents=True, exist_ok=True)
    if not (TOOLS_BIN / "nft").exists():
        prefix = WORK / "nft-prefix"
        if prefix.exists():
            shutil.rmtree(prefix)
        cc = " ".join(cc_cmd())
        env = dict(os.environ, PKG_CONFIG_PATH=f"{prefix}/lib/pkgconfig", PKG_CONFIG_LIBDIR=f"{prefix}/lib/pkgconfig")
        common = ["--host=arm-linux-gnueabi", "--enable-static", "--disable-shared", f"--prefix={prefix}", f"CC={cc}"]
        src = unpack(LIBMNL, WORK / "src")
        run(["./configure", *common], cwd=src, env=env)
        run(["make", f"-j{jobs}", "install"], cwd=src, env=env)
        src = unpack(LIBNFTNL, WORK / "src")
        run(["./configure", *common], cwd=src, env=env)
        run(["make", f"-j{jobs}", "install"], cwd=src, env=env)
        src = unpack(NFTABLES, WORK / "src")
        run(["./configure", *common, "--without-cli", "--without-json", "--disable-python", "--disable-man-doc",
             "--disable-debug", "--with-mini-gmp", "LDFLAGS=-static"], cwd=src, env=env)
        # libtool drops a plain -static at the program link; -all-static links libc statically too (no ld-musl on the board)
        run(["make", f"-j{jobs}", "LDFLAGS=-all-static"], cwd=src, env=env)
        run([f"{CROSS}strip", str(src / "src/nft")])
        shutil.copy2(src / "src/nft", TOOLS_BIN / "nft")
    hdr = subprocess.run([f"{CROSS}readelf", "-l", str(TOOLS_BIN / "nft")], capture_output=True, text=True).stdout
    if "INTERP" in hdr:
        raise SystemExit(f"{TOOLS_BIN / 'nft'} is dynamically linked (PT_INTERP): the rootfs has no musl loader; delete it to rebuild")
    dst = stage / "usr/sbin"
    dst.mkdir(parents=True, exist_ok=True)
    shutil.copy2(TOOLS_BIN / "nft", dst / "nft")
    log(f"nft staged: {(dst / 'nft').stat().st_size} B")


def static_only(f: Path) -> None:
    hdr = subprocess.run([f"{CROSS}readelf", "-l", str(f)], capture_output=True, text=True).stdout
    if "INTERP" in hdr or "Program Headers" not in hdr:
        raise SystemExit(f"{f} is dynamically linked (PT_INTERP) or unreadable: the rootfs has no musl loader; delete it to rebuild")


def build_bridge(jobs: int, stage: Path) -> None:
    """iproute2 `bridge` + `tc` static against musl, built once into TOOLS_BIN (delete to rebuild); busybox has neither."""
    TOOLS_BIN.mkdir(parents=True, exist_ok=True)
    tools = (("bridge", "bridge/bridge"), ("tc", "tc/tc"))  # tc: flower offload into the FP (docs/fp-offload.md, #241)
    if not all((TOOLS_BIN / n).exists() for n, _ in tools):
        src = unpack(IPROUTE2, WORK / "src")
        # PKG_CONFIG_LIBDIR empty: no host libs (libmnl, libelf, libcap, selinux); SHARED_LIBS=n: tc finds flower etc. without dlsym
        env = dict(os.environ, CC=" ".join(cc_cmd()), AR=f"{CROSS}ar", PKG_CONFIG_LIBDIR=str(WORK / "no-pkgconfig"))
        run(["./configure"], cwd=src, env=env)
        run(["make", f"-j{jobs}", "SUBDIRS=lib bridge tc", "SHARED=0", "SHARED_LIBS=n", "LDFLAGS=-static", f"CC={env['CC']}", f"AR={CROSS}ar"],
            cwd=src, env=env)
        for n, rel in tools:
            run([f"{CROSS}strip", str(src / rel)])
            shutil.copy2(src / rel, TOOLS_BIN / n)
    dst = stage / "usr/sbin"
    dst.mkdir(parents=True, exist_ok=True)
    for n, _ in tools:
        static_only(TOOLS_BIN / n)
        shutil.copy2(TOOLS_BIN / n, dst / n)
        log(f"{n} staged: {(dst / n).stat().st_size} B")


def build_ethtool(jobs: int, stage: Path) -> None:
    """ethtool static against musl + libmnl (netlink), built once into TOOLS_BIN (delete to rebuild)."""
    TOOLS_BIN.mkdir(parents=True, exist_ok=True)
    if not (TOOLS_BIN / "ethtool").exists():
        prefix = WORK / "ethtool-prefix"
        if prefix.exists():
            shutil.rmtree(prefix)
        cc = " ".join(cc_cmd())
        env = dict(os.environ, PKG_CONFIG_PATH=f"{prefix}/lib/pkgconfig", PKG_CONFIG_LIBDIR=f"{prefix}/lib/pkgconfig")
        src = unpack(LIBMNL, WORK / "src")
        run(["./configure", "--host=arm-linux-gnueabi", "--enable-static", "--disable-shared", f"--prefix={prefix}",
             f"CC={cc}"], cwd=src, env=env)
        run(["make", f"-j{jobs}", "install"], cwd=src, env=env)
        src = unpack(ETHTOOL, WORK / "src")
        # no NIC register decoders (`ethtool -d` prints hex): an empty driver table lets --gc-sections drop them, 517 KB
        # of 822; the SFP/QSFP decoders that `ethtool -m` needs (inform-status) stay
        c = (src / "ethtool.c").read_text()
        c, n = re.subn(r"(\} driver_list\[\] = \{\n).*?\n(\};\n)", r"\1\2", c, count=1, flags=re.S)
        assert n == 1, "ethtool.c: driver_list not found"
        (src / "ethtool.c").write_text(c)
        run(["./configure", "--host=arm-linux-gnueabi", f"CC={cc}", "CFLAGS=-ffunction-sections -fdata-sections",
             "LDFLAGS=-static -Wl,--gc-sections"], cwd=src, env=env)
        run(["make", f"-j{jobs}", "ethtool"], cwd=src, env=env)
        run([f"{CROSS}strip", str(src / "ethtool")])
        shutil.copy2(src / "ethtool", TOOLS_BIN / "ethtool")
    static_only(TOOLS_BIN / "ethtool")
    dst = stage / "usr/sbin"
    dst.mkdir(parents=True, exist_ok=True)
    shutil.copy2(TOOLS_BIN / "ethtool", dst / "ethtool")
    log(f"ethtool staged: {(dst / 'ethtool').stat().st_size} B")


def build_netsnmp(jobs: int, stage: Path) -> None:
    """snmpd static against musl, mini agent with MIB-II system + IF-MIB only, built once into TOOLS_BIN (delete to rebuild)."""
    TOOLS_BIN.mkdir(parents=True, exist_ok=True)
    if not (TOOLS_BIN / "snmpd").exists():
        src = unpack(NETSNMP, WORK / "src")
        env = dict(os.environ, PKG_CONFIG_LIBDIR=str(WORK / "no-pkgconfig"))
        # flags in CFLAGS, not CC: libtool cannot infer its tag from a CC with flags
        run(["./configure", "--host=arm-linux-musleabi", "--with-defaults", "--with-endianness=little",
             "--enable-mini-agent", "--disable-applications", "--disable-manuals", "--disable-scripts", "--disable-mibs",
             "--disable-mib-loading", "--disable-embedded-perl", "--without-perl-modules", "--without-openssl",
             "--without-pcre", "--without-rpm", "--without-nl", "--disable-shared", "--enable-static", "--disable-ipv6",
             "--with-transports=UDP", "--with-out-transports=TCP Unix TCPIPv6 UDPIPv6", "--with-mib-modules=if-mib",
             "--with-persistent-directory=/tmp/net-snmp", "--with-default-snmp-version=2", "--with-sys-contact=",
             "--with-sys-location=", "--with-logfile=none", "--without-kmem-usage",
             # read-only v1/v2c (cfg-apply): no SET code (a SET gets no answer, not noAccess), no SNMPv3 privacy or MD5
             "--enable-read-only", "--disable-des", "--disable-privacy", "--disable-md5",
             f"CC={CROSS}gcc", f"CFLAGS={' '.join(ARCH_FLAGS)}", "LDFLAGS=-static", f"AR={CROSS}ar", f"RANLIB={CROSS}ranlib"],
            cwd=src, env=env)
        run(["make", f"-j{jobs}", "LDFLAGS=-all-static"], cwd=src, env=env)
        run([f"{CROSS}strip", str(src / "agent/snmpd")])
        shutil.copy2(src / "agent/snmpd", TOOLS_BIN / "snmpd")
    static_only(TOOLS_BIN / "snmpd")
    dst = stage / "usr/sbin"
    dst.mkdir(parents=True, exist_ok=True)
    shutil.copy2(TOOLS_BIN / "snmpd", dst / "snmpd")
    log(f"snmpd staged: {(dst / 'snmpd').stat().st_size} B")


def build_mstpd(stage: Path) -> None:
    """mstpd + mstpctl static against musl, built once into TOOLS_BIN (delete to rebuild). No autotools: the sources of
    the two programs as Makefile.am lists them, and a config.h with what configure would define."""
    TOOLS_BIN.mkdir(parents=True, exist_ok=True)
    progs = (("mstpd", ["main.c", "epoll_loop.c", "brmon.c", "bridge_track.c", "libnetlink.c", "mstp.c", "packet.c",
                        "netif_utils.c", "ctl_socket_server.c", "hmac_md5.c", "driver_deps.c"]),
             ("mstpctl", ["ctl_main.c", "ctl_socket_client.c"]))
    if not all((TOOLS_BIN / n).exists() for n, _ in progs):
        src = unpack(MSTPD, WORK / "src")
        (src / "config.h").write_text('#define PACKAGE_VERSION "0.2.0"\n#define PACKAGE_BUILD ""\n'
                                      "#define HAVE_STRUCT_TIMESPEC 1\n#define HAVE_CLOCK_GETTIME 1\n")
        flags = ["-Os", "-Wall", "-D_REENTRANT", "-D__LINUX__", "-D_GNU_SOURCE", "-I.", '-DMSTPD_PID_FILE="/run/mstpd.pid"']
        for n, files in progs:
            run([*cc_cmd(), *flags, "-o", n, *files], cwd=src)
            run([f"{CROSS}strip", str(src / n)])
            shutil.copy2(src / n, TOOLS_BIN / n)
    dst = stage / "usr/sbin"
    dst.mkdir(parents=True, exist_ok=True)
    for n, _ in progs:
        static_only(TOOLS_BIN / n)
        shutil.copy2(TOOLS_BIN / n, dst / n)
    log(f"mstpd staged: mstpd {(dst / 'mstpd').stat().st_size} B, mstpctl {(dst / 'mstpctl').stat().st_size} B")


def build_lldpd(jobs: int, stage: Path) -> None:
    """lldpd + lldpcli static against musl, built once into TOOLS_BIN (delete to rebuild); peerwatch.conf from awto-sfp-core if present."""
    TOOLS_BIN.mkdir(parents=True, exist_ok=True)
    if not (TOOLS_BIN / "lldpd").exists():
        src = unpack(LLDPD, WORK / "src")
        cc = " ".join(cc_cmd())
        env = dict(os.environ, PKG_CONFIG_LIBDIR=str(WORK / "no-pkgconfig"))
        # localstatedir=/ -> control socket /run/lldpd.socket; privsep user _lldpd is in overlay/etc/passwd
        run(["./configure", "--host=arm-linux-gnueabi", "--prefix=/usr", "--sysconfdir=/etc", "--localstatedir=/",
             "--with-embedded-libevent", "--without-readline", "--without-snmp", "--without-xml", "--without-seccomp",
             "--disable-shared", "--enable-static", "--with-privsep-user=_lldpd", "--with-privsep-group=_lldpd",
             "--with-privsep-chroot=/run/lldpd", "--disable-cdp", "--disable-fdp", "--disable-edp", "--disable-sonmp",
             f"CC={cc}", "LDFLAGS=-static", f"CPPFLAGS=-I{src}/libevent/compat"], cwd=src, env=env)  # musl has no sys/queue.h
        run(["make", f"-j{jobs}", "LDFLAGS=-all-static"], cwd=src, env=env)
        for n, f in (("lldpd", "src/daemon/lldpd"), ("lldpcli", "src/client/lldpcli")):
            run([f"{CROSS}strip", str(src / f)])
            shutil.copy2(src / f, TOOLS_BIN / n)
    dst = stage / "usr/sbin"
    dst.mkdir(parents=True, exist_ok=True)
    for n in ("lldpd", "lldpcli"):
        static_only(TOOLS_BIN / n)
        shutil.copy2(TOOLS_BIN / n, dst / n)
    conf = SFP_CORE / "peerwatch/peerwatch.conf"
    if conf.exists():
        shutil.copy2(conf, stage / "etc/peerwatch.conf")
    else:
        log(f"peerwatch.conf: {conf} absent, S07 uses its built-in defaults")
    log(f"lldpd staged: lldpd {(dst / 'lldpd').stat().st_size} B, lldpcli {(dst / 'lldpcli').stat().st_size} B")


def build_hostapd(jobs: int, stage: Path) -> None:
    """hostapd + hostapd_cli static against musl, built once into TOOLS_BIN (delete to rebuild); /usr/sbin/dot1x runs them."""
    TOOLS_BIN.mkdir(parents=True, exist_ok=True)
    progs = ("hostapd", "hostapd_cli")
    if not all((TOOLS_BIN / n).exists() for n in progs):
        src = unpack(HOSTAPD, WORK / "src") / "hostapd"
        (src / ".config").write_text(HOSTAPD_CONFIG)
        # CFLAGS through the environment: the Makefile adds its include paths with +=, a command-line CFLAGS drops them
        env = dict(os.environ, CFLAGS=" ".join([*ARCH_FLAGS, "-MMD", "-ffunction-sections", "-fdata-sections"]),
                   LDFLAGS="-static -Wl,--gc-sections")
        run(["make", f"-j{jobs}", f"CC={CROSS}gcc", *progs], cwd=src, env=env)
        for n in progs:
            run([f"{CROSS}strip", str(src / n)])
            shutil.copy2(src / n, TOOLS_BIN / n)
    dst = stage / "usr/sbin"
    dst.mkdir(parents=True, exist_ok=True)
    for n in progs:
        static_only(TOOLS_BIN / n)
        shutil.copy2(TOOLS_BIN / n, dst / n)
    log(f"hostapd staged: hostapd {(dst / 'hostapd').stat().st_size} B, hostapd_cli {(dst / 'hostapd_cli').stat().st_size} B")


def install_sfpwatch(stage: Path) -> None:
    """sfpwatch (awto-sfp-core sfpwatch/, POSIX sh) -> /usr/sbin; /etc/sfpwatch.conf port list generated from hwdb (SFP ports only)."""
    src = SFP_CORE / "sfpwatch/sfpwatch"
    if not src.exists():
        raise SystemExit(f"{src} missing: clone awto-au/awto-sfp-core beside this repo or set AWTO_SFP_CORE_REPO")
    dst = stage / "usr/sbin/sfpwatch"
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dst)
    sys.path.insert(0, str(ROOT / "scripts"))
    import hwdb
    db = hwdb.lite()
    ports = [(db.netdev(p["front"]), p["front"]) for p in db.ports if p["front"] >= 49 and p.get("linux", "").startswith("xe")]
    # kernel sfp driver names the DDM hwmon after the DT node: sfp-49 -> sfp_49
    (stage / "etc/sfpwatch.conf").write_text("# generated by scripts/build_rootfs.py (install_sfpwatch); do not edit\n"
                                             f'SFPWATCH_PORTS="{" ".join(f"{n}=sfp_{f}" for n, f in ports)}"\n')
    log(f"sfpwatch staged: {dst.stat().st_size} B, ports {[n for n, _ in ports]}")


def build_tools(jobs: int, stage: Path) -> None:
    """Static test tools (#84) into stage/usr/bin; each is built once into TOOLS_BIN (delete to rebuild)."""
    TOOLS_BIN.mkdir(parents=True, exist_ok=True)
    flags = " ".join(ARCH_FLAGS)
    cc = " ".join(cc_cmd())
    if not (TOOLS_BIN / "memtester").exists():
        src = unpack(MEMTESTER, WORK / "src")
        (src / "conf-cc").write_text(f"{CROSS}gcc {flags} -O2 -Wno-parentheses -DPOSIX -D_POSIX_C_SOURCE=200809L -D_FILE_OFFSET_BITS=64 -DTEST_NARROW_WRITES -c\n")
        (src / "conf-ld").write_text(f"{CROSS}gcc -static -s\n")
        run(["make", f"-j{jobs}", "memtester"], cwd=src)
        shutil.copy2(src / "memtester", TOOLS_BIN / "memtester")
    if not (TOOLS_BIN / "tinymembench").exists():
        src = unpack(TINYMEMBENCH, WORK / "src")
        run(["make", f"-j{jobs}", f"CC={cc} -O2"], cwd=src)  # NEON paths are #ifdef'd out (no VFP/NEON on this SKU)
        run([f"{CROSS}strip", str(src / "tinymembench")])
        shutil.copy2(src / "tinymembench", TOOLS_BIN / "tinymembench")
    if not (TOOLS_BIN / "cyclictest").exists():
        stub = ROOT / "tools/numa-stub"
        obj = WORK / "numa-stub"
        obj.mkdir(parents=True, exist_ok=True)
        run([f"{CROSS}gcc", *ARCH_FLAGS, "-c", str(stub / "numa.c"), "-o", str(obj / "numa.o")])
        run([f"{CROSS}ar", "rcs", str(obj / "libnuma.a"), str(obj / "numa.o")])
        src = unpack(RTTESTS, WORK / "src")
        run(["patch", "-p1", "-i", str(ROOT / "tools/rt-tests-musl.patch")], cwd=src)  # raw sched_* syscalls (musl ENOSYS)
        cyc = src / "src/cyclictest/cyclictest.c"  # musl already defines sigev_notify_thread_id
        cyc.write_text(cyc.read_text().replace("#define sigev_notify_thread_id _sigev_un._tid",
                                               "#ifndef sigev_notify_thread_id\n#define sigev_notify_thread_id _sigev_un._tid\n#endif"))
        run(["make", f"-j{jobs}", f"CC={CROSS}gcc", f"AR={CROSS}ar", "no_libcpupower=1", "PYLIB=x",
             f"CFLAGS={' '.join(ARCH_FLAGS)} -I{stub} -I{src}/src/include -include musl-sched.h", f"LDFLAGS=-static -L{obj}", "cyclictest"], cwd=src)
        run([f"{CROSS}strip", str(src / "cyclictest")])
        shutil.copy2(src / "cyclictest", TOOLS_BIN / "cyclictest")
    for name in ("us48bench", "rngtest", "pktblast"):  # our own, rebuilt every time (a second)
        run([*cc_cmd(), "-Wall", "-Wextra", "-o", str(TOOLS_BIN / name), str(ROOT / f"tools/{name}.c")])
        run([f"{CROSS}strip", str(TOOLS_BIN / name)])
    dst = stage / "usr/bin"
    dst.mkdir(parents=True, exist_ok=True)
    for name in ("memtester", "tinymembench", "cyclictest", "us48bench", "rngtest", "pktblast"):
        shutil.copy2(TOOLS_BIN / name, dst / name)
    log("tools staged: " + ", ".join(f"{n} {(dst / n).stat().st_size} B" for n in ("memtester", "tinymembench", "cyclictest", "us48bench", "rngtest", "pktblast")))


def build_informd(stage: Path) -> None:
    """tools/informd.c (open UniFi inform agent, static, no libraries) -> /usr/sbin/informd (selftest: informd -T)."""
    dst = stage / "usr/sbin/informd"
    dst.parent.mkdir(parents=True, exist_ok=True)
    run([*cc_cmd(), "-std=c11", "-Wall", "-Wextra", "-Werror", "-o", str(dst), str(ROOT / "tools/informd.c")])
    run([f"{CROSS}strip", str(dst)])


def build_loopd(stage: Path) -> None:
    """tools/loopd.c (loop protection, UniFi keepalive) -> /usr/sbin/loopd, tools/radauth.c (802.1X MAB) -> /usr/sbin/radauth
    (selftests: loopd -T, radauth -T)."""
    for n in ("loopd", "radauth"):
        dst = stage / "usr/sbin" / n
        dst.parent.mkdir(parents=True, exist_ok=True)
        run([*cc_cmd(), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-o", str(dst), str(ROOT / f"tools/{n}.c")])
        run([f"{CROSS}strip", str(dst)])


def build_fw_verify(stage: Path) -> None:
    """tools/fw-verify.c (Ed25519 check of the update manifest, TweetNaCl) -> /usr/sbin/fw-verify (selftest: fw-verify -T).
    The two -Wno- cover the unchanged TweetNaCl source (tools/tweetnacl/)."""
    dst = stage / "usr/sbin/fw-verify"
    dst.parent.mkdir(parents=True, exist_ok=True)
    run([*cc_cmd(), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-sign-compare", "-Wno-unterminated-string-initialization",
         "-o", str(dst), str(ROOT / "tools/fw-verify.c")])
    run([f"{CROSS}strip", str(dst)])


def write_conf(stage: Path) -> None:
    """/etc/us48.conf (sourced by us48-health + us48-selftest): netdev roles and register addresses from hwdb, expected CPU MHz."""
    sys.path.insert(0, str(ROOT / "scripts"))
    import hwdb
    db = hwdb.lite()
    mhz = re.search(r"^CONFIG_US48_CPU_MHZ=(\d+)", (ROOT / "uboot-port/configs/us48_defconfig").read_text(), re.M)
    sfp = [db.netdev(p["front"]) for p in db.ports if p["front"] >= 49 and p.get("linux", "").startswith("xe")]
    probe = db.probe_netdevs(1)
    if not (mhz and sfp and probe):
        raise SystemExit(f"us48.conf: cpu_mhz={mhz and mhz.group(1)} sfp={sfp} unit1_probe={probe}: hwdb/uboot-port facts missing")
    head = subprocess.run(["git", "rev-parse", "--short", "HEAD"], capture_output=True, text=True, cwd=ROOT).stdout.strip()
    dirty = subprocess.run(["git", "status", "--porcelain"], capture_output=True, text=True, cwd=ROOT).stdout.strip()
    full = hwdb.default()
    conf = "\n".join([
        "# generated by scripts/build_rootfs.py (write_conf); do not edit",
        f"IMAGE_ID={head}{'-dirty' if dirty else ''}_{time.strftime('%Y%m%d-%H%M%S')}",
        f"EXPECT_CPU_MHZ={mhz.group(1)}",
        f"NET_MGMT=\"{db.mgmt_netdev()}\"",
        f"NET_SFP=\"{' '.join(sfp)}\"",
        f"NET_PROBE=\"{' '.join(probe)}\"",
        f"RESET_REASON_ADDR={hex(full.addr('sdk_iproc.DMU_PCU_IPROC_RESET_REASON'))}",
        f"CRU_REASON_ADDR={hex(full.addr('sdk_iproc.DMU_PCU_CRU_RESET_REASON'))}",
        ""])
    (stage / "etc/us48.conf").write_text(conf)
    log("us48.conf: " + conf.replace("\n", " ; "))


def build(stage: Path, jobs: int = os.cpu_count() or 4, tools: bool = False) -> None:
    stage = stage.resolve()
    """Stage = busybox + dropbear + overlay + authorized_keys (+ test tools). Modules/firmware are added by build_mainline.py."""
    if stage.exists():
        shutil.rmtree(stage)
    for d in ("dev", "proc", "sys", "tmp", "run", "root/.ssh", "etc/dropbear", "lib/modules", "lib/firmware", "mnt"):
        (stage / d).mkdir(parents=True, exist_ok=True)
    ensure_toolchain(jobs)
    build_busybox(jobs, stage)
    build_dropbear(jobs, stage)
    build_bridge(jobs, stage)
    build_ethtool(jobs, stage)
    (stage / "etc").mkdir(exist_ok=True)
    build_lldpd(jobs, stage)
    build_netsnmp(jobs, stage)
    build_mstpd(stage)
    build_hostapd(jobs, stage)
    install_sfpwatch(stage)
    build_informd(stage)
    build_loopd(stage)
    build_fw_verify(stage)
    if tools:
        build_nft(jobs, stage)
        build_tools(jobs, stage)
    shutil.copytree(SRC / "overlay", stage, symlinks=True, dirs_exist_ok=True)
    write_conf(stage)
    if os.environ.get("US48_RAMTEST"):  # RAM-test image: rc.sh leaves the awto-cfg flash partition alone
        (stage / "etc/ramtest").touch()
    # US48_AUTHORIZED_KEYS: the builder's own keys in place of the repository's (whoever holds a key is root on the switch)
    keys = Path(os.environ.get("US48_AUTHORIZED_KEYS") or SRC / "authorized_keys")
    shutil.copy2(keys, stage / "root/.ssh/authorized_keys")
    (stage / "root").chmod(0o700)
    (stage / "root/.ssh").chmod(0o700)
    (stage / "root/.ssh/authorized_keys").chmod(0o600)
    # Firmware updates from a feed (usr/sbin/fw-update): the public half of the release signing key and the feed URL.
    # Without the key the switch installs no update from a feed; without a URL it needs /config/fw-feed.
    for env, name in (("US48_FW_PUBKEY", "fw-sign.pub"), ("US48_FW_FEED", "fw-feed")):
        v = os.environ.get(env)
        if v:
            (stage / "etc" / name).write_text(Path(v).read_text() if env == "US48_FW_PUBKEY" else v.strip() + "\n")
    size = sum(f.stat().st_size for f in stage.rglob("*") if f.is_file() and not f.is_symlink())
    log(f"rootfs staged in {stage}: {size} B of files (before modules/firmware)")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--stage", type=Path, default=ROOT / "tmp/mainline/rootfs")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--tools", action="store_true",
                    help="also stage the static test tools (memtester, cyclictest, tinymembench, us48bench, rngtest)")
    ap.add_argument("--toolchain-only", action="store_true", help="build the musl cross toolchain, then exit")
    ap.add_argument("--regen-busybox-config", action="store_true",
                    help="rewrite mainline/rootfs/busybox.config from busybox defconfig + BUSYBOX_OPTS, then exit")
    a = ap.parse_args()
    if a.regen_busybox_config:
        ensure_toolchain(a.jobs)
        src = unpack(BUSYBOX, WORK / "src")
        busybox_config(src, regen=True)
        return 0
    if a.toolchain_only:
        ensure_toolchain(a.jobs)
        return 0
    build(a.stage, a.jobs, tools=a.tools)
    return 0


if __name__ == "__main__":
    sys.exit(main())
