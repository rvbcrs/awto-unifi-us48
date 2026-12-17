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
- Trap and priority exist in tc only (`action trap`, `action skbedit priority N`); nft offload has no verb for them. Redirect: nft `fwd to` or tc `mirred egress redirect`.
- Rules also run in software for frames that reach the CPU (frames to the port's own address): the HW hit is in the FP counter (nft `counter` = HW stats).

## Supported

| Match | Key |
|---|---|
| ingress port | implicit (the bound netdev): F1 sel 1 SrcPort = modid << 6 \| lport |
| IPv4 src/dst (masked), ip proto, L4 sport/dport (masked), TOS, TCP flags | slice 0: F2 sel 0 + FIXED IpType = IPv4 |
| EtherType, src/dst MAC (masked) | slice 1: F2 sel 5 |

- IPv4 fields and MACs in one rule: refused (different slices).
- Actions: accept (DropCancel), drop, trap (copy to CPU + drop), redirect to a switch port (`fwd to`; DGLP, crosses HiGig), priority 0..7. Every rule has its own HW counter.
- Board-tested on both units (#241): accept, drop, counters, port match, MAC match; tc drop, trap, redirect (cross-unit, both directions), priority.
- Not yet: police/meter, mirror (`dup`), VLAN match, IPv6, NAT (stateful: stays on the CPU zero-copy flowtable, `us48_cmic_zc.c`).

## Hardware facts (BCM53344, SDK 6.5.16 + board, 2026-12-15)

- Slices: physical 0 = driver CPU-queue rules ([cpu-protect.md](cpu-protect.md)), 1 = IPv4 user rules, 2 = MAC user rules; a higher slice wins a conflicting action.
- `field_slice_size128` (SDK `feature.c`): 128 entries per slice, slice s at FP_TCAM index s × 256; counters slice × 256 + 2 × COUNTER_INDEX (mode 1 = even slot, verified).
- `fp_stage_multi_stage` false: no VFP / EFP stage on this part.
- FP_GLOBAL_MASK_TCAM IPBM is ignored (rule matched with IPBM of another port and with VALID 0): the port must be in the key. VALID still written (SDK).
- X/Y TCAM encoding as L2_USER_ENTRY. Within a slice the lowest index wins; equal prio keeps insertion order (nft chain order).
- New int pri (priority action) shows as the CPU COS in RX DCB word 4 bits 5:0. Trapped copies set RX DCB w8 bit 12 and a w9 bit, and arrive with their VLAN tag (+4 bytes). Read with the `rx_dump=N` module parameter.
- A port leaving a netns with a live offloaded chain: nft sends no unbind; the driver flushes the port's rules on NETDEV_UNREGISTER.
