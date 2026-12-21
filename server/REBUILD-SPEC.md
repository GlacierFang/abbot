# abbot 服务端重建规格（REBUILD-SPEC）

> 背景：`server/app/` 下 8 个模块在刻盘里是 **0 字节**（`config.py` / `security.py` / `storage.py` /
> `weather.py` / `device_bridge.py` / `pack_builder.py` / `router_ai.py` / `speech_engine.py`），
> 实现确实不在盘上。`main.py`(54KB)、`ota_manager.py`、`book_cleaner.py`、`host_render_bridge.py`
> 是原件，`server/tests/` 两个测试也是原件。
>
> **本文件是这次重建的唯一口径**：所有模块按此实现，逐字对齐 `main.py` 的调用面、
> 固件侧的解析契约（`abbot/firmware/include/cards.h`、`include/net_req.h`）与
> 刻盘上留存的契约文档（`doc/00`、`doc/04`、`doc/06`、`doc/08`）。
>
> 恢复日期：2026-12-04

---

## 0. 全局约定

### 0.1 目录与运行

| 项 | 值 |
|---|---|
| 服务端根 | `/mnt/openclaw/.openclaw/workspace/abbot/server/` |
| 应用包 | `server/app/`（`uvicorn app.main:app`，工作目录 `server/`） |
| 配置 | `server/config.yaml`（YAML，热更新） |
| 存储根 | `server/storage/`（**全部**数据放这里） |
| 管理台 | `server/web/index.html`（零构建单文件） |
| 设备端 API | `/api/v1/*`；管理台 `/admin/api/*` |
| 监听 | `0.0.0.0:18843`（公网入口 `http://ruohan.site/abbot/`，明文 HTTP 是既定决策） |
| 依赖 | FastAPI + uvicorn + cryptography + PyYAML + requests/httpx。**vendor 已有一份**：`PYTHONPATH=/mnt/openclaw/.openclaw/workspace/vendor`（fastapi 0.165 / uvicorn 0.55 / httpx / yaml / requests / pillow）；`cryptography` 43.0 在系统 dist-packages；`python3-multipart` 用 apt 装。 |
| Python | 3.13 |

### 0.2 设备密钥与安全信封（**逐字节不可改**）

- 设备密钥 `device_secret` = **32 字节**（64 位 hex 字符串）。签发时 `secrets.token_bytes(32).hex()`。
- **AES 密钥 = `device_secret[0:16]`**（前 16 字节）；**HMAC 密钥 = 完整 32 字节**。
- 请求签名（`X-Signature`）：

  ```
  HMAC-SHA256(key=secret_bytes(32),
              msg=f"{METHOD}\n{PATH}\n{X-Timestamp}\n{SHA256(raw_body).hexdigest()}").hexdigest()
  ```
  - `METHOD` 大写；`PATH` = **纯路径**（不含域名、**不含 query string**、不含 `/abbot` 前缀）。
  - `X-Timestamp` = Unix 秒的十进制字符串。
- 响应签名（`X-Resp-Signature`）：

  ```
  HMAC-SHA256(key=secret_bytes(32),
              msg=f"{X-Timestamp}\n{SHA256(resp_body).hexdigest()}").hexdigest()
  ```
  （响应签名**没有 METHOD 和 PATH**，就是 `ts\nsha256(body)`）
- 业务信封：`{"payload": "<base64(IV||CTR密文)>"}`，AES-128-CTR，IV 16 字节**每次随机**，
  密钥 = `secret[0:16]`。响应体外层是明文 JSON：`{"code":0,"msg":"ok","payload":"<b64>"}`。
- 时间窗：`|now - X-Timestamp| > 60` → 业务码 **4001**（`CODE_SIGN`）。签名不符 → **4001**。

### 0.3 业务码（`router_ai` 导出）

| 常量 | 值 | 含义 |
|---|---|---|
| `CODE_OK` | 0 | 成功 |
| `CODE_SIGN` | 4001 | 签名/时间窗/未登记 |
| `CODE_ASR` | 4003 | 语音没听清 |
| `CODE_PROFILE` | 4004 | 档案缺字段（学段未设置等） |
| `CODE_QUOTA` | 4291 | 当日深度导学配额用完 |
| `CODE_UPSTREAM` | 5001 | 上游模型/网络异常 |

