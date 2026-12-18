#!/usr/bin/env python3
"""gen_bcm_hr2_sdk_data: register/memory names + unit 0 and 1 port maps (p2l, GE block/lane, HiGig) for the SDK-derived init -> common/bcm-cmic/bcm_cmic_hr2_sdk_data.h (#233).

Usage: python3 scripts/gen_bcm_hr2_sdk_data.py [--check]
- Registers/memories: the subset used by bcm_hr2_sdk_init.c (REGS, MEMS below), names and masks copied from regdb/hr2-regs.h
  so the file builds without regdb (awto-uboot stages common/bcm-cmic only).
- BCM_HR2_U<n>_HG_PBMP (n = unit 0, 1): logical ports with phy = higig (SDK IS_HG_PORT).
- BCM_HR2_U<n>_P2L: phys -> logical, from hwdb/board/ports.toml unit n (CPU = phys 0 / logical 0, SDK soc_hu2_get_port_mapping), -1 = unused.
- --check: fail if the file on disk differs. Log: tmp/logs/gen_bcm_hr2_sdk_data.log
"""
import pathlib
import re
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hwdb  # noqa: E402
from _cli import help_guard  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "common/bcm-cmic/bcm_cmic_hr2_sdk_data.h"
LOG = ROOT / "tmp/logs/gen_bcm_hr2_sdk_data.log"
NPHYS = 34   # SDK CUSTOM_MAPPING_ARRAY_SIZE (hurricane2.c:2196)
REGS = ["HOLCOSPKTSETLIMIT", "HOLCOSPKTRESETLIMIT", "HOLCOSMINXQCNT", "LWMCOSCELLSETLIMIT", "HOLCOSCELLMAXLIMIT",
        "DYNXQCNTPORT", "DYNRESETLIMPORT", "IBPDISCARDSETLIMIT", "DYNCELLLIMIT", "IBPPKTSETLIMIT", "IBPCELLSETLIMIT",
        "E2EFC_CNT_SET_LIMIT", "E2EFC_CNT_RESET_LIMIT", "E2EFC_CNT_DISC_LIMIT", "E2EFC_HG_MIN_TX_TIMER",
        "E2EFC_HG_MAX_TX_TIMER", "IE2E_CONTROL", "TOTALDYNCELLSETLIMIT", "TOTALDYNCELLRESETLIMIT", "PKTAGINGTIMER",
        "PKTAGINGLIMIT", "SW2_RAM_CONTROL_4", "L2_USER_ENTRY_CAM_DBGCTRL", "VLAN_SUBNET_CAM_DBGCTRL",
        "MMUPORTENABLE", "MISCCONFIG", "EGR_LOGICAL_TO_PHYSICAL_PORT_NUMBER_MAPPING", "LOG_TO_PHY_PORT_MAPPING",
        # A7 / A8 / A9
        "TOP_CORE_PLL_CTRL4", "TOP_CORE_PLL_CTRL2", "UMAC_EEE_REF_COUNT", "MII_EEE_WAKE_TIMER", "GMII_EEE_WAKE_TIMER",
        "MII_EEE_DELAY_ENTRY_TIMER", "GMII_EEE_DELAY_ENTRY_TIMER", "L2_AUX_HASH_CONTROL", "L3_AUX_HASH_CONTROL",
        "EPC_LINK_BMAP_64", "GPORT_CONFIG", "XLPORT_CONFIG", "XLPORT_SOFT_RESET", "XLPORT_MODE_REG", "XLPORT_ENABLE_REG",
        "ING_CONFIG_64", "EGR_CONFIG_1", "EGR_VLAN_CONTROL_1", "MC_CONTROL_1", "MC_CONTROL_2", "MC_CONTROL_3", "MC_CONTROL_4",
        "EGR_MC_CONTROL_1", "EGR_MC_CONTROL_2", "SW2_FP_DST_ACTION_CONTROL", "EGR_PORT", "IEGR_PORT",
        "XLPORT_LED_CHAIN_CONFIG", "TOP_CLOCKING_ENFORCE_PSG", "XLPORT_POWER_SAVE", "XLPORT_XGXS0_CTRL_REG",
        "IARB_TDM_CONTROL", "IP_TO_CMICM_CREDIT_TRANSFER", "CFAPCONFIG",
        # A11 / B2 / B3 / B5
        "EGR_VLAN_CONTROL_2", "EGR_VLAN_CONTROL_3", "VLAN_CTRL", "L2_AGE_TIMER", "SYS_MAC_LIMIT_CONTROL", "GPORT_CNTMAXSIZE",
        "RDISC", "TDBGC0", "GRFCS", "EGRDROPPKTCOUNT_COS", "CNGDROPCOUNT0", "CNGDROPCOUNT1",
        # B4
        "MAXBUCKETCONFIG", "MINBUCKETCONFIG", "MAXBUCKET", "MINBUCKET", "XQCOSARBSEL", "WRRWEIGHT_COS", "CNGCOSPKTLIMIT0",
        "CNGCOSPKTLIMIT1", "HIGIG_TRUNK_CONTROL", "HG_TRUNK_BITMAP", "HG_TRUNK_GROUP",
        # B1
        "COMMAND_CONFIG", "FRM_LENGTH", "GPORT_RSV_MASK", "GPORT_STAT_UPDATE_MASK", "PAUSE_CONTROL", "PAUSE_QUANT", "TX_IPG_LENGTH",
        "FLUSH_CONTROL", "MMUFLUSHCONTROL", "EGRMETERINGCONFIG", "COSLCCOUNT",
        "XLMAC_CTRL", "XLMAC_RX_CTRL", "XLMAC_TX_CTRL", "XLMAC_PAUSE_CTRL", "XLMAC_PFC_CTRL", "XLMAC_LLFC_CTRL", "XLMAC_RX_MAX_SIZE",
        "XLMAC_MODE", "XLMAC_RX_LSS_CTRL", "XLMAC_MACSEC_CTRL", "XLMAC_TXFIFO_CELL_CNT", "XLPORT_TXFIFO_CTRL", "XLPORT_MAC_RSV_MASK",
        "XLPORT_FAULT_LINK_STATUS", "XLPORT_MIB_RESET",
        # B6
        "STORM_CONTROL_METER_CONFIG", "STORM_CONTROL_METER_MAPPING", "EGR_IPMC_CFG2",
        "EFP_METER_CONTROL", "AUX_ARB_CONTROL_2",
        "ICONTROL_OPCODE_BITMAP", "MIRROR_CONTROL", "IMIRROR_CONTROL", "EMIRROR_CONTROL_64", "IEMIRROR_CONTROL_64", "EGR_RSPAN_VLAN_TAG",
        "IMIRROR_BITMAP", "IP1_INTR_ENABLE", "IARB_OAM_REFRESH_CONTROL", "OAM_TX_CONTROL", "LMEP_COMMON", "PER_PORT_REPL_CONTROL",
        "PER_PORT_AGE_CONTROL",
        # stock application config (bcm_hr2_app_config)
        "CPU_CONTROL_1", "DOS_CONTROL", "DOS_CONTROL_2", "HASH_CONTROL", "EGR_CONFIG", "ING_MISC_CONFIG2", "EGR_SHAPING_CONTROL",
        # A3
        "ING_HW_RESET_CONTROL_1", "ING_HW_RESET_CONTROL_2", "EGR_HW_RESET_CONTROL_0", "EGR_HW_RESET_CONTROL_1", "XLPORT_MAC_CONTROL",
        # A1
        "SER_RANGE_0_START", "SER_RANGE_0_END", "SER_RANGE_0_ADDR_MASK", "SER_RANGE_0_RESULT", "SER_RANGE_0_PROT_WORD_0", "SER_RANGE_0_CONFIG",
        "SER_RING_ERR_CTRL", "SER_RANGE_ENABLE", "SER_CONFIG_REG",
        "TOP_PLL_BYP_AND_REFCLK_CONTROL", "TOP_TS_PLL_CTRL_0", "TOP_TS_PLL_CTRL_2", "TOP_TS_PLL_CTRL_3", "TOP_TS_PLL_CTRL_4", "TOP_BS_PLL0_CTRL_0", "TOP_BS_PLL0_CTRL_1", "TOP_BS_PLL0_CTRL_3", "TOP_BS_PLL1_CTRL_0", "TOP_BS_PLL1_CTRL_1", "TOP_BS_PLL1_CTRL_3", "TOP_BROAD_SYNC0_LCPLL_FBDIV_CTRL_0", "TOP_BROAD_SYNC0_LCPLL_FBDIV_CTRL_1", "TOP_BROAD_SYNC1_LCPLL_FBDIV_CTRL_0", "TOP_BROAD_SYNC1_LCPLL_FBDIV_CTRL_1", "TOP_SOFT_RESET_REG", "TOP_SOFT_RESET_REG_2", "TOP_PVTMON_CTRL_0", "TOP_PVTMON_CTRL_1", "TOP_XG_PLL0_CTRL_3", "TOP_XG_PLL1_CTRL_3", "TOP_MISC_CONTROL_1"] + \
       [f"RDBGC{n}_SELECT" for n in range(3)] + [f"TDBGC{n}_SELECT" for n in range(6)] + [f"GE{n}_EEE_CONFIG" for n in range(8)]
