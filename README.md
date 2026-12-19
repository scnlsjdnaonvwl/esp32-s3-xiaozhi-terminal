# ESP32-S3 小智语音终端

我用现成的 ESP32-S3 N16R8 核心板、INMP441 麦克风、TFT 和 MAX98357A 功放做了一台可对话的终端，自行设计载板和 3D 打印外壳。载板通过 MCP23017 扩展按键与 LED，给显示、音频和 USB 摄像头提供接口。

[![S3 终端的语音、回复与外设流程](docs/architecture.png)](docs/architecture.svg)

[English diagram (SVG)](docs/architecture-en.svg) · [English cover (SVG)](docs/cover-en.svg)

## 对话与外设

1. 按住 PTT 说话、松开结束录音。固件还支持 WakeNet 板端唤醒和连续接话，播放时可用 PTT 打断。
2. 设备经 I²S 获取麦克风数据，编码为 Opus，通过 Wi-Fi 上的加密 WebSocket 送到小智官方服务。语音识别与对话回复由官方服务提供。
3. 回复文字在 ST7735S 彩屏与局域网页显示。声音在 S3 上解码，经 I²S 功放驱动喇叭。长文本可翻页。
4. 小智可通过设备端 MCP 控制 RGB 灯效。外接 USB UVC 摄像头可用于预览与单帧抓拍。可选的电脑端邮件服务支持草稿、联系人、明确确认后发送与 JPEG 附件，用法见 [邮件服务部署](mcp_mail/README.md)。

## 项目文件

| 路径 | 用途 |
| --- | --- |
| `hardware/baseboard/ESP32_S3_board.eprj2` | 嘉立创 EDA 专业版底板及 2026-10-04 制板导出 |
| `firmware/` | `test_1` 主工程，应用版本 `2.13.1-mail-photo.1` |
| `firmware/components/` | 固件依赖，含 Opus、唤醒、摄像头、音频和 WebSocket 组件 |
| `firmware/voice_data/` | 与分区表配套的本地中文合成语音数据 |
| `mcp_mail/` | Windows 局域网邮件服务 `1.1.1-preview-off`、安装脚本及配置模板 |
| `enclosure/` | Fusion 参数化脚本、v9 底壳与上盖、装配试件和屏幕垫片 |

## 设备部署

核心板使用 ESP32-S3 N16R8，配 16 MiB Flash 和 8 MiB Octal PSRAM。ST7735S 通过 SPI 连接，分辨率为 128 × 160。

| 外设 | 接线或交互 |
| --- | --- |
| TFT SPI | SCK / MOSI / RST / DC / CS 对应 GPIO12 / GPIO11 / GPIO14 / GPIO13 / GPIO10 |
| MAX98357A | DIN / BCLK / WS 对应 GPIO7 / GPIO15 / GPIO16 |
| 核心板 RGB | GPIO48 |
| 底板按键 | PTT1 录音或打断，SW4/SW5 调音量，SW7/BOOT 翻页 |

在 ESP-IDF v6.1 环境中打开 `firmware`。归档构建所用 SDK 提交为 `fff9895c82d744c7237be8847347bdd1b07c6643`。先在本机生成设备与可选邮件服务配对用的头文件。预留该配置后，也可以先部署语音功能。

```powershell
cd firmware
python -c "from pathlib import Path; from secrets import token_hex; p=Path('main/mail_bridge_key.h'); p.open('x', encoding='utf-8').write(Path(str(p)+'.example').read_text(encoding='utf-8').replace('replace-with-your-local-64-hex-digit-key',token_hex(32)))"
idf.py menuconfig
idf.py build
idf.py -p COMx flash monitor
```

在 `menuconfig` 设置本机 Wi-Fi，选择开发板对应串口。已有 `mail_bridge_key.h` 时继续用原来的本机密钥。完整烧录会写入应用、分区表、中文声音数据和唤醒模型；日常更新可用同一入口保留 NVS。联网后根据屏幕或网页的激活状态绑定小智设备，随后可用 PTT 测试语音或从同网段的浏览器进入文字页。

Windows 也可使用仓库中的 `idf.ps1`。该脚本可读取现有 ESP-IDF 环境变量。USB 摄像头连接底板 USB-A，使用核心板的 UART/CH343 端口进行串口烧录。

## 外壳与验证

实拍展示了底板、模块装配、上盖和设备的连线状态。外壳 v9 档案含已检查的独立网格和可继续修改的设计脚本，见 [外壳说明](enclosure/README.md)。

归档副本已从干净配置完成 ESP-IDF 6.1 构建。旧开发记录确认了小智连接、语音灯效、摄像头预览与文字邮件。最新版照片附件在源码档案中保留了实现；本次验证未重新连接实板或重新实发邮件。

依赖的许可文件与组件一同归档。公开展示见 [Yancheng_Wen的个人博客](https://yancheng-wen.github.io/projects/esp32-s3-xiaozhi-terminal.html)。

## 开源许可

Copyright © 2026 yancheng-wen

- 原创固件、工具、服务代码及配套文档采用 [MIT](LICENSE)。允许使用、修改、再发布和商用，分发代码或其重要部分时须保留版权和许可声明。
- `hardware/` 和 `enclosure/` 中的原创硬件与外壳设计采用 [CERN-OHL-P-2.0](LICENSE-HARDWARE)，包括原理图、PCB、制板资料、参数化建模脚本及其导出的模型。允许修改、制造和销售产品。分发设计源文件时请保留适用声明并附上许可证，分发修改版时还须注明修改日期和内容。交付产品时应让接收者能查阅适用声明。
- 第三方组件、字体、模型、音频资源和库文件等按各自的许可条款使用。