`4290` = 同设备并发请求被拒（`main.py` 里直接写字面量，不属于 router 常量）。
温和中文文案表在 `main.py` 的 `ERROR_TEXT` 里，**不要在模块里再造一套**。

### 0.4 上游模型（MiniMax，实测结论见 `doc/08`）

| 能力 | 端点 | 模型 |
|---|---|---|
| 文本 | `/v1/text/chatcompletion_v2`（或 `/v1/chat/completions`） | `MiniMax-M2.5` / `MiniMax-M3.1-Flash` |
| 视觉（拍题） | `/v1/text/chatcompletion_v2`（**必须** v2） | `MiniMax-M3.1-Flash`（2026-12-22 起统一；只接受 `thinking.type=adaptive`） |
| ASR | `/v1/speech_to_text`（multipart/form-data，语言走 `language` 请求头） | `asr-1.0` |
| TTS | `/v1/t2a_v2`（返回 hex 字符串，`response_format: hex`） | `speech-02-hd` + `male-qn-qingse` |

- Base URL 默认 `https://api.minimaxi.com`；API key 从 `config.yaml` 的 `ai.api_key` 读，
  环境变量 `MINIMAX_API_KEY` **优先**（部署时用 EnvironmentFile 注入）。
- **陷阱**：模型下线/参数错也返回 HTTP 200，错误码在 body 的 `base_resp.status_code`；
  `2069` = 模型已下架。只看 HTTP 状态码会把「模型没了」误判成「内容为空」。
- 视觉模型归属：**只有 M3 / M3.1-Flash 能看图**，M2.5 / M2.7 没有视觉能力。

---

## 1. `app/config.py` —— `settings` 单例

`main.py` 用到的成员（缺一个就 500）：

| 成员 | 类型 | 语义 |
|---|---|---|
| `settings.raw` | `dict` | **可写**的完整配置字典（热更新时 `raw.setdefault("ai", {})[...] = ...` 后 `settings.save(raw)`） |
| `settings.save(raw) -> bool` | 方法 | 原子写回 `config.yaml`，成功 True |
| `settings.json() -> dict` | 方法 | 原始配置快照（dict 副本） |
| `settings.web_dir` | `Path` | `server/web/` |
| `settings.storage_root` | `Path` | `server/storage/` |
| `settings.public_base_url` | `str` | 如 `http://ruohan.site/abbot`（OTA `bin_url` 直接拼它） |
| `settings.host` | `str` | 监听地址，默认 `0.0.0.0` |
| `settings.port` | `int` | 监听端口，默认 `18843` |
| `settings.daily_quota` | `int` | 每日深度导学配额，默认 `10` |
| `settings.ota` | `dict` | OTA 策略段：`strategy`(PAUSED/CANARY/ALL)、`canary_devices`(list)、`circuit_breaker_threshold`(int, 默认 3)、`max_size_mb`(float, 默认 3.9)、`keep_versions`(int, 默认 5)、`magic`(hex 字符串, 默认 `"e9"`) |

`config.yaml` 结构（**键名固定**，热更新接口按这些键写回）：

```yaml
server:
  host: "0.0.0.0"
  port: 18843
  public_base_url: "http://ruohan.site/abbot"
storage:
  root: "storage"          # 相对 server/ 的路径
quota:
  daily_limit: 10
ai:
  base_url: "https://api.minimaxi.com"
  api_key: ""              # 空则读环境变量 MINIMAX_API_KEY
  text_model: "MiniMax-M3.1-Flash"
  vision_model: "MiniMax-M3.1-Flash"
  timeout_seconds: 60
speech:
  api_key: ""              # 空则回落 ai.api_key
  asr_model: "asr-1.0"
  tts_model: "speech-02-hd"
  tts_voice: "male-qn-qingse"
  asr_language: "zh"
ota:
  strategy: "ALL"
  canary_devices: []
  circuit_breaker_threshold: 3
  max_size_mb: 3.9
  keep_versions: 5
  magic: "e9"
weather:
  city: "北京"
  latitude: 39.9042
  longitude: 116.4074
  ttl_seconds: 7200
```

