# Storm control (#221)

Per-port ingress meters for broadcast, unknown multicast and unknown unicast (DLF). Code: `kernel/us48-cmic/us48_cmic_storm.c`.
Stock programs the meters at init and sets thresholds per interface from its config ([sdk-runtime-map.md](sdk-runtime-map.md) gap 16); we left them off before this.

## Hardware (all in IPIPE, block 10)

| item | address | source |
|---|---|---|
| `STORM_CONTROL_METER_CONFIG` | `0x38000200 + lport` (per port) | `regdb/hr2_regs.tsv`; stock writes `0x38000202..21d` ([init-phases-u0.md](init-phases-u0.md) B6) |
| `STORM_CONTROL_METER_MAPPING` | `0x3a000100` | regdb; stock value `0xe64` (B6) |
| `FP_STORM_CONTROL_METERS` | `0x3c1c0000 + lport*4 + meter`, 120 x 2 words | regdb `hr2_mems.tsv`; index rule `(port<<2)+meter` from OpenBCM `rate.c` `_bcm_trx_rate_meter_rate_set` (no `STORM_CONTROL_PTR` in the HR2 `PORT_TAB`) |

- CONFIG fields: `PACKET_QUANTUM` 11:0, `BYTE_MODE` 12, `BCAST_ENABLE` 13, `KNOWN_L2MC` 14, `UNKNOWN_L2MC` 15, `KNOWN_IPMC` 16, `UNKNOWN_IPMC` 17, `DLFBC_ENABLE` 18.
- MAPPING `0xe64`: BCAST -> meter 0, known MC -> 1, unknown MC -> 2, DLFBC -> 3. Same as the OpenBCM default indexes (`_BCM_TRX_RATE_*_INDEX`).
- Meter entry: `BUCKETCOUNT` 29:0, `BUCKETSIZE` 32:30, `REFRESHCOUNT` 51:33, `METER_SPARE` 52, `EVEN_PARITY` 53 (parity over the whole entry, as every table of this driver; the stock init enables `IFP_STORM_CONTROL_PARITY_CONTROL`).
- Byte mode (stock init sets `BYTE_MODE`, quantum `0x100`): limit kbit/s = `REFRESHCOUNT * 64`, `REFRESHCOUNT` max `0x7ffff` (OpenBCM `rate.c`, "other TRX devices" branch).
- Bucket size 4 = 1 MB (OpenBCM `_bcm_trx_rate_bucketSz_map`: 4K, 16K, 64K, 256K, 1M, 4M, 8M, 16M).
- Classes metered: broadcast (meter 0), unknown multicast L2+IP (meter 2), DLF (meter 3). Known multicast (meter 1) stays unmetered: legitimate group traffic.
- `AUX_ARB_CONTROL_2` bit 26 `FP_REFRESH_ENABLE` (IPIPE `0x02000100`) must be set or the meters never refresh and any enabled class drops everything. Unit 1 idles with it clear; `us48_storm_unit_init` sets it. Measured limits: [#221](https://github.com/awto-au/awto-unifi-us48/issues/221).
- Applied to the front ports of both units. HiGig 28/29 are not metered: they carry the other unit's legitimate floods.

## Interface

- Module param `us48_cmic.storm_ctl` (read at probe, 0444): percent of the port's rated line rate allowed per class. `0` = off, the default (stock never enables a class).
- Per port netdev sysfs (`/sys/class/net/<if>/`):
  - `storm_ctl` (rw): `"<bc> <umc> <dlf>"` kbit/s, `0` = class off; write `off` to clear all. Read returns the programmed limits. A class may also be written as `<n>%` of the port's rated line rate (at least 1 kbit/s): cfg-apply writes the UniFi storm control level that way.
  - `storm_meters` (ro): per class on/off, limit, `REFRESHCOUNT`, `BUCKETSIZE`, live `BUCKETCOUNT` (a bucket held near 0 = the meter is limiting now).
- Why sysfs + param, not tc/devlink:
  - tc flower cannot express unknown unicast (a lookup result, not a header field); only broadcast/multicast DA matches map to meters.
  - `TC_SETUP_BLOCK` + police needs a flow-block callback, rule parsing and rate conversion for three classes; no consumer (`bridge`/`ip` have no storm knob).
  - The meters are per class per port in HW: a 3-number file is the direct model. tc can be layered later on `storm_ctl` for broadcast without changing the HW code.
- `BR_BCAST_FLOOD` / `BR_MCAST_FLOOD` switch flooding on/off; they are not rates.

## Default threshold (line-rate arithmetic)

- 1G port: 1,000,000 kbit/s = `REFRESHCOUNT` 15625; 50 % = 500,000 kbit/s = 7813 (rounded up).
- 10G xe port: 10,000,000 kbit/s = 156250; 50 % = 78125. Both far below the 19-bit maximum (524287 = 33.5 Gbit/s).
- 1G worst-case frame rate: 64 B + 20 B preamble/IPG = 84 B -> 1,488,095 pps; 50 % admits about 744k pps of one class.
- Normal LAN broadcast and unknown-multicast load is kilobits to a few Mbit/s; DLF is the learning window of one flow (frames until the destination's first reply).
- The percent is of the rated speed. A copper port linked at 100M with `storm_ctl=50` allows 500 Mbit/s, i.e. never limits: set `storm_ctl` per port for slower links.

## Not done / unsourced

- Drop counters: the debug-counter bit for "storm control drop" on HR2 is not in the repo or the fetched OpenBCM files (OpenBCM `stat.c` lists it for TD3 only, bit 84). `RDBGC*_SELECT` are left alone. Meanwhile `storm_meters` shows the live bucket.
- tc / devlink front end (see above).
