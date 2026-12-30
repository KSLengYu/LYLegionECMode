# LYLegionECMode

[English](README.md)

原仓库名 `LegionECMode-kext`；内核扩展文件名仍为 `LegionECMode.kext`。

给 Lenovo Legion（拯救者）macOS 用的 IOKit 内核扩展，通过 `_SB.GZFD.WMAA` 切换 EC 电源模式，并接管 `MCHBAR + 0x59A0` 写入分档 PL1 / PL2 / Tau。不依赖 Lilu。

## 档位表

**2.0.5** 的默认参数来自 Legion 5 Pro 2025（Core Ultra 7 255HX + RTX 5070）Windows WMI `LENOVO_CAPABILITY_DATA_01` 与 BIOS `SSD1` `GDDV` Block #2 `APAT`：

| 档位 | `debug.legionec.mode` | 插电 PL1 / PL2 | 电池 PL1 / PL2 | Tau | 插电 / 电池 EPP |
| --- | --- | --- | --- | --- | --- |
| 安静 | `1` | 55 W / 65 W | 35 W / 60 W | 56 s | 153 / 184 |
| 均衡 | `2` | 70 W / 125 W | 45 W / 65 W | 56 s | 64 / 128 |
| 狂暴 | `3` | 120 W / 185 W | 45 W / 65 W | 56 s | 32 / 84 |
| 超能 | `224`（`0xE0`） | 130 W / 190 W | 45 W / 65 W | 56 s | 0 / 128 |
| 自定义 | `255`（`0xFF`） | 默认 70 W / 125 W | 45 W / 65 W | 56 s | 32 / 128 |

下发前按 `MSR 0x610` 硬件上限钳位，且不置位 `MCHBAR + 0x59A0` 的 bit 63 锁位。

## 实测数据

macOS 26.7.3（`25G342`），20 线程 4 KB L1D + AVX2 FMA 压测，`powermetrics --samplers cpu_power` 采样：

- 安静（`1`）：65.00 W / 3165 MHz（`CPU LIMIT PL2_PL3`）。连续 90 s 维持 64-65 W、3130-3182 MHz，温度从 66 C 升至 77 C（Tau 56 s 为指数滑窗，从 16 W 空载阶跃到 65 W 约 89 s 才跨过 55 W 均值线）。
- 均衡（`2`）：125.00 W / 3939 MHz（`CPU LIMIT PL2_PL3`，95-98 C）。
- 狂暴（`3`）：171.71 W / 4459 MHz（102-104 C，`CPU LIMIT THERMAL`，未触发 `PL1`/`PL2_PL3`）。
- 超能（`224`）：174.09 W / 4198 MHz（103-104 C，`CPU LIMIT THERMAL`）。
- `_SB.IETM.SEN1._TMP` 待机读数：42-46 C。
- 配合 **xegfx-displayd** 的 EPP 中继：安静 153、均衡 64、狂暴 32、超能 0；手动改 `debug.legioncpu.epp=100` 保持 3 s 未被回盖，再次切档后恢复同步（`WTLLegionCpuPower` `passes 11 -> 18`、`miss 0`）。**2.0.3** 重启后实测接管正常（`target_epp=153`、`epp_seq=1`、`epp 1 (relay 153)`、`wakes 1`）。
- **2.0.5** 双风扇转速：均衡档（`mode 0x2`）实测 `debug.legionec.fan1_rpm=2100`、`debug.legionec.fan2_rpm=2100`（status 末尾 `fan 2100/2100 rpm`，`mchbar mapped`、`rewrites 1`）。

## 行为说明

- 后台 1 s 定时器刷新温度/功耗和热守护。`start()` 后 3 s 执行一次初始轮询（读取 `WMAA(0x2D)`、`WMAA(0x3E)`、`SEN1` 及启用时的只读双风扇 `WMAE(0x11)` 转速），等到 uptime 满 35 s 才开始每 2 s 后台轮询，避开独显启动期。后台线程不调用 `WMAA(0x2C)`。
- 从自定义（`255`）切往非均衡档时，先经均衡档（`2`）中转并等 20 ms，清掉 `CTMB`，规避 DSDT `WMAA(0x2C)` 时序导致电源键灯停在紫色。
- 封装过热守护（`guard=1`）：>=100 C 持续 60 s 每次降 10 W（最低 20 W）；<90 C 持续 30 s 每次回升 5 W，直到回到目标 PL2。
- `SEN1` 机身温控（`skin_guard=1`）：uptime 满 35 s 后开始计数。安静 >=52 C（下限插电 35 W / 电池 25 W）、均衡 >=55 C（下限插电 45 W / 电池 30 W）持续 10 s 每次降 PL1 5 W（PL2 保持 `cap + 15 W`）；低于阈值 3 C 持续 20 s 每次回升 5 W。
- HWP EPP 联动（`epp=1`）：不直接写 `MSR 0x774`。开机 35 s 后、切档、插拔电源或 S3 唤醒时，在释放 `gLock` 后通过 `sysctlbyname` 写入 `debug.legioncpu.epp`；返回非 0（如目标节点没带 `CTLFLAG_KERN`）时，更新只读 `debug.legionec.target_epp` 和 `debug.legionec.epp_seq`（status 显示 `relay <val>`）由 **xegfx-displayd** 代写；返回 `0` 时将 `target_epp` 复位为 `-1` 且不递增 `epp_seq`。
- S3 唤醒（`kIOMessageSystemHasPoweredOn`）后立即重读模式/电源状态并重刷 `MCHBAR + 0x59A0`。
- 若检测到 `MCHBAR + 0x59A0` 被持续改回 `MSR 0x610`，status 会附加 `CONFLICT(add -legioncpunopl)`。