- 读不到文件 / YAML 损坏 → 用默认值兜底，**不能**抛异常（否则整个网关起不来）。
- `save()` 必须**原子写**（临时文件 + `os.replace`），避免半截 YAML。
- `settings.ota` 必须是 `dict`（`main.py` 直接 `.get()`）。

---

## 2. `app/storage.py` —— 文件型存储

`main.py` 用到的全部成员：

| 成员 | 语义 |
|---|---|
| `get_storage() -> Storage` | **进程级单例**（多次调用返回同一实例） |
| `_now_iso() -> str` | UTC ISO8601，形如 `2026-12-04T09:30:00+00:00`（秒级，带时区） |
| `storage.init()` | 建目录 + 首次初始化（幂等） |
| `storage.root` | `Path` —— 存储根（`packs/` `books/` `schedules/` `cache/` `ota/` 的父目录） |
| `storage.ota_dir` | `Path` —— `<root>/ota` |
| `storage.tts_cache_dir` | `Path` —— `<root>/cache/tts`（TTS 音频缓存，`*.wav`） |
| `storage.register_device(device_id) -> (secret_hex, created)` | **幂等**：同 id 重复登记返回**同一份**密钥；新设备生成 32 字节 hex |
| `storage.get_device(device_id) -> dict | None` | 设备档案，含 `device_secret_hex` |
| `storage.read_devices() -> dict[str, dict]` | 全部设备档案 |
| `storage.write_devices(devices) -> bool` | 覆盖写 |
| `storage.touch_device(device_id)` | 更新 `last_seen` |
| `storage.set_device_clock(device_id, clock) -> bool` | 写设备墙钟副本；设备不存在返回 False |
| `storage.read_quota() -> dict[str, dict]` | 配额账本：`{device_id: {"date": "...", "used_count": N, "charged_sessions": [...], "device_reported_remaining": M}}` |
| `storage.write_quota(ledger) -> bool` | 覆盖写 |
| `storage.read_schedule() -> dict | None` | 课表 JSON（无则 None） |
| `storage.write_schedule(schedule) -> bool` | 写 `<root>/schedules/latest.json` |
| `storage.list_pack_ids() -> list[str]` | 学科包 id 列表（目录名） |
| `storage.list_book_ids() -> list[str]` | 电子书 id 列表 |
| `storage.write_pack_file(pack_id, filename, data: bytes) -> bool` | 写 `<root>/packs/<pack_id>/<filename>` |
| `storage.write_book_file(book_id, filename, data) -> bool` | 写 `<root>/books/<book_id>/<filename>`（bytes 或 str 都收） |

补充约定：

- 设备档案字段：`device_id`、`device_secret_hex`、`registered_at`(iso)、`last_seen`(iso)、
  `city`、`clock`。
- 设备城市是**服务端权威源**：`<root>/settings.json` → `{"cities": {"<device_id>": "北京"}}`。
- 所有 JSON 读写**原子写**（临时文件 + `os.replace`）；读坏了返回默认值而不是炸。
- 并发：进程内 `threading.Lock` 保护读改写。

---

## 3. `app/security.py` —— 双向验签 + AES-CTR 信封

