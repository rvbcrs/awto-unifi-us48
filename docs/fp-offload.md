# Ingress FP offload (tc flower / nft netdev)

Stateless per-port rules in the ASIC field processor instead of the A9. Driver: `kernel/us48-cmic/us48_cmic_fp.c`. Plan + findings: #241. Test: `scripts/fp_offload_test.py`.

## Use

- nft: netdev ingress chain with `flags offload`, **priority ≥ 1** (0 = "Chain of type filter is not supported": tc prio must be > 0).
  ```
  nft add table netdev f
  nft add chain netdev f in '{ type filter hook ingress device ge17 priority 1; flags offload; }'
  nft add rule netdev f in ip saddr 10.0.0.0/8 tcp dport 22 counter drop
  ```
- `ether saddr` adds `meta iiftype` (not offloadable): use `@ll,48,48 0x<mac>` (source), `@ll,0,48` (destination).
- A rule nft cannot offload makes the add fail; nothing falls back silently.
- tc flower: same callback (TC_SETUP_BLOCK). `/usr/sbin/tc` (iproute2, static); kernel has `NET_SCHED`, clsact, flower, gact/mirred/skbedit.
  ```
  tc qdisc add dev ge17 clsact
  tc filter add dev ge17 ingress protocol ip pref 1 flower skip_sw ip_proto icmp action trap
  ```
