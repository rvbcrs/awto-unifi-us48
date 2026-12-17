#!/usr/bin/env python3
"""build_uboot — second-stage mainline U-Boot for the UniFi US-48-500W (BCM53344), issue #46.

- Tree: tmp/u-boot-v2026.07 = detached worktree of the machine U-Boot store (#45) at TAG, reached via the
  gitignored symlink tmp/u-boot-store (or $US48_UBOOT_STORE / --store). Never a clone, never gc in the store.
- Shared core: common/bcm-cmic/ staged read-only into lib/bcm-cmic by scripts/sync_bcm_cmic.py every build.
- Scaffold: uboot-port/ (tracked) is copied into the tree every build; uboot-port/patches/*.patch are
  applied with git apply after the tree is reset to pristine, then PATCH_MARKERS are verified.
- Build: out of tree in tmp/uboot-build, Fedora cross gcc (arm-linux-gnu-), STAGING_DIR = empty dir.
- Output: tmp/uboot/us48-uboot-chain.bin = legacy uImage (ARM/Linux/kernel, load = entry = TEXT_BASE)
  wrapping u-boot-dtb.bin, for stock `loady 0x01000000; bootm 0x01000000`.
- Logs: tmp/logs/build_uboot.log.

- Target us48-a2 (#83, docs/a2-uboot.md): configs/us48_a2_defconfig + arch/arm/dts/us48-a2.dts, build dir tmp/uboot-build-a2,
  output tmp/uboot/us48-a2-uboot.bin = raw u-boot-dtb.bin (load = entry = hwdb a2_carveout base).
  The DT header us48-a2-hwdb.h is generated from hwdb here.

Usage: build_uboot.py [--target us48|us48-a2] [--tree DIR] [--clean] [--save-patches] [--jobs N] [--cpu-mhz N] [--stock]
  --save-patches   write the tree's tracked-file diffs to uboot-port/patches/000N-*.patch (PATCH_SETS), then exit
  --clean          remove the build dir first
"""

import argparse
import collections
import os
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path


def repo_root() -> Path:
    env = os.environ.get("US48_REPO")
    if env:
        return Path(env)
    r = subprocess.run(["git", "rev-parse", "--show-toplevel"], capture_output=True, text=True,
                       cwd=Path(__file__).resolve().parent)
    if r.returncode == 0 and r.stdout.strip():
        return Path(r.stdout.strip())
    return Path(__file__).resolve().parent.parent


ROOT = repo_root()
TAG = "v2026.07"
TREE = Path(os.environ.get("US48_UBOOT_TREE", ROOT / f"tmp/u-boot-{TAG}"))  # --tree: private worktree for parallel builds
STORE_LINK = ROOT / "tmp/u-boot-store"  # symlink -> machine U-Boot store; no host path in this repo
SCAFFOLD = ROOT / "uboot-port"
PATCHES = SCAFFOLD / "patches"
BUILD = ROOT / "tmp/uboot-build"
OUTDIR = ROOT / "tmp/uboot"
OUT = OUTDIR / "us48-uboot-chain.bin"
LOG = ROOT / "tmp/logs/build_uboot.log"
CROSS = "arm-linux-gnu-"  # dnf: gcc-arm-linux-gnu binutils-arm-linux-gnu
STAGING = OUTDIR / "staging"
MKUIMAGE = ROOT / "scripts/mkuimage.py"
LOADADDR = 0x04000000  # = CONFIG_TEXT_BASE in us48_defconfig, checked after the build
DEFCONFIG = "us48_defconfig"
CFG_OPTS: list = []  # extra scripts/config args applied after the defconfig (--cpu-mhz)
from autochain_env import UBOOT_READ_BYTES as ENV_READ  # `sf read` size in the flashed env bootcmd (docs/autochain.md, #164)
MAX_IMAGE = 0x200000  # the 2 MiB uboot slot; above ENV_READ the image can be built and RAM-booted but not flashed
# worktree add: ~9k files, seconds; store git calls are local
GIT_TIMEOUT = 120
# stall guard (awto-dan#53): no output for STALL_S = hung; backstop = 3x a ~2 min cold build
STALL_S, BUILD_CAP_S = 60, 600
NICE = ["nice", "-n", "19", "ionice", "-c3"]

