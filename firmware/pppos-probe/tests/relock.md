# 蓝牙解锁后，车辆会自己锁上吗

**多款比亚迪有这项功能，现有资料不足以确认全系。** 这里仅讨论原车蓝牙钥匙解锁后、短时间内车辆没有任何操作的情形。开过门再离车、行驶落锁、微动开关和 NFC 解锁各有条件。手册没有验证本固件的 Legacy 或 DK 指令与官方入口是否完全等效。

## 宋 PLUS

[中国官网](https://www.byd.com/cn/user-manual)的海洋系列列出五条宋 PLUS 下载，五份都有蓝牙无操作回锁说明。其他车型分类还有两份同车系手册，指向电子版说明。未指定年款时不能直接套用其中一份。

| 官网手册 | PDF 页码 | 蓝牙钥匙说明 |
| --- | ---: | --- |
| [2025款宋PLUS DM-i](https://www.byd.com/material/domestic-official/user-manual/dynasty/2025%E6%AC%BE%E5%AE%8BPLUS%20DM-i%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C260324.pdf#page=241) | 241 | 短时间无操作会自动落锁 |
| [宋PLUS DM-i 智驾版](https://www.byd.com/material/domestic-official/user-manual/ocean/%E5%AE%8BPLUSDM-i%20%E6%99%BA%E9%A9%BE%E7%89%88%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C.rar) | 247 | 短时间无操作会自动落锁 |
| [2025款宋PLUS EV](https://www.byd.com/material/domestic-official/user-manual/ocean/2025%E6%AC%BE%E5%AE%8BPLUS%20EV-%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C1104.pdf#page=65) | 65 | 短时间无操作会自动落锁 |
| [宋PLUS EV智驾版](https://www.byd.com/material/__CN/domestic-official/user-manual/ocean/%E5%AE%8BPLUS%20EV%E6%99%BA%E9%A9%BE%E7%89%88%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C260804.pdf#page=60) | 60 | 短时间无操作会自动落锁 |
| [宋PLUS EV冠军版＆荣耀版](https://www.byd.com/material/__CN/domestic-official/user-manual/ocean/%E5%AE%8BPLUS%20EV%E5%86%A0%E5%86%9B%E7%89%88%EF%BC%86%E8%8D%A3%E8%80%80%E7%89%88%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C260813.pdf#page=222) | 222 | 短时间无操作会自动落锁 |
| [宋PLUS](https://www.byd.com/material/domestic-official/user-manual/other/%E5%AE%8BPLUS%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C.rar) | 64 | 参见电子手册，同页的 30 秒针对 NFC |
| [宋PLUS EV](https://www.byd.com/material/__CN/domestic-official/user-manual/ocean/%E5%AE%8BPLUS%20EV%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C260813.pdf#page=67) | 67 | 参见电子手册，同页的 30 秒针对 NFC |

[2025 款宋 PLUS DM-i 第 73 页](https://www.byd.com/material/domestic-official/user-manual/dynasty/2025%E6%AC%BE%E5%AE%8BPLUS%20DM-i%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C260324.pdf#page=73)在微动开关章节有 30 秒规则。蓝牙章节只说短时间。[第 240 页](https://www.byd.com/material/domestic-official/user-manual/dynasty/2025%E6%AC%BE%E5%AE%8BPLUS%20DM-i%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C260324.pdf#page=240)还提到限时免钥匙启动权限，适用条件请按具体版本核对。车门稍后自动锁上无法消除解锁期间的风险。

## 跨车型核查

2027-01-01 提取中国官网全部 **182 条下载记录**的用户手册正文，逐条检索蓝牙解锁、无操作、自动落锁及相近表述，并抽查关键页。官网注明部分车型暂不提供下载。条目包含不同年款、同名条目和重复手册，不能据此计算车型普及率。

| 官网分类 | 下载记录 | 明确蓝牙无操作回锁 | 提及蓝牙钥匙或蓝牙解锁，回锁未确认 | 未检出相关说明 | 文本不足 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 王朝 | 58 | 44 | 13 | 1 | 0 |
| 海洋 | 50 | 49 | 1 | 0 | 0 |
| 其他车型 | 74 | 2 | 19 | 49 | 4 |
| 合计 | 182 | 95 | 33 | 50 | 4 |

[每份手册的链接、页码及检索结果](manuals.md)。按提取后逐页去空白的正文去重，95 条明确记录对应 92 份不同文本。四条文本不足的链接都指向同一份 3 系扫描件。对未命中的手册，只能标记为未确认，不能断言车辆不支持。

- [秦 MAX DM-i 第 67 页](https://www.byd.com/material/__CN/domestic-official/user-manual/dynasty/%E7%A7%A6MAX%20DM-i%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C261225.pdf#page=67)、[2025 款海豚第 197 页](https://www.byd.com/material/domestic-official/user-manual/ocean/2025%E6%AC%BE%E6%B5%B7%E8%B1%9A%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C.zip)都有蓝牙无操作回锁说明。
- [2026 款宋 L DM-i 第 67 页](https://www.byd.com/material/__CN/domestic-official/user-manual/dynasty/2026%E6%AC%BE%E5%AE%8BL%20DM-i%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C261217.pdf#page=67)介绍蓝牙钥匙，[第 71 页](https://www.byd.com/material/__CN/domestic-official/user-manual/dynasty/2026%E6%AC%BE%E5%AE%8BL%20DM-i%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C261217.pdf#page=71)的 30 秒条款在微动开关章节。
- 海外另查两份，未计入上表。[欧洲版 2024 ATTO 3 手册第 163 页](https://www.byd.com/material/byd-site/eu/support/service/manual/20250812/BYD%20ATTO%203%202024%20Owner's%20Manual-Left-hand%20Drive-EN.pdf#page=164)使用 “will lock automatically”，[英国版 ATTO 2 EV 手册第 44 页](https://www.byd.com/material/__EU/byd-site/byd-uk/manuals/owner/04-BYD%20ATTO%202%20EV%20Owner's%20Manual-RHD.pdf#page=45)使用 “may lock automatically”。这说明官方措辞有差异，不能据此认定哪款车一定不会回锁。

## 固件怎么处理

保留现有离车锁车逻辑，不添加统一回锁定时器。运行 `python3 tests/replay.py --mode passby` 可在固件目录复验 12 种输入。默认配置下，模拟解锁后明确远离在 30 秒发起锁车，手机完全静默在 45 秒发起。监测重置后静默、另一台手机留在近区、持续处于阈值之间等轨迹，在 120 秒内没有发起锁车。这里的时间始于第一次入队，取决于板端配置，无法推算原车回锁时间。

[passby.c](passby.c) 的 12 个场景如下。主机向控制回调注入不同结果，统计的是锁车请求入队，时间从首次解锁入队算起。模拟锁车后无回执的用例不会再次发锁车指令。

| 输入 | 场景数 | 120 秒内板端锁车请求 |
| --- | ---: | --- |
| 解锁已确认、仅有回执、结果未知、明确未发出，各自随后远离 | 4 | 各 1 次，30 秒 |
| 解锁已确认，手机完全静默 | 1 | 1 次，45 秒 |
| 明确远离后发起锁车，但锁车回执丢失 | 1 | 1 次，30 秒，最终状态未知 |
| 车机持续在场、第二台手机仍近 | 2 | 均为 0 |
| 持续 −87 dBm、确认远离后又持续 −87 dBm | 2 | 均为 0 |
| 重置监测后静默、关闭自动锁车 | 2 | 均为 0 |

**空调联动**　开启后一次误解锁也可能触发空调。手册未说明该操作是否影响回锁。车辆已有其他操作时，不能继续假设满足无操作条件。

如果核对具体车辆，在安全、受控、空车且有备用钥匙的条件下分别比较原厂蓝牙和授权固件入口。隔离板端主动锁车、其他钥匙和联动，记录实际锁态及时间，再单独比较开启空调联动的情况。不能只看指令回执。结束后恢复原设置并确认已锁车。该核验尚未执行。

反馈时建议提供车型和年款、销售地区、车机版本、钥匙类型、触发方式、板端是否发出锁车、车端实际回锁时间和联动状态。请隐去 VIN、蓝牙地址、密钥、账号及定位信息。
