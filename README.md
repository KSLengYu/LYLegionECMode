# LYLegionECMode

[中文](README.zh-CN.md)

Renamed from `LegionECMode-kext`; the kext is still `LegionECMode.kext`.

IOKit kext for Lenovo Legion Hackintosh machines that switches EC power modes through `_SB.GZFD.WMAA` and writes per-mode PL1, PL2, and Tau to `MCHBAR + 0x59A0`. No Lilu dependency.

## Profiles

Values in **2.0.5** come from a Legion 5 Pro 2025 (Core Ultra 7 255HX + RTX 5070) via Windows WMI `LENOVO_CAPABILITY_DATA_01` and BIOS `SSD1` `GDDV` Block #2 `APAT`:

| Mode | `debug.legionec.mode` | AC PL1 / PL2 | Battery PL1 / PL2 | Tau | AC / Battery EPP |
| --- | --- | --- | --- | --- | --- |
| Quiet | `1` | 55 W / 65 W | 35 W / 60 W | 56 s | 153 / 184 |
| Balanced | `2` | 70 W / 125 W | 45 W / 65 W | 56 s | 64 / 128 |
| Performance | `3` | 120 W / 185 W | 45 W / 65 W | 56 s | 32 / 84 |
| Extreme | `224` (`0xE0`) | 130 W / 190 W | 45 W / 65 W | 56 s | 0 / 128 |
| Custom | `255` (`0xFF`) | 70 W / 125 W default | 45 W / 65 W | 56 s | 32 / 128 |

Targets are clamped to `MSR 0x610` before writing, and lock bit 63 on `MCHBAR + 0x59A0` is never set.

## Measured numbers

Tested on macOS 26.7.3 (`25G342`) with a 20-thread 4 KB L1D + AVX2 FMA workload sampled by `powermetrics --samplers cpu_power`:

- Quiet (`1`): 65.00 W / 3165 MHz (`CPU LIMIT PL2_PL3`). Over 90 s sustained load it stayed at 64-65 W, 3130-3182 MHz, and 66 to 77 C (with Tau 56 s EWMA from 16 W idle, crossing 55 W occurs around 89 s).
- Balanced (`2`): 125.00 W / 3939 MHz (`CPU LIMIT PL2_PL3`, 95-98 C).
- Performance (`3`): 171.71 W / 4459 MHz (102-104 C, `CPU LIMIT THERMAL`, no `PL1` or `PL2_PL3` flag).
- Extreme (`224`): 174.09 W / 4198 MHz (103-104 C, `CPU LIMIT THERMAL`).
- `SEN1` idle read 42-46 C via `_SB.IETM.SEN1._TMP`.
- EPP relay with **xegfx-displayd**: Quiet 153, Balanced 64, Performance 32, Extreme 0; manual override to 100 stayed untouched until the next mode switch (`WTLLegionCpuPower` `passes 11 -> 18`, `miss 0`). Verified post-reboot on **2.0.3** (`target_epp=153`, `epp_seq=1`, `epp 1 (relay 153)`, `wakes 1`).
- Dual-fan RPM on **2.0.5**: `debug.legionec.fan1_rpm=2100`, `debug.legionec.fan2_rpm=2100` (`fan 2100/2100 rpm` in status, `mode 0x2 (balanced)`, `mchbar mapped`, `rewrites 1`).

## Behavior

- A 1 s timer tracks package temperature/power and guards. It runs one initial poll (`WMAA(0x2D)`, `WMAA(0x3E)`, `SEN1`, and `WMAE(0x11)` dual-fan RPM when enabled) 3 s after `start()`, then starts the 2 s background poll once uptime reaches 35 s so dGPU bring-up is undisturbed. The background timer never calls `WMAA(0x2C)`.
- Leaving Custom (`255`) for any mode other than Balanced (`2`) bounces through Balanced (`2`) with a 20 ms delay, clearing `CTMB` so the DSDT `WMAA(0x2C)` sequence does not leave the power LED stuck on purple.
- Package heat guard (`guard=1`): after 60 s at >=100 C, caps PL down by 10 W (floor 20 W); after 30 s below 90 C, raises it by 5 W until reaching the target PL2.
- Skin guard (`skin_guard=1`): reads `_SB.IETM.SEN1._TMP` and becomes active once uptime reaches 35 s. After 10 s at >=52 C in Quiet (floor 35 W AC / 25 W battery) or >=55 C in Balanced (floor 45 W AC / 30 W battery), caps PL1 down by 5 W (PL2 stays at PL1 cap + 15 W); after 20 s at least 3 C below the threshold, raises it by 5 W.
- EPP sync (`epp=1`): never writes `MSR 0x774`. After 35 s uptime, on mode or AC changes, or on S3 wake, calls `sysctlbyname` on `debug.legioncpu.epp` outside `gLock`. If `sysctlbyname` returns non-zero (for example when `debug.legioncpu.epp` lacks `CTLFLAG_KERN`), it updates read-only `debug.legionec.target_epp` and `debug.legionec.epp_seq` (`relay <val>` in status) for userspace forwarding by **xegfx-displayd**; when `sysctlbyname` returns `0`, `target_epp` stays `-1` and `epp_seq` is not incremented.
- On S3 wake (`kIOMessageSystemHasPoweredOn`), re-polls mode/AC state and refreshes `MCHBAR + 0x59A0`.
- If another driver keeps reverting `MCHBAR + 0x59A0` to `MSR 0x610`, status appends `CONFLICT(add -legioncpunopl)`.