```python
class SecurityError(RuntimeError):
    def __init__(self, message: str, code: int = 4001): ...
    # main.py: except security.SecurityError as exc → err(CODE_SIGN, str(exc))
    # 也用 security.SecurityError(f"...", CODE_SIGN) 构造 → 需要接受 code 参数

def aes_key(secret_hex: str) -> bytes:
    """AES-128 密钥 = device_secret 前 16 字节。输入可 hex 字符串或 bytes。"""

def add_counter(iv: bytes, counter: int) -> bytes:
    """大端序 128-bit 进位（与固件 net_client.h 的 nonce 公式对齐）。"""

def encrypt(plaintext: bytes, secret_hex: str, iv: bytes | None = None) -> str:
    """返回 base64(IV||CT)。不传 iv 时随机 16 字节。"""

def decrypt(envelope_b64: str, secret_hex: str) -> bytes:
    """base64 → 去前 16 字节 IV → AES-128-CTR 解密。"""

def encrypt_json(obj, secret_hex: str) -> str:
    """json.dumps(ensure_ascii=False).encode() → encrypt。"""

def decrypt_json(envelope_b64: str, secret_hex: str):
    """decrypt → json.loads。"""

def sign_request(method: str, path: str, timestamp: str, body: bytes, secret_hex: str) -> str:
    """HMAC-SHA256(secret32, f"{METHOD}\n{path}\n{ts}\n{sha256(body).hexdigest()}").hexdigest()"""

def sign_response(timestamp: str, body: bytes, secret_hex: str) -> str:
    """HMAC-SHA256(secret32, f"{ts}\n{sha256(body).hexdigest()}").hexdigest()"""

def verify_request(method, path, timestamp, body, signature, secret_hex) -> bool:
    """校验请求签名 + 时间窗（±60s）。不通过抛 SecurityError（code=4001）。"""

def verify_token(token: str, device_id: str, secret_hex: str) -> str:
    """校验下载令牌，返回它承载的相对路径（rel_path）。失败抛 SecurityError。"""

def issue_token(device_id: str, rel_path: str, secret_hex: str) -> str:
    """签发下载令牌（绑定 device_id + rel_path + 有效期）。"""
```

令牌方案（自洽即可，固件只当不透明串用）：

```
payload = f"{device_id}\n{rel_path}\n{exp_epoch}"     # exp = now + 3600
token   = base64url(payload) + "." + hmac_sha256(secret32, payload).hexdigest()[:32]
```

- `verify_token` 必须校验：HMAC 一致（`hmac.compare_digest`）、`device_id` 一致、未过期，
  **且 rel_path 不得含 `..`**（防穿越；`main.py` 还会再查一层落盘路径）。
- `encrypt` 必须用 `cryptography` 的 `Cipher(AES(key), CTR(iv))`，**IV 每次随机**（两次密文必须不同）。
- `add_counter` 必须**大端** 128 位进位：`int.from_bytes(iv,'big') + counter` 再 `to_bytes(16,'big')`。
- 异常一律抛 `SecurityError`，`main.py` 靠它统一映射 4001。

---

## 4. `app/weather.py` —— Open-Meteo 天气

```python
def read_weather_snapshot(device_id: str | None = None) -> dict:
    """读服务端天气快照。形状固定 {"temp": <int>, "text": "<中文天气描述>"}
    （固件 nr_weather_t 只认 temp/text）。取不到 → 返回 {}（空对象 = 空态）。"""

def set_city(city: str, device_id: str) -> bool:
    """记录设备上报的城市 → 写 storage/settings.json 的权威城市表。非法城市返回 False。"""

def start_background_task(app) -> None:
    """启动后台抓取循环（asyncio task）。"""

async def stop_background_task(app) -> None:
    """停止后台任务（可 await）。"""
```

- 数据源：**Open-Meteo**（`https://api.open-meteo.com/v1/forecast`，无需 key，已实测 200）。
  请求：`current=temperature_2m,weather_code` + `daily=temperature_2m_max,temperature_2m_min` +
  `timezone=Asia/Shanghai` + `forecast_days=1`。
- 缓存：`<root>/cache/weather.json`，**TTL 2 小时**（7200s）。过期重抓。
  抓取失败**保留上一次缓存**继续提供（不报错）；缓存本身缺失/损坏才返回空对象。
- 城市 → 经纬度：内置小表 + `config.yaml` 的 `weather.city/latitude/longitude` 默认值；
  未知城市**回落到默认城市**（text 里标注城市名），不要崩。
- 天气码 → 中文描述（WMO：0 晴、1/2 多云、3 阴、45/48 雾、51-57 毛毛雨、61/63/65 雨、
  71-77 雪、80-82 阵雨、95/96/99 雷雨）。`temp` 取整。
- 后台任务：`asyncio.create_task` + `await asyncio.sleep(900)` 循环（15 分钟一跳），
  失败只记日志不崩；`stop_background_task` 能安全取消。

---

## 5. `app/pack_builder.py` —— 学科包打包