# scaffold path -> tree path (new files only; hooks into upstream files are in patches/)
FILES = {
    "arch/arm/dts/us48-uboot.dts": "arch/arm/dts/us48-uboot.dts",
    "board/ubiquiti/us48/Kconfig": "board/ubiquiti/us48/Kconfig",
    "board/ubiquiti/us48/Makefile": "board/ubiquiti/us48/Makefile",
    "board/ubiquiti/us48/MAINTAINERS": "board/ubiquiti/us48/MAINTAINERS",
    "board/ubiquiti/us48/board.c": "board/ubiquiti/us48/board.c",
    "board/ubiquiti/us48/sram_clk.c": "board/ubiquiti/us48/sram_clk.c",
    "board/ubiquiti/us48/fan.c": "board/ubiquiti/us48/fan.c",
    "board/ubiquiti/us48/us48_fan.h": "board/ubiquiti/us48/us48_fan.h",
    "board/ubiquiti/us48/pcie.c": "board/ubiquiti/us48/pcie.c",
    "board/ubiquiti/us48/poe.c": "board/ubiquiti/us48/poe.c",
    "board/ubiquiti/us48/us48_pcie.h": "board/ubiquiti/us48/us48_pcie.h",
    "board/ubiquiti/us48/us48_sram_clk.h": "board/ubiquiti/us48/us48_sram_clk.h",
    "include/configs/us48.h": "include/configs/us48.h",
    "cmd/bcm_cmic.c": "cmd/bcm_cmic.c",
    "cmd/us48boot.c": "cmd/us48boot.c",
    "drivers/net/us48_cmic_eth.c": "drivers/net/us48_cmic_eth.c",
    "configs/us48_defconfig": "configs/us48_defconfig",
    "configs/us48_a2_defconfig": "configs/us48_a2_defconfig",
    "arch/arm/dts/us48-a2.dts": "arch/arm/dts/us48-a2.dts",
}
A2_DTS_HDR = "arch/arm/dts/us48-a2-hwdb.h"  # generated from hwdb, untracked in the tree
# tree path -> (marker, patch that supplies it)
PATCH_MARKERS = {
    "arch/arm/Kconfig": ("config TARGET_US48", "0001-arm-add-TARGET_US48.patch"),
    "lib/Makefile": ("bcm-cmic/", "0002-lib-wire-bcm-cmic.patch"),
    "lib/Kconfig": ("lib/bcm-cmic/Kconfig", "0002-lib-wire-bcm-cmic.patch"),
    "cmd/Makefile": ("CONFIG_TARGET_US48) += us48boot.o", "0003-cmd-wire-bcm-cmic.patch"),
    "cmd/sf.c": ("disabled in this build (read-only)", "0004-cmd-sf-read-only.patch"),
    "Makefile": ('\\"awto-uboot \\" PLAIN_VERSION', "0007-version-awto-uboot.patch"),
    "drivers/net/Makefile": ("CONFIG_US48_CMIC_ETH", "0005-net-build-us48-cmic-eth.patch"),
    "drivers/spi/iproc_qspi.c": ("a plain READ (0x03) has no dummy phase", "0006-spi-nor-3byte-window.patch"),
    "drivers/mtd/spi/spi-nor-core.c": ("SNOR_F_4B_WINDOW", "0006-spi-nor-3byte-window.patch"),
    "include/linux/mtd/spi-nor.h": ("SNOR_F_4B_WINDOW", "0006-spi-nor-3byte-window.patch"),
}
# patch file -> (subject, tracked files it covers); --save-patches writes one patch per entry
PATCH_SETS = {
    "0001-arm-add-TARGET_US48.patch": ("arm: add TARGET_US48 and source the board Kconfig", ["arch/arm/Kconfig"]),
    "0002-lib-wire-bcm-cmic.patch": ("lib: hook lib/bcm-cmic (staged by sync_bcm_cmic.py)", ["lib/Kconfig", "lib/Makefile"]),
    "0003-cmd-wire-bcm-cmic.patch": ("cmd: build bcm_cmic.c and us48boot.c", ["cmd/Makefile"]),
    "0004-cmd-sf-read-only.patch": ("cmd: sf accepts probe and read only (us48 never writes flash)", ["cmd/sf.c"]),
    "0005-net-build-us48-cmic-eth.patch": ("net: build us48_cmic_eth.c", ["drivers/net/Makefile"]),
    "0007-version-awto-uboot.patch": ("version: banner says awto-uboot instead of U-Boot", ["Makefile"]),
    "0006-spi-nor-3byte-window.patch": (
        "spi: iproc_qspi no divide by zero on a plain READ; spi-nor keeps EN4B-only 32 MiB parts in 3-byte mode, 4-byte mode only inside one read",
        ["drivers/spi/iproc_qspi.c", "drivers/mtd/spi/spi-nor-core.c", "include/linux/mtd/spi-nor.h"]),
}
# Make a file in the tree dirty that is not meant to be: only these tracked files may differ from TAG
EXPECTED_DIRTY = {f for _, fs in PATCH_SETS.values() for f in fs}
NET_OVERRIDES: list = []
SYNC = ROOT / "scripts/sync_bcm_cmic.py"
CORE_DIR = "lib/bcm-cmic"  # staged shared core, untracked in the tree


