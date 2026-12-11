# Pocket Tank · MaTouch P4 10.1 离线版

本目录仅用于 Makerfabs MaTouch ESP32-P4 10.1 MIPI：JD9365 屏幕、GT911 触摸、ES8311 音频、16 MB Flash、32 MB PSRAM，P4 芯片版本 v3.1 及以上。

保留鱼缸、触摸操作、声音、NVS 存档和离线 AI。构建已固定此板型，不再提供其它板子的构建配置。已移除 OTA 实现、OTA 分区、固件签名和密钥要求；保留原有设置界面、升级入口和无线联机入口。升级页面显示 `NO INTERNET OTA IN THIS BUILD`，并提示通过 VSCode 使用 USB/UART 编译烧录；无线联机页面提示当前构建不可用。OTA 后端仍禁用，本版尚未接入可用的无线联机驱动。Wi-Fi、C6、4G、以太网、摄像头不在本版使用范围内。

模型文件和推理实现保持原样。模型继续单独烧录，普通项目 Flash 不会写入模型。部分通用源码保留兼容接口和历史板型判断，不能通过本工程配置启用其它板型或 OTA。

## VSCode 编译烧录

1. 打开根目录的 `MaTouch-P4.code-workspace`，或直接打开 `firmware` 文件夹。
2. 在 ESP-IDF 扩展中选择 **ESP-IDF 5.5.3**、目标 **esp32p4**、烧录方式 **UART**，并选择板子的实际 COM 端口。
3. 执行 **Build**，成功后执行整个项目的 **Flash**。首次迁移到本版需要一并烧录 bootloader、分区表和应用，不能只写应用文件。
4. 打开串口监视器，波特率 **115200**。

不需要生成密钥或额外叠加板型配置。首次编译时，IDF 组件管理器可能需要联网下载 JD9365 驱动依赖；固件运行本身离线。

也可以在已激活 ESP-IDF 5.5.3 的终端中执行（将 COM7 换成实际端口）：

```powershell
cd firmware
idf.py build
idf.py -p COM7 flash
idf.py -p COM7 monitor
```

## 模型单独烧录

模型仍为 `model/out/model_q4.bin`，不修改、不打包进普通 Flash，固定地址为 **0x290000**。如果板子尚未烧录模型，在 ESP-IDF 终端、`firmware` 目录下单独执行：

```powershell
python -m esptool --chip esp32p4 --port COM7 write_flash 0x290000 ..\model\out\model_q4.bin
```

已烧过相同模型时无需重复烧录。不要执行全片擦除来更新应用，否则需要重新烧录模型。模型大小为 7,557,640 字节，SHA256：

```text
50bed3e16a6b11f3496dde21d8784da9067f40ec9f0a77cf97f60a95acb80f6b
```

配套 tokenizer 已嵌入应用，与 `model/out/tokenizer.bin` 一致。

## 分区与文件

| 分区 | 地址 | 大小 | 用途 |
| --- | --- | --- | --- |
| nvs | 0x9000 | 0x6000 | 配置及存档 |
| phy_init | 0xF000 | 0x1000 | PHY 数据保留区 |
| factory | 0x10000 | 0x280000 | 唯一应用分区 |
| model | 0x290000 | 0x800000 | 单独烧录模型 |
| storage | 0xD20000 | 0x2E0000 | 原项目扩展存储 |

`firmware` 为 ESP-IDF 工程，`common` 为鱼缸和 UI 通用逻辑，`assets` 为音效等资源，`model` 保持原样。引脚及显示参数见 [板级说明](docs/board-matouch-p4-10.1.md)。原项目许可证见 `LICENSE` 和 `NOTICE`。

## 已完成的检查

本机使用 ESP-IDF 5.5.3 编译、链接和分区容量检查通过。烧录清单只包含 bootloader、分区表、应用，不含模型。固件签名和 OTA 回滚未启用。

尚未连接实物或烧录；画面方向、触摸位置、背光和声音效果需要你上板确认。首次启动可检查日志中的 MaTouch 板型和 GT911 ready，再检查投喂、拖动、音效及重启后的存档。离线运行不提供网络校时。
