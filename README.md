# abbot · 学科盒子

![固件构建](https://github.com/GlacierFang/abbot/actions/workflows/firmware-build.yml/badge.svg)
![许可证](https://img.shields.io/badge/license-abbot%201.0-lightgrey)
![固件平台](https://img.shields.io/badge/firmware-ESP32--S3%20%2B%20LVGL%208.3-orange?logo=espressif)
![服务端](https://img.shields.io/badge/gateway-FastAPI%20%2B%20Raspberry%20Pi-blue?logo=raspberrypi)

**一台装在书桌上的学习终端 —— 拍一道题，它讲给你听；摘一册书，它陪你读。**

面向自主学习的**本地优先、云端增强**型随身学习终端。

![设备主页](images/home.png)

*屏上这些画面就是固件 UI 本体渲染出来的 —— 管理台「真机画面」用的同一份源码。*

- **硬件**：ESP32-S3-CAM N16R8 + 3.5 寸 320×480 竖屏（ST7796S）+ 双轴摇杆，
  **TF 卡是设备侧唯一真实数据源**。
- **云端**：树莓派 4B 网关（`server/`），承担安全鉴权、多模态 AI 路由、
  云端 ASR/TTS 中转、离线学科包加密打包，以及一个零构建单文件 Web 管理台。
- **固件**：`firmware/` —— **就在本仓**（2026-12-09 起从独立仓并回来；
  CI 走本仓的 `.github/workflows/firmware-build.yml`）。

断网时本地题库刷卡 / 纯本地电子书阅读 / 番茄钟 / 本地课表 **100% 独立可用**；
拍题与语音在无网络时明确提示「目前无网络」，不做暂存队列与补传。

---

## 现在做到哪一步了

> 🟢 **服务端已落地并实测**。端云加密信封、AI 路由、ASR/TTS 中转、学科包打包、
> 电子书清洗入库、管理台全部可用；e2e **40 项**与安全向量 **16 项**全绿。
>
> 🟢 **固件可编译**，UI **13 个页面**已落地并在 host 回显台上逐帧验证过。
> CI 覆盖 host 目标与 WASM 目标双门禁。
>
> 🟡 **真机验证** —— 硬件在位（ESP32-S3-CAM + ST7796S + 摇杆），
> 编译产物已出（`firmware.bin`），但**尚未完成整链路实机走查**：
> 拍照、语音、TF 卡读写、OTA 回滚这几段仍以 host 回显与代码审读为准。

## 三个硬约束（决定了整个架构）

1. **TF 卡是唯一真相源** —— 学科包、电子书、课表、学习进度全在卡上。
   网关只做「分发与推理」，不做内容存储。拔了卡，这台设备就是一台离线机。
2. **端云之间永远走加密信封** —— AES-128-CTR + HMAC-SHA256 双向签名，
   业务码统一格式。网关不解析业务语义，只做转发与鉴权。
3. **「面板 = 固件」** —— 管理台的「真机画面」不是截图，是把**固件 UI 本体**
   编到 host 上渲染出来的帧。所以改一行 UI，面板立刻同步，不需要烧板子。

## 架构

```
┌─────────────────────┐  端云加密信封   ┌──────────────────┐   HTTPS    ┌──────────┐
│  ESP32-S3-CAM        │ ─────────────▶ │  网关（树莓派）   │ ─────────▶ │ AI 上游  │
│  ├ ST7796S 320×480   │ ◀───────────── │  app/main.py     │            │ 天气服务 │
│  ├ OV5640 DVP 拍照    │  签名 + AES    │  ├ security.py   │            └──────────┘
│  ├ 双轴摇杆          │                │  ├ router_ai.py  │
│  └ TF 卡（内容源）    │                │  ├ pack_builder  │
└─────────────────────┘                │  └ web/ 管理台    │
                                        └──────────────────┘
```

## 快速开始

### 没有硬件（先跑通网关）

```bash
git clone https://github.com/GlacierFang/abbot.git
cd abbot

# 依赖（FastAPI / uvicorn / cryptography / PyYAML / httpx）
export PYTHONPATH=/path/to/vendor
bash server/tools/install_vendor_deps.sh

# 配你自己的模型 key（只有拍题 / 语音需要）
export MINIMAX_API_KEY=xxxx
# 管理台口令（从环境变量读，不进仓库）
export ADMIN_PASSWORD=你自己的口令

cd server
cp config.yaml config.yaml.local
python3 -m uvicorn app.main:app --host 0.0.0.0 --port 18843
```

打开 <http://127.0.0.1:18843/> 登录管理台。

> 💡 管理台登录框会记住密码（浏览器自动填入），会话有效期 7 天。

### 固件回显（改 UI 不用烧板子）

把**固件 UI 本体**编译到 host 上渲染出帧，管理台的「真机画面」用的就是它：

```bash
cd firmware
LVGL_DIR=/tmp/lvgl83    # LVGL 8.3.11 源码（见 tools/lvgl/fetch_lvgl.sh）
bash test/host_render/build.sh
```

改完 UI 直接跑 `bash test/host_render/build.sh --net`，看门狗会自动重建并重启面板。

### 真机

固件用 PlatformIO 编译（`firmware/platformio.ini` 已钉死工具链与 LVGL commit）：

```bash
cd firmware
pio run -e esp32s3
```

## 设备上有什么

| 页 | 做什么 |
|---|---|
| 首页 | 六宫格入口 + 今日课表块（读卡上的 `schedule.json`） |
| 拍题导学 | 取景 → 拍照 → 云端出逐步解析 + 费曼反问 |
| 语音提问 | 对话式语音问答，支持多轮上下文 |
| 学科卡片 | 离线刷卡：正面题干 ↔ 背面答案，可语音追问 |
| 电子书 | 书架 → 目录 → 跳转 → 阅读（首行缩进两字，章节顶格） |
| 番茄钟 | 15 / 25 / 45 分钟 + 自定义（5~60），断网可用 |
| 系统设置 | 无线网络 / 音量 / 屏幕亮度 / 固件升级 / 所在城市 / 关机 |

| 首页 | 学科卡片 | 解析结果 |
|---|---|---|
| ![](images/home.png) | ![](images/card_study.png) | ![](images/solve_result.png) |

## 端云协议

| 项 | 值 |
|---|---|
| 设备密钥 | 32 字节（64 hex），登记接口幂等签发 |
| AES 密钥 | `device_secret[0:16]`，AES-128-CTR，IV 每次随机 |
| HMAC 密钥 | **完整 32 字节** |
| 请求签名 | `HMAC-SHA256(secret, f"{METHOD}\n{纯路径}\n{TS}\n{SHA256(body)}")` |
| 响应签名 | `HMAC-SHA256(secret, f"{TS}\n{SHA256(resp_body)}")`（无 METHOD/PATH） |
| 时间窗 | ±60 秒，超限业务码 4001 |
| 业务码 | 0 / 4001 签名 / 4003 语音 / 4004 档案 / 4290 并发 / 4291 配额 / 5001 上游 |

业务信封：`{"payload": "<base64(IV||密文)>"}`；响应外层是明文
`{"code":..,"msg":..,"payload":"<b64>"}`。

**请求路径用纯路径**（不含域名、不含 query、不含网关挂载前缀）—— 签名必须唯一确定。

## 学科包格式

- `cards.enc` = `IV(16B) || AES-128-CTR(JSONL 明文)`
  （每行一张卡：`id / question / answer / hint / chapter`）
- `index.idx` = `"IDX1"` + uint16 版本(1) + uint16 张数 N + uint32 CRC32（**只算偏移区**）
  + N × uint32 大端偏移（**第 0 张恒为 16**，偏移是文件内偏移）
- 密钥：`key_type=device` → `device_secret[0:16]`；`demo` → 固定演示密钥 `b"STUDY_DEMO_KEY16"`
- 固件侧解析器在 `firmware/src/net/cards.c`，服务端产出必须与它**逐字节**对齐

## 目录结构

```
server/            网关（FastAPI）
├── app/           config / security / storage / router_ai / speech_engine /
│                   weather / pack_builder / device_bridge / ota_manager /
│                   book_cleaner / host_render_bridge / main
├── web/           管理台单文件（零构建）
├── tests/         端到端测试 + 安全向量闸门（vectors.json）
├── doc/           契约文档（05 云端接口与 AI 推理引擎契约）+ verify/ 验证脚本
├── tools/         打包 / OTA / 看门狗工具
└── config.yaml    配置（可热更新）
firmware/          固件（本仓的一部分）
├── src/ui/        LVGL 界面层（host 与真机共用同一份源码）
├── src/net/       端云协议、Wi-Fi、卡片解析
├── src/hal/       硬件抽象（TF 卡 / 摄像头 / 音频 / 电源 / 显示）
├── test/          主机侧可跑的纯 C 单测
└── test/host_render/  host 回显台 + 19 张基准帧
ui/                设计稿原图（开机图 / 背景 / 图标）
tools/             固件发布工具
```

## 测试

```bash
# 安全向量闸门（16 项）：改实现不改向量必报 FAIL
PYTHONPATH=vendor python3 server/tests/test_security_vectors.py
# 端到端（需要真实网关在跑 + 真实模型密钥）
PYTHONPATH=vendor python3 server/tests/test_e2e_flow.py --base http://127.0.0.1:18843
# 固件：主机侧纯 C 单测（不需要硬件）
gcc -Wall -Wextra -Werror -I firmware/test/host_stubs -I firmware/include -I firmware/src \
    firmware/test/test_ui_data.c firmware/src/ui/ui_data.c -o /tmp/t && /tmp/t
```

向量组由 `server/doc/verify/gen_vectors.py` 用**独立第二实现**重算并固化到
`server/tests/vectors.json`。

## 硬件

| 物料 | 规格 | 备注 |
|---|---|---|
| 开发板 | ESP32-S3-CAM **N16R8** | 16MB Flash / 8MB OPI PSRAM |
| 屏幕 | **3.5" ST7796S 320(H)×480(V)** 竖屏 | SPI2 / FSPI，40MHz |
| 摄像头 | OV5640（DVP） | 与电量计共用 I²C_NUM_0 |
| 摇杆 | 双轴五向 | ADC1 |
| 电量计 | MAX17043 | I²C_NUM_0 |
| 存储 | TF 卡 | 内容的唯一真相源 |

引脚矩阵是**零冲突**硬约束，唯一真相源在 `firmware/include/board_config.h`。

**逐信号接线表、通电检查清单与排错表见 [docs/接线说明.md](docs/接线说明.md)。**

## 文档

| 你想做的事 | 看哪篇 |
|---|---|
| 跑起来 | 本 README 的「快速开始」 |
| **接线** | **[docs/接线说明.md](docs/接线说明.md)** —— 逐信号接线表 + 通电检查清单 |
| 端云协议 | 本 README 的「端云协议」+ `server/doc/05-云端接口与AI推理引擎契约.md` |
| 学科包格式 | 本 README 的「学科包格式」+ `firmware/src/net/cards.c` |
| 安全边界 | [SECURITY.md](SECURITY.md) |
| 想知道这轮改了什么、哪些问题判定为「不是问题」 | [docs/2026-12-12-代码自查报告.md](docs/2026-12-12-代码自查报告.md) |
| 第三方依赖与授权 | [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) |
| 参与方式 | [CONTRIBUTING.md](CONTRIBUTING.md) |

## 项目状态

**服务端**：可用。端云信封、AI 路由、ASR/TTS、学科包打包、电子书清洗入库、
管理台、OTA 仓库都已实现，e2e 40 项与安全向量 16 项全绿。

**固件**：可编译，UI 13 个页面已落地，host 回显台逐帧验证过，
基准帧 19 张（CI 只报告不判 pass/fail —— 像素 diff 不做硬门禁，
人眼审阅才是对的判断方式）。**真机整链路走查尚未完成。**

**硬件**：设计已闭合，编译产物已出，样机走查待做。

## 维护

这个仓库由 **FangTao** 维护（GitHub 账号 GlacierFang）。

- **Issue 会看**。报 bug 请尽量附上管理台「真机画面」的截图与对应日志
- **不接受 PR**。代码采用 abbot 许可证，见 [CONTRIBUTING.md](CONTRIBUTING.md)
- 回复时间：工作日通常一周内回

## 参与

见 [CONTRIBUTING.md](CONTRIBUTING.md)。本项目**不接受 Pull Request**，
问题和建议请开 issue。

## 许可证

**abbot 许可证 1.0** —— 见 [LICENSE](LICENSE)。版权所有者 FangTao（2026）。

非商业使用可自由获取、修改、fork、分发；商业使用须事先取得版权人书面授权。
代码与美术素材适用同一份许可证；内嵌的思源黑体字库适用 SIL Open Font License 1.1。

## 数据流向

设备上的内容在 TF 卡里，网关只做分发与推理。设备与网关之间是加密信封，
网关与设备之间不传明文业务数据。详见 [SECURITY.md](SECURITY.md)。