MEMS = ["ING_PHYSICAL_TO_LOGICAL_PORT_NUMBER_MAPPING_TABLE", "MMU_CBPDATA0",
        "VFP_TCAM", "L2_USER_ENTRY", "L2_USER_ENTRY_ONLY", "L3_DEFIP_ONLY", "FP_TCAM", "FP_GLOBAL_MASK_TCAM", "CPU_COS_MAP_ONLY", "EFP_TCAM",
        "VLAN_SUBNET", "VLAN_SUBNET_ONLY", "SER_MEMORY"]   # A3 CAM list
MEM_FIELDS = ["PORT_TAB", "IPORT_TABLE", "ING_1588_INGRESS_CTRL", "IARB_TDM_TABLE", "MMU_ARB_TDM_TABLE", "EGR_ENABLE", "MMU_CFAP",   # all macros incl. field BP/LEN and BYTES
              "LPORT_TAB", "EGR_PRI_CNG_MAP", "ING_VLAN_TAG_ACTION_PROFILE", "EGR_VLAN_TAG_ACTION_PROFILE", "ING_VLAN_RANGE",
              "SYSTEM_CONFIG_TABLE", "STG_TAB", "EGR_VLAN_STG", "EGR_VLAN", "VLAN_PROFILE_TAB", "VLAN_PROFILE_2", "VLAN_TAB",
              "CPU_COS_MAP", "EGR_PORT_CREDIT_RESET", "TCP_FN", "TTL_FN", "TOS_FN", "MMU_IPMC_VLAN_TBL", "DSCP_TABLE", "PORT_COS_MAP", "ING_PRI_CNG_MAP"] + \
             [f"MMU_IPMC_GROUP_TBL{n}" for n in range(6)] + \
             ["L3_DEFIP", "ING_L3_NEXT_HOP", "EGR_L3_NEXT_HOP", "INITIAL_ING_L3_NEXT_HOP", "EGR_L3_INTF", "L3_MTU_VALUES", "EGR_PERQ_XMT_COUNTERS"]   # B6i..B6n