```python
class PackBuildError(RuntimeError): ...

def parse_source_text(text: str) -> list[dict]:
    """把原始讲义/知识点文本解析成卡片列表（字段同下）。
    识别「问题: xxx」「答案: xxx」「提示: xxx」「章节: xxx」这类标签行，
    以及「Q:」「A:」「知识点:」等变体；没有标签时按空行/行首编号切分。"""

def build_pack(pack_id: str, name: str, cards: list[dict],
               key_type: str = "demo", device_secret_hex: str | None = None) -> dict:
    """返回 dict：
      "cards.enc" -> bytes / "index.idx" -> bytes / "meta.json" -> bytes /
      "source.json" -> bytes / "meta" -> dict（给管理台回显）"""
```

**包格式（与固件 `include/cards.h` / `src/net/cards.c` 逐字对齐，一字节都不能差）**：

- `cards.enc` = `IV(16B) || AES-128-CTR(明文 JSONL 流)`
  - 密钥：`key_type=="device"` → `device_secret_hex` 的**前 16 字节**；
    `key_type=="demo"` → **固定演示密钥 `b"STUDY_DEMO_KEY16"`（恰好 16 字节）**。
    （固件 `cards.c` 的 `CARDS_DEMO_KEY` 就是这 16 字节；旧服务端写的 `b"STUDY_DEMO_KEY_16"` 是 17 字节，已废弃。）
  - 明文 = JSONL，每行一张卡，`ensure_ascii=False`，字段
    `{"id","question","answer","hint","chapter"}`
    （`id` ≤16B、`question` ≤128B、`answer` ≤512B、`hint` ≤512B、`chapter` ≤32B，
    超长按 UTF-8 字符边界截断，不切半个字。）
- `index.idx` =
  `"IDX1"`(4) + `uint16 版本=1`(2 大端) + `uint16 张数 N`(2 大端)
  + `uint32 CRC32`(4 大端) + N × `uint32 起始偏移`(大端)
  - **CRC32 对「偏移区」（N×4 字节）** 计算，算法 = `zlib.crc32`（IEEE 802.3，反转多项式 0xEDB88320）。
  - 偏移是**文件内偏移**（含 16 字节 IV 头），所以**第 0 张恒为 16**。
  - N 上限 128（固件 `CARDS_MAX_COUNT`）；N=0 视为无效包。
- `meta.json` 至少含 `pack_id`、`name`、`card_count`、`key_type`、`created_at`，
  以及 `cards.enc` / `index.idx` 的字节数与 sha256。
- `source.json` = **明文**卡片列表（给语音追问做上下文），不要加密。

---

## 6. `app/device_bridge.py` —— 回环设备桥 + 读卡 + 扫 Wi-Fi

```python
class BridgeError(RuntimeError): ...

class DeviceBridge:
    def __init__(self, base_url: str, device_id: str, secret_provider): ...
    # secret_provider: 无参可调用 → 返回 device_secret 的 hex（取不到返回 ""）
    def call(self, method: str, path: str, payload: dict) -> dict:
        """对 base_url + path 发一次**真实设备端请求**：签名 + 加密信封 + 解密响应 + 验签。
        返回 {"status": int, "code": int, "msg": str, "data": <解密后的业务数据>,
              "ts": str, "sig": str, "resp_sig": str, "verify": bool}。出错抛 BridgeError。"""

def read_pack_cards(root: Path, pack_id: str, secret_hex: str) -> list[dict]:
    """读 <root>/packs/<pack_id>/{meta.json,index.idx,cards.enc} 并解密出卡片列表。
    文件不存在 → FileNotFoundError；索引/密文损坏 → ValueError。
    （main.py 捕获 (FileNotFoundError, ValueError) → 404。）"""

async def scan_wifi() -> list[dict]:
    """扫周边热点。返回 [{"ssid": str, "locked": bool, "signal": int|None, "bssid": str|None}, ...]
    真实调用 `iw` / `nmcli`（nmcli 优先）；都没有 → 返回 []（不抛异常）。
    `locked` = 加密热点（需要密码）。"""
```

- `DeviceBridge.call` 必须**走真实协议**：请求体 `{"payload": b64}`、头
  `X-Device-Id` / `X-Timestamp` / `X-Signature` / `Content-Type: application/json`；
  响应要用**请求时的 ts** 验签（拿当前时间验会差 1~2 秒）。
