# PayBox A2 网络收音机固件

[![PlatformIO](https://img.shields.io/badge/PlatformIO-ESP32-orange)](https://platformio.org/)
[![MCU](https://img.shields.io/badge/MCU-ESP32%20(no%20PSRAM)-blue)](https://www.espressif.com/)
[![Version](https://img.shields.io/badge/version-v13.24--smooth-success)]()
[![Flash](https://img.shields.io/badge/flash-16MB-green)]()

PayBox A2 是一款基于 ESP32（无 PSRAM、16MB Flash）的网络收音机固件。支持局域网配网、Web 后台管理、320×240 屏幕 UI 与实时频谱、断电记忆，并针对喜马拉雅 HLS-AAC 音频流做了深度优化，实现接近无缝的分段续播体验。

> 当前稳定版本：**v13.24-smooth**（线刷包见 Release / `firmware_v13_24_smooth` 目录）

---

## ✨ 功能特性

- **海量电台**：内置 54 个实测可用电台（AsiaFM 直连源 + 喜马拉雅 HLS-AAC 源），江苏/西安等地热门广播覆盖。
- **HLS 逐段无缝续播**：固件自行解析 `.m3u8`，按分段顺序播放；后台预取列表、段内提前解析下一段 URL，消除 7 秒切段顿挫。
- **局域网 Web 后台**：配网、切台、音量、`/status` 实时状态、`/diag` 诊断页一应俱全。
- **断电记忆**：NVS 保存上次电台与音量，重新上电自动恢复。
- **配网热点**：固定热点 `A2`，密码 `12345678`。
- **屏幕 UI**：蜜桃汽水配色、台名跑马灯、日期时间、16 段 AGC 频谱、音量格。
- **按键交互**：松手触发，长按音量预览；默认音量 10%。
- **稳定守护**：断流检测、同台自动重试、任务看门狗、输出静音闸门防爆音。

---

## 🚀 v13.24-smooth 更新亮点

| 优化项 | 说明 |
|---|---|
| 提前解析下一段 URL | 分段播放约 0.6s 后后台非阻塞解析下一段，EOF 时零网络等待直接切换 |
| 预取更勤 + 超时收紧 | m3u8 预取间隔约 2.4s → 1.5s，请求超时收紧为 connect 0.8s / read 1.2s，失败快速重试 |
| 更低的预缓冲门槛 | 库 `ST_WEBFILE` 预缓冲 6000 → 3000 字节，新段提前 0.1~0.2s 开始解码 |
| 更大输入缓冲 | `InBuff` 24KB → 32KB，源站抖动容忍从约 2.8s 提升到约 3.8s |
| 移除提示音 | 删除全部滴声代码与互斥锁，减少并发与干扰，只为更流畅的收听体验 |
| 切段耗时监控 | `/diag` 新增 `sw` / `swmax`，可直接观察每次切段耗时 |

**实测参考**：正常切段耗时约 77~96ms，`err=0`；配合约 371ms 的 I2S DMA 余量，分段衔接基本听不出断点。

---

## 🛠️ 硬件与引脚

板级引脚定义见 [`include/PayBox.h`](include/PayBox.h)，屏幕配置见 [`include/lgfx.h`](include/lgfx.h)。

- **MCU**：ESP32（无 PSRAM）
- **Flash**：16MB（`default_16MB.csv` 分区表）
- **音频输出**：I2S（SDATA=14 / SCLK=26 / LRCK=27），功放使能 CTRL=2
- **屏幕**：320×240 TFT（SPI，LovyanGFX 驱动）
- **按键**：ON=34 / ADD=39 / MINUS=36 / REFRESH=35 / RESET=5
- **RGB 灯**：4 / 33 / 13

---

## 📦 编译

环境：PlatformIO + `espressif32@^6.6.0` + Arduino framework。

```bash
pio run -d <本工程目录>
```

说明：

- 工程已内置打过补丁的 `ESP32-audioI2S`（`lib/ESP32-audioI2S`），无需再从外部拉取。
- 建议使用英文路径编译，避免中文路径下的工具链兼容问题。
- 若需编译 MP3 台单变体，在构建时加入宏 `-DALT_MP3_SOURCES` 即可。

构建产物位于 `.pio/build/paybox-a2/`。

---

## 🔥 线刷说明

16MB 整片包地址对应关系：

| 文件 | 刷写地址 | 说明 |
|---|---|---|
| `OnlineRadio-esp32_paybox-a2_16MB_0x0.bin` | `0x0` | 整片包，会擦除 NVS，刷后需重新配网 |
| `app_firmware.bin` | `0x10000` | 仅应用包，保留配网和记忆 |

本版不提供 OTA，统一使用线刷包。

**v13.24-smooth 校验值**

- 整片包：`OnlineRadio-esp32_paybox-a2_16MB_0x0.bin`（2405600B）
  - SHA256：`C164D005508FD7E8D43A8A9A6A9D0F453333D6135652F7D3A5FC004D946AA49B`
- app 包：`app_firmware.bin`（2340064B）
  - SHA256：`1652B282C78F51CB2B0ED0AC7EF9D26F869D14BC26EBF86FE4B92417F9C65B1C`

---

## 🌐 配网与后台

1. 首次上电进入配网模式，手机连接热点 **`A2`**，密码 **`12345678`**。
2. 打开局域网后台（默认 `http://<设备IP>`）：
   - 默认账号：`admin`
   - 默认密码：`paybox123`
3. 常用接口：`/status`（运行状态 JSON）、`/diag`（诊断页）、`/next`（远程切台）。

---

## 📁 目录结构

```
├── include/                # 板级引脚、屏幕配置
├── src/
│   ├── main.cpp            # 收音机核心逻辑（按键/UI/音频/配网）
│   └── webcfg.h            # Web 后台与配网页面
├── lib/ESP32-audioI2S/     # 内置并打补丁的音频库
├── misc/merge.py           # 生成 0x0 整片包脚本
├── platformio.ini          # PlatformIO 配置
├── firmware_v13_24_smooth/ # 当前稳定版线刷包
└── README.md
```

---

## 🔍 技术要点

- **并发模型**：所有 `audio.*` 调用收敛在 core0 独立音频任务，其余任务通过命令队列交互，避免互斥与死锁。
- **HLS 播放**：解析 m3u8 后将分段 `.aac` 作为普通网络文件交给音频库；EOF 回调驱动顺序续播，按上一段 URL 定位防重复。
- **稳定性**：解码缓冲首次分配后不释放，减少堆碎片；`setSampleRate` 同采样率早退，避免 I2S 时钟重复配置造成爆音。
- **诊断**：`/diag` 提供分段进度、切段耗时、重连次数、堆内存等运行时指标。

---

## 🙏 致谢

- [ESP32-audioI2S](https://github.com/schreibfaul1/ESP32-audioI2S) — 音频解码与播放库（已内置并二次修改）
- [LovyanGFX](https://github.com/lovyan03/LovyanGFX) — 高性能屏幕驱动
- [OneButton](https://github.com/mathertel/OneButton) — 按键处理库

## 📄 License

本项目代码仅供学习与个人使用；内置第三方库遵循其各自原始许可协议。