# Per-port counter blocks cleared in B5: registers at base + 0x100 * index (+ port or lane); checked against regdb in build().
CTR_IPIPE = ("RDISC RUC RPORTD RDBGC0 RDBGC1 RDBGC2 RDBGC3 RDBGC4 RDBGC5 RDBGC6 RDBGC7 RDBGC8 RIPD4 RIPC4 RIPHE4 IMRP4 RIPD6 RIPC6 "
             "RIPHE6 IMRP6 IUNHGI ICTRL IBCAST ILTOMC IIPMC IUNKOPC HOL_DROP").split()
CTR_XE_FIRST, CTR_XE_N = 20, 6    # IUNHGI..IUNKOPC: only on non-GE ports (CPU, HiGig/xe)
CTR_EPIPE = [f"TDBGC{n}" for n in range(12)] + ["TPCE"]
CTR_GPORT_LAST = "GTX_EEE_LPI_DURATION_COUNTER"   # GRFCS .. this, 64 registers
GPORT_BLK0 = 2    # S-channel block of GPORT0 (regdb/hr2_blocks.tsv); QSGMII<n> = GPORT<n>
XLPORT_BLK0 = 5
XL_PHYS0 = 26     # first TSC physical port (SDK hurricane2.c port map); 4 physical ports per XLPORT block


