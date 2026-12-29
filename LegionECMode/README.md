# LegionECMode.kext

完整说明与实测数据见 [../README.zh-CN.md](../README.zh-CN.md)。

适用于包含 `_SB.GZFD.WMAA` 与 `WMAE` 的 Lenovo Legion macOS 驱动，按档位控制 EC 模式、`MCHBAR + 0x59A0`（PL1 / PL2 / Tau = 56 s）、`SEN1` 机身温控、EPP 同步与只读双风扇 RPM 查询（`debug.legionec.fan1_rpm` / `fan2_rpm`），不依赖 Lilu。

**2.0.5** 默认表（Legion 5 Pro 2025，255HX + RTX 5070）：

- 安静（`1`）：插电 55 W / 65 W，电池 35 W / 60 W，EPP 153 / 184
- 均衡（`2`）：插电 70 W / 125 W，电池 45 W / 65 W，EPP 64 / 128
- 狂暴（`3`）：插电 120 W / 185 W，电池 45 W / 65 W，EPP 32 / 84
- 超能（`224`）：插电 130 W / 190 W，电池 45 W / 65 W，EPP 0 / 128
- 自定义（`255`）：默认 70 W / 125 W（`custom_pl` 范围 50..135 / 60..195），EPP 32 / 128

与 `WTLLegionCpuPower` 共存时，在 `boot-args` 加 `-legioncpunopl` 并保持 `debug.legioncpu.fan=0`。

启动参数：`-legionecoff`、`-legionecnopl`、`-legionecnoguard`、`-legionecnoskin`、`-legionecnoepp`、`-legionecnofan`。

```bash
./build.sh
sysctl debug.legionec.status
sysctl -w debug.legionec.mode=1
sudo sysctl -w debug.legionec.custom_pl=80,135
sysctl -w debug.legionec.mode=255
```
