# CPU protection (#241 step 2)

Keep the A9 and its management traffic alive while floods reach the CPU port. Code: `kernel/us48-cmic/us48_cmic_cpuq.c` + the FP system slice in `us48_cmic_fp.c`. Test: `scripts/cpu_flood_test.py`. Background: [cpu-port-policy.md](cpu-port-policy.md) (#71).

## Mechanism

- Stock `CPU_COS_MAP` rows 119-127 map int pri n -> queue n (X/Y TCAM, verified: int pri 5 -> queue 5). Since the stock QoS trust (2026-12-18) the internal priority follows DSCP and 802.1p, so a flood marked DSCP 56 would reach queue 7 past the queue 0 cap (measured on a prototype: 20 of 20 frames in queue 7). The system rules therefore set the CPU queue itself (FP `CHANGE_CPU_COS` + `CPU_COS`), and a last rule puts everything else in queue 0.
- FP system rules in physical slice 0 (F2 sel 5, any port); user rules sit in slices 1 (IPv4), 2 (MAC) and 3 (QoS), and a higher slice wins a conflicting action, so a user `priority` rule (also `CHANGE_CPU_COS`) overrides these. A QoS rule (new COS) is another action and leaves the CPU queue alone. Lowest index wins within the slice:

| DMAC | int pri / CPU queue | What |
|---|---|---|
| 01:80:c2:00:00:0x | 7 | link-local control: STP, LACP, 802.1X, LLDP |
| 02:75:73:34:38:xx | 6 | the driver's own MACs (ports, bridges): host traffic |
| a port's MAC outside that prefix, from that port only | 6 | index 2 + lport, written on a MAC change (`us48_fp_host_mac`): ge1 carries the board MAC (`S04us48-net`) |
| anything else (mask 0), index 63 | 0 | floods: broadcast, unknown unicast/multicast copies, whatever their DSCP or 802.1p |

- CPU port (MMU port 0) scheduler: strict priority (`XQCOSARBSEL.COSARB` 0; was WRR 2).
- Queue 0 cap: `PKTMAXBUCKETCONFIG[0]` pps + burst 256 (= RX ring), `PKTSHAPECONFIG.ENABLE` 1; SDK `hurricane2/cosq.c` sequence.
- Module param `us48_cmic.cpu_flood_pps` (rw, both units, default 4000; 0 = no cap).
- A port MAC outside the 02:75:73:34:38 prefix gets its own queue 6 rule, keyed on DMAC and ingress port: a flood to the same MAC through another port stays in queue 0. Before this rule ge1 (management, not in `br0`, the board's own MAC since feature parity step 1) put host traffic in queue 0 with the floods (step5e: 50 pings, +48 in queue 0). A MAC set back into the prefix clears the rule; a unit remove clears all system entries and the stored MACs.
- Step5e (2026-12-18, unit 0 of 48-1): 20 frames DSCP 56 to `br0`'s MAC -> queue 6; floods with DSCP 0 to 56 and IPv6 DSCP 46 -> queue 0 only; with a QoS rule (new COS) on the same VLAN, frames to `br0`'s MAC still queue 6 (before: queue 0, the QoS rule's action replaced the system rule's priority).
- Step5f (2026-12-18, unit 0 of 48-1): ge1 rule at index 4 (lport 2), CPU queue 6. 50 pings from the LAN to ge1: rule counter +70 and queue 6 +70 against +21 / +21 in 12 s idle (ssh, inform). 20 frames to ge1's MAC sent into ge16: queue 0, queue 6 +0. ge17 MAC set to 02:11:22:33:44:55 (port down; a live change returns EBUSY): index 20 written; set back: cleared. dscp2 (floods queue 0 only, COS per DSCP) and the p14 ACL test unchanged from step5e.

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