# A6: SDK parity tables (hurricane2.c); block = SOC_BLK_* of the group, 53344 has no field_multi_stage -> wf IP0 table.
PAR_GROUPS = [("MMU", 12, "MEMFAILINTMASK", "_soc_hu2_mmu_parity_info"), ("EP", 11, "EGR_INTR_ENABLE", "_soc_hu2_ep_parity_info"),
              ("IP0", 10, "IP0_INTR_ENABLE", "_soc_wf_ip0_parity_info"), ("IP1", 10, "IP1_INTR_ENABLE", "_soc_hu2_ip1_parity_info"),
              ("IP2", 10, "IP2_INTR_ENABLE", "_soc_hu2_ip2_parity_info"),
              ("XLP", 5, "XLPORT_INTR_ENABLE", "_soc_hu2_xlp_parity_info")]   # XLP: once per XLPORT block, from block 5
PAR_CONTROL_TYPES = {"_SOC_PARITY_INFO_TYPE_SINGLE_PARITY", "_SOC_PARITY_INFO_TYPE_SINGLE_ECC", "_SOC_PARITY_INFO_TYPE_DUAL_PARITY"}


def sdk_file(rel: str) -> pathlib.Path:
    """tmp/ is gitignored: a worktree reads the main checkout's copy."""
    main = pathlib.Path(subprocess.check_output(["git", "-C", str(ROOT), "rev-parse", "--git-common-dir"], text=True).strip()).resolve().parent
    p = next((b / rel for b in (ROOT, main) if (b / rel).exists()), None)
    if p is None:
        sys.exit(f"{rel}: missing (OpenBCM 6.5.16 copy, see docs/sdk-init-map.md)")
    return p


SER_INFO = "_soc_wf_tcam_ser_info_template"   # 53344: no field_multi_stage -> no VFP/EFP TCAM
SER_NRANGES = 7
SER_L3_DEFIP = "HU2_L3_DEFIP_ENTRIES"          # soc_mem_index_max of L3_DEFIP on HR2 (regdb has the superset)


def ser_table(off: dict) -> list:
    """soc_generic_ser_init input rows: (mem, alias row or 0xff, prot mode, interleave, [(start, end) x4]); checks the SER register layout."""
    src = re.sub(r"/\*.*?\*/", "", sdk_file("tmp/openbcm/hurricane2.c").read_text(), flags=re.S)
    drv = sdk_file("tmp/openbcm/soc_drv.h").read_text()

    def enum(name: str) -> dict:
        body = re.search(r"typedef enum \{([^{}]*)\} " + name + ";", drv, flags=re.S).group(1)
        d, n = {}, 0
        for it in re.split(r",", re.sub(r"/\*.*?\*/", "", body)):
            m = re.fullmatch(r"\s*(\w+)(?:\s*=\s*(\w+))?\s*", it)
            if m:
                n = d[m.group(2)] if m.group(2) in d else n
                d[m.group(1)] = n
                n += 1
        return d
    mode, typ, ilv = enum("_soc_ser_protection_mode_t"), enum("_soc_ser_protection_type_t"), enum("_soc_ser_interleave_type_t")
    body = re.search(SER_INFO + r"\[\]\s*=\s*\{(.*?)\n\};", src, flags=re.S).group(1)
    rows = []
    for m in re.finditer(r"\{\s*(\w+)m,\s*(\w+)m,\s*(\w+),\s*(\w+),\s*(\w+),\s*\{((?:\s*\{[^}]*\},?)+)\s*\}", body):
        if typ[m.group(3)] != typ["_SOC_SER_TYPE_PARITY"]:
            sys.exit(f"ser: {m.group(1)}: only parity ranges are generated")
        bits = [tuple(int(x) for x in b.split(",")) for b in re.findall(r"\{([^}]*)\}", m.group(6))]
        alias = next((i for i, r in enumerate(rows) if r[0] == m.group(2)), 0xff) if m.group(2) != "INVALID" else 0xff
        rows.append((m.group(1), alias, mode[m.group(4)], ilv[m.group(5)], bits))
    if len(rows) != SER_NRANGES:
        sys.exit(f"ser: {len(rows)} ranges in {SER_INFO}, expected {SER_NRANGES}")
    for n in range(SER_NRANGES):
        for reg in ("START", "END", "ADDR_MASK", "RESULT", "CONFIG"):
            if off[f"SER_RANGE_{n}_{reg}"] != off[f"SER_RANGE_0_{reg}"] + 0x100 * n:
                sys.exit(f"ser: SER_RANGE_{n}_{reg} is not at SER_RANGE_0_{reg} + 0x100 * {n}")
        for k in range(4):
            if off[f"SER_RANGE_{n}_PROT_WORD_{k}"] != off["SER_RANGE_0_PROT_WORD_0"] + 0x100 * (4 * n + k):
                sys.exit(f"ser: SER_RANGE_{n}_PROT_WORD_{k} breaks the 0x100 stride")
    return rows