## sysctl 与 boot-args

| 节点 | 权限 | 说明 |
| --- | --- | --- |
| `debug.legionec.mode` | 普通用户可读写 | `1` 安静 / `2` 均衡 / `3` 狂暴 / `224` 超能 / `255` 自定义 |
| `debug.legionec.pl` | root 可读写 | `1` 接管 `MCHBAR + 0x59A0`，`0` 恢复启动原值 |
| `debug.legionec.guard` | root 可读写 | `1` 开启 100 C 封装热守护，`0` 关闭 |
| `debug.legionec.skin_guard` | root 可读写 | `1` 开启 `SEN1` 机身温控，`0` 关闭 |
| `debug.legionec.epp` | root 可读写 | `1` 开启分档 EPP 同步，`0` 关闭 |
| `debug.legionec.target_epp` | 只读 | 当前档位目标 EPP（`-1` 未激活） |
| `debug.legionec.epp_seq` | 只读 | 每次请求 EPP 同步递增的序号 |
| `debug.legionec.fan1_rpm` | 只读 | CPU 风扇（Fan 1）转速，单位 RPM（`-1` 不可用） |
| `debug.legionec.fan2_rpm` | 只读 | GPU 风扇（Fan 2）转速，单位 RPM（`-1` 不可用） |
| `debug.legionec.custom_pl` | root 可读写 | `"PL1,PL2"`（瓦），PL1 50..135、PL2 60..195 且 PL2 >= PL1 |
| `debug.legionec.status` | 只读 | 档位、AC/DC、目标/生效功耗、温控、EPP、温度/功耗、MCHBAR、重写、唤醒计数、双风扇转速 |

```bash
sysctl debug.legionec.status
sysctl -w debug.legionec.mode=1
sysctl -w debug.legionec.mode=2
sysctl -w debug.legionec.mode=3
sysctl -w debug.legionec.mode=224
sudo sysctl -w debug.legionec.custom_pl=80,135
sysctl -w debug.legionec.mode=255
```

启动参数：`-legionecoff` 禁用整个驱动；`-legionecnopl`、`-legionecnoguard`、`-legionecnoskin`、`-legionecnoepp`、`-legionecnofan` 分别关闭对应功能。

与 `watchthelight` 的 [WTLLegionCpuPower](https://github.com/watchthelight-labs/WTLLegionCpuPower) 共存时，OpenCore `boot-args` 加 `-legioncpunopl`，并保持 `debug.legioncpu.fan=0`。

## 安装与编译

将 `LegionECMode/prebuilt/LegionECMode.kext` 放入 `EFI/OC/Kexts/`，在 `config.plist -> Kernel -> Add` 启用后重启。配套 EFI：[KSLengYu/Legion5Pro-2025-Hackintosh](https://github.com/KSLengYu/Legion5Pro-2025-Hackintosh)。

```bash
cd LegionECMode
./build.sh
```

## 变更记录

- **2.0.5**：新增只读 `_SB.GZFD.WMAE(0x11, 0x04030001 / 0x04030002)` 双风扇转速查询（兼容 4 字节 `OSData` 返回），暴露 `debug.legionec.fan1_rpm` / `fan2_rpm`、status 末尾 `fan <f1>/<f2> rpm` 与 `-legionecnofan` 参数（均衡档实测 2100 / 2100 rpm）。
- **2.0.4**：调整 `SEN1` 机身温控阈值与下限（安静 >=52 C，插电 35 W / 电池 25 W；均衡 >=55 C，插电 45 W / 电池 30 W），机身限功时 PL2 保持 `cap + 15 W`。
- **2.0.3**：新增只读 `target_epp` / `epp_seq` 和 `relay <val>` 状态，支持 `debug.legioncpu.epp` 无 `CTLFLAG_KERN` 时经 **xegfx-displayd** 代写（实测 153/64/32/0，手动 100 保留，`passes 11 -> 18`，`miss 0`）。
- **2.0.2**：新增 `_SB.IETM.SEN1._TMP` 机身温控（安静 50 C / 均衡 45 C），封装与机身守护最低限统一放宽到 20 W；新增锁外 `debug.legioncpu.epp` 同步。
- **2.0.1**：后台 2 s 轮询延后到开机 35 s 后；退出自定义 `255` 时经均衡 `2` 中转 20 ms；`custom_pl` 收紧到 50..135 / 60..195。
- **2.0.0**：接入 `MCHBAR + 0x59A0` 分档 PL1/PL2/Tau=56 s、超能（`224`）与自定义（`255`）`WMAE` 同步、100 C 热守护、S3 唤醒重刷和 `CONFLICT` 检测。
- **1.0.0**：基础 `_SB.GZFD.WMAA` 三档切换（`1` / `2` / `3`）。

## 局限

- 不同拯救者型号的功耗表及 `WMAA` / `WMAE` / `SEN1` 定义可能不同，迁移前先核对本机 DSDT 和 `LENOVO_CAPABILITY_DATA_01`。
- 固件若置位 `MCHBAR + 0x59A0` bit 63，`pl` 会自动关闭并显示 `locked`。
- 不控制独显 TGP 或 Dynamic Boost（macOS 无 `nvpcf.sys`）。
- `debug.legioncpu.epp` 未带 `CTLFLAG_KERN` 时，EPP 同步依赖 [KSLengYu/LYLegionHybrid](https://github.com/KSLengYu/LYLegionHybrid) 的 `xegfx-displayd` 中继。

## 许可证

[MIT License](LICENSE)，Copyright (c) 2026 KSLengYu。
