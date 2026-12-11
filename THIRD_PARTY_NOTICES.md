# 第三方声明

本项目自身代码、美术素材与内嵌字库采用 [abbot 许可证 1.0](LICENSE)。
下面列出它依赖的第三方软件 —— 那些组件**不适用**本许可证，仍受各自原有许可证约束。

## 服务端（Python）

| 组件 | 许可证 | 用途 |
|---|---|---|
| [FastAPI](https://fastapi.tiangolo.com/) | MIT | Web 框架（设备端 API + 管理台 API） |
| [Uvicorn](https://www.uvicorn.org/) | BSD-3-Clause | ASGI 服务器 |
| [httpx](https://www.python-httpx.com/) | BSD-3-Clause | HTTP 客户端（调上游 AI / 天气服务） |
| [cryptography](https://cryptography.io/) | Apache-2.0 OR BSD-3-Clause | AES-128-CTR 加解密、HMAC-SHA256 签名 |
| [PyYAML](https://pyyaml.org/) | MIT | 读 `config.yaml` |
| [pypdf](https://pypi.org/project/pypdf/) | BSD-3-Clause | PDF 文字层提取（电子书清洗） |

DOCX 清洗**不依赖任何第三方库** —— 走 Python 标准库（`zipfile` + `xml.etree`）。

> `vendor/` 目录**不在仓库里**（`server/tools/install_vendor_deps.sh` 现场装），
> 由使用者的操作系统与包管理器提供，本项目不重新分发这些二进制。

## 固件（C / C++）

| 组件 | 版本 | 许可证 | 用途 |
|---|---|---|---|
| [LVGL](https://github.com/lvgl/lvgl) | **8.3.11（钉死到 commit `fbb73d4b`）** | MIT | 图形库 |
| [LovyanGFX](https://github.com/lovyan03/LovyanGFX) | ^1.1.16 | MIT | 显示驱动（DMA 刷屏） |
| [Arduino ESP32 core](https://github.com/espressif/arduino-esp32) | espressif32@6.9.0 | LGPL-2.1 | Arduino 框架层 |
| [ESP-IDF](https://github.com/espressif/esp-idf) | 随 core 4.4 | Apache-2.0 | 底层框架与工具链 |
| [mbedTLS](https://github.com/Mbed-TLS/mbedtls) | 随 core 2.16 | Apache-2.0 | 加密原语（端云信封） |
| [esp32-camera](https://github.com/espressif/esp32-camera) | 随 core | Apache-2.0 | 摄像头驱动（OV5640 DVP） |

**LVGL 为什么要钉死 commit**：固件端与 host 回显调试台编译的是**同一份** LVGL 源码，
版本一旦漂移，字体栅格化与抗锯齿可能变 —— 「面板 = 固件」就不成立了。
升级流程见 `firmware/platformio.ini` 的注释。

## 字体

| 字体 | 许可证 | 说明 |
|---|---|---|
| 思源黑体（Source Han Sans） | SIL Open Font License 1.1 | 固件内嵌字库（`firmware/src/ui/fonts/ui_font_*.c`） |

OFL 授权全文随字库一同分发：`firmware/src/ui/fonts/LICENSE-SourceHanSans-OFL.txt`。
OFL 允许自由使用、修改、再分发，**要求保留授权声明、不得单独售卖字体本身**。

## 硬件

| 组件 | 许可证 | 备注 |
|---|---|---|
| ESP32-S3-CAM N16R8 开发板 | Espressif 模组自带认证 | 模组本体带 FCC / CE / SRRC 认证 |
| ST7796S 3.5" 320×480 竖屏 | 由屏模组供应商提供 | 驱动代码由本项目编写 |
| OV5640 摄像头 | 通用器件 | 驱动代码由本项目编写 |
| 双轴摇杆 | 通用无源器件 | — |
| MAX17043 电量计 | 通用器件 | I²C 驱动代码由本项目编写 |

## 未收录

以上未列出的部分（如使用者自行安装的 Python 包、操作系统组件、Arduino 库）
不受本项目控制，其许可证请查阅各自的发行说明。