def parity_tables(defs: dict) -> list:
    """[(group, blk, group reg offs, [(control reg offs or 0, enable mask, group-field mask, 'REG.FIELD')])] in SDK table order."""
    src = re.sub(r"/\*.*?\*/", "", sdk_file("tmp/openbcm/hurricane2.c").read_text(), flags=re.S)

    def mask(reg: str, fld: str) -> int:
        m = re.match(r"#define \w+ GENMASK\((\d+), (\d+)\)", defs.get(f"HR2_{reg}_{fld}_MASK", ""))
        if not m:
            sys.exit(f"parity: {reg}.{fld} not in regdb/hr2-regs.h")
        return ((1 << (int(m.group(1)) - int(m.group(2)) + 1)) - 1) << int(m.group(2))

    def offs(reg: str) -> int:
        m = re.match(r"#define \w+ (0x[0-9a-fA-F]+)", defs.get(f"HR2_{reg}_OFFS", ""))
        return int(m.group(1), 16) if m else 0
    out = []
    for grp, blk, greg, arr in PAR_GROUPS:
        body = re.search(r"_soc_parity_info_t\s+" + arr + r"\[\]\s*=\s*\{(.*?)\n\};", src, flags=re.S).group(1)
        rows = []
        for e in re.findall(r"\{([^{}]*)\}", body):
            f = [x.strip() for x in re.split(r',(?=(?:[^"]*"[^"]*")*[^"]*$)', e)]
            if f[0] == "INVALIDf":
                break
            efld, errf, typ, creg = f[0][:-1], f[1][:-1], f[4], f[5][:-1]
            ctl = 0
            if typ in PAR_CONTROL_TYPES:
                ctl = offs(creg)
                if not ctl:
                    continue                 # SDK: control register not valid on the chip -> table skipped
                fld = efld
                errfld = errf
            else:
                fld = None
                errfld = efld                # generic / MMU / OAM: the enable field is the group register's field
            rows.append((ctl, mask(creg, fld) if ctl else 0, mask(greg, errfld), f"{creg}.{fld}" if ctl else errfld))
        if not offs(greg):
            sys.exit(f"parity: group register {greg} not in regdb")
        out.append((grp, blk, offs(greg), rows))
    return out


