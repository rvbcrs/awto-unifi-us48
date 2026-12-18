# switchdev L2 offload (us48_cmic)

Linux bridge -> ASIC mapping for both BCM5334x units; base for the L3/NAT offload ([route-nat-fw.md](route-nat-fw.md)). Issue [#57](https://github.com/awto-au/awto-unifi-us48/issues/57). Code: `kernel/us48-cmic/us48_cmic_sw.c`. Board test: `scripts/switchdev_test.py`.

- Decision (switch-model.md stage 4): switchdev in the CMIC driver, not DSA. The CPU port is a DMA ring per unit, not an Ethernet MAC a DSA conduit needs; both units already have their own netdevs.
- Stage 1: VLAN-unaware bridges, one unit per hardware domain. Stage 1.5: HW-learned/aged entries reported to the bridge (L2 change FIFO, below). Stage 1.6 (branch `wip/vlan-aware-57`, build only): VLAN-aware bridges ([below](#vlan-aware-bridges-stage-16)). Stage 2: HiGig cross-unit offload (below); MDB open.
- Board-tested 2026-11-18 on unit 0 (`switchdev_test.py` all + mgmt, results in #57); unit 1: L2X walk timing (#57) and the `burst` step (#134). VLAN-aware: not board-tested.

## Model

| Linux | ASIC (per unit) | Source |
|---|---|---|
| port outside a bridge | private VLAN {CPU, port} = 4040 + front, STG of VLAN 1, CML 0: unchanged | `ge_vlan_init` / `port_vlan_init`, [driver-internals.md](driver-internals.md) 14.4; VID plan below |
| VLAN-unaware bridge `brX` (slot i of 8) | ASIC VLAN 4032 + i, STG 2 + i, FID_ID = 4032 + i | VLAN 4032-4039 and STG 2-9: no write in `tmp/schan_stock_writes*.txt`; free check at create (`VLAN_TAB.VALID`) |
| VLAN-aware bridge (one per unit) | ASIC VLAN = bridge VID, FID_ID = VID, STG = VLAN 1's | section VLAN-aware bridges |
| port joins | VLAN_TAB/EGR_VLAN bitmap bit, untagged egress, `PORT_TAB.PORT_VID` = bridge VLAN, CML 8 | below |
| port STP state | `SP_TREE_PORT<lport>` in STG_TAB + EGR_VLAN_STG | SDK `include/soc/ptable.h` |
| bridge-local MAC (`is_local`, on br dev) | static L2X entry -> CPU (port 0, CPU bit) | `l2_op_cpu` pattern |
| user static FDB on a port | static L2X entry -> {modid, lport} | regdb L2X fields |
| dynamic FDB | HW learning (CML 8) + HW ageing; the bridge's software-learned entries are not pushed. HW entries -> bridge as `extern_learn offload` from L2_MOD_FIFO | #57 learn run; L2 change FIFO below |
| ageing_time | `L2_AGE_TIMER` (global per unit, last writer wins) | SDK `soc/esw/firebolt.c` |
| RX from an offloaded port | `skb->offload_fwd_mark = 1` | net/bridge `br_switchdev.c` hwdom check |
| switch id | `ndo_get_port_parent_id` = {0x48, 0} on both units when stacked (one hwdom), else {0x48, modid} | Cross-unit bridges below |

- Module params (`/sys/module/us48_cmic/parameters/`): `switchdev` (Y default; N = CPU-path bridges, applies to joins after the change), `mgmt_bridge` (N default: ge1 join refused with EPERM + extack + log).
- No bridge: no table write, no change in RX/TX. `ndo_fdb_dump` falls back to `ndo_dflt_fdb_dump`; `phys_switch_id` becomes readable.
- `stp_loop_test.py` sets `switchdev` N for its CPU-path run and restores it.

## Tables (addresses: `common/bcm-cmic/bcm_cmic_hr2_memtab.h` / `regtab.h`, generated from `regdb/hr2_mems.tsv` / `hr2_regs.tsv`; not in hwdb)

| Table | Blk / base | Fields used (lsb:width, regdb) | Write source |
|---|---|---|---|
| `VLAN_TAB` | IPIPE 10 `0x14000000` + vid, 4 w | PORT_BITMAP 0:30, VALID 38, STG 39:9, FID_ID 48:12, EVEN_PARITY 126 | clone of VLAN 1 as `ge_vlan_init`; FID_ID = vid (below) |
| `EGR_VLAN` | EPIPE 11 `0x100c0000` + vid, 3 w | UT_BITMAP 0:30, PORT_BITMAP 30:30, STG 60:8, VALID 68, EVEN_PARITY 76 | clone of VLAN 1 as `ge_vlan_init` |
| `STG_TAB` / `EGR_VLAN_STG` | 10 `0x14040000` / 11 `0x10100000` + stg, 2 w | SP_TREE_PORTn 2n:2, EVEN_PARITY 60 | values: PVP_STP_DISABLED 0, BLOCKING 1 (also listening), LEARNING 2, FORWARDING 3 (SDK 6.5.16 `include/soc/ptable.h:17-20`); init all 0 (SDK `bcm/esw/firebolt/stg.c` `_bcm_xgs3_stg_stp_init`), CPU 3 as `ge_vlan_init` |
| `PORT_TAB` | 10 `0x04000000` + lport, 8 w | EN_IFILTER 5, PORT_VID 24:12, CML_FLAGS_NEW 121:4, CML_FLAGS_MOVE 125:4 | CML 8 = HW learn + forward (SDK `bcm/esw/trx/port.c` `_bcm_trx_port_cml_flags2hw`; #57 `--learn` run, driver-internals 15.4) |
| `L2X` | 10 `0x1c000000`, 16384 x 4 w, hashed | KEY_TYPE 0:2, VLAN_ID 2:12, MAC_ADDR 14:48, PORT_NUM 62:6, MODULE_ID 68:7, T 75, CPU 91, STATIC_BIT 97, VALID 99, EVEN_PARITY 100 | TABLE_INSERT/DELETE (0x24/0x26) as `l2_op_cpu`; index reads (0x07) for walks; MODULE_ID = PORT_TAB.MY_MODID (below) |
| `L2_MOD_FIFO` | 10 `0x1c1c0000`, 128 x 6 w | OPERATION 0:4, ENTRY_INDEX 5:3, BUCKET_INDEX 8:11, L2_ENTRY_DATA 20:101 (= L2X bits 0-100), REPLACED_ASSOC_DATA 121:37, STATION_MOVE 161 | FIFO_POP (0x2a, SDK `include/soc/schanmsg.h`); count `L2_MOD_FIFO_CNT` 10 `0x1e011300` NUM_OF_ENTRIES 0:8; enable `AUX_ARB_CONTROL` 10 `0x02000000` |
| `L2_USER_ENTRY` | 10 `0x1c100000`, 128 x 6 w, TCAM | VALID 0, MAC_ADDR 1:48, MASK 70:69 (KEY layout: MAC mask 70:48, KEY_TYPE mask 130), CPU 142, PORT_NUM 148:6, MODULE_ID 154:7, BPDU 162 | SDK 6.5.16 `bcm/esw/l2cache.c` `bcm_esw_l2_cache_init` (887-897) + `_bcm_l2_cache_to_l2u` (565-683) |
| `L2_AGE_TIMER` | 10 reg `0x02000400` | AGE_VAL 0:20 (s), AGE_ENA 20 | SDK `soc/esw/firebolt.c` `soc_firebolt_age_timer_set`; stock 0x0010012c = 300 s (trace line 12427 u0, 32253 u1). Cold init writes it on both units (#131): unit 0 final-value list, unit 1 after the minimum list (stock u1 write at 83485 ms in `tmp/bde_stock_init.log`, after VLAN 1; its B3 write is 0) |

- L2 key: `ING_CONFIG_64.SVL_ENABLE` (bit 14) is 1 in stock (0x2080f042, trace line 1587); #57 found unit 0 keyed by FID (0) and unit 1 by VLAN. FID_ID = vid makes both keys = vid. C for the rule, I for SVL on our cold init.
- L2_USER_ENTRY: not in the stock S-channel capture (capture partial, or written by table DMA). The driver reuses a matching valid entry, else writes the first free index, and removes it with the unit's last bridge.
- L2_USER_ENTRY is a TCAM stored X/Y: HR2 has `soc_feature_xy_tcam` + `xy_tcam_direct` (SDK `soc/common/feature.c` bcm56150), so `soc_mem_write` encodes KEY = K & M, MASK = K | ~M (40 nm, `soc/common/mem.c` `_soc_mem_tcam_dm_to_xy`). Written raw (data/mask) the unmasked VLAN_ID bits read as "must be 0" and the trap never matched in a bridge VLAN (#57 board run). The driver encodes (`l2u_dm_to_xy`).

## Sequences (rtnl held throughout; S-channel ops under `schan_seq`)

- PRECHANGEUPPER link: refuse ge1 (unless `mgmt_bridge`), a second VLAN-aware bridge on the unit (EBUSY), vlan_protocol 802.1ad or mst_enabled (EOPNOTSUPP), all with extack. Slots full / VLAN not free / no BPDU trap -> no offload, CPU-path bridge, logged.
- Bridge create (first port on the unit): BPDU trap; STG entries (CPU 3, rest 0); EGR_VLAN, then VLAN_TAB (ingress last = live); L2_AGE_TIMER from `br_get_ageing_time`. (`PORT_TAB.EN_IFILTER` is 1 on every port from probe, not per bridge: VLAN-aware section.)
- Join: STG state 0 (bridge sends the state after the join), VLAN bitmaps (egress first), PORT_TAB PORT_VID + CML; RX tag strip follows `rx_vid`; `switchdev_bridge_port_offload` (ctx = port, no TX forward offload).
- STP attr: STG_TAB + EGR_VLAN_STG; leaving learning/forwarding -> flush the port's dynamic L2X entries.
- Leave: unoffload at PRECHANGEUPPER (unlink, as DSA); at CHANGEUPPER PORT_TAB back to private VID + CML 0, out of the bitmaps, STG 0, flush all (static too) L2X entries of the port in the VLAN. Last port: host entries deleted, VLAN_TAB/EGR_VLAN/STG zeroed, BPDU trap removed with the last bridge.
- Copper port joined before its first `ip link set up`: `copper_enable` rewrites PORT_TAB; `us48_sw_port_reapply` puts the bridge VLAN back.
- Brport flags: BR_LEARNING (CML 8 / 0 + flush), BR_ISOLATED (port isolation, `isolation_sync`), BR_PORT_LOCKED (802.1X: CML 3, an unknown source is dropped and copied to the CPU, as SDK `auth.c` BCM_AUTH_MODE_AUTH with LEARN_CPU, so EAPOL and MAB sources reach the bridge; the CML is written before the flush, else an entry learned in between passes the locked port) and BR_PORT_MAB (bridge only: the locked entries are software entries; `/usr/sbin/dot1x` turns an authorized host into a static entry, offloaded like any static one). Flood flags off, or hairpin/mcast-to-unicast on: -EINVAL (the VLAN always floods). The refusal sits on the atomic notifier: the bridge sends PRE_BRIDGE_FLAGS with `call_switchdev_notifiers` (`net/bridge/br_switchdev.c`).
- FDB to device: atomic notifier -> ordered workqueue (rtnl), every VID below 4032; dynamically learned entries skipped, foreign ports skipped (stage 2). Kept per bridge (`struct us48_fdb`); in L2X only in their mode: vid 0 = VLAN-unaware (slot key), vid 1-4031 = VLAN-aware (VID key). Port static entries in L2X reply `SWITCHDEV_FDB_OFFLOADED` (with the vid).
- L2X walk (flush, `ndo_fdb_dump`): 16384 index reads per walk, under rtnl. `ndo_fdb_dump` is called once per bridge
  port for one netlink dump, so the first call walks L2X once and keeps the valid entries (`l2snap`), keyed by the
  dump's netlink port id and sequence number; the other ports read that snapshot. Before that, `bridge -s fdb show`
  (inform-status runs it every inform) took about 5 s of system CPU on unit 0 (23 walks); now 0.07 s (step5h, 2026-12-18). PPA (`PER_PORT_AGE_CONTROL`, stock writes 0x10000002 u0 line 19821, 0x1000005b u1 line 39646) is the HW alternative; not used: static-entry handling unknown.

## L2 change FIFO: HW learn/age -> bridge (stage 1.5, #134)

- Decision (Dan 2026-11-18): L2_MOD_FIFO, not the SDK's HR2 default (L2MODE_POLL, `soc/esw/l2xmsg.c` `soc_l2x_mode_cfg_get`; taken as convenience, not a HW limit). Table walk only as resync/check.
- Enable: `AUX_ARB_CONTROL` |= LEARN 1, PPA_REPLACE 2, AGE 4, PPA_DELETE 5 (0x36) while the unit has an offloaded bridge; cleared + leftovers popped with the last bridge. SDK set (`l2mod.c` `_soc_l2mod_fifo_enable`) minus L2_DELETE 6: CPU deletes (flush) notify the bridge where they are made; no FIFO-full refusal of our own ops (`SCHAN_GEN_RESP_L2_MOD_FIFO_FULL`).
- Drain: S-channel FIFO_POP (SDK `soc_mem_pop`; HR2 has `soc_feature_mem_push_pop` via bcm56624_a0, `feature.c`), header data_byte_len 0 as `_soc_mem_pop`; NACK = empty. No CMIC FIFO DMA (Dan 2026-11-19, #135), no IRQ: delayed work reads `L2_MOD_FIFO_CNT`, pops that many (max 128), applies under rtnl.
- Adaptive period (#135):
  - idle: 10 ms delayed work = 3 jiffies at HZ 250 = 12 ms; cost one register read per period. Cap 128 / 12 ms = 10.7k changes/s.
  - a drain that found >= 64 (half full) re-runs after 1 ms (`usleep_range`, hrtimer: a jiffy is 4 ms) until one finds < 64. Ceiling 128 / 1 ms = 128k/s; the real cap is the per-event cost (pops + notifier + rtnl), board numbers below.
- Timings (old -> new, #135):
  - overflow walk gap: none at first overflow; next one after a gap = the last walk's own time (walking <= 50 % duty under a sustained flood).
  - walk chunk: 512 x 32 entries, FIFO drained between chunks: 32 reads stay under the 1 ms fast-drain period on unit 1 (PCIe ~10-13 us per read), rtnl only for the diff of 32.
  - consistency walk: off (`l2_check_s` 0; N s for diagnostics). 43 check walks at 2 s over a full `switchdev_test all` run: 42 found nothing, 1 found 3 entries inside a burst (FIFO full) that the overflow walk would have caught.
  - unchanged: 10 ms idle drain (Dan), `L2_AGE_TIMER` (user-set ageing).
- Decode (SDK `_soc_hu2_l2mod_fifo_process`): op 5 LEARN / 3 INSERT / 4 PPA_REPLACE -> entry; 2 AGE / 0 DELETE / 1 PPA_DELETE -> gone; 7 = hash bucket full (not learned). L2X index = BUCKET_INDEX x 8 + ENTRY_INDEX (I; 0 index mismatches in every board run).
- Shadow (16384 records) = what the bridge was told. Reported: valid, KEY_TYPE 0, dynamic, not CPU/trunk, MODULE_ID = PORT_TAB.MY_MODID, port a member of that VLAN: the slot VLAN (VLAN-unaware) or a VID 1-4031 of the port (VLAN-aware). Private VLANs never. Changed record -> `SWITCHDEV_FDB_DEL_TO_BRIDGE` old + `ADD_TO_BRIDGE` new (offloaded; vid 0 VLAN-unaware, the VID VLAN-aware). Static user add drops the record (bridge owns it).
- FIFO full (count 128) or a pop error -> one L2X walk (32-entry chunks, FIFO drained before each chunk read) diffs table vs shadow, started at once.
- FIFO full loses events, not only learns: each overflow walk adds 2-9 entries that HW learned without a FIFO record (#135 runs).
- Board 2026-11-19 (#134, RAM boot build #132 + this module, both units):
  - FIFO full **pauses HW learning**: 512 new sources back to back (4-11 ms) -> 139-305 learned over 6 runs, resync 0-1 corrections, bridge = L2X. Sources beyond 12800/s learn at a later frame.
  - Learn latency (probe frame TX -> `bridge -timestamp monitor` extern_learn): 0.7-10.6 ms. Ageing 10 s: bridge Deleted 17.6-19.1 s after the last frame.
  - Idle CPU with one bridge vs none (6 s windows): unit 1 7.7 vs 7.5 %, unit 0 7.2 vs 7.2 %.
- Board 2026-11-19 (#135, RAM boot build #136 + the final module, `switchdev_test.py rate`: 4096 new sources per run, DA = static sink, frames never leave the chip; sender max ~30-42k/s, so 50k/100k runs are sender-bound):

  | run | u0 old (a8c6198) | u0 adaptive | u1 old | u1 adaptive |
  |---|---|---|---|---|
  | back to back (39-42k/s u0, 29-30k/s u1) | 770 | 2295-2541 | 523 | 1966-2271 |
  | 20k/s | 1254 | 3995-4032 | 834 | 2938-3183 |
  | ~28-35k/s (50k asked) | 887 | 2901-3421 | 523 | 2155-2230 |
  | ~20-35k/s (100k asked) | 1016 | 2708-3360 | 524 | 2187-2656 |

  - Learned = L2X = bridge in every run; 0 index mismatches. FIFO full 11-22 per run; overflow walks add 2-9 entries each.
  - Now bound by per-event cost, not the period: drain CPU (busy - sender - idle base) ~255-375 ms per run u0, ~480-720 ms u1 (pops + switchdev notifier + `bridge monitor` writer), most drains run inside the overflow walk (1-5 fast drains per run).
  - Walk (no traffic, after a burst): u0 53-87 ms, u1 168-318 ms; during a burst u0 225-290 ms, u1 345-420 ms.
  - Idle CPU with one bridge vs none: u0 7.2 vs 7.2 %, u1 7.8 vs 7.5 %. Learn latency 0.7-11.1 ms.
- Carrier loss (`linkdown` step): bridge sets the port DISABLED -> STP attr -> `port_flush` dynamic (the SDK linkscan `bcm_l2_addr_delete_by_port` equivalent, L2X TABLE_DELETE 0x26 per entry), static kept. Admin down of ge8: flush logged 228 ms after the command (one 16384-entry walk). Far-end admin down powers the far PHY down (#133, driver-internals 12.7): ge8 link down +1.1-1.3 s, flush +1.2-1.4 s (2026-11-19). Station-move test needs a second cable (#138).
- MODULE_ID: both units program PORT_TAB.MY_MODID = unit modid (unit 1: 1) and EGR_PORT.MY_MODID + EN_EFILTER 1 at probe (`port_modid_efilter`, #136, #200; cold init leaves unit 1 at 0). The L2X/L2_USER_ENTRY fields use MY_MODID read at the first join (`l2_modid_check`); the switch id keeps modid.

## Learn limit + station moves (#226, `us48_cmic_learn.c`)

- Kernel 7.4-rc1 (`tmp/linux-mainline`) has no switchdev learning-limit attr and no `IFLA_BRPORT_LEARNING_LIMIT`: interface = per-netdev sysfs (`/sys/class/net/<port>/`):
  - `learn_limit`: `off` | `<n> [drop] [cpu]`, n 0..16382; read-back from the table
  - `learn_count`: `PORT_OR_TRUNK_MAC_COUNT[128 + lport]`
  - `l2_moves`: `in <n> out <n>` since module load
- ethtool -S rows: `us48_learn_stat_names` / `us48_learn_stats()` (`l2_move_in`, `l2_move_out`), merged by the stats owner; not wired to an ethtool_ops here.
- Limit HW (regdb `hr2_mems.tsv` / `hr2_regs.tsv`; SDK `bcm/esw/l2.c` `_bcm_tr_l2_learn_limit_set`, `_bcm_enduro_l2_learn_limit_init`):

| Item | Addr / index | Fields |
|---|---|---|
| `PORT_OR_TRUNK_MAC_LIMIT` | 10 `0x1c240000` + 128 + lport, 3 w, 158 entries | LIMIT 2:15, OVER_LIMIT_DROP 1, OVER_LIMIT_TOCPU 0 |
| `PORT_OR_TRUNK_MAC_COUNT` | 10 `0x1c200000` + 128 + lport, 1 w | COUNT 0:15 |
| `VLAN_OR_VFI_MAC_LIMIT` | 10 `0x1c2c0000` + vid, 3 w, 4096 entries | same fields |
| `SYS_MAC_LIMIT_CONTROL` | 10 `0x1e000300` | ENABLE 17, SYS_LIMIT 2:15, SYS_OVER_LIMIT_DROP 1, SYS_OVER_LIMIT_TOCPU 0; stock cold init writes 0xfffc (ENABLE 0) |
| `L2X.LIMIT_COUNTED` | bit 95 | set by HW on counted entries |

- Sequence on the first limit of a unit: every PORT and VLAN limit entry = 16383 (SDK Enduro/HR init; reset 0 would block all once ENABLE), then the port entry, `SYS ENABLE` 1, then the port's dynamic L2X entries flushed (earlier entries have LIMIT_COUNTED 0). Last limit off: `ENABLE` 0.
- Over-limit action: DROP and TOCPU as the SDK flags `BCM_L2_LEARN_LIMIT_ACTION_DROP/CPU`; neither = not learned only. Effects on frames are not in the SDK source here: board test below.
- Station move: L2_MOD_FIFO entry OPERATION LEARN (5) or INSERT (3) with STATION_MOVE (bit 161); new port = L2_ENTRY_DATA PORT_NUM/MODULE_ID/T (fifo bits 82/88/95), old port = REPLACED_ASSOC_DATA (fifo bits 121/127/134, assoc data = L2X bit 62 on). Counted for own-module, non-trunk ports only; the peer unit counts its own.
- CML_FLAGS_MOVE stays = CML_FLAGS_NEW (8). CML bits (SDK `_bcm_trx_port_cml_flags2hw`): 0 no forward, 1 copy to CPU, 2 pending, 3 ARL learn. A move policy (e.g. 0 = keep the old port) is not wired: HW effect unverified.
- Not covered: VLAN limit and system limit interfaces, trunk limits, the FIFO ops 11-13 (MAC_LIMIT_DELETE_FOR_*), "StationMoveOverLearnLimitToCpu" (stock string, no register found).
- Limits are not reset on module unload (cold init at probe resets the unit; unverified).
- Board test plan (module reload only): `ge16/ge17/ge40/ge41` down first, never rebuild br0 with them up; private port pair, 3-4 source MACs from a netns host:
  - `learn_limit` unset: read `learn_count` while learning 4 MACs
  - `learn_limit` 2 (no action), 2 then 4 MACs: count stops at 2, bridge fdb shows 2 on the port, frames still reach the far end
  - add `drop`, then `cpu`: which frames pass; CPU RX count
  - `off`: count semantics, MACs learn again
  - move: same MAC from the second port: `l2_moves` in +1 on the new port, out +1 on the old; bridge fdb follows
  - index check: `learn_count` of the tested port changes, no other port's does

## offload_fwd_mark

- Set on every frame from an offloaded port: the ASIC already delivered known unicast, and flooded unknown/broadcast/multicast to the unit's other members (+ CPU).
- The bridge then forwards only to ports in another hwdom (other unit, non-us48 ports). Link-local frames (BPDU) are not forwarded by the bridge either way.
- Gap (I): a frame trapped to the CPU only (L2_USER_ENTRY, CPU-bit entries) is marked too. Fine for BPDUs and host MACs; DCB reason bits (w13/w14) would separate trap from flood copies (stage 2).

## STP

- BPDUs: L2_USER_ENTRY {01:80:c2:00:00:00/48, CPU, BPDU, dest CMIC port, own modid}, X/Y encoded. The BPDU bit lets the frame past a blocking STG state (SDK BCM_L2_CACHE_BPDU): C, `bpdu` step (roots agree 0.5 s after the joins, both ports SP_TREE 1). Without it a blocking port hears no BPDU and goes forwarding after max_age.
- CPU-sent BPDUs leave by the SOBMH module header (`us48_xmit`): egress STG does not drop them, C (`bpdu` step: GTPKT counts the netdev TX of a listening port).
- Not mapped: MST (`SWITCHDEV_ATTR_ID_PORT_MST_STATE`), MRP.

## Cross-unit bridges (stage 2, HiGig)

- Stacking: `us48_cmic_xe` probe, `stack=1` (default; 0 = CPU path): `us48_higig_up` on both units (driver-internals 15.3), then `us48_sw_stack_up` writes the stacking tables, then one hwdom (switch id {0x48, 0}) for every port of both units. Failure is logged and leaves one hwdom per unit (cross-unit frames via the CPU). Refused if a unit 1 port is already bridged: its hwdom would change under the bridge.
- Stacking tables (regdb fields; stock values driver-internals 15.2), written on both units:

  | Entry | Value | Meaning |
  |---|---|---|
  | `PORT_TAB/EGR_PORT[0..27].MY_MODID` | unit's modid (unit 1: 1; stock EGR_PORT[0..29] = 1) | source module of the unit's ports; L2X MODULE_ID of what it learns |
  | `PORT_TAB/EGR_PORT[28/29]` | unit 0's words (cold init = stock), MY_MODID = unit | PORT_TYPE 1 (HiGig), HIGIG2, HIGIG_TRUNK, trunk id 1, CML 8 (learns across the stack) |
  | `EGR_ENABLE[phys 30/32]` | 1 | HiGig egress on |
  | `HG_TRUNK_BITMAP[1]` / `HG_TRUNK_GROUP[1]` | 0xc / RTAG 3, ports {28, 29, 28, 29} | HiGig trunk 1 = 28 + 29 (bit = lport - 26) |
  | `MODPORT_MAP_SW/IM/EM[peer]` | HIGIG_PORT_BITMAP bit 29 + parity (0x88) | known unicast to the other module -> HiGig (trunk picks the member) |
  | `E2EFC_TX/RX_RMODID` | V0 + peer modid | end-to-end flow control peer |
  | `EPC_LINK_BMAP_64` | 28, 29 set | HiGig ports may forward |

- Per bridge: same slot on both units (`br_slot`: the slot the other unit uses for this bridge, else one free on both). Bridge with members on both units (`hg_sync` after every join/leave/mode change): HiGig 28/29 tagged members of its VLAN(s) on both units, STG forwarding (`hg_apply`); last member on one unit gone -> out again on both.
  - VLAN-unaware: the slot VLAN + slot STG. VLAN-aware: every ASIC VID of the bridge on the unit (new VIDs created with HiGig in), shared STG set forwarding for 28/29 (never cleared: VLAN 1's STG had them from the cold init).
- Learning: each unit learns the other's MACs over HiGig as {peer modid, port}; the L2 change FIFO reports only own-module entries, so each MAC reaches the bridge once (from the unit that owns the port). Station moves between units: CML 8 on 28/29.
- Flush (STP leave, learning off, port leave): the port's entries on its own unit, then on the other unit the entries {modid, lport} in the bridge VLAN (`peer_flush`, one more L2X walk).
- CPU: floods reach both CPUs (each unit's VLAN has the CPU). The copy that came in over HiGig has DCB src = 28/29 (HiGig2 SRC_MOD/SRC_PORT in module-header word 3), no netdev: dropped in `rx_one`, counted (`higig=2` status line). The bridge sees each frame once, from the unit that received it; `offload_fwd_mark` keeps it from forwarding to any us48 port.
- Host entries (bridge MAC -> CPU): on each unit, its own CPU.
- Static FDB across the stack (#202): a user static on a port is also written on the other unit's bridge (when it exists) as `{owner modid, lport}` (HiGig destination, `remote` record in that bridge's list), removed with it and by `peer_flush all` on port leave. A unit that joins the bridge after the static was added does not get it (gap, I). Unit 1 `EGR_PORT.EN_EFILTER` is 1 from probe (#200).
- `us48_cmic_xe`-only reload and `higig=1/3/4` (bring-up again on a live stack) keep the stack: `hg_mac` puts the XLMAC in SOFT_RESET before the EP credit reset (a credit reset under a live MAC stalls TX for good, #201). Test: `scripts/hg_reup_test.py`.
- Board numbers: #57.

## VID plan (decision 2026-11-19, #57)

| VIDs | Use | Source |
|---|---|---|
| 1-4031 | bridge VIDs, ASIC VLAN = VID (identity) | `hwdb/board/vlan.toml` `VID_RSVD_MIN` |
| 4032-4039 | VLAN-unaware bridge slots 0-7 | `VID_SLOT_BASE` |
| 4040 + front (4041-4092) | private VLAN {CPU, port}, every port type (was copper 100 + front, xe front) | `VID_PRIVATE_BASE`; `hwdb_gen.py ports_c` -> `us48_ports.h` `.vid`, `hwdb.py pvid()` |
| 4093 | spare | |
| 4094 | stock FASTPATH internal VLAN (VLAN_TAB L3_IIF 4094, HiGig 28/29, trace 58575-58577); not written since #233, kept reserved | `VID_RSVD_MAX` |

- Bridge VIDs 4032-4094 are refused (port and host VLANs, extack "internal VLANs"). Constants are compile-time checked in `us48_cmic_sw.c` (`static_assert`).
- Why identity + a reserved block:
  - No VID translation on the wire: tagged frames carry the ASIC VLAN id; FID_ID = VID keeps the L2 key rule (SVL on or off).
  - Rejected VLAN_XLATE / EGR_VLAN_XLATE (2048 entries each, keyed per port + VID): 4094 VIDs x 48 ports does not fit, and every tagged port would need a pair.
  - Rejected VFP: TCAM for a function VLAN_TAB already does.
  - Private VLANs are unit-local and never tagged on a wire: any free VID works; the top block costs 63 of 4094 user VIDs. Stock caps 255 VLANs (#32).
- VID 1 (the bridge default PVID) exists from the cold init (VLAN_TAB {28, 29}, FID 0, STG 1; EGR_VLAN UT all front ports). First VLAN-aware member: both entries saved, bitmaps -> {CPU} + members, FID 1; last member: saved entries written back. HiGig 28/29 are out of VLAN 1 meanwhile unless the bridge spans both units (stacked: `hg_apply` puts them back).
- One VLAN-aware bridge per unit: its VIDs are the unit's ASIC VLANs. VLAN-unaware bridges coexist (slots).

## VLAN-aware bridges (stage 1.6)

`CONFIG_BRIDGE_VLAN_FILTERING=y` (`us48_defconfig`). Not board-tested.

| Linux | ASIC | Source |
|---|---|---|
| PORT_VLAN obj add vid v | `vid_set`: VLAN_TAB/EGR_VLAN[v] PORT_BITMAP bit, EGR_VLAN UT_BITMAP bit = BRIDGE_VLAN_INFO_UNTAGGED | regdb fields above; SDK `bcm/esw/firebolt/vlan.c` `_bcm_xgs3_vlan_table_port_add` (UT_BITMAP: remove port, OR ubmp) |
| first member of v | VLAN_TAB[v] from VLAN 1's template (profile, flood pointers), PORT_BITMAP {CPU}, STG = VLAN 1's, FID_ID v; EGR_VLAN[v] PORT {CPU}, UT 0 (CPU tagged); egress written first | as `ge_vlan_init`; CPU tagged: same SDK function drops CMIC from ubmp |
| last member gone | VLAN_TAB then EGR_VLAN zeroed (VID 1: restored) | |
| PVID | `PORT_TAB.PORT_VID` = PVID; no PVID: PORT_VID = the private VLAN (untagged -> CPU only, the bridge drops them, BPDUs still trapped) | regdb PORT_TAB PORT_VID 24:12 |
| ingress filtering | `PORT_TAB.EN_IFILTER` (5) = 1 on every driver port of both units from probe on (`us48_cmic_core.c` `port_ifilter_on`, Dan #144) | SDK `firebolt/port.c` `_bcm_xgs3_port_table_write` (pc_en_ifilter), `bcm_esw_port_vlan_member_set`; stock sets b5 per port: 1 on u0 lport 2/6/14/16 (0x01430039, trace ords 4875/4879/4887/4889) and u1 lport 26/27 (ords 28945/28946), 0 on the rest (0x01430019) |
| egress filtering | `EGR_PORT.EN_EFILTER` (3): already 1 from the cold init (init data 0x09000108), not written | regdb EGR_PORT; SDK `_bcm_fb_port_cfg_init` sets 1 |
| STP state | SP_TREE of the port in STG = VLAN 1's STG (1): every VID of the bridge in one STG, MST refused | `stg_port_set`; the port's private-STG state saved at join, restored at leave |
| vlan_filtering 0 <-> 1 | HW-learned entries withdrawn (`DEL_TO_BRIDGE`), statics out of L2X, members leave in the old mode and join in the new (slot VLAN <-> per-VID), statics back under the new key | `br_mode_set`; the bridge does not replay VLANs or FDB on a toggle |
| FDB | L2X key = VID (FID_ID = VID); host (bridge-local) entries per VID -> CPU; dump adds NDA_VLAN | |
| VID removed from a port | dynamic L2X entries of the port in VIDs it left: one deferred walk for all removals queued (`vflush_work`) | the bridge drops its own extern_learn entries for that VID (`br_fdb_cleanup_by_dst`) |
| vlan_protocol 802.1ad, mst_enabled 1 | refused (EINVAL / EOPNOTSUPP, extack) | the bridge treats -EOPNOTSUPP as "not offloaded, fine" for both |

- CPU membership: the CPU is a member of every ASIC VLAN of the bridge, host VLAN (`self`) or not. Floods must reach the bridge for ports in other hwdoms (cross-unit, non-us48) and for host VLANs; the bridge drops the rest in software (offload_fwd_mark).
- RX: VLAN-aware ports keep the tag (`rx_vid` = 0xffff, never matches); `__netif_receive_skb_core` untags it into the skb, the bridge classifies by it. Untagged at the CPU (I: CPU egress tagging when UT bit 0 is clear) would land in the port's PVID in the bridge, same as the ASIC.
- TX: SOBMH module header (`us48_xmit`, OM `bcm56150_a0_bmd_tx`): the frame leaves as the bridge built it (tag inserted in software when the egress VLAN is tagged). (I) that the EP does not retag SOBMH frames: board test `vlan` tagged ping.
- Ingress filter on every port, not only bridge members (#144, Dan 2026-11-19: always on): a private port with EN_IFILTER 0 accepts a tagged frame into any valid VLAN (a bridge VID, VLAN 1, 4094, a slot); on the loop cable (16 <-> 17) a tagged bridge frame out of ge16 would re-enter the bridge VLAN through ge17 and loop. Cold init leaves 0 (init data PORT_TAB 0x01c00001); probe sets 1. Private ports still pass untagged (PORT_VID = private VLAN, the port is a member); every later PORT_TAB write is a read-modify-write of PORT_VID/CML only.
- Gaps (I): HW may learn from a frame the ingress filter drops (logged by the test, not a pass criterion); a no-PVID port learns untagged sources in its private VLAN (FID 0, never reported); VLAN-unaware bridges still drop tagged frames (VID not an ASIC VLAN), as before.

## Open (#57)

- Answered (board run in #57): BPDU trap passes listening/blocking; SOBMH TX not dropped by egress STG; CML 8 forwards unicast in the bridge VLAN (`fdb` ping).
- L2X walk under rtnl: one per STP-leave/port-leave; unit 1 (PCIe) ~2x unit 0 (numbers in #57). PPA static-entry behaviour untested.
- iproute2 `bridge` (7.3.0 static, `build_rootfs.py`) in the rootfs: static FDB add/del + learned/aged entries tested (`fdb` step).

## Board test (`scripts/switchdev_test.py`, dry-run unless `--apply`)

| Step | Setup | Pass |
|---|---|---|
| preflight | read only | params Y/N; VLAN 4032-4039 free; L2_AGE_TIMER 0x0010012c on both units; PORT_TAB ge16/ge15/ge17 private, CML 0, EN_IFILTER 1; logs L2_USER_ENTRY, SVL_ENABLE, EGR_PORT EN_EFILTER |
| bpdu | brA{ge16}, brB{ge17}, STP on, forward_delay 6 s (4 s counter window in listening); two VLANs, no loop | same root_id while both ports listen (SP_TREE 1), both forwarding within 16.25 s, STG 3/3, bitmaps {CPU, port}; logs GRPKT/GTPKT + netdev rx/tx of the listening window |
| fdb | brsw{ge16, ge15} STP off; ge17 in a netns = host A 10.48.30.2/24, brsw 10.48.30.1/24 | ping; VLAN_TAB/EGR_VLAN bitmap {0, 16, 17}, STG/FID; STG ge16 3, ge15 0; PORT_TAB VID + CML 8; L2 A on lport 17 dynamic; A in `bridge fdb` extern_learn + offload; brsw MAC -> CPU static; static `bridge fdb add` on ge15 in L2X; learning off -> CML 0 + A flushed; flood off refused; probe frame (DA = the ge15 static) TX -> `bridge -timestamp monitor` extern_learn <= 17.5 ms (12 ms idle drain + 2 ms, x1.25); ageing 10 s: A + probe gone from L2X + bridge within 1.25 x (2 x 10 s + 1 s); statics kept; `bridge fdb del`; 300 s restored; FIFO off line: 0 index mismatches |
| linkdown | brld{ge16, ge15}, host ge17 (netns); A learned on ge16; far end ge17 admin down (PHY power-down, #133), then ge16 admin down | ge16 carrier 0, A gone from L2X + bridge within 1.25 x (1.77 s carrier loss + 0.4 s walk + 1 s sampling), static sink kept; flush latency from dmesg |
| burst | per unit: brbu{ge16, ge15} + host ge17 (u0), brbu{ge40, ge39} + host ge41 (u1); static sink on ge15/ge39 | probe latency <= 17.5 ms; idle CPU with the bridge - without < 5 points; 512 sources back to back (`tools/l2_burst`, DA = sink: no frame reaches the CPU or a wire) -> 'L2 resync (FIFO full)' within 1.88 s; bridge extern_learn set = driver L2X dump (`self`), > 128; statics kept; 0 index mismatches |
| rate | as burst, one bridge per run; 4096 sources at 0/20k/50k/100k pps | bridge = L2X per run; logs learned vs sent by time mark, resyncs, FIFO counters, drain CPU |
| stp | runs only after bpdu passes; brstp{ge16, ge17} = loop cable, STP on before the joins | one blocking (STG 1) one forwarding (STG 3); blocking port rx >= 1 BPDU/s; < 2000 pps while held 5 s; states stable |
| mgmt | brmg + ge1 (named only here), 5 s deadman | join refused, ge1 has no master, dmesg "refused join" |
| vlan | brv{ge16, ge15} vlan_filtering 1 before the joins, STP off; host A = ge17 in a netns (untagged + ge17.10 + ge17.20); ge17 stays private (EN_IFILTER 1 checked before any tagged frame); ge16 vid 1 PVID untagged + 10 tagged, ge15 10 + 20 tagged (no PVID), brv self vid 10 + brv.10 | VLAN_TAB/EGR_VLAN[1, 10, 20] bitmaps/UT/FID/STG; PORT_TAB VID/CML/EN_IFILTER; untagged ping (VID 1) + tagged ping (VID 10, brv.10); A learned in VID 1 and 10 (L2X + `bridge fdb` vlan); host entries per VID; static per VID; VID 20 from A dropped by ge16's ingress filter (ge16 rx delta 0 vs VID 10 control 100); PVID 1 -> 10 moves untagged learning to VID 10; reserved VID 4040 and a second VLAN-aware bridge (ge10, no cable) refused; vlan_filtering 0 -> slot VLAN, VLANs 10/20 invalid, VLAN 1 = snapshot; 1 again -> same as the first check; EN_IFILTER 1 before and after; teardown VLAN 1 = snapshot words |

- Every step: snapshot before; teardown waits for carrier on ports that were up (<= LINK_S, AN after PHY power-up), then verifies VLANs invalid, PORT_TAB private + CML 0, test MACs gone, ports = snapshot.
- Guards as `stp_loop_test.py`: host sampler 0.5 s (> 2000 pps, CPU > 90 % twice, both loop ports forwarding; fdb: CPU guard paused around L2X walks, no loop possible there), board loop 1 s steps with the same pps limit and a 40 s deadman (fdb 130 s) (bridges deleted, netns holder killed). Temps stop: die >= 108 C, LM75 >= 78 C.
- Order: `preflight`, `bpdu`, `fdb`, `linkdown`, `burst`, `rate`, `vlan`, `stp` (`all`); `mgmt` on its own.
