# CPU protection (#241 step 2)

Keep the A9 and its management traffic alive while floods reach the CPU port. Code: `kernel/us48-cmic/us48_cmic_cpuq.c` + the FP system slice in `us48_cmic_fp.c`. Test: `scripts/cpu_flood_test.py`. Background: [cpu-port-policy.md](cpu-port-policy.md) (#71).

## Mechanism

- CPU queue = internal priority: stock `CPU_COS_MAP` rows 119-127 map int pri n -> queue n (X/Y TCAM, verified: int pri 5 -> queue 5).
- FP system rules in physical slice 0 (F2 sel 5, any port); user rules sit in slices 1 (IPv4) and 2 (MAC), and a higher slice wins a conflicting action, so a user `priority` rule overrides these. Lowest index wins within the slice:

| DMAC | int pri / CPU queue | What |
|---|---|---|
| 01:80:c2:00:00:0x | 7 | link-local control: STP, LACP, 802.1X, LLDP |
| 02:75:73:34:38:xx | 6 | the driver's own MACs (ports, bridges): host traffic |
| anything else | 0 (default) | floods: broadcast, unknown unicast/multicast copies |

- CPU port (MMU port 0) scheduler: strict priority (`XQCOSARBSEL.COSARB` 0; was WRR 2).
- Queue 0 cap: `PKTMAXBUCKETCONFIG[0]` pps + burst 256 (= RX ring), `PKTSHAPECONFIG.ENABLE` 1; SDK `hurricane2/cosq.c` sequence.
- Module param `us48_cmic.cpu_flood_pps` (rw, both units, default 4000; 0 = no cap).
- A MAC changed away from the 02:75:73:34:38 prefix loses the queue 6 class.

## What did not work

- `CPU_COS_MAP` `SW_PKT_TYPE`: unicast to the CPU's MAC and broadcast in a private VLAN both read 3 (switched + non-unicast) — no split.
- L2X `PRI` + `RPE` on the CPU's static entries (read back correct): CPU queue stayed 0. Not used.

## Measurements (2026-12-15, unit 0, build #389 + module)

Regression with the module: switchdev_test 120, xloop_test 21, stp_loop_test, route_nat_fw_test 30, copper_check, fp_offload_test 28 PASS.

Storm: bridge {ge16, ge17} on the unit 0 loop cable, STP off, one broadcast circulating (~0.6-1.1 Mpps on the loop); host pings 192.168.25.207 (ge1) every 10 ms for 2.5 s.

| Setting | Mgmt ping loss | CPU got (pps) | CPU idle |
|---|---|---|---|
| before (all in queue 0, WRR, no cap) | 95-99 % | 0-26k | 0-64 % |
| classes + strict, no cap | 0 % (1 run) | 9.2k, 232 RX ring holes | 56 % |
| classes + strict, cap 2000 | 0 % | 2.0k | 26 % |
| classes + strict, cap 4000 | 0 % (6 runs), max RTT 1.5 ms | 4.0k | 23-28 % |

- Remaining CPU (~60 % sys) under the storm is not RX: station moves of the looping SA flood L2_MOD_FIFO (19k events / 149 FIFO-full in one run) and the full-FIFO L2 resync walks.
- Before the change, with the CPU partly idle, RX to the CPU still stopped (bridge got 0 frames for 2.3 s, ge1 ~75 frames): the RX path under line-rate overload, open.
- The loop storm does not always start (higher-cap runs got 0 pps): an external generator (st1008f SPG) is the better source.
