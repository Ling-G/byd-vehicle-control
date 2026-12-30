# 比亚迪无感控车套件 v2.4.4

可从 [GitHub Releases](https://github.com/Ling-G/byd-vehicle-control/releases) 直接下载 `vehicle-control.apk`（安卓手机 OTG 一体化刷机 + 配网 + 写钥匙）、`QCBY-ESP32-Flasher.exe`（Windows 单文件刷机助手）和独立网页 OTA 升级包（`ota-*-v2.4.4.bin`）。请使用同一版本的 `SHA256SUMS.txt` 校验文件。

公开版 4G 固件的 `CONFIG_QCBY_GATEWAY_URL` 默认为 `https://gateway.example.com/byd`（占位地址）。使用 4G 兜底前，请在 ESP-IDF menuconfig 的 `QCBY board application` 中设置自建网关的 HTTPS 地址（末尾不加斜杠），重新编译并刷入固件。纯蓝牙版无需配置网关。

## 核心特性

- **门把手微动开关与只读诊断（`feat/micro-switch` 分支）**：基于 `v2.4.4` 合并门把手微动开关（默认关闭，支持 `0x23`/`0x32` 与 `0x28` 兼容模式、多手机并发稳定锚定及纯 IRK 隔离）与 A～H 八组[微动只读诊断](firmware/pppos-probe/README.md#微动只读诊断)，详见[门把手微动开关](firmware/pppos-probe/README.md#门把手微动开关)。
- **海湾蓝极简管理页与设备改名（v2.4.4）**：全新浅色智驾海湾蓝界面、底部四图标导航、联动子项按需展开与高级阈值折叠；自动读取手机/车机真实蓝牙名称，支持标题行内快捷改名。
- **每设备感应模式与断电恢复开 Wi-Fi（v2.4.4）**：支持逐台切换「自动混合 / 纯 IRK 广播」释放连接名额并展示 IRK 轮次统计；新增「断电恢复后自动开启 Wi-Fi」独立开关。
- **双协议蓝牙无感控车**：支持比亚迪 Legacy 老钥匙与 DK 新钥匙，靠近解锁、远离/失联锁车、自动熄火/关窗、解锁自动开空调及首页解锁组合自动测试，兼容 Android / iOS 最多 4 台设备绑定。
- **车机蓝牙角色**：可将车辆中控标记为车机蓝牙（4 路并发连接），中控唤醒不误触发解锁/空调，车机在线期间暂停自动锁车。
- **自定义 BOOT 按键与临时驻留**：短按（默认临时驻车）与长按 3 秒（默认开关 Wi-Fi）均可自定义为驻车、开关 Wi-Fi、解锁或上锁。
- **门锁实时核验与锁车重试**：支持纯蓝牙读锁与控车后锁态核验、自动锁车联动间隔调节及 `0x41` 拒绝复核重试。
- **蓝牙标识与 S3 指示灯**：C3/S3 可自定义蓝牙图标（HID/键盘/钥匙扣等）；ESP32-S3 支持独立调节 TX 灯（Wi-Fi 常亮）与 RGB 灯（临时驻留橙色常亮）亮度。
- **零门槛刷机与安全写钥匙**：提供安卓 OTG APK 与 Windows 单文件 EXE，支持原生 USB + UART0 双口免换线配网、Watch 扫码写钥匙（HMAC 校验 + 断电回滚）及网页 OTA 无损升级。

> 详细功能说明、触发规则与接口文档见 [固件文档](firmware/pppos-probe/README.md)。

![车控助手管理后台新旧界面对比](docs/ui-v2.4.4-compare.png)

## 两种零门槛上手方式

### 方式一：纯安卓手机 OTG（无需电脑）
准备 Android 8.0+ 手机、支持数据传输的 Type-C / OTG 数据线、ESP32-C3 或 ESP32-S3 开发板，以及装有比亚迪官方 App 的手机：
1. 安装 `vehicle-control.apk`，在「USB 刷机与配网」页插入开发板（**双 Type-C 口的 ESP32-S3 建议优先插标有 `USB` 的原生接口**），点击「检测芯片」。
2. 选择对应内置固件方案一键刷入并自动 MD5 校验（默认保留旧配置 NVS）。
3. 刷完重启后通过 USB 选择 2.4 GHz Wi-Fi 配网（双口固件支持原生 USB 和 UART/COM 口直接配网，无需换线）。
4. 切换到「扫码写钥匙」页，生成比亚迪 Watch 授权二维码并用比亚迪官方 App 扫码，自动识别老钥匙或新钥匙并一键推送到开发板。

### 方式二：Windows 电脑助手（兼容 Android / iOS 手机）
准备 **Windows 10/11 x64** 电脑（不支持 Windows 7；旧电脑请改用上方安卓 OTG 或网页 OTA）、USB 数据线和装有比亚迪官方 App 的手机（**Android 和 iOS 都能直接扫电脑屏幕上的二维码**）：
1. 双击单文件 `QCBY-ESP32-Flasher.exe`，连接开发板原生 USB 接口并识别 ESP32-C3 或 ESP32-S3。
2. 选择方案（`c3-4g-ble` / `c3-bleonly` / `s3-bleonly`）一键刷入（默认保留 NVS；已有旧版板子也可直接在网页后台上传 `ota-*-v2.4.4.bin` 完成 OTA 升级）。
3. 通过 USB 写入 2.4 GHz Wi-Fi 并查看局域网管理后台地址、用户名 `admin`、局域网访问口令与板载热点 `QCBY-XXXXXX` 密码。
4. 在第 5 步生成 BYD Watch 授权二维码，用比亚迪官方 App 扫码，自动识别老钥匙（Legacy）或新钥匙（DK）并通过跨端校验一键写入开发板。

已配好网络的板子可从第 1 步直达写钥匙步骤。绑定 iPhone 时请在后台「蓝牙」页点击 **开启配对模式**，再到 iPhone「设置 → 蓝牙」中点击 `QCBY-Key-XXXXXX` 配对。详见[刷机助手指南](pc-flasher/README.md)。公开仓库为 [Ling-G/byd-vehicle-control](https://github.com/Ling-G/byd-vehicle-control)。

## 四个模块

| 模块 | 用途 |
| --- | --- |
| [app/](app/) | 「车控配网助手」`v2.4.4`（Android 8.0+）。支持 USB OTG 直刷 ESP32-C3/S3（内置 3 套最新固件 + 标准 4 分区 ZIP 导入）、USB 串口配网，以及 Watch 扫码自动识别老钥匙（Legacy）/ 新钥匙（DK）、AndroidKeyStore AES-GCM 本地加密缓存与跨端校验写入。仅声明 `android.permission.INTERNET`（USB Host 为可选硬件特性）。 |
| [pc-flasher/](pc-flasher/) | Windows x64 单文件刷机助手 `v2.4.4`。内置 3 套最新固件（12 个分区镜像）、USB 配网及基于 Unicorn 的 ARM64 Watch 扫码（自动识别老钥匙/新钥匙 DK）与跨端校验写入功能。运行免装 Python 和 ESP-IDF。 |
| [firmware/pppos-probe/](firmware/pppos-probe/README.md) | 三种板型均内置 BYD Legacy + DK 双协议蓝牙直控、纯蓝牙门锁核验、解锁后自动开空调、原子钥匙存储、远距预连、纯蓝牙自动熄火/关窗、车旁失联兜底锁车、最多 4 台多设备绑定、iOS HID `0x1812` 配对和 USB 配网。默认短按 BOOT 切换临时驻留模式、长按 3 秒切换 Wi-Fi（均可在「设置 → BOOT 按键」自定义为驻车/Wi-Fi/解锁/上锁）；C3 用 GPIO9，S3 用 GPIO0。4 MB 双槽 Web OTA 保持既有分区布局并保留 NVS。仅 ML307A 版支持 4G 兜底。 |
| [gateway/](gateway/) | Java 17 独立 4G 兜底网关。源码和资源均在 `gateway/src/main/`，构建不依赖 Android 工程。 |

USB 配网使用 `QCBY_HELLO`、`QCBY_WIFI_SCAN`、`QCBY_WIFI_SET` 和 `QCBY_NET_INFO`。纯 BLE 版仍有 Wi-Fi 管理页，无需部署网关。

## 从源码构建

以下 PowerShell 命令均从仓库根目录执行。仅使用成品 APK / EXE 可跳过本节。

### Android 与网关

设置 `JAVA_HOME` 指向 JDK 17。Android 还需 SDK Platform 36、Build-Tools 36.1.0 和 Kotlin 2.0.21。脚本默认从 Gradle 缓存查找编译器，另备编译器及运行库时可用 `-KotlinLib` 指定目录；传入 `-FirmwareBundles` 可将三套最新固件一并内置到 APK 中：

```powershell
# 仅构建应用（刷机时可通过系统文件选择器导入固件 ZIP）
.\build-apk.ps1 -JavaHome $env:JAVA_HOME

# 构建内置三套最新固件的一体化 APK
.\build-apk.ps1 -JavaHome $env:JAVA_HOME -FirmwareBundles .\pc-flasher\firmware-bundles

# 构建独立 4G 兜底网关
.\gradlew.bat -p gateway gatewayJar
```

产物分别为 `app/build/outputs/apk/debug/vehicle-control.apk` 和 `gateway/build/libs/qcby-gateway.jar`。

### 固件

在 ESP-IDF 5.5.6 环境中按板型选择一条命令。三套配置使用独立构建目录。

```powershell
# c3-4g-ble
idf.py -C firmware/pppos-probe -B build/vehicle-status -D IDF_TARGET=esp32c3 -D SDKCONFIG=sdkconfig.status -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.status.defaults" build

# c3-bleonly
idf.py -C firmware/pppos-probe -B build/vehicle-ble-c3 -D IDF_TARGET=esp32c3 -D SDKCONFIG=sdkconfig.ble-c3 -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.status.defaults;sdkconfig.bleonly.defaults" build

# s3-bleonly
idf.py -C firmware/pppos-probe -B build/vehicle-ble-s3 -D IDF_TARGET=esp32s3 -D SDKCONFIG=sdkconfig.ble-s3 -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.status.defaults;sdkconfig.bleonly.defaults" build
```

### Windows 刷机助手

使用 Python 3.13 x64 和已准备好的 `pc-flasher/firmware-bundles/`（12 个分区镜像 + `manifest.json`）。打包前如有固件更新，先同步镜像和清单。

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\pc-flasher\build_exe.ps1
.\pc-flasher\dist\QCBY-ESP32-Flasher.exe --self-check
```

## 使用边界与许可

仅为本人有权管理的车辆配网。请在可信网络操作，勿公开串口输出、授权二维码或带凭据的截图。首次上车请在现场确认锁车与解锁结果。

本项目的原创代码和文档采用 [MIT + NO CLAUDE License（MITNC-1.0）](LICENSE)。除第 2 条列明的 Anthropic 及其他受限对象外，使用者可按许可条款使用、修改、分发和商用。分发时须保留版权声明和许可文本，衍生作品也须遵守第 2 条的限制。

第三方代码、依赖和素材沿用各自的许可及版权声明。

## 参考项目与致谢

感谢以下项目的作者和贡献者。

| 项目 | 本项目如何使用或参考 |
| --- | --- |
| [Qcby/Bydkz](https://github.com/Qcby/Bydkz) | 初期参考其靠近解锁、远离锁车、蓝牙信号阈值和操作冷却设置。 |
| [BYD Vehicle Bridge（byd-android）](https://github.com/fm1223/byd-android) | Linux 网关沿用其比亚迪中国区账号协议和 WBSK 实现，保留了 [MIT 许可声明](gateway/src/main/resources/META-INF/licenses/byd-android-MIT.txt)。 |
| [lejw0925/byd-China](https://github.com/lejw0925/byd-China) | 据 [byd-android 的第三方声明](https://github.com/fm1223/byd-android/blob/master/THIRD_PARTY_NOTICES.md)，其中国区协议和 WBSK 实现参考了该项目的 `pybyd_china` 模块。 |
| [CodeWithQingZ/byd-ble-key](https://github.com/CodeWithQingZ/byd-ble-key) | 固件参考其蓝牙门锁状态解析和微动开关字段处理，独立实现了[门锁核验与微动开关](firmware/pppos-probe/README.md#门锁核验)。 |

调研原车门把手微动开关时，还参考了 [BY KEY 的更新日志](https://github.com/muleos/BYKEY-release/blob/main/CHANGELOG.md)和 [CarKey Firmware 的 CAN 监听方案](https://github.com/w-async-owl/carkey-firmware)。本套件通过蓝牙检测微动信号，无需接入车辆 CAN 总线。

感谢 [@kfzx3427](https://github.com/kfzx3427) 在 [PR #6](https://github.com/Ling-G/byd-vehicle-control/pull/6) 中贡献的「车机蓝牙角色」方案，已整合至 `v2.4.3` 及后续正式版。

固件基于 [ESP-IDF](https://github.com/espressif/esp-idf) 开发。Windows 助手使用 [esptool](https://github.com/espressif/esptool) 刷写固件，并使用 [Unicorn](https://github.com/unicorn-engine/unicorn) 运行扫码授权所需的 ARM64 代码。Android 助手使用 [esp-flasher-stub](https://github.com/espressif/esp-flasher-stub/releases/tag/v1.0.0) 的刷写程序，详见[许可说明](app/src/main/assets/esptool-stubs/README.md)。

本项目由作者主导设计与实车验证，并借助 **Google Antigravity / Gemini**、**OpenAI GPT / Codex** 与 **DeepSeek** 协作完成代码开发、调试与文档编写。