def log(msg: str) -> None:
    line = f"[{time.strftime('%Y-%m-%dT%H:%M:%S%z')}] {msg}"
    print(line, flush=True)
    with LOG.open("a") as f:
        f.write(line + "\n")


def die(msg: str, rc: int = 1):
    log("ABORT: " + msg)
    sys.exit(rc)


def git(*args, cwd=None, timeout=GIT_TIMEOUT, check=True) -> subprocess.CompletedProcess:
    try:
        r = subprocess.run(["git", *args], cwd=cwd or TREE, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        die(f"git {args[0]} gave no result within {timeout} s")
    if check and r.returncode:
        die(f"git {' '.join(args)}: {r.stderr.strip()}")
    return r


def ensure_tree(store: Path) -> None:
    if (TREE / ".git").exists():
        return
    if not store.exists():
        die(f"no U-Boot store: link tmp/u-boot-store to it, or set $US48_UBOOT_STORE / --store (#45)")
    if git("rev-parse", "-q", "--verify", f"refs/tags/{TAG}", cwd=store, check=False).returncode:
        die(f"tag {TAG} not in the store {store}")
    git("worktree", "prune", cwd=store)
    git("worktree", "add", "--detach", str(TREE), TAG, cwd=store, timeout=300)
    log(f"worktree {TREE.relative_to(ROOT)} @ {TAG}")


def reset_tree() -> None:
    """Pristine tree: tracked files back to TAG, staged new files removed. Nothing else edits this tree."""
    git("checkout", "-q", "-f", TAG, "--", ".")
    for dst in FILES.values():
        p = TREE / dst
        if p.exists():
            p.unlink()
    (TREE / A2_DTS_HDR).unlink(missing_ok=True)
    shutil.rmtree(TREE / "board/ubiquiti", ignore_errors=True)
    shutil.rmtree(TREE / CORE_DIR, ignore_errors=True)
    log(f"reset {TREE.relative_to(ROOT)} to {TAG}")


def stage() -> None:
    reset_tree()
    for p in sorted(PATCHES.glob("0*.patch")):
        git("apply", "--whitespace=nowarn", str(p))
        log(f"applied {p.name}")
    for src, dst in FILES.items():
        d = TREE / dst
        d.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(SCAFFOLD / src, d)
    write_a2_dts_header()
    # generated hwdb constants (single source), staged beside the board files
    shutil.copy2(ROOT / "hwdb/gen/us48_hwdb.h", TREE / "board/ubiquiti/us48/us48_hwdb.h")
    shutil.copy2(ROOT / "hwdb/firmware/bcm59111-v21.bin", TREE / "board/ubiquiti/us48/bcm59111-v21.bin")  # poe.c .incbin
    log(f"staged {len(FILES)} files from uboot-port/ + hwdb/gen/us48_hwdb.h")
    r = subprocess.run([sys.executable, "-I", str(SYNC), "stage", "uboot", "--dest", str(TREE / CORE_DIR)],
                       capture_output=True, text=True, env=dict(os.environ, US48_REPO=str(ROOT)))
    if r.returncode:
        die(f"sync_bcm_cmic: {r.stdout.strip()} {r.stderr.strip()}")
    missing = [f"  {rel}: no {m!r}, supplied by patches/{p}" for rel, (m, p) in PATCH_MARKERS.items()
               if m not in (TREE / rel).read_text()]
    if missing:
        die("tree is not at the expected patch state:\n" + "\n".join(missing))
    dirty = {x[3:] for x in git("status", "--porcelain", "--untracked-files=no").stdout.splitlines()}
    if dirty - EXPECTED_DIRTY:
        die(f"unexpected modified tracked files in the tree: {sorted(dirty - EXPECTED_DIRTY)}")
    log(f"verified {len(PATCH_MARKERS)} patch marker(s)")


def write_a2_dts_header() -> None:
    """DT macros for the a2 target from hwdb (same set as build_a2_linux.py, no second copy of the addresses)."""
    sys.path.insert(0, str(ROOT / "scripts"))
    import hwdb
    db = hwdb.load()
    ram, shared = db.region("a2_carveout"), db.region("a2_shared")
    if shared.base + shared.size != ram.base + ram.size:
        die("hwdb a2_shared is not the last bytes of a2_carveout")
    ram_size = ram.size - shared.size  # U-Boot RAM = carveout minus the shared MiB
    lines = ["/* generated by scripts/build_uboot.py from hwdb, do not edit */"]
    for name, base, size in (("RAM", ram.base, ram_size), ("SHARED", shared.base, shared.size),
                             ("GTIMER", db.addr("gtimer"), None)):
        lines += [f"#define A2_{name}_BASE 0x{base:x}", f"#define A2_{name}_BASE_H {base:x}"]
        if size is not None:
            lines.append(f"#define A2_{name}_SIZE 0x{size:x}")
    (TREE / A2_DTS_HDR).write_text("\n".join(lines) + "\n")
    cfg = dict(x.split("=", 1) for x in (SCAFFOLD / "configs/us48_a2_defconfig").read_text().splitlines()
               if x.startswith("CONFIG_") and "=" in x)
    text, sp = int(cfg["CONFIG_TEXT_BASE"], 0), int(cfg["CONFIG_CUSTOM_SYS_INIT_SP_ADDR"], 0)
    if text != ram.base:
        die(f"us48_a2_defconfig TEXT_BASE {text:#x} != hwdb a2_carveout base {ram.base:#x}")
    if not ram.base < sp <= ram.base + ram_size:
        die(f"us48_a2_defconfig init SP {sp:#x} outside the U-Boot RAM")
    log(f"staged {A2_DTS_HDR}: RAM {ram.base:#x}+{ram_size:#x}, shared {shared.base:#x}")


def save_patches() -> None:
    PATCHES.mkdir(parents=True, exist_ok=True)
    for name, (subject, files) in PATCH_SETS.items():
        diff = git("diff", "--no-ext-diff", "--", *files).stdout
        if not diff:
            die(f"no tracked changes in the tree for {name}")
        head = (f"Subject: {subject}\n\nBase: U-Boot {TAG}. Other files are staged from uboot-port/ by "
                "scripts/build_uboot.py.\n\n")
        (PATCHES / name).write_text(head + diff)
        log(f"wrote patches/{name}")


def make_env() -> dict:
    (STAGING / "usr/include").mkdir(parents=True, exist_ok=True)
    return dict(os.environ, ARCH="arm", CROSS_COMPILE=str(CROSS), STAGING_DIR=str(STAGING))


def run(cmd, cwd=None) -> int:
    """Run cmd, tee output to the console and LOG. Stall (no output) and overall caps kill it."""
    log("$ " + " ".join(map(str, cmd)))
    t0 = time.monotonic()
    tail = collections.deque(maxlen=40)
    p = subprocess.Popen(cmd, cwd=cwd or TREE, env=make_env(), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True, errors="replace")
    last = [time.monotonic()]
    why = []

    def watch() -> None:
        while p.poll() is None:
            time.sleep(1)
            now = time.monotonic()
            if now - last[0] > STALL_S:
                why.append(f"stall: no output for {STALL_S} s, last line {tail[-1].strip() if tail else '(none)'!r}, "
                           f"loadavg {os.getloadavg()[0]:.1f}")
            elif now - t0 > BUILD_CAP_S:
                why.append(f"overall cap {BUILD_CAP_S} s exceeded")
            if why:
                p.kill()
                return

    threading.Thread(target=watch, daemon=True).start()
    with LOG.open("a") as f:
        for line in p.stdout:
            last[0] = time.monotonic()
            f.write(line)
            tail.append(line)
    rc = p.wait()
    if why:
        log(f"KILLED {' '.join(map(str, cmd))}: {why[0]}")
        return 124
    log(f"exit {rc} ({time.monotonic() - t0:.0f} s)")
    if rc:
        log("last lines:")
        for line in tail:
            log("  | " + line.rstrip())
    return rc


A2 = False  # --target us48-a2
A2_WANT = ("CONFIG_US48_A2=y", "CONFIG_SKIP_LOWLEVEL_INIT=y", "CONFIG_ARM_DCC=y", "CONFIG_ARM_GLOBAL_TIMER=y",
           "CONFIG_US48_L2=y", "CONFIG_SYS_L2_PL310=y", "CONFIG_CMD_BOOTZ=y", "CONFIG_CMD_BOOTM=y",
           "# CONFIG_BCM_CMIC is not set", "# CONFIG_NET is not set", "# CONFIG_US48_PCIE is not set",
           "# CONFIG_US48_FAN is not set")
A2_FORBID = ("CONFIG_SPI_FLASH=y", "CONFIG_DM_ETH=y", "CONFIG_CMD_TFTPBOOT=y", "CONFIG_WDT=y", "CONFIG_US48_CMIC_ETH=y")


def ident() -> str:
    r = subprocess.run(["git", "rev-parse", "--short", "HEAD"], capture_output=True, text=True, cwd=ROOT)
    dirty = subprocess.run(["git", "status", "--porcelain", "--", "uboot-port"], capture_output=True, text=True,
                           cwd=ROOT).stdout.strip()
    return f" {'us48-a2' if A2 else 'us48'}-{r.stdout.strip()}{'-mod' if dirty else ''}"


def build(jobs: int) -> int:
    BUILD.mkdir(parents=True, exist_ok=True)
    o = f"O={BUILD}"
    if run(NICE + ["make", o, DEFCONFIG]):
        return 1
    # ident in the banner = repo revision; changes every commit, so not a defconfig line
    ident_str = ident()
    # net defaults: override at build time with $US48_IPADDR / $US48_SERVERIP / $US48_GATEWAYIP
    for var, key in () if A2 else (("US48_IPADDR", "IPADDR"), ("US48_SERVERIP", "SERVERIP"), ("US48_GATEWAYIP", "GATEWAYIP")):
        if os.environ.get(var):
            log(f"{key} = {os.environ[var]} (from ${var})")
            NET_OVERRIDES.append((key, os.environ[var]))
    if run([str(TREE / "scripts/config"), "--file", str(BUILD / ".config"), "--set-str", "IDENT_STRING", ident_str]):
        return 1
    for key, val in NET_OVERRIDES:
        if run([str(TREE / "scripts/config"), "--file", str(BUILD / ".config"), "--set-str", key, val]):
            return 1
    for opt in CFG_OPTS:
        if run([str(TREE / "scripts/config"), "--file", str(BUILD / ".config")] + opt):
            return 1
    if run(NICE + ["make", o, "olddefconfig"]):
        return 1
    cfg = (BUILD / ".config").read_text().splitlines()
    for want in A2_WANT + (f"CONFIG_TEXT_BASE=0x{LOADADDR:08x}",) if A2 else ("CONFIG_TARGET_US48=y", "CONFIG_SKIP_LOWLEVEL_INIT=y", "CONFIG_WDT_SP805=y", "CONFIG_WATCHDOG=y",
                 "CONFIG_ARM_GLOBAL_TIMER=y", "CONFIG_SYSRESET_SYSCON=y", "CONFIG_CMD_LOADB=y", "CONFIG_CMD_SF=y", "CONFIG_IPROC_QSPI=y",
                 "CONFIG_SPI_FLASH_MACRONIX=y", "CONFIG_CMD_BCM_CMIC=y", "CONFIG_US48_CMIC_ETH=y", "CONFIG_CMD_TFTPBOOT=y", "CONFIG_CMD_PING=y", "# CONFIG_SPI_FLASH_UNLOCK_ALL is not set",
                 f"CONFIG_TEXT_BASE=0x{LOADADDR:08x}"):
        if want not in cfg:
            die(f"{want} missing from the final .config")
    for bad in A2_FORBID if A2 else ():
        if bad in cfg:
            die(f"{bad} must be off for the a2 target (#83)")
    r = subprocess.run([sys.executable, "-I", str(SYNC), "check", "--dest", str(TREE / CORE_DIR)], capture_output=True,
                       text=True, env=dict(os.environ, US48_REPO=str(ROOT)))
    log(r.stdout.strip())
    if r.returncode:
        die("staged lib/bcm-cmic differs from common/bcm-cmic right before make (#128)")
    if run(NICE + ["make", o, f"-j{jobs}"]):
        return 1
    return 0


def pack() -> None:
    binp = BUILD / "u-boot-dtb.bin"
    if not binp.exists():
        die(f"{binp} not built")
    OUTDIR.mkdir(parents=True, exist_ok=True)
    if A2:
        shutil.copyfile(binp, OUT)  # raw: us48_a2 mode=uboot copies it to the carveout base and releases a2 there
        log(f"u-boot-dtb.bin {binp.stat().st_size} B -> {OUT.relative_to(ROOT)} (raw, load = entry = {LOADADDR:#x})")
        return
    r = subprocess.run([sys.executable, "-I", str(MKUIMAGE), str(binp), str(OUT), "--load", hex(LOADADDR),
                        "--name", "us48-uboot"], capture_output=True, text=True)
    if r.returncode:
        die(f"mkuimage: {r.stderr.strip()}")
    log(r.stdout.strip())
    log(f"u-boot-dtb.bin {binp.stat().st_size} B, chain image {OUT.stat().st_size} B -> {OUT.relative_to(ROOT)}")
    if OUT.stat().st_size > ENV_READ:
        log(f"WARN: image {OUT.stat().st_size} B > {ENV_READ} B read by the env bootcmd: do NOT flash (bootm CRC fails), RAM boot only (#78)")
    if OUT.stat().st_size > MAX_IMAGE:
        die(f"chain image over the {MAX_IMAGE} B budget (2 MiB uboot slot)")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--jobs", type=int, default=os.cpu_count())
    ap.add_argument("--clean", action="store_true")
    ap.add_argument("--save-patches", action="store_true")
    ap.add_argument("--store", type=Path, default=Path(os.environ.get("US48_UBOOT_STORE", STORE_LINK)),
                    help="machine U-Boot store (default $US48_UBOOT_STORE, else tmp/u-boot-store)")
    ap.add_argument("--target", choices=("us48", "us48-a2"), default="us48",
                    help="us48-a2: awto-uboot for unit 1's A9, out tmp/uboot/us48-a2-uboot.bin (docs/a2-uboot.md)")
    ap.add_argument("--tree", type=Path, help="private U-Boot worktree (default tmp/u-boot-TAG); for builds in parallel")
    ap.add_argument("--stock", action="store_true",
                    help="RAM-load variant with the us48stock command (reads kernel1, boots stock, #78); out tmp/uboot/us48-uboot-stock.bin, never flash")
    ap.add_argument("--stock-no-u1", action="store_true",
                    help="with --stock: no unit 1 access before us48stock (no PCIe/PERST#, no CMIC probe, no fan frames); out tmp/uboot/us48-uboot-stock-nou1.bin")
    ap.add_argument("--cpu-mhz", type=int, help="RAM-boot variant: CONFIG_US48_CPU_MHZ=N + CPU_REENTRY, out tmp/uboot/us48-uboot-cpuN.bin (docs/cpu-sweep.md)")
    ap.add_argument("--axi-mhz", type=int, choices=(400, 500, 667, 750, 800),
                    help="with --cpu-mhz: CONFIG_US48_AXI_MHZ (GENPLL ch3 from SRAM, APB = AXI/4), out ...-cpuN-axiM.bin (#17)")
    a = ap.parse_args()
    global BUILD, OUT, TREE, DEFCONFIG, LOADADDR, A2
    if a.tree:
        TREE = a.tree.resolve()
    if a.target == "us48-a2":
        A2, DEFCONFIG, BUILD, OUT = True, "us48_a2_defconfig", ROOT / "tmp/uboot-build-a2", OUTDIR / "us48-a2-uboot.bin"
        LOADADDR = 0x08000000  # = CONFIG_TEXT_BASE of us48_a2_defconfig = hwdb a2_carveout base, both checked
    if a.stock:
        BUILD, OUT = ROOT / "tmp/uboot-build-stock", OUTDIR / "us48-uboot-stock.bin"
        CFG_OPTS.append(["--enable", "US48_STOCKBOOT"])
        CFG_OPTS.append(["--enable", "LZMA"])  # stock kernel1 is an lzma uImage
        if a.stock_no_u1:
            BUILD, OUT = ROOT / "tmp/uboot-build-stock-nou1", OUTDIR / "us48-uboot-stock-nou1.bin"
            CFG_OPTS.append(["--enable", "US48_STOCK_NO_U1"])
    if a.cpu_mhz:
        BUILD = ROOT / f"tmp/uboot-build-cpu{a.cpu_mhz}"
        OUT = OUTDIR / f"us48-uboot-cpu{a.cpu_mhz}.bin"
        CFG_OPTS.append(["--set-val", "US48_CPU_MHZ", str(a.cpu_mhz)])
        CFG_OPTS.append(["--enable", "US48_CPU_REENTRY"])
    if a.axi_mhz:
        if not a.cpu_mhz:
            sys.exit("--axi-mhz needs --cpu-mhz (RAM-boot variant chained from the flashed awto-uboot)")
        BUILD = ROOT / f"tmp/uboot-build-cpu{a.cpu_mhz}-axi{a.axi_mhz}"
        OUT = OUTDIR / f"us48-uboot-cpu{a.cpu_mhz}-axi{a.axi_mhz}.bin"
        CFG_OPTS.append(["--set-val", "US48_AXI_MHZ", str(a.axi_mhz)])
        CFG_OPTS.append(["--enable", "US48_SRAM_CLK"])
        CFG_OPTS.append(["--enable", "US48_SRAM_CLK_GENPLL"])
    LOG.parent.mkdir(parents=True, exist_ok=True)
    ensure_tree(a.store)
    if a.save_patches:
        save_patches()
        return 0
    if a.clean:
        shutil.rmtree(BUILD, ignore_errors=True)
    stage()
    if build(a.jobs):
        log("BUILD FAILED")
        return 1
    pack()
    return 0


if __name__ == "__main__":
    sys.exit(main())