def build() -> str:
    hdr = (ROOT / "regdb/hr2-regs.h").read_text().splitlines()
    tsv = {}
    for ln in (ROOT / "regdb/hr2_regs.tsv").read_text().splitlines()[1:]:
        f = ln.split("\t")
        tsv[f[1]] = [x.split(":")[0] for x in f[16].split(",") if x]
    o = ["/* Generated by scripts/gen_bcm_hr2_sdk_data.py from regdb/hr2-regs.h and hwdb/board/ports.toml, do not edit. */",
         "#ifndef BCM_CMIC_HR2_SDK_DATA_H", "#define BCM_CMIC_HR2_SDK_DATA_H", "", "#ifdef __UBOOT__", "#include <linux/bitops.h>", "#else", "#include <linux/bits.h>", "#endif", ""]
    for r in REGS:
        want = [f"HR2_{r}_OFFS", f"HR2_{r}_NUMELS"] + [f"HR2_{r}_{f}_MASK" for f in sorted(tsv[r])]
        found = {}
        for ln in hdr:
            m = re.match(r"#define (\w+) ", ln)
            if m and m.group(1) in want:
                found[m.group(1)] = ln
        if f"HR2_{r}_OFFS" not in found:
            sys.exit(f"{r}: not in regdb/hr2-regs.h")
        o += [found[w] for w in want if w in found]
    for m in MEMS:
        n = 0
        for ln in hdr:
            if re.match(rf"#define HR2_MEM_{m}_(BASE|INDEX_MAX) ", ln):
                o.append(ln)
                n += 1
        if n != 2:
            sys.exit(f"{m}: memory macros missing in regdb/hr2-regs.h")
    defs = {}
    for ln in hdr:
        m = re.match(r"#define (\w+) ", ln)
        if m:
            defs[m.group(1)] = ln
    mflds = {}
    for ln in (ROOT / "regdb/hr2_mems.tsv").read_text().splitlines()[1:]:
        f = ln.split("\t")
        mflds[f[1]] = [x.split(":")[0] for x in f[16].split(",") if x]
    for m in MEM_FIELDS:
        want = [f"HR2_MEM_{m}_{k}" for k in ("BASE", "INDEX_MAX", "BYTES")]
        want += [f"HR2_MEM_{m}_{f}_{k}" for f in sorted(mflds[m]) for k in ("BP", "LEN")]
        got = [defs[w] for w in want if w in defs]
        if len(got) < 2:
            sys.exit(f"{m}: memory macros missing in regdb/hr2-regs.h")
        o += got
    off = {}
    for ln in (ROOT / "regdb/hr2_regs.tsv").read_text().splitlines()[1:]:
        f = ln.split("\t")
        off.setdefault(f[1], int(f[7], 16))
    for names, nm_base in ((CTR_IPIPE, "RDISC"), (CTR_EPIPE, "TDBGC0")):
        for i, n in enumerate(names):
            if off[n] != off[nm_base] + 0x100 * i:
                sys.exit(f"counter {n}: not at {nm_base} + 0x100 * {i}")
    if off[CTR_GPORT_LAST] != off["GRFCS"] + 0x100 * 63:
        sys.exit(f"{CTR_GPORT_LAST}: GPORT counters are not 64 consecutive registers")
    o += ["", "/* B5 counter blocks: register = HR2_<base>_OFFS + 0x100 * index (+ port; GPORT: + lane) */",
          "#define BCM_HR2_CTR_IPIPE_N\t%d" % len(CTR_IPIPE), "#define BCM_HR2_CTR_XE_FIRST\t%d" % CTR_XE_FIRST,
          "#define BCM_HR2_CTR_XE_N\t%d" % CTR_XE_N, "#define BCM_HR2_CTR_EPIPE_N\t%d" % len(CTR_EPIPE), "#define BCM_HR2_CTR_GPORT_N\t64"]
    o += ["", "/* A6 parity enable (hurricane2.c _soc_hurricane2_parity_enable tables); rows { control reg or 0, control enable mask, group mask } */"]
    for grp, blk, greg, rows in parity_tables(defs):
        o += [f"#define BCM_HR2_PAR_{grp}_BLK\t{blk}", f"#define BCM_HR2_PAR_{grp}_REG\t0x{greg:08x}", f"#define BCM_HR2_PAR_{grp} {{ \\"]
        o += [f"\t{{ 0x{c:08x}, 0x{e:x}, 0x{g:x} }}, /* {n} */ \\" for c, e, g, n in rows]
        o += ["}"]
    o += ["", "/* A6 SER ranges (hurricane2.c %s, soc_generic_ser_init): { mem base, entries, alias row (0xff none), PROT_MODE, INTERLEAVE, { start, end } x4 } */" % SER_INFO,
          "#define BCM_HR2_SER_N\t%d" % SER_NRANGES, "#define BCM_HR2_SER_INFO { \\"]
    for mem, alias, md, il, bits in ser_table(off):
        n = SER_L3_DEFIP if mem == "L3_DEFIP" else f"HR2_MEM_{mem}_INDEX_MAX + 1"
        o.append(f"\t{{ HR2_MEM_{mem}_BASE, {n}, {alias}, {md}, {il}, {{ " + ", ".join(f"{{ {a}, {b} }}" for a, b in bits) + " } }, \\")
    o += ["}"]
    for unit in (0, 1):
        o += unit_macros(unit)
    o += ["", "#endif", ""]
    return "\n".join(o)


