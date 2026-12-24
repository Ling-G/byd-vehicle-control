# 比亚迪无感控车套件 v2.4.3

可从 [GitHub Releases](https://github.com/Ling-G/byd-vehicle-control/releases) 直接下载 `vehicle-control.apk`（安卓手机 OTG 一体化刷机 + 配网 + 写钥匙）、`QCBY-ESP32-Flasher.exe`（Windows 单文件刷机助手）和独立网页 OTA 升级包（`ota-*-v2.4.3.bin`）。请使用同一版本的 `SHA256SUMS.txt` 校验文件。

公开版 4G 固件的 `CONFIG_QCBY_GATEWAY_URL` 默认为 `https://gateway.example.com/byd`（占位地址）。使用 4G 兜底前，请在 ESP-IDF menuconfig 的 `QCBY board application` 中设置自建网关的 HTTPS 地址（末尾不加斜杠），重新编译并刷入固件。纯蓝牙版无需配置网关。

## v2.4.3 核心特性
- **车机蓝牙角色（v2.4.3 新增，合并 PR #6）**：在「蓝牙 → 已绑定设备」可将配对的车机标记为「设为车机蓝牙」（支持 Legacy/DK，并发连接上限扩至 4 路）；远程开空调唤醒车机不会误触发解锁或空调，车机蓝牙在线或广播期间自动暂停锁车，离线满失联超时后再按规则锁车。
- **BOOT 按键自定义 + 临时驻留模式（v2.4.3 新增）**：在「设置 → BOOT 按键」可分别自定义 **短按（≤1 秒）** 与 **长按（3 秒）** 的功能：**临时驻车**（默认短按）、**开关 Wi-Fi**（默认长按）、**解锁车辆**、**上锁车辆**（复用自动控车队列、锁态核验与已开启联动，需已配对手机靠近授权）；若改掉 Wi-Fi 切换，可通过 USB 配网「重新扫描」恢复开启。
- **自动锁车联动间隔 + `0x41` 拒绝重试 & 解锁开空调容错优化（v2.4.3 新增）**：在「蓝牙 → 自动化设置」新增「联动指令间隔」（默认 `1000 ms`，`0～3000 ms` 可调）；自动锁车或 BOOT 上锁遇 `0x41` 拒绝时，在同连接核实连续未锁后等待间隔自动重试一次锁车；解锁后自动开空调继承触发时的靠近状态，信号回落到近远滞回区仍可正常联动。
- **自定义蓝牙标识（Appearance）+ ESP32-S3 板载指示灯（v2.4.3 新增）**：C3/S3 均可在「设置 → 蓝牙标识」切换通用 HID / 键盘 / 鼠标 / 遥控器 / 钥匙扣 / 手柄图标；ESP32-S3 新增「设置 → 指示灯亮度」，支持 TX 灯（GPIO43，Wi-Fi 开启且串口空闲常亮）和板载 RGB 灯（临时驻留橙色常亮，默认 GPIO48，支持 `CONFIG_QCBY_S3_RGB_GPIO38` 编译适配 GPIO38 板）亮度独立调节。
- **原生 USB + UART0 双口免换线配网与串口诊断**：固件同时启用原生 USB-Serial/JTAG 与 UART0（115200 8N1），双 Type-C 开发板插在 CH340/CP2102/FTDI 口刷完即可直接配 Wi-Fi、无需拔线换口；Windows 助手新增串口启动故障自动诊断与文件版本属性，Android App 新增写完钥匙后的「带上开发板去车旁测试」三步引导页。
- **纯蓝牙门锁实时核验**：总览新增「车门锁」与「读取锁态」（监听约 6 秒不发送控车指令）；手动/自动解锁与锁车收到 `E5/01` 回执后，在原连接上继续核对最多约 3.2 秒的连续一致锁态（`0xD2` 订阅 / `0x32` 解码），确认相符即标记 `confirmed`，仍相反则明确提示「仍然锁定 / 仍未锁定」，且自动锁车核验未锁时自动跳过后续关窗。
- **靠近自动解锁后「自动开空调」联动**：在「蓝牙 → 自动化设置」新增「解锁后自动开空调」（默认关闭），仅在靠近自动解锁收到成功回执（且未明确仍锁定）时在同一条已鉴权连接上尝试一次 `0x03` 开空调，失败不重发。
- **原子钥匙存储与跨端写入校验**：固件写入钥匙前自动落盘备份并在写完后逐字节读回核对、断电重启自动回滚恢复；Android 与 Windows 刷机助手支持沿用板上同一车机的地址类型与预连开关、每次写入带随机编号与 HMAC-SHA256 校验、回包丢失只查状态不重复写入。
- **自动控车与 Wi-Fi/蓝牙并发深度加固**：已保存 Wi-Fi 后台重连关联上限缩短至 **5 秒**（关联后立刻与蓝牙并行、不再黑掉蓝牙 30 秒）；新钥匙（DK）新增「DK 自动解锁预连提速」独立开关（默认关闭）；自动解锁发帧前复查最近 1 秒手机信号（1 包擦边需再确认一包）；配对纳入统一操作互斥、前台最多等后台预连 1 秒、失联不中断前台回执、明确未发送的临时故障最多自动重试 2 次（1 秒 / 2 秒退避）。
- **首页「解锁组合自动测试」（最多 4 组）+ 息屏 HID 快连**：支持依次实测 `老钥匙/新钥匙 × 公开/随机`（固定使用 `0x05` 解锁，测完一键应用），HID 后台回连广播 `152.5–211.25 ms`（`HID Flags=0x03`）。
- **双端零门槛刷机配网与既有稳定能力**：一体化安卓 APK（USB OTG 直刷 ESP32-C3/S3）+ Windows 单文件 EXE，老钥匙内置实时密钥派生算法（支持网页 OTA 无损升级）、纯蓝牙自动熄火 `0x08` + 关车窗 `0x0C`、车旁失联兜底锁车、最多 4 台多设备绑定（兼容 Android / iOS）。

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
2. 选择方案（`c3-4g-ble` / `c3-bleonly` / `s3-bleonly`）一键刷入（默认保留 NVS；已有旧版板子也可直接在网页后台上传 `ota-*-v2.4.3.bin` 完成 OTA 升级）。
3. 通过 USB 写入 2.4 GHz Wi-Fi 并查看局域网管理后台地址、用户名 `admin`、局域网访问口令与板载热点 `QCBY-XXXXXX` 密码。
4. 在第 5 步生成 BYD Watch 授权二维码，用比亚迪官方 App 扫码，自动识别老钥匙（Legacy）或新钥匙（DK）并通过跨端校验一键写入开发板。

已配好网络的板子可从第 1 步直达写钥匙步骤。绑定 iPhone 时请在后台「蓝牙」页点击 **开启配对模式**，再到 iPhone「设置 → 蓝牙」中点击 `QCBY-Key-XXXXXX` 配对。详见[刷机助手指南](pc-flasher/README.md)。公开仓库为 [Ling-G/byd-vehicle-control](https://github.com/Ling-G/byd-vehicle-control)。

## 四个模块

| 模块 | 用途 |
| --- | --- |
| [app/](app/) | 「车控配网助手」`v2.4.3`（Android 8.0+）。支持 USB OTG 直刷 ESP32-C3/S3（内置 3 套最新固件 + 标准 4 分区 ZIP 导入）、USB 串口配网，以及 Watch 扫码自动识别老钥匙（Legacy）/ 新钥匙（DK）、AndroidKeyStore AES-GCM 本地加密缓存与跨端校验写入。仅声明 `android.permission.INTERNET`（USB Host 为可选硬件特性）。 |
| [pc-flasher/](pc-flasher/) | Windows x64 单文件刷机助手 `v2.4.3`。内置 3 套最新固件（12 个分区镜像）、USB 配网及基于 Unicorn 的 ARM64 Watch 扫码（自动识别老钥匙/新钥匙 DK）与跨端校验写入功能。运行免装 Python 和 ESP-IDF。 |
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
| [CodeWithQingZ/byd-ble-key](https://github.com/CodeWithQingZ/byd-ble-key) | 固件参考其蓝牙门锁状态解析思路，独立实现了[门锁核验](firmware/pppos-probe/README.md#门锁核验)。 |

感谢 [@kfzx3427](https://github.com/kfzx3427) 在 [PR #6](https://github.com/Ling-G/byd-vehicle-control/pull/6) 中贡献的「车机蓝牙角色」方案，已整合至 `v2.4.3` 正式版。

固件基于 [ESP-IDF](https://github.com/espressif/esp-idf) 开发。Windows 助手使用 [esptool](https://github.com/espressif/esptool) 刷写固件，并使用 [Unicorn](https://github.com/unicorn-engine/unicorn) 运行扫码授权所需的 ARM64 代码。Android 助手使用 [esp-flasher-stub](https://github.com/espressif/esp-flasher-stub/releases/tag/v1.0.0) 的刷写程序，详见[许可说明](app/src/main/assets/esptool-stubs/README.md)。

本项目由作者主导设计与实车验证，并借助 **Google Antigravity / Gemini**、**OpenAI GPT / Codex** 与 **DeepSeek** 协作完成代码开发、调试与文档编写。
