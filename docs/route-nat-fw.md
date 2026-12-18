# Copper routing, NAT, firewall tests (#40)

- Goal: CPU-path routing/NAT/firewall numbers with the existing loop cables, no switch-table writes. Tool: `scripts/route_nat_fw_test.py` (dry-run by default, `--apply` acts over ssh on the board).
- Image: debug profile only. `mainline/us48_debug.config` has nftables as modules (network namespaces are in the base
  config) and the debug rootfs has `nft`; the normal image has neither, to fit the update slot. Results: #40.

## Topology

```
host A (netns)               router (root ns)                 host B (netns)
ge16 10.48.10.2/24  --cable-- ge17 10.48.10.1/24 | ge41 10.48.20.1/24 --cable-- ge40 10.48.20.2/24
gw 10.48.10.1                forwarding v4+v6                gw 10.48.20.1
v6: 2001:db8:48:10::/64 and 2001:db8:48:20::/64 (::1 router, ::2 hosts)
```

- Cables: the loop cables, see "Fixed cabling" in [port-map.md](port-map.md); link state in `scripts/cabling.json`.
- The copper ports stay in their private CPU VLANs: every packet goes to the CPU and back out (one A->B packet = 4 CPU-port DMA transfers: ge16 tx, ge17 rx, ge41 tx, ge40 rx; hosts A and B are on the same CPU).
- ge1 (management, 192.168.25.207) is never named in a write command (`Ctx.sh` refuses it). No bridge, no switch-table writes.
- Forwarding is set per router port only (`conf/ge17|ge41/forwarding`, v6 `force_forwarding`); `ip_forward`, `conf/all/*` and every other port stay as they are.

## Commands

