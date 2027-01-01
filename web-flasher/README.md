# 用浏览器通过 USB 刷写 ESP32

适用于 Mac 和 Windows 的桌面版 Chrome、Edge。成品 `byd-vehicle-control-web-flasher.html` 内含固件和 [esptool-js](https://espressif.github.io/esptool-js/docs/)，打开后可离线刷写。使用成品无需安装 Python、Node.js 或 ESP-IDF。只拿到项目源码时，请按下方步骤生成 HTML，直接打开源码中的 `index.html` 无法刷写。

| 场景 | 入口 |
| --- | --- |
| 空板、恢复固件 | 本页的 USB 网页刷机 |
| 已有兼容固件，保留分区升级 | 板子的管理页 → 设置 → 固件升级 (OTA)，上传同板型的 `ota-*.bin` |
| USB 配网、扫码授权 | [macOS 向导](../pc-flasher/macos.md)、[Windows 向导](../pc-flasher/README.md)或[安卓 OTG](../README.md) |

## 使用成品

1. 从可信来源获取 HTML，按发布者提供的 SHA-256 核对文件。内置校验只检查镜像和清单是否一致，无法保证网页本身可信。用桌面浏览器打开原始文件，避免在聊天或网盘预览中操作。
2. 只连接一块开发板，关闭占用串口的工具。板上有要保留的数据请先备份，并将板子带离车辆。刷写会覆盖原程序、引导程序、分区表和 OTA 选择信息。保留本项目的 NVS 地址范围不保证其他固件的数据可用。
3. 裸板选 ESP32-C3 或 ESP32-S3。只有 C3 外接 ML307A 时才选 4G 版，芯片识别无法区分这两种 C3。4G 兜底需要[配置自建网关并重编译](../README.md)。
4. 点「连接开发板」，在浏览器弹窗中选择 USB 串口。连接会重置开发板并运行内存刷写程序。核对识别出的芯片、容量、目标版本和方案。不确定时点「断开」退出。
5. 点「确认写入」，保持供电、网页打开和电脑唤醒，直到提示校验完成。若没有自动重启，按一下 RESET。要继续配网，可在电脑向导中选「跳过刷机，直接配 Wi-Fi」。

连接失败时检查数据线、驱动和串口占用。按住 BOOT，短按 RESET 后松开 BOOT，重新选择串口。写入中断时，进入下载模式重刷全部四个镜像。遇到芯片不符、修订版超出镜像范围、容量未知或小于 4 MB、安全保护启用时，助手会阻止写入。

[Web Serial](https://developer.chrome.com/docs/capabilities/serial) 需要受信任的环境。如果本地文件不能使用串口，可把 HTML 放入独立目录，在该目录执行 `python3 -m http.server 8000 --bind 127.0.0.1`，打开 `http://127.0.0.1:8000/byd-vehicle-control-web-flasher.html`。用完按 Ctrl+C 退出。也可以通过 HTTPS 分发同一文件。

## 从源码生成单文件

从项目根目录执行。使用 Python 3.10+、curl、Node.js 22 或更新版本和 npm。首次获取发布包与安装依赖需要联网。

```sh
python3 pc-flasher/prepare_firmware.py
cd web-flasher
npm ci --ignore-scripts
npm test
npm run build
```

- `prepare_firmware.py` 与 Mac 助手共用，校验同版本发布包和 12 个镜像。已有 `pc-flasher/firmware-bundles/` 时复核并复用，请确认来源和版本。
- `build.mjs` 读取清单、检查应用版本一致，打包依赖、许可、页面和镜像，输出 `dist/byd-vehicle-control-web-flasher.html`。发布时可将单文件及其 SHA-256 一起放入 Release。无需部署后端。
- `app.js` 处理串口授权、二次确认和进度。`firmware.js` 在连接前核对镜像 SHA-256、长度、芯片标识和写入范围，连接后核对硬件。仅写入 `0x0`、`0x8000`、`0xe000`、`0x10000`，不执行整片擦除。写后由 esptool-js 逐段核对 MD5。
- `firmware.test.js` 用真实镜像和模拟设备检查压缩写入、分区内容与失败处理。仍需实板验证 USB 驱动、自动复位、掉线恢复和刷后启动。