def unit_macros(unit: int) -> list:
    """BCM_HR2_U<unit>_*: phys -> logical, GE block/lane, TSC blocks, HiGig pbmp of one unit from ports.toml."""
    p2l = [-1] * NPHYS     # entries not in ports.toml stay -1
    p2l[0] = 0
    hg = g1 = 0
    ge = []
    gt1g = False
    for p in hwdb.lite().ports:
        if p["unit"] != unit:
            continue
        if p2l[p["phys"]] != -1:
            sys.exit(f"phys {p['phys']} used twice in ports.toml unit {unit}")
        p2l[p["phys"]] = p["logical"]
        if p["phy"] == "higig":
            hg |= 1 << p["logical"]
        if p["phys"] >= XL_PHYS0:
            gt1g |= p["phy"] == "higig" or p.get("speed_cap", 10000) > 1000   # SDK port_speed_max > 1000
            if p["phy"] != "higig" and p.get("speed_cap", 10000) <= 1000:
                g1 |= 1 << p["logical"]
        else:
            m = re.fullmatch(r"QSGMII(\d) lane (\d)", p["lane"])
            if not m:
                sys.exit(f"port {p['logical']}: lane '{p['lane']}' is not 'QSGMII<n> lane <m>'")
            ge.append((p["logical"], GPORT_BLK0 + int(m.group(1)), int(m.group(2))))
    ge.sort()
    u = f"BCM_HR2_U{unit}_"
    o = ["", f"/* GE ports of unit {unit}: {{ logical, S-channel block (GPORT0 = {GPORT_BLK0}), lane }} from ports.toml 'QSGMII<n> lane <m>' */",
         f"#define {u}GE_N\t{len(ge)}", f"#define {u}GE {{ \\"]
    o += [f"\t{{ {a}, {b}, {c} }}," + " \\" for a, b, c in ge]
    o += ["}", "", f"/* TSC (XLPORT) physical ports start here, 4 per block (block {XLPORT_BLK0} + n) */",
          f"#define {u}XL_PHYS0\t{XL_PHYS0}",
          f"#define {u}XL_NBLK\t{(max(i for i, x in enumerate(p2l) if x != -1) - XL_PHYS0) // 4 + 1}",
          "/* any TSC port above 1G (SDK port_speed_max > 1000: HiGig, or xe without speed_cap) */",
          f"#define {u}TSC_GT1G\t{int(gt1g)}"]
    o += ["", "/* logical ports in HiGig mode (ports.toml phy = higig) */", f"#define {u}HG_PBMP\t0x{hg:08x}",
          "/* TSC ports with SDK port_speed_max 1000 (ports.toml speed_cap 1000) */", f"#define {u}XL_1G_PBMP\t0x{g1:08x}",
          "", f"/* phys -> logical, unit {unit} (OpenBCM p2l_mapping_24_2_2); index = physical port, -1 = unused */",
          f"#define {u}P2L_N\t{NPHYS}", f"#define {u}P2L {{ \\"]
    for i in range(0, NPHYS, 8):
        o.append("\t" + ", ".join(str(x) for x in p2l[i:i + 8]) + ("," if i + 8 < NPHYS else "") + " \\")
    return o + ["}"]


def main() -> int:
    text = build()
    LOG.parent.mkdir(parents=True, exist_ok=True)
    if "--check" in sys.argv:
        ok = OUT.exists() and OUT.read_text() == text
        print("ok" if ok else "STALE: " + str(OUT))
        return 0 if ok else 1
    OUT.write_text(text)
    msg = f"wrote {OUT}: {len(REGS)} regs, {len(MEMS)} mems, {text.count(chr(10))} lines"
    LOG.write_text(msg + "\n")
    print(msg)
    return 0


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