- `route_nat_fw_test.py setup|route|nat|fw|flowtable|teardown|all [--apply] [--no-v6] [--mib N]`; log `tmp/logs/route_nat_fw_test.log`.
- Dry-run prints every board command. `all` = setup, route, nat, fw, flowtable, then teardown in a `finally`.
- Netns without `iproute2`: busybox `unshare -n sh -c 'read x <> fifo'` holds a namespace (fifo never written), `ip link set geN netns PID` moves the port in, `nsenter -t PID -n` runs commands in it. Counters come from `/proc/net/dev` inside each namespace (sysfs shows the root namespace only).
- busybox gaps: `ip` has no `nodad` and no `neigh add` (setup polls carrier, then DAD until no address is tentative); `nc -l` listens dual-stack (peer check reads `tcp6`, v4-mapped).
- nft: `fwd` is a keyword (chain `rnf_fwd`); `masquerade` takes options, so `}` goes on its own line.
- Per transfer: temps before/after (stop die >= 108 C, LM75 >= 78 C), `/proc/stat` CPU busy + softirq, router rx pps (ge17+ge41, `/proc/1/net/dev`).
- Teardown verifies: snapshot state equal (link-local addresses ignored), ge16/ge40 in the root ns, no holders/listeners, no `rnf_` tables, no `/tmp/rnf`.
- IPv6 on both cables passes since the unknown-multicast CPU block was cleared per port (#127, driver-internals 14.5); `--no-v6` is only a skip switch.
- Modules (`modprobe`, `modules.dep` from host `depmod`, built by `build_mainline.py`): nf_conntrack, nf_nat, nf_tables, nft_ct, nft_chain_nat, nft_nat, nft_masq, nft_limit, nft_log, nft_reject(_inet), nf_flow_table(_inet), nft_flow_offload. They stay loaded after teardown until reboot.
- TCP test: `dd` 10 MiB through busybox `nc` between the namespaces, receiver counts bytes (must be exactly N MiB), MB/s from `/proc/uptime` (10 ms resolution).
- Limits: 15 s per board command, 30 s per 10 MiB transfer; expiry = step fails, logged with the command, restore runs.

| Subcommand | Proves |
|---|---|
| `setup` | snapshot (admin state, addresses, ipv6 disable, router-port forwarding, nft rule count) saved on the board in `/tmp/rnf/snapshot`; ports move into namespaces; bridge membership refused |
| `route` | v4/v6 ping both ways through the CPU; 10 MiB TCP both ways with MB/s; every one of the four ports saw rx and tx packets |
| `nat` | masquerade on ge41 for 10.48.10.0/24: B's socket table shows peer 10.48.20.1, conntrack holds the SNAT tuple, entry count, 10 MiB both ways |
| `fw` | stateless: TCP 5001 A->B dropped (`c_drop`), ping and TCP 5002 pass (`c_icmp`, `c_pass`). Stateful: policy drop, `ct established,related` accepted, new only A->B 5002 + ping; B->A new flows dropped (`c_drop_rev`) while replies pass (`c_est`) |
| `flowtable` | route and NAT, each without and with the nftables software flowtable (`flow add @ft`, devices ge17+ge41); MB/s per direction and the ratio; OFFLOAD-flagged conntrack entries |
| `teardown` | ports back in the root namespace, holders killed, our nft tables deleted (`flush ruleset` only if the ruleset was empty before), forwarding/addresses/admin state restored |

## Offload model for the US-48 (plan, not a claim)

Source model: awto-tl-st1008f docs: [NAT-STACKS.md](https://github.com/awto-au/awto-tl-st1008f/blob/main/docs/NAT-STACKS.md), [ROUTING-OFFLOAD.md](https://github.com/awto-au/awto-tl-st1008f/blob/main/docs/ROUTING-OFFLOAD.md), [UPSTREAM-L3.md](https://github.com/awto-au/awto-tl-st1008f/blob/main/docs/UPSTREAM-L3.md), [DECISIONS.md](https://github.com/awto-au/awto-tl-st1008f/blob/main/docs/DECISIONS.md) ("No netfilter guard on L3 offload"), [CPU-PORT.md](https://github.com/awto-au/awto-tl-st1008f/blob/main/docs/CPU-PORT.md) (read-only).

- Kernel stays the source of truth: FIB, neighbour table, conntrack, nftables. No TCP termination offload (TOE): not acceptable upstream.
- Routes reach the ASIC through FIB/neighbour notifiers (switchdev router pattern: mlxsw, prestera). On-link and unmatched traffic traps to the CPU.
- NAT flows: nftables flowtable. Their stack numbers: conntrack + masquerade without flowtable is about 3.5x slower than with the software flowtable ([NAT.md](https://github.com/awto-au/awto-tl-st1008f/blob/main/docs/NAT.md), RTL9303, their conditions). `flowtable` above measures the same pair here first.
- Firewall stays nftables; nothing in the driver checks nft rules before offloading routes (their decision, in-tree routers do not either).
- HR2 mapping to check before any driver work (all from `regdb/hr2_mems.tsv`, generated from the stock SDK tables; sizes = index range):

| Need | HR2 table | Fields seen (regdb) | To verify |
|---|---|---|---|
| IPv4 LPM | `L3_DEFIP` (512 x 168 bit) | `IP_ADDR_L/U`, masks, `NEXT_HOP_INDEX0` (10 bit), `ECMP`, `ECMP_PTR0`, `DST_DISCARD0`, `MODE`, `DEFAULTROUTE0` | v4/v6 share rows (`MODE`)? `L3_DEFIP_128` has no mem_info (`docs/REGISTERS.md`): v6 prefix > 64 bit possible? |
| IPv4 host | `L3_ENTRY_IPV4_UNICAST` (4096 x 88 bit) | `IP_ADDR`, `NEXT_HOP_INDEX`, `VALID`, `HIT`, `DST_DISCARD` | hash bucket layout; `L3_ENTRY_ONLY` view |
| IPv6 host | `L3_ENTRY_IPV6_UNICAST` (2048 x 176 bit) | `IP_ADDR_UPR_64/LWR_64`, `NEXT_HOP_INDEX` | key type bits |
| Next hop (ingress) | `ING_L3_NEXT_HOP` (1024 x 42 bit) | `PORT_NUM`, `MODULE_ID`, `TGID`, `VLAN_ID`, `INTF_NUM`, `DROP`, `COPY_TO_CPU` | module id on unit 1 and HiGig egress (#57) |
| Next hop (egress rewrite) | `EGR_L3_NEXT_HOP` (1024 x 87 bit) | `MAC_ADDRESS` (DA), `INTF_NUM`, `OVID`, `IVID`, `L3_UC_DA/SA/TTL/VLAN_DISABLE` | entry type values |
| L3 interface (egress) | `EGR_L3_INTF` (512 x 95 bit) | `MAC_ADDRESS` (SA), `VID`, `OVID`, `IVID`, `TTL_THRESHOLD`, `L2_SWITCH` | MTU: `L3_MTU_VALUES` (768 x 15 bit) |
| L3 interface (ingress, my-station) | `L3_IIF` (named, `mem_info` NULL in the stock build: `docs/REGISTERS.md` lines 72-73); `VLAN_TAB` has `L3_IIF` field | not in regdb | does silicon have it, or pruned by the SDK/SKU? Read-only S-channel probe (#13 steps) |
| Routed-packet enable | `PORT_TAB`/`VLAN_TAB` L3 bits (`L3_IIF`, IPv4/IPv6 enables) | to read | which bits make a port route instead of bridge |
| ECMP | `ECMP_PTR0`/`ECMP_NH_INFO` (FP policy) | | likely unused |

- Rewrite capability (#13): routing rewrites DA (`EGR_L3_NEXT_HOP.MAC_ADDRESS`), SA (`EGR_L3_INTF.MAC_ADDRESS`), VLAN, TTL. `FP_POLICY_TABLE` (2048), `EFP_POLICY_TABLE` (512) and `VFP_POLICY_TABLE` (512) list actions for priority, DSCP/ECN, drop, copy to CPU, redirection, L2/VLAN change (`G_L3SW_CHANGE_MACDA_OR_VLAN`), mirror, meters, counters: no source/destination IP or L4 port rewrite action. Same conclusion as TL-ST1008F #58/#68. Plan: confirm with the #13 live probes; until then NAT is CPU + software flowtable, ASIC L3 only for plain routing.
- No ASIC NAT, so `TC_SETUP_FT` feeds the CPU zero-copy fast path below, not ASIC tables.
- Steps, in order (each a separate issue/decision, none started):
  - Measure the CPU baseline with `route_nat_fw_test.py` (this tool) and the CPU-port budget (#40, #17).
  - Read-only probe: `L3_IIF`, `L3_DEFIP_128`, tunnel tables present or fused/pruned (#13).
  - Which stock init writes L3 tables / enable bits (`init-phases-u0.md`, `init-phases-u1.md`).
  - Driver: FIB/neighbour notifier mirror into `L3_DEFIP`/`L3_ENTRY_*` + next-hop tables; unit 1 needs module-id/HiGig next hops (#57).

## Zero-copy fast path (`us48_cmic.zc`, #208 row 1)

Model: st1008f `300-39` (`zc=1`). Code: `kernel/us48-cmic/us48_cmic_zc.c`.

- Flows: nftables flowtable `flags offload` -> `ndo_setup_tc(TC_SETUP_FT)` on each us48 port of the flowtable; one refcounted callback per flow block. Accepted: IPv4 TCP/UDP, ingress and egress both us48 ports, rewrites of MACs, IPv4 addresses, L4 ports (whole fields). Rejected (stay software): VLAN/PPPoE/tunnel actions, other ports, partial masks.
- Stats: per-flow deltas + `lastused` on `FLOW_CLS_STATS`: conntrack counters and timeouts refresh.
- Stays in the stack: SYN/FIN/RST, IP options, fragments, TTL <= 1, non-IPv4, frames with a tag other than the port's RX VLAN, ports in an offloaded bridge, egress down / frame over egress MTU, flow misses.
- Per hit, in NAPI, no skb: sync the first 64 B of the RX slot for the CPU, parse, hash lookup (5-tuple + ingress port), rewrite MACs, NAT address/port, TTL with incremental checksums, clean the 64 B, queue on the egress port's unit TX ring from the RX slot. The 2-DCB TX split (DA+SA, then from the ethertype) drops the RX VLAN tag without moving bytes. Payload lines never enter the cache.
- Cross-unit (e.g. xe50 unit 1 -> ge4 unit 0): the RX ring is `dma_map`ped once for the other unit's DMA device (both rings below 128 MiB); TX on the egress unit reads the RX slot directly. No copy. Mapping logged at first cross-unit flow; `zc_stats` shows it.
- TX launch: frames queued during one poll go out as one chain at the end of the poll (`us48_zc_kick`).
- RX buffers are mapped `DMA_BIDIRECTIONAL` (headers written by the CPU, read by TX DMA); slow-path RX hand-back sync is now a clean instead of an invalidate.
- Limits:
  - The RX engine does not honour DONE bits: a frame still queued on a TX ring is overwritten if the RX ring laps it (256 more frames before its TX DMA reads it). TX ring = 64 frames; full ring = fall back to the stack (`busy`).
  - The flowtable keeps our callback after our netdevs unregister: the callback pins `us48_cmic`, so `rmmod` waits for `nft delete table`.
  - IPv4 only; no VLAN push/pop.
- Controls: `/sys/module/us48_cmic/parameters/zc` (0 default), `zc_stats` (`fwd`, `xunit`, `miss` = candidate without flow, `skip` = not a candidate, `busy`, `nomap`, flow adds/rejects/dels, binds; per-unit ring map). Reject reasons logged rate-limited.
- Test: `scripts/route_linerate.py --only nat-ft,nat-zc,route-ft,route-zc` (cases `-zc` = flowtable `flags offload` + `zc=1`). Results: #208.