- Trap, priority and egress queue exist in tc only (`action trap`, `action skbedit priority N`, `action skbedit queue_mapping N`); nft offload has no verb for them. Redirect: nft `fwd to` or tc `mirred egress redirect`.
- Rules also run in software for frames that reach the CPU (frames to the port's own address): the HW hit is in the FP counter (nft `counter` = HW stats).

## Supported

| Match | Key |
|---|---|
| ingress port | implicit (the bound netdev): F1 sel 1 SrcPort = modid << 6 \| lport |
| VLAN ID (`vlan_id`, 802.1Q only) | F3 sel 3 OuterVlanId (both user slices) |
| IPv4 src/dst (masked), ip proto, L4 sport/dport (masked), TOS, TCP flags | slice 0: F2 sel 0 + FIXED IpType = IPv4 |
| EtherType, src/dst MAC (masked) | slice 1: F2 sel 5 |

- IPv4 fields and MACs in one rule: refused (different slices). A rule without IPv4 fields whose only action is
  `skbedit priority` or `queue_mapping` goes to the QoS slice.
- A VLAN match is the VLAN the ASIC classified the frame into. In a VLAN-aware bridge this is the tag of a tagged frame
  and the port's PVID for an untagged one; the IPv4 key is parsed past the tag. In a VLAN-unaware bridge a tagged frame
  keeps its tag as OuterVlan, but an untagged frame gets the bridge's slot VLAN 4032, so `vlan_id 1` does not match it.
  VLAN priority, DEI and 802.1ad are refused.
- Capacity: 64 TCAM entries per user slice. Identical rules on several ports of one unit (same pref, match and actions,
  and no other rule with that pref in the slice) share one hardware rule. Its entries cover the ports in aligned
  SrcPort blocks, so one rule on ge2..ge24 takes 5 entries instead of 23. The shared rule has one counter: the tc stats
  of each port show the hits of all its ports, counted from the moment the port's rule was added. A rule that does not
  fit is refused ("slice full (64 TCAM entries)").
- Shield: IPBM is ignored on this part, so the port has to be in the key. When it saves entries, a slice starts with
  entries without an action for every lport that has no rule in the slice (the shield): frames from those ports end
  the slice there. The rules behind it may then also cover the shielded ports, which aligns better: a rule on ge2..ge24
  takes 1 entry instead of 5. A shield change goes in two steps (old and new shield together first), so a frame never
  meets a rule of other ports.
- Order matters: a rule whose port set differs from the others (a port with only part of the rules) costs every other
  rule of the slice several entries again. cfg-apply therefore puts each rule on all ports before the next one. Set up
  port by port, a full IPv4 slice (4 DHCP guard + 6 IP ACL + 4 network isolation rules) overflowed on ge21 and ge23
  even though the end state needs 18 entries; rule by rule the worst moment needs 23. A simulation of the planner
  puts the limit at about 54 rules per slice on ge2..ge24 when they are added rule by rule.
- Actions: accept (DropCancel), drop, trap (copy to CPU + drop), redirect to a switch port (`fwd to`; DGLP, crosses HiGig),
  priority 0..7 (`CHANGE_CPU_COS`: the CPU queue only), egress queue 0..7 (`skbedit queue_mapping`: new COS, the queue
  the frame leaves a front port through, over the DSCP or 802.1p one). One priority and one queue per rule. A rule without an action matches
  and does nothing: as the first hit of its slice it stops the later rules of that slice (an ACL permit), while a rule
  in the other slice still applies. Every hardware rule has its own counter.
- Board-tested on both units (#241): accept, drop, counters, port match, MAC match; tc drop, trap, redirect (cross-unit, both directions), priority.
  VLAN match, the 64-entry capacity, shared rules, the egress queue and rules without an action: board-tested on unit 0
  of 48-1 (2026-12-18). Priority as CPU queue (`CHANGE_CPU_COS`): tc `skbedit priority 3` put the frames in CPU queue 3
  while their front-port COS stayed the DSCP one (step5e, 2026-12-18).
  Shield and rule order (step5h, 2026-12-18): the full set (DHCP guard on VLAN 1 and 20, QoS on VLAN 1 and 20, 6 IP
  ACLs, 2 networks, 6 MAC ACLs) on ge2..ge24: all 22 rules of every port in hardware; on ge16 the last IPv4 rules
  (network 2 both ways, IP ACL 6) and MAC ACL 6 dropped, other traffic passed, each counter +10.
- Not yet: police/meter, mirror (`dup`), IPv6, NAT (stateful: stays on the CPU zero-copy flowtable, `us48_cmic_zc.c`).

## Hardware facts (BCM53344, SDK 6.5.16 + board, 2026-12-15)

- Slices: physical 0 = driver CPU-queue rules ([cpu-protect.md](cpu-protect.md)), 1 = IPv4 user rules, 2 = MAC user rules,
  3 = QoS user rules (MAC slice key); a higher slice wins a conflicting action. Slice 3 has storage of its own (a TCAM
  write at 0x300 left slices 0 to 2 alone) and `FP_SLICE_ENABLE` reads 0xffff (all 8 slices and lookups on).
- Within a slice the first hit is the only hit. A QoS rule (VLAN + EtherType, new COS) in the MAC slice therefore hid
  every MAC rule after it for the frames it matched (a MAC drop in that VLAN passed, 2026-12-18). Rules without an
  IPv4 field whose only action is priority or queue now go to slice 3, so a queue and a drop both apply.
- Slice s at FP_TCAM index s × 256; counters slice × 256 + 2 × COUNTER_INDEX (mode 1 = even slot, verified).
- Only 64 entries per slice work, although the SDK `feature.c` sets `field_slice_size128` for this part. Measured
  2026-12-18 with 100 rules in one slice: an entry written at index 64 + k replaces the entry at index k, and its hits
  count on the counter of the rule at index k. Indexes 0 to 63 each match and count on their own.
- `fp_stage_multi_stage` false: no VFP / EFP stage on this part.
- FP_GLOBAL_MASK_TCAM IPBM is ignored (rule matched with IPBM of another port and with VALID 0): the port must be in the key. VALID still written (SDK).
- X/Y TCAM encoding as L2_USER_ENTRY. Within a slice the lowest index wins; equal prio keeps insertion order (nft chain order).
- COS as stock (`bcm_hr2_app_config`, since 2026-12-18): internal priority from DSCP for IPv4 and IPv6 (`DSCP_TABLE`:
  0-7 -> 1, 8-15 -> 0, 16-23 -> 2, ..., 56-63 -> 7), else from 802.1p of a tagged frame (`ING_PRI_CNG_MAP` profile 0,
  identity), else 0; COS = internal priority (`PORT_COS_MAP` 0..15, `COS_MAP_SEL` 0). Before, `PORT_COS_MAP` and
  `ING_PRI_CNG_MAP` were all zero and every front-port frame was in COS 0: the SDK writes both with table DMA, so the
  stock S-channel trace never showed them. Egress schedules the 8 queues with WDRR (`XQCOSARBSEL` 3, weights in
  `WRRWEIGHT_COS`, 8 × (COS + 1)).
- Policy `CHANGE_COS_OR_INT_PRI` (3 bits at 151 / 168 / 192, red / yellow / green): 1 = new COS, the front-port queue
  whatever the priority says; 5 = new internal priority (also the CPU queue through `CPU_COS_MAP`, and since the stock
  COS map the front-port queue too; not used). `CHANGE_CPU_COS` (139) + `CPU_COS` (36, 6 b) set the CPU queue alone.
  Measured 2026-12-18 with `EGR_PERQ_XMT_COUNTERS` (EPIPE 0x34580000 + lport × 8 + COS, packets in bits 0..26; matches
  the MIB TX count; lport 0 = the CPU queues).
- A redirect back to the ingress port is dropped, and so is one to ge1 (not in `br0`, so not in the frame's VLAN).
- New int pri (priority action) shows as the CPU COS in RX DCB word 4 bits 5:0. Trapped copies set RX DCB w8 bit 12 and a w9 bit, and arrive with their VLAN tag (+4 bytes). Read with the `rx_dump=N` module parameter.
- A port leaving a netns with a live offloaded chain: nft sends no unbind; the driver flushes the port's rules on NETDEV_UNREGISTER.