## sysctl and boot-args

| OID | Access | Description |
| --- | --- | --- |
| `debug.legionec.mode` | RW (`CTLFLAG_ANYBODY`) | `1` Quiet, `2` Balanced, `3` Performance, `224` Extreme, `255` Custom |
| `debug.legionec.pl` | RW (root) | `1` manage `MCHBAR + 0x59A0`, `0` restore boot value |
| `debug.legionec.guard` | RW (root) | `1` enable 100 C package guard, `0` disable |
| `debug.legionec.skin_guard` | RW (root) | `1` enable `SEN1` skin guard, `0` disable |
| `debug.legionec.epp` | RW (root) | `1` enable per-mode EPP sync, `0` disable |
| `debug.legionec.target_epp` | Read-only | Target HWP EPP for current mode (`-1` inactive) |
| `debug.legionec.epp_seq` | Read-only | Counter incremented on each EPP sync request |
| `debug.legionec.fan1_rpm` | Read-only | CPU fan (Fan 1) speed in RPM (`-1` unavailable) |
| `debug.legionec.fan2_rpm` | Read-only | GPU fan (Fan 2) speed in RPM (`-1` unavailable) |
| `debug.legionec.custom_pl` | RW (root) | `"PL1,PL2"` watts (PL1 50..135, PL2 60..195, PL2 >= PL1) |
| `debug.legionec.status` | Read-only | Mode, AC/DC, target/active W, guards, `SEN1`, EPP state, temp/W, MCHBAR, rewrites, wakes, fan RPM |

```bash
sysctl debug.legionec.status
sysctl -w debug.legionec.mode=1
sysctl -w debug.legionec.mode=2
sysctl -w debug.legionec.mode=3
sysctl -w debug.legionec.mode=224
sudo sysctl -w debug.legionec.custom_pl=80,135
sysctl -w debug.legionec.mode=255
```

Boot-args: `-legionecoff` disables the kext; `-legionecnopl`, `-legionecnoguard`, `-legionecnoskin`, `-legionecnoepp`, and `-legionecnofan` turn off individual features.

When running alongside `watchthelight`'s [WTLLegionCpuPower](https://github.com/watchthelight-labs/WTLLegionCpuPower), add `-legioncpunopl` to OpenCore `boot-args` and leave `debug.legioncpu.fan=0`.

## Build and install

Copy `LegionECMode/prebuilt/LegionECMode.kext` to `EFI/OC/Kexts/`, enable it under `config.plist -> Kernel -> Add`, and reboot. Matching EFI: [KSLengYu/Legion5Pro-2025-Hackintosh](https://github.com/KSLengYu/Legion5Pro-2025-Hackintosh).

```bash
cd LegionECMode
./build.sh
```

## Changelog

- **2.0.5**: added read-only dual-fan RPM polling via `_SB.GZFD.WMAE(0x11, 0x04030001 / 0x04030002)` with 4-byte `OSData` fallback, exposed `debug.legionec.fan1_rpm` / `fan2_rpm` and `fan <f1>/<f2> rpm` in status, plus `-legionecnofan` boot-arg (live test: 2100 / 2100 rpm in Balanced).
- **2.0.4**: raised `SEN1` skin guard thresholds and floors (Quiet >=52 C, 35 W AC / 25 W battery; Balanced >=55 C, 45 W AC / 30 W battery) and kept skin-capped PL2 at `cap + 15 W`.
- **2.0.3**: added read-only `target_epp` / `epp_seq` and `relay <val>` status for **xegfx-displayd** forwarding when `debug.legioncpu.epp` lacks `CTLFLAG_KERN` (live test: 153/64/32/0, manual 100 kept, `passes 11 -> 18`, `miss 0`).
- **2.0.2**: added `_SB.IETM.SEN1._TMP` skin guard (Quiet 50 C, Balanced 45 C) and lowered both guard floors to 20 W; added `debug.legionec.epp` sync outside `gLock`.
- **2.0.1**: delayed 2 s background `Fn+Q` / AC poll until 35 s uptime, added Balanced `2` bounce (20 ms) when exiting Custom `255`, tightened `custom_pl` to 50..135 / 60..195.
- **2.0.0**: added `MCHBAR + 0x59A0` PL1/PL2/Tau=56 s per-mode limits, Extreme (`224`) and Custom (`255`) WMAE sync, 100 C guard, S3 wake refresh, and `CONFLICT` detection.
- **1.0.0**: initial `_SB.GZFD.WMAA` mode switching (`1` / `2` / `3`).

## Limitations

- Power tables and `WMAA` / `WMAE` / `SEN1` layouts differ across Legion models; verify your DSDT and `LENOVO_CAPABILITY_DATA_01` first.
- If firmware sets bit 63 on `MCHBAR + 0x59A0`, `pl` disables itself and status reports `locked`.
- Does not control dGPU TGP or Dynamic Boost (no `nvpcf.sys` on macOS).
- **2.0.3** `relay` mode requires a root daemon such as `xegfx-displayd` from [KSLengYu/LYLegionHybrid](https://github.com/KSLengYu/LYLegionHybrid) unless `debug.legioncpu.epp` adds `CTLFLAG_KERN`.

## License

[MIT License](LICENSE), Copyright (c) 2026 KSLengYu.