- 签名路径用**纯路径**（去 query），与 §0.2 一致。
- 回环目标：`http://{settings.host}:{settings.port}`（`main.py` 传入）。
  `httpx`/`requests` 都要 `trust_env=False`（本机回环必须绕开出口代理，否则 403）。
- `read_pack_cards` 解密：读 `meta.json` 看 `key_type`；`device` → `secret_hex` 前 16 字节；
  `demo` → `b"STUDY_DEMO_KEY16"`。IV = `cards.enc` 前 16 字节；
  偏移是文件内偏移（减 16 得载荷区偏移），整段 CTR 解密时密钥流从载荷区第 0 字节开始。

---

## 7. `app/router_ai.py` —— AI 路由（拍题 / 语音 / 文本）

```python
CODE_OK = 0
CODE_SIGN = 4001
CODE_ASR = 4003
CODE_PROFILE = 4004
CODE_QUOTA = 4291
CODE_UPSTREAM = 5001

class RouterError(RuntimeError):
    def __init__(self, message: str, code: int = CODE_UPSTREAM, user_msg: str = ""): ...
    # main.py: exc.code / str(exc) / exc.user_msg

def derive_grade_anchor(edu_stage: str, enrollment_year: int, now=None) -> str:
    """按统一日历规则（9 月 1 日为新学年开始）从「基础学段 + 入学年份」派生当前学段标签。
    edu_stage: "JUNIOR" / "SENIOR" / "PRIMARY" 之类；返回中文标签，如「初中二年级」。"""

def get_router() -> Router:
    """进程级单例。"""
```

`Router` 必须有：

| 方法 | 语义 |
|---|---|
| `lock_for(device_id) -> asyncio.Lock` | 同设备串行（`async with lock:`） |
| `solve(device_id, payload: dict) -> dict` | 拍题导学；返回**明文业务数据**（main.py 会加密） |
| `voice(device_id, payload: dict) -> dict` | 语音指令/问答/卡片追问 |
| `effective_remaining(device_id) -> int` | `max(0, daily_quota - used_count)` |
| `_text_call(system_prompt: str, user_text: str) -> str` | 纯文本模型调用，返回**原始文本**（管理台课表解析/讲义拆解用它；JSON 解析由 main.py 做） |

**拍题导学 `solve` 的契约**（`doc/05 §4.3` 四步脚手架 + 固件 `net_req.h` 字段）：

- 入参：`solve_session_id`、`image_b64`、`edu_stage`、`enrollment_year`、`hint_level`、
  `device_remaining_quota`、可选 `voice_text`。
- 出参字段（固件只认这些）：`status`（`"NEED_DRAFT"` / `"HINTING"` / `"SOLVED"`）、
  `display_markdown`、`feynman_question`、`speech_text`、`effective_remaining_quota`、
  可选 `has_audio`、`audio_url`。
- **NEED_DRAFT 判定铁律**：画面空白、与学科无关，**且**语音没给出任何知识点线索
  → 判 `NEED_DRAFT`，**不扣配额**。
- 阶梯：`hint_level` 0/1/2 对应初筛 / 阶梯拆解 / 回填检验；产出 `display_markdown` + `feynman_question`。
- **配额仲裁**（`tests/test_e2e_flow.py` 会验）：
  - `NEED_DRAFT` 不扣；
  - 首次成功返回扣 1 次；
  - **同 `solve_session_id` 的追问不再扣**（`charged_sessions` 去重，跨轮次持久化）；
  - 配额用尽 → `RouterError(code=CODE_QUOTA, user_msg="今天的深度导学次数用完啦，明天再来")`。
- 视觉调用：图片以 base64 内联传给 `chatcompletion_v2` 的 `MiniMax-M3.1-Flash`；
  要求模型返回**严格 JSON**，解析失败 → `RouterError(code=CODE_UPSTREAM)`。
  模型不可用（`base_resp.status_code != 0`）→ 同样映射 5001。
- 出错文案走 `main.py` 的 `ERROR_TEXT`，模块只管 `code` 和 `user_msg`。

**语音 `voice` 的三级分流**（`doc/05`）：

1. **一级（本地规则）**：PCM 音量检查 —— 全静音/音量过低 → `RouterError(code=CODE_ASR)`，
   设备端显示「没有听清，再说一次好吗」。**不发网络请求**。
