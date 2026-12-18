# Features

- One row per user-visible or platform feature. Status: **on** (default on in the image), **opt** (built, off or manual), **wip** (partial), **plan** (not started).
- Detail lives in the linked doc/issue; a superseded row is edited, not annotated.

## Switching and management

| Feature | Status | Default / toggle | Doc / issue |
|---|---|---|---|
| switchdev L2 offload (FDB, STP, VLAN, link-down flush) | on | `us48_cmic` | [switchdev.md](switchdev.md), #57 |
| Learn/age from `L2_MOD_FIFO` (no table poll) | on | — | #134, #135 |
| Default bridge `br0`: ge2..ge48 + SFP+ 1/2 (xe49/xe50), STP fd 4 | on | `/etc/us48-no-bridge` disables | `S06us48-bridge` |
| HiGig stacking: both chips one switch, cross-unit forwarding in hardware | on | `us48_cmic_xe stack=0` off | [switchdev.md](switchdev.md), #57, #201 |
| Management: .207 on ge1 + .210 on br0, source-policy rules | on | ip-registry `us48-br0` | #205 |
| Always contactable on any link (DHCP + static fallback, st1008f model) | plan | — | #205 |
| L3 routing / NAT / firewall (NAT is CPU only: HR2 has no NAT; debug image only) | opt | `route_nat_fw_test.py` | [route-nat-fw.md](route-nat-fw.md), #40 |
| CPU-port meters and CoS map | on | — | [cpu-port-policy.md](cpu-port-policy.md) |
| lldpd on every front port (tx 1 s / hold 4) | on | `S07us48-lldpd` | #198 |
| SFP DDM + link watch (`sfpwatch`, core in awto-sfp-core) | on | `S08us48-sfpwatch` | #139 |
| Line rate measured off-board | wip | `scripts/linerate_test.py` | #203 |

## Power and thermal

| Feature | Status | Default / toggle | Doc / issue |
|---|---|---|---|
| PoE on all 48 ports at boot | on | `us48-poe-off` kill switch | [poe.md](poe.md), #24 |
| Open BCM59111 PoE firmware (own DW8051 image, stock v21 still loaded) | wip | DT `firmware-name` | [poe-fw-rewrite.md](poe-fw-rewrite.md), #26 |
| Copper PHY auto power-down (link-less port sleeps, wakes on energy) | on | `us48_cmic phy_apd=0` off | [phy.md](phy.md), #204 |
| Unused SFP lane / HiGig power-down | plan | — | #204 |
| Fans: presets 50/70/90/100 %, quiet rule | on | `US48_FAN_BOOT_LEVEL`, `us48_fan.level` | [fan.md](fan.md), #19, #115 |
| Thermal zones (die0/die1) + critical trip / PoE shed | wip | `S14us48-thermal` | #117 |

## SoC and boot

| Feature | Status | Default / toggle | Doc / issue |
|---|---|---|---|
| CPU at 1000 MHz (stock 400) | on | uboot-2 `CONFIG_US48_CPU_MHZ` | [uboot-cpu-clock.md](uboot-cpu-clock.md), [cpu-sweep.md](cpu-sweep.md), #17 |
| Clock / DDR trials past rated (Dan picks run value) | opt | `scripts/clock_trial.py` | [clocks.md](clocks.md), [ddr.md](ddr.md), #55 |
| Second CPU: Linux on a2 (unit 1 A9) over PCIe, `vnet0` link | opt | `us48_pci` loader | [a2-linux.md](a2-linux.md), #79 |
| awto-uboot (uboot-2) auto-chained from stock U-Boot | on | `dev.py uboot-chain` | [autochain.md](autochain.md), #63 |
| Persistent `/config` (jffs2, `awto-cfg` mtd, per-device SSH host key) | on | — | [mainline.md](mainline.md) |
| Health-gated watchdog + reset-cause record | on | `/tmp/wdt-guard-off` | `S96us48-wdtguard`, `S88us48-health` |
| Boot self-test | on | `S90us48-selftest` | [selftest.md](selftest.md) |
| Port LEDs (LEDUP), system LED, reset button | on | `S95us48-leds` | [leds.md](leds.md) |
