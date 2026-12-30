# 比亚迪无感控车套件 · 门把手微动开发分支（`feat/micro-switch`）

## 分支基线

本分支基于 **`v2.4.4`**（`main` 分支）切出，保留 `v2.4.4` 全部功能（海湾蓝管理页、设备自动读名与改名、多设备感应模式、车机蓝牙角色、自定义 BOOT 按键、断电恢复开 Wi-Fi 等），并重新合入封存的门把手微动开关与只读诊断代码。

> 如需稳定日常使用，请切换回 [`main`](https://github.com/Ling-G/byd-vehicle-control/tree/main) 分支或下载 [Releases](https://github.com/Ling-G/byd-vehicle-control/releases) 正式版。

## 当前实测兼容性

- **已实测可用**：**21 款宋 Plus DM-i** 测试可用。
- **其他车型**：**目前其他大多数车型不可用或不稳定**（常见表现为无按键上报、协议字段不一致，或按下门把手后出现 `531` 断链）。

## 测试固件下载（纯蓝牙网页 OTA）

以下为公开脱敏版纯蓝牙测试固件（仅存放于本分支，不占用 Releases）。已刷 `v2.4.x` 的板子可在管理页 **设置 → 固件升级 (OTA)** 上传对应 `.bin`，自动保留 Wi-Fi、钥匙与蓝牙绑定；如需切回正式版，再 OTA 刷回 [Releases](https://github.com/Ling-G/byd-vehicle-control/releases) 的 `v2.4.4` 即可。

| 方案 | 网页 OTA 固件 | SHA-256 |
| --- | --- | --- |
| ESP32-C3 纯蓝牙 | [ota-c3-bleonly-v2.4.4-micro.bin](firmware-preview/ota-c3-bleonly-v2.4.4-micro.bin)（[直链下载](https://github.com/Ling-G/byd-vehicle-control/raw/feat/micro-switch/firmware-preview/ota-c3-bleonly-v2.4.4-micro.bin)） | `b2e3644738a50a3f39f93916e9f39e6204506d89678d43ce233e154255a41f39` |
| ESP32-S3 纯蓝牙 | [ota-s3-bleonly-v2.4.4-micro.bin](firmware-preview/ota-s3-bleonly-v2.4.4-micro.bin)（[直链下载](https://github.com/Ling-G/byd-vehicle-control/raw/feat/micro-switch/firmware-preview/ota-s3-bleonly-v2.4.4-micro.bin)） | `2167256598aedd0014173e6e79f12a98d91caa409dce9c520a1b0456b30b7b0a` |

- 校验文件：[firmware-preview/SHA256SUMS.txt](firmware-preview/SHA256SUMS.txt)

## 微动控车当前开发进度

当前微动功能处于**实验开发阶段**，默认关闭（仅维护在本分支，暂未合入 `main`）：

- **已完成**：
  - Legacy 老钥匙与 DK 新钥匙门把手微动监听与开关门控车（已锁解锁 / 已解锁锁车，锁态不明时不执行）。
  - 支持默认 `0x23 + 0x32` 模式及 `0x28` 兼容模式，支持与靠近自动解锁、远离自动锁车独立共存（微动优先、自动解锁后 3 秒防反向锁车、断链后核验锁态与有限同向补发）。
  - 已适配 `v2.4.4` 多手机并发连接与「纯 IRK 广播」隔离策略，以及新版海湾蓝管理页入口。
  - 内置 **A～H 八组微动只读诊断页**（`/micro-diag`），支持单次观察或「空白 + 两轮」对照并一键复制脱敏摘要，诊断期间自动暂停控车。
- **待推进**：
  - 不同车型/车机版本蓝牙上报差异较大，仍缺少更多实车协议样本，需继续定位 `0x23` / `0x28` / `0x36` 变化位、锁态上报中断及 `531` 断链行为。
  - 完整触发逻辑与诊断用法见 [固件文档](firmware/pppos-probe/README.md#微动只读诊断)。

## 欢迎提交 PR 与实车诊断

欢迎有兴趣的车友和开发者一起完善更多车型的微动适配：

- **提交 PR**：欢迎直接基于 `feat/micro-switch` 分支优化协议解析、断链恢复或车型兼容逻辑并提交 Pull Request。
- **提供实车样本**：如本车暂不可用，可刷入本分支固件后打开管理页 **微动诊断（`/micro-diag`）**，优先测试 **E 组**（空白 + 两轮），将导出的**脱敏摘要**（不含车辆 MAC、密钥及原始帧）附带车型年份反馈到 Issue / PR，方便共同排查。

本项目原创代码与文档采用 [MITNC-1.0](LICENSE) 许可。