2. **二级（云端 ASR + 文本模型）**：PCM → ASR（`speech_to_text`）→ 文本模型作答 → 可选 TTS。
3. **三级（卡片追问）**：`context_page == "card"` 时带上卡片上下文追问。
- 入参：`context_page`、`context`、`pcm_base64`、`edu_stage`、`enrollment_year`、`local_time`。
- 成功返回同样形状的业务数据（含 `speech_text` = 转写文本）。

**TTS**：`has_audio=True` 时给 `audio_url`（签名下载通道，走
`/api/v1/content/download?token=...`），音频落盘 `<storage>/cache/tts/<key>.wav`，
格式 **16kHz / 单声道 / 16bit**。TTS 实现在 `speech_engine.py`，router 只调用。

---

## 8. `app/speech_engine.py` —— ASR / TTS

```python
class SpeechError(RuntimeError):
    def __init__(self, message: str, code: int = 4003): ...

def get_speech_engine() -> SpeechEngine:
    """进程级单例。"""
```

| 方法 | 语义 |
|---|---|
| `rms(pcm: bytes) -> float` | 16bit PCM 的 RMS 音量（本地静音判定用） |
| `transcribe(pcm: bytes) -> str` | ASR → 中文文本；失败抛 `SpeechError(code=4003)` |
| `synthesize(text: str, cache_dir: Path) -> Path` | TTS → 落盘 `*.wav`（16kHz/单声道/16bit），返回路径；失败抛 `SpeechError` |
| `audio_url(rel_path: str, token: str) -> str` | 拼签名下载地址（`/api/v1/content/download?token=...`） |

- ASR：`POST {base_url}/v1/speech_to_text`，`multipart/form-data`（文件字段名 `file`），
  语言提示走 **`language` 请求头**（不是 form 字段），模型 `asr-1.0`。
- TTS：`POST {base_url}/v1/t2a_v2`，body `{"model":"speech-02-hd","voice":"male-qn-qingse",
  "text": ..., "response_format":"hex"}`，返回体里的 hex 解码成 PCM，再包成 16kHz 单声道 16bit WAV 头落盘。
- 缓存：同名文本不重复合成（按文本 sha256 取 key）。
- API key：`speech.api_key` → 空则回落 `ai.api_key` → 再回落环境变量 `MINIMAX_API_KEY`。

---

## 9. 验收口径

1. `python3 -c "import app.main"` 在 `PYTHONPATH=vendor` 下必须**不报错**（8 个模块齐全）。
2. 网关能起（`uvicorn app.main:app --host 0.0.0.0 --port 18843`），`GET /api/v1/ping`
   返回 `{"code":0,"msg":"ok","payload":""}`。
3. `tests/test_security_vectors.py` 的**向量组来源文档已丢**（`doc/05-云端接口与AI推理引擎契约.md`
   在刻盘里是 0 字节）→ 改为：重写 `server/tests/test_security_vectors.py`，
   从**新写的向量文件**（`server/tests/vectors.json`）读期望值，用 `app.security` 复算比对；
   同时保留「改文档不改实现必报 FAIL」的闸门思想。
4. `tests/test_e2e_flow.py` 需要**真实模型**与**真机 JPEG 夹具**（`tests/assets/solve_sample.jpg`、
   `tests/assets/blank_page.jpg` 刻盘上没有）→ 用 PIL 生成夹具即可（vendor 里有 pillow）。
5. 打包产物必须能被**固件解析器**接受：把 `index.idx` 的解析逻辑用 Python 复刻一遍自检
   （魔数/版本/张数/CRC32/偏移 ≥16），再对照 `abbot/firmware/src/net/cards.c` 的判定逐条核。

---

## 10. 不许做的事

- 不许改 `main.py` / `ota_manager.py` / `book_cleaner.py` / `host_render_bridge.py` 的既有行为
  （除非发现真 bug，先在报告里说明）。
- 不许硬编码厂商名以外的模型名到代码里（一切走 `config.yaml`）。
- 不许把密钥/密钥派生写进日志。
- 不许起 systemd 服务、不许改 nginx —— 部署由主控统一做。
