# 在 Mac 上刷写 ESP32 并配网

按下文启动与 [Windows 版](README.md) 共用的五步向导。已有同板型、双 OTA 分区兼容固件且能登录管理页时，可直接在「设置 → 固件升级 (OTA)」上传匹配的 `ota-*.bin`。空板需要完整的四个镜像。

## 启动助手

1. 准备 macOS、Python 3.10 或更新版本、USB 数据线和一块开发板。已在 Apple Silicon 和 Python 3.13 上做过离线自检。使用 Homebrew 时可运行 `brew install python@3.13`。无需安装 ESP-IDF。
2. 下载并解压含本指南的项目源码，保留整个 `pc-flasher/` 目录。双击其中的 `启动刷机助手.command`，保持终端窗口打开。也可先在终端进入解压后的项目根目录，再执行下列命令。

```zsh
zsh pc-flasher/启动刷机助手.command
```

3. 首次运行需要联网。启动器在本目录创建 `.venv` 并安装依赖。若缺少 `firmware-bundles/`，会从 [GitHub Releases](https://github.com/Ling-G/byd-vehicle-control/releases) 获取与助手版本匹配的 `SHA256SUMS.txt` 和 `vehicle-control.apk`。核对 APK 后只提取固件清单与镜像，不安装 APK。以后启动会复核本地镜像。网络受限时可按下文手工准备本地固件。
4. 浏览器打开本机向导。若 macOS 提示无法验证来源，先核对来源与代码，不要关闭系统安全保护。没有自动打开页面时，可用下方的 `--no-browser` 命令获取本机地址。

## 网络受限：手工准备固件

1. 在能够访问 GitHub 的设备上，从同一 [Release](https://github.com/Ling-G/byd-vehicle-control/releases) 下载与助手版本匹配的 `SHA256SUMS.txt` 和 `vehicle-control.apk`，传到 Mac。当前版本为 `v2.4.4`，不要混用不同版本的文件。
2. 对 APK 计算 SHA-256：`shasum -a 256 vehicle-control.apk`，与同版本清单中 `vehicle-control.apk` 的唯一记录核对。若缺少对应条目或哈希不符，请停止，不使用该文件。
3. 用归档工具解开已核验的 APK（无需安装），将其 `assets/firmware-bundles/` 整个目录复制到项目的 `pc-flasher/firmware-bundles/`，保持内部目录结构，包含 `manifest.json` 和清单列出的全部镜像。已有旧目录时先备份并移走，不覆盖或混合。
4. 在该目录下新增纯文本文件 `.release`（当前内容为 `2.4.4`，不加 `v`）。启动器会核对该版本及清单中的全部镜像大小、SHA-256；本地完整且通过校验时，不再从 GitHub 下载固件。首次安装 Python 依赖仍需联网或自行准备可信的本地依赖。

## 选择板子并刷写

1. 将开发板放在远离车辆的位置，连接一块板，退出其他占用串口的软件。双口 S3 优先选标有 USB 的原生接口。
2. 点「刷新串口」，选择插入后新增的 `/dev/cu.usbmodem…`、`/dev/cu.usbserial…` 或 `/dev/cu.SLAB_USBtoUART` 等 USB 串口。核对后手动点「检测芯片」，检测可能使开发板重启。看不到端口时，可在插拔前后分别运行 `ls /dev/cu.*` 对比。检查数据线和转串口驱动。必要时按住 BOOT，短按 RESET，再松开 BOOT，刷新后重试。
3. C3 裸板选 `c3-bleonly`，C3 外接 ML307A 选 `c3-4g-ble`，S3 裸板选 `s3-bleonly`。芯片检测无法判断是否外接 4G 模组。刷写覆盖原程序和分区表，请先备份。默认保留本项目 NVS，保持供电直到校验完成。
4. 参照[五步向导](README.md#五步向导)完成 2.4 GHz Wi-Fi 配网和授权。已经刷过兼容固件可点「跳过刷机，直接配 Wi-Fi」。若重启后串口改名，刷新并重新选择。完成后点「退出助手」。请勿分享密码、授权二维码或原始串口日志。

## 自检与排错

下列命令在项目根目录执行，按需选一条。自检不会打开串口。首次运行仍需先准备依赖和固件。

```zsh
zsh pc-flasher/启动刷机助手.command --self-check
zsh pc-flasher/启动刷机助手.command --no-browser
```

如需验证源码，在完成首次自检后运行两组单元测试（均不连接实板）：

```zsh
(cd pc-flasher && .venv/bin/python -m unittest discover -v)
(cd pc-flasher && .venv/bin/python -m unittest discover -s tests -v)
```

- Python 版本不符时，用 `python3.13 --version` 检查安装。更换 Python 或移动项目后，将助手自动创建的 `pc-flasher/.venv` 移出项目再启动。
- 如果版本或 SHA-256 校验失败，请核对发布版本和文件来源。先备份并移走 `pc-flasher/firmware-bundles`，再重新启动。助手不会覆盖已有的固件目录。
- 从源码编译固件请先按[乐鑫 macOS 指南](https://docs.espressif.com/projects/esp-idf/zh_CN/v5.5.6/esp32c3/get-started/linux-macos-setup.html)配置 ESP-IDF 5.5.6，激活环境后再使用[对应板型的构建参数](../firmware/pppos-probe/README.md#构建)。刷写前请核对[串口和下载模式](https://docs.espressif.com/projects/esp-idf/zh_CN/v5.5.6/esp32c3/get-started/establish-serial-connection.html)。
