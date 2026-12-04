# abbot · 学科盒子

面向自主学习的**本地优先、云端增强**型随身学习终端。

- **硬件**：ESP32-S3-CAM N16R8 + 3.5 寸 320×480 竖屏 + 双轴摇杆，TF 卡（`/sdcard`）为设备唯一真实数据源。
- **云端**：树莓派 4B 网关（`server/`），承担安全鉴权、多模态 AI 路由、云端 ASR/TTS 中转、
  离线学科包加密打包，以及一个零构建单文件 Web 管理台。
- **固件**：`firmware/`（独立仓库 [GlacierFang/abbot-firmware](https://github.com/GlacierFang/abbot-firmware)）。

断网时本地题库刷卡 / 纯本地电子书阅读 / 番茄钟 / 本地课表 **100% 独立可用**；
拍题与语音在无网络时明确提示「目前无网络」，不做暂存队列与补传。

---

## 目录

```
server/            网关（FastAPI）
├── app/           13 个模块（config / security / storage / router_ai / speech_engine /
│                   weather / pack_builder / device_bridge / ota_manager / book_cleaner /
│                   host_render_bridge / main）
├── web/           管理台单文件（零构建）
├── tests/         端到端测试 + 安全向量闸门（vectors.json）
├── doc/           契约文档（05 云端接口与 AI 推理引擎契约）+ verify/ 验证脚本
├── tools/         打包与 OTA 工具
└── config.yaml    配置（可热更新）
ui/                设计稿原图（开机图 / 首屏背景 / 通用背景 / 功能图标）
firmware/          固件（独立仓库，本仓不重复收录）
```

## 跑起来（网关）

```bash
# 依赖（FastAPI / uvicorn / cryptography / PyYAML / httpx）
export PYTHONPATH=/path/to/vendor
cd server
cp config.yaml config.yaml.local   # 按需改端口/城市/模型名
python3 -m uvicorn app.main:app --host 0.0.0.0 --port 18843
```

- 配置：`config.yaml`（`ai.api_key` 留空则读环境变量 `MINIMAX_API_KEY`；
  `ADMIN_PASSWORD` 从环境变量读，**不要**写进仓库）。
- 设备端 API：`/api/v1/*`（签名 + 加密信封）；管理台：`/admin/api/*`（会话 Cookie + CSRF 头）。
- 设备端 API 的**请求路径用纯路径**（不含域名、不含 query、不含网关挂载前缀）。

## 端云协议要点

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

## 学科包格式

- `cards.enc` = `IV(16B) || AES-128-CTR(JSONL 明文)`
  （每行一张卡：`id / question / answer / hint / chapter`）
- `index.idx` = `"IDX1"` + uint16 版本(1) + uint16 张数 N + uint32 CRC32（**只算偏移区**）
  + N × uint32 大端偏移（**第 0 张恒为 16**，偏移是文件内偏移）
- 密钥：`key_type=device` → `device_secret[0:16]`；`demo` → 固定演示密钥 `b"STUDY_DEMO_KEY16"`（16 字节）
- 固件侧解析器在 `firmware/src/net/cards.c`，服务端产出必须与它**逐字节**对齐

## 测试

```bash
# 安全向量闸门（16 项）：改实现不改向量必报 FAIL
PYTHONPATH=vendor python3 server/tests/test_security_vectors.py
# 端到端（需要真实网关在跑 + 真实模型密钥）
PYTHONPATH=vendor python3 server/tests/test_e2e_flow.py --base http://127.0.0.1:18843
```

向量组由 `server/doc/verify/gen_vectors.py` 用**独立第二实现**重算并固化到
`server/tests/vectors.json`。

## 固件回显（host 渲染器）

把**固件 UI 本体**编译到 host 上渲染出帧，管理台的「真机画面」用的就是它：

```bash
cd firmware
LVGL_DIR=/tmp/lvgl83   # LVGL 8.3.11 源码
bash test/host_render/build.sh
```

---

## 许可

尚未选定，**开源前由作者确定**（MIT / Apache-2.0 等）。
仓库内不含任何密钥与用户数据：`server/.env`、`server/storage/`、`server/logs/` 均已忽略。
