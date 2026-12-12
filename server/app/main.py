"""
05 §2.2 `app/main.py`：FastAPI 入口、全局异常处理、静态页面挂载。

设备端 API（05 §5，唯一口径来源）：
    GET  /api/v1/ping              标准响应信封自检
    POST /api/v1/sync/bootstrap    心跳同步（天气/课表/学科包/电子书元数据）
    POST /api/v1/device/clock     设备上报本地墙钟（手动校时记账，§5.3）
    GET  /api/v1/content/download  统一签名资产流式下载
    POST /api/v1/study/solve       拍题导学
    POST /api/v1/study/voice       语音指令 / 问答 / 卡片追问
    GET  /api/v1/ota/check         单通道固件升级检查

Admin API（05 §6.2）：`/admin/api/*`，会话 Cookie + CSRF 头校验。

**屏幕文案铁律**：所有对设备端返回的 `msg` 必须是温和、可操作的中文，
**不得**暴露技术术语（不出现 "signature" / "AES" / "HTTP 403" 这类字样）。
"""

import base64
import hashlib
import hmac
import json
import asyncio
import os
import secrets
import struct
import threading
import time
import zlib
from contextlib import asynccontextmanager
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

from fastapi import FastAPI, File, Form, Request, UploadFile
from fastapi.concurrency import run_in_threadpool
from fastapi.responses import FileResponse, JSONResponse, Response, StreamingResponse

from app import security
from app.book_cleaner import BookCleanError, clean_book
from app.config import settings
from app.device_bridge import BridgeError, DeviceBridge, read_pack_cards, scan_wifi
from app.host_render_bridge import (
    FRAME_BYTE_ORDER,
    FRAME_H,
    FRAME_W,
    HostRenderBridge,
    HostRenderError,
)
from app.ota_manager import OtaError, OtaManager
from app.pack_builder import PackBuildError, build_pack, parse_source_text
from app.router_ai import (
    CODE_ASR,
    CODE_OK,
    CODE_PROFILE,
    CODE_QUOTA,
    CODE_SIGN,
    CODE_UPSTREAM,
    RouterError,
    derive_grade_anchor,
    get_router,
)
from app.speech_engine import SpeechError, get_speech_engine
from app.storage import _now_iso, get_storage
from app.weather import (
    read_weather_snapshot,
    set_city as set_weather_city,
    start_background_task,
    stop_background_task,
)


@asynccontextmanager
async def lifespan(app: FastAPI):
    """
    进程生命周期：启动时初始化存储并挂起后台天气任务，退出时收掉。
    天气抓取走 `asyncio.sleep` 循环，不阻塞事件循环。
    """
    get_storage().init()
    print(f"[gateway] 启动完成，storage 目录：{settings.storage_root}")
    start_background_task(app)
    try:
        yield
    finally:
        await stop_background_task(app)
        _host_render_bridge().shutdown()


app = FastAPI(title="abbot study gateway", version="1.0.0", lifespan=lifespan)

# ---------------------------------------------------------------- 错误码 → 温和中文
# 设备端只显示 msg，**不显示 code**。措辞要像人对学生说话。
ERROR_TEXT = {
    4001: "连接有点不稳，请再试一次",
    4003: "没有听清，再说一次好吗",
    4004: "还没设置好学段哦，先去设置里选一下",
    4290: "上一个问题还在想，等一下下",
    4291: "今天的深度导学次数用完啦，明天再来",
    5001: "云端有点忙，稍后再试一次",
}


def err(
    code: int, detail: str = "", secret_hex: str = "", ts: str = "", user_msg: str = ""
) -> JSONResponse:
    """
    统一错误响应。

    `msg` 用 `ERROR_TEXT` 里的温和文案；`detail` 只进服务端日志，**不回给设备端**。

    `user_msg` 是业务层给出的**更准确的温和文案**（可选）—— 同一业务码可能对应
    多种原因（4004 既可能是学段没设置，也可能是没拍到题），文案必须与真实原因
    相符，否则会把用户引向错误的操作。

    **签名**：05 §3.2 要求「网关返回**任何**业务响应时」都附 `X-Resp-Signature` ——
    错误响应同样要签。已知设备密钥时（`secret_hex` + `ts`）一律加签，
    否则设备端无法区分「网关伪造的错误」与「真实错误」。
    """
    text = user_msg or ERROR_TEXT.get(code, "出了点小状况，稍后再试")
    if detail:
        print(f"[api] 错误 {code}: {detail}")
    body = json.dumps(
        {"code": code, "msg": text, "payload": ""}, ensure_ascii=False, separators=(",", ":")
    ).encode("utf-8")
    resp = Response(content=body, media_type="application/json")
    if secret_hex and ts:
        resp.headers["X-Resp-Signature"] = security.sign_response(ts, body, secret_hex)
    return resp


def ok_envelope() -> JSONResponse:
    """标准响应信封（无业务数据时 `payload` 为空串）。"""
    return JSONResponse({"code": CODE_OK, "msg": "ok", "payload": ""})


def encrypted_response(
    secret_hex: str, req_timestamp: str, data: Dict[str, Any], code: int = CODE_OK, msg: str = "ok"
) -> Response:
    """
    加密业务响应 + 响应签名。

    响应体 = `{"code":.., "msg":.., "payload":"<Base64(IV||CT)>"}`，
    响应头 `X-Resp-Signature = HMAC(secret, "REQ_TS\\nSHA256(resp_body)")`。
    """
    payload_b64 = security.encrypt_json(data, secret_hex)
    body = json.dumps(
        {"code": code, "msg": msg, "payload": payload_b64}, ensure_ascii=False, separators=(",", ":")
    ).encode("utf-8")
    resp = Response(content=body, media_type="application/json")
    resp.headers["X-Resp-Signature"] = security.sign_response(req_timestamp, body, secret_hex)
    return resp


def _device_secret(device_id: str) -> Optional[str]:
    device = get_storage().get_device(device_id)
    if not device:
        return None
    return device.get("device_secret_hex", "")


def _authenticate(req: Request, raw_body: bytes) -> Tuple[str, str, Optional[JSONResponse]]:
    """
    设备端请求鉴权。返回 `(device_id, device_secret_hex, 错误响应)`。

    三项校验：设备存在 → 时间戳窗口 → 签名一致。
    """
    device_id = req.headers.get("X-Device-Id", "")
    timestamp = req.headers.get("X-Timestamp", "")
    signature = req.headers.get("X-Signature", "")
    if not device_id:
        return "", "", err(CODE_SIGN, "缺少设备标识")
    secret = _device_secret(device_id)
    if not secret:
        return "", "", err(CODE_SIGN, f"设备未登记：{device_id}")
    path = req.url.path  # 不含域名的纯路径
    try:
        security.verify_request(req.method, path, timestamp, raw_body, signature, secret)
    except security.SecurityError as exc:
        return "", "", err(CODE_SIGN, str(exc))
    return device_id, secret, None


def _decrypt_body(raw_body: bytes, secret_hex: str) -> Dict[str, Any]:
    """解析并解密请求信封 `{"payload": "<b64>"}`。"""
    try:
        envelope = json.loads(raw_body.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise security.SecurityError(f"请求体不是合法 JSON：{exc}", CODE_SIGN)
    payload_b64 = envelope.get("payload", "")
    if not payload_b64:
        raise security.SecurityError("缺少 payload", CODE_SIGN)
    return security.decrypt_json(payload_b64, secret_hex)


# ================================================================ 设备端 API
_REGISTER_WINDOW_S = 60.0        # 登记限流窗口
_REGISTER_MAX_PER_WINDOW = 20   # 同一 IP 每窗口最多登记次数
_REGISTER_MAX_DEVICES = 64      # 设备总数上限（伪造设备会撑爆 devices.json）
_register_hits: Dict[str, List[float]] = {}
_register_lock = threading.Lock()


def _register_rate_limited(req: Request) -> bool:
    """登记接口限流（同一 IP 每分钟 20 次）。

    登记接口**无鉴权**（设备开机自报身份）——不限流的话，外部可以无限注册
    伪造设备：每登记一个就要整份重写 devices.json（O(N²) 写放大），
    鉴权路径每次全量读+解析也会越来越慢。
    """
    ip = req.client.host if req.client else "-"
    now = time.time()
    with _register_lock:
        hits = [t for t in _register_hits.get(ip, []) if now - t < _REGISTER_WINDOW_S]
        if len(hits) >= _REGISTER_MAX_PER_WINDOW:
            _register_hits[ip] = hits
            return True
        hits.append(now)
        _register_hits[ip] = hits
        # 顺手清掉过期的 IP 条目，别让这个字典无限长
        for key in list(_register_hits.keys()):
            if not any(now - t < _REGISTER_WINDOW_S for t in _register_hits[key]):
                _register_hits.pop(key, None)
    return False


@app.get("/api/v1/ping")
async def api_ping():
    """标准响应信封自检。"""
    return ok_envelope()


@app.post("/api/v1/device/register")
async def api_register(req: Request):
    """
    自动登记（零码，doc/04 §1.2）。

    设备开机联网后用芯片 MAC 派生的 `device_id`（`esp32s3_<mac8>`）自报身份，
    网关按 `device_id` **幂等**签发 `device_secret`。

    - **明文 JSON 请求**：此时设备还没有密钥，无法签名（与 `/api/v1/device/register` 同性质）。
    - **幂等**：同一个 `device_id` 重复登记拿到**同一份**密钥（`storage.register_device`）。
    - 应答形状：`payload` 是明文 JSON 串，内含
      `device_secret`（64 位 Hex），固件侧复用同一段解析。
    """
    try:
        data = json.loads((await req.body()).decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError):
        return err(CODE_SIGN, "登记请求格式错误")

    device_id = str(data.get("device_id", "")).strip()
    if not device_id:
        return err(CODE_SIGN, "缺少设备标识")
    if len(device_id) > 64 or not all(
        c.isalnum() or c in "_-" for c in device_id
    ):
        return err(CODE_SIGN, "设备标识格式不对")

    if _register_rate_limited(req):
        return err(CODE_SIGN, "登记太频繁，稍后再试")

    # **持有证明**：设备侧引导密钥对 device_id 的 HMAC。
    # 登记接口无鉴权（设备开机自报身份），以前「已登记就回吐密钥」等于
    # 任何知道 device_id 的人都能拿到设备密钥 → 可完整冒充该设备签名调用云端接口。
    proof = str(data.get("proof") or "").strip()
    secret_hex, created, refused = get_storage().register_device(device_id, proof)
    if refused:
        # 拒绝时不回吐任何密钥。设备若真的丢了密钥 → 管理台解绑后重新登记。
        print(f"[api] 设备登记被拒（已登记且持有证明不匹配）：{device_id}")
        return err(CODE_SIGN, "设备已登记且持有证明不匹配，请联系管理员解绑后重试")
    # 设备可在上报档案时一并带城市（明文请求同性质，不影响登记主流程）
    reported_city = str(data.get("city", "") or "").strip()
    reported_code = str(data.get("city_code", "") or "").strip()
    # 有名字**或**有码都要落库 —— 只有码时服务端按码反查中文名（L-4b）。
    if reported_city or reported_code:
        set_weather_city(reported_city, device_id, reported_code)
    print(f"[api] 设备登记：{device_id}（{'新设备' if created else '已有设备，取回原密钥'}）")
    return JSONResponse(
        {
            "code": CODE_OK,
            "msg": "ok",
            "payload": json.dumps(
                {
                    "device_secret": secret_hex,
                    "server_time": int(time.time()),
                    "registered": created,
                },
                ensure_ascii=False,
            ),
        }
    )


@app.post("/api/v1/sync/bootstrap")
async def api_bootstrap(req: Request):
    """心跳同步：天气、课表、新学科包与电子书元数据。"""
    raw = await req.body()
    device_id, secret, failure = _authenticate(req, raw)
    if failure:
        return failure
    try:
        payload = _decrypt_body(raw, secret)
    except security.SecurityError as exc:
        return err(CODE_SIGN, str(exc), secret, req.headers.get("X-Timestamp", ""))

    storage = get_storage()
    storage.touch_device(device_id)

    # 课表
    schedule = storage.read_schedule()
    schedule_download = None
    if schedule:
        schedule_download = {
            "rel_path": "schedules/latest.json",
            "updated_at": schedule.get("updated_at"),
            "token": security.issue_token(device_id, "schedules/latest.json", secret),
        }

    # 待更新学科包 / 电子书
    local_packs = set(payload.get("local_packs") or [])
    local_books = set(payload.get("local_books") or [])
    # 待更新学科包：**整个包**都要下发（meta.json / index.idx / cards.enc）。
    #   只给 meta.json 的话，设备端拿不到 cards.enc —— 卡片永远解密不出来
    #   （真机与模拟器同一条链路，这里漏了就是真机也翻不了卡）。
    pending_packs = []
    for pid in storage.list_pack_ids():
        if pid in local_packs:
            continue
        for fname in storage.list_pack_files(pid):
            pending_packs.append({"pack_id": pid, "rel_path": f"packs/{pid}/{fname}"})
    # 电子书：**正文 .txt 与配套目录 .toc 一起下发**。
    #   固件书架按同名 .toc 重建章节（doc/07 §2.2）——
    #   只给 .txt 的话，书能列出来，章节全是空的。
    pending_books = []
    for bid in storage.list_book_ids():
        in_local = bid in local_books
        for fname in storage.list_book_files(bid):
            # 目录（`.toc`）**每次都重发**：它很小（几百字节），
            # 但服务端重洗一本书 / 改了章节表之后，设备上那份必须立刻换掉 ——
            # 只按 book_id 判断「设备有没有这本书」的话，设备会一直拿着旧目录
            # （固件按 `.toc` 重建章节 → 目录页空、章节跳转不到）。
            if in_local and not fname.endswith(".toc"):
                continue
            pending_books.append({"book_id": bid, "rel_path": f"books/{bid}/{fname}"})
    for item in pending_packs:
        item["token"] = security.issue_token(device_id, item["rel_path"], secret)
    for item in pending_books:
        item["token"] = security.issue_token(device_id, item["rel_path"], secret)

    # 设备上报城市（档案字段）→ 写回服务端权威源 storage/settings.json
    # `city_code` 是可选的行政区划码（L-4b）：给了就按码取坐标，没给走城市名。
    reported_city = str(payload.get("city") or "").strip()
    reported_code = str(payload.get("city_code") or "").strip()
    # 有名字**或**有码都要落库 —— 只有码时服务端按码反查中文名（L-4b）。
    if reported_city or reported_code:
        set_weather_city(reported_city, device_id, reported_code)

    weather_data = _weather_snapshot(device_id)

    data = {
        "weather": weather_data,
        "schedule_download": schedule_download,
        "pending_packs": pending_packs,
        "pending_books": pending_books,
        # **完整书目清单** —— 设备端按它清理「服务端已删除」的书。
        # 没有清单的话，服务端删了书，设备上那份还在（设备不会自己删）。
        "books_manifest": storage.list_book_ids(),
        # **完整学科包清单** —— 同理：服务端删了包，设备上的包目录也要删。
        "packs_manifest": storage.list_pack_ids(),
        "effective_remaining_quota": get_router().effective_remaining(device_id),
        "server_time": int(time.time()),
    }
    return encrypted_response(secret, req.headers.get("X-Timestamp", ""), data)


@app.post("/api/v1/device/clock")
async def api_device_clock(req: Request):
    """
    设备上报本地墙钟（手动校时结果记账，doc/05 §5.3）。

    **这个接口不校准设备，也不改服务端时钟** —— 设备的时钟权威在它自己的
    RTC + NVS（doc/04 §1.3）。服务端只把设备上报的墙钟存一份副本，
    用于对账与排查设备时钟漂移。

    手动校时的**离线语义**：设备离线时先写本地（当场解除时钟熔断），
    上报是联网后的补报动作，补报失败不影响本地校时结果。
    """
    raw = await req.body()
    device_id, secret, failure = _authenticate(req, raw)
    if failure:
        return failure
    try:
        payload = _decrypt_body(raw, secret)
    except security.SecurityError as exc:
        return err(CODE_SIGN, str(exc), secret, req.headers.get("X-Timestamp", ""))

    ts = req.headers.get("X-Timestamp", "")
    # 报错文案照 doc/03 §12.2 的已登记条目走 —— 模拟屏会把它当 Toast 显示给用户，
    # 写成别的字就会与固件侧不一致（固件用的是「时间格式错误，请重新输入」）。
    fmt_err = "时间格式错误，请重新输入"
    try:
        epoch = int(payload.get("epoch"))
    except (TypeError, ValueError):
        return err(CODE_PROFILE, "epoch 不是整数", secret, ts, fmt_err)
    if epoch <= 0:
        return err(CODE_PROFILE, f"epoch 非法：{epoch}", secret, ts, fmt_err)

    local_time = str(payload.get("local_time") or "")
    try:
        parsed = datetime.strptime(local_time, "%Y-%m-%dT%H:%M:%S")
    except ValueError:
        return err(CODE_PROFILE, f"local_time 格式不对：{local_time}", secret, ts, fmt_err)

    source = str(payload.get("source") or "").strip()
    if source not in ("manual", "ntp"):
        return err(CODE_PROFILE, f"source 非法：{source}", secret, ts, fmt_err)

    # local_time 是 UTC+8 墙钟；把它按 UTC+8 解释出的秒数必须与 epoch 一致。
    # 对不上 = 设备把时区搞错了，这种数据写进账本只会污染对账口径。
    as_utc8 = parsed.replace(tzinfo=timezone(timedelta(hours=8)))
    if int(as_utc8.timestamp()) != epoch:
        return err(CODE_PROFILE, "epoch 与 local_time(UTC+8) 不一致", secret, ts, fmt_err)

    clock = {
        "epoch": epoch,
        "local_time": local_time,
        "source": source,
        "updated_at": _now_iso(),
    }
    if not get_storage().set_device_clock(device_id, clock):
        return err(CODE_PROFILE, f"设备未登记：{device_id}", secret, ts,
                   "学习助手未连接，正在自动重试")

    print(f"[api] 设备上报时钟：{device_id} {local_time} ({source})")
    return encrypted_response(secret, ts, {
        "server_time": int(time.time()),
        "clock": clock,
    })


@app.get("/api/v1/content/download")
async def api_download(req: Request, token: str = ""):
    """统一签名资产流式下载。响应头含 `Content-Length` 与 `X-File-Sha256`。"""
    device_id = req.headers.get("X-Device-Id", "")
    if not device_id:
        return err(CODE_SIGN, "缺少设备标识")
    secret = _device_secret(device_id)
    if not secret:
        return err(CODE_SIGN, f"设备未登记：{device_id}")
    try:
        rel_path = security.verify_token(token, device_id, secret)
    except security.SecurityError as exc:
        return err(CODE_SIGN, str(exc))

    storage = get_storage()
    target = (storage.root / rel_path).resolve()
    root = storage.root.resolve()
    # 路径白名单防穿越（verify_token 已查一层，这里再查一层实际落盘路径）
    if not str(target).startswith(str(root)) or not target.is_file():
        return err(CODE_SIGN, f"资源不存在或路径非法：{rel_path}")

    sha = hashlib.sha256(target.read_bytes()).hexdigest()
    size = target.stat().st_size

    def stream():
        with open(target, "rb") as f:
            while True:
                chunk = f.read(64 * 1024)
                if not chunk:
                    break
                yield chunk

    return StreamingResponse(
        stream(),
        media_type="application/octet-stream",
        headers={"Content-Length": str(size), "X-File-Sha256": sha},
    )


@app.post("/api/v1/study/solve")
async def api_solve(req: Request):
    """拍题导学（第三级：多模态视觉模型）。"""
    raw = await req.body()
    device_id, secret, failure = _authenticate(req, raw)
    if failure:
        return failure
    try:
        payload = _decrypt_body(raw, secret)
    except security.SecurityError as exc:
        return err(CODE_SIGN, str(exc))

    router = get_router()
    lock = router.lock_for(device_id)
    ts = req.headers.get("X-Timestamp", "")
    if lock.locked():
        return err(4290, "同设备并发请求被拒", secret, ts)
    async with lock:
        try:
            # **线程池**：router.solve 内部是同步 httpx/requests（上游可能慢到 60s）。
            # 直接在 async def 里调它 → **整个事件循环被卡住** → 其它设备的心跳、
            # 管理台取帧、后台天气任务全停摆（同仓库的电子书清洗早就用线程池避过这个坑）。
            data = await run_in_threadpool(router.solve, device_id, payload)
        except RouterError as exc:
            return err(exc.code, str(exc), secret, ts, exc.user_msg)
        except SpeechError as exc:
            return err(exc.code, str(exc), secret, ts)
        except Exception as exc:  # 兜底：不让异常泄到设备端
            return err(CODE_UPSTREAM, f"拍题导学异常：{exc}", secret, ts)
    return encrypted_response(secret, ts, data)


@app.post("/api/v1/study/voice")
async def api_voice(req: Request):
    """语音指令 / 问答 / 卡片追问（三级分流）。"""
    raw = await req.body()
    device_id, secret, failure = _authenticate(req, raw)
    if failure:
        return failure
    try:
        payload = _decrypt_body(raw, secret)
    except security.SecurityError as exc:
        return err(CODE_SIGN, str(exc))

    router = get_router()
    lock = router.lock_for(device_id)
    ts = req.headers.get("X-Timestamp", "")
    if lock.locked():
        return err(4290, "同设备并发请求被拒", secret, ts)
    async with lock:
        try:
            data = await run_in_threadpool(router.voice, device_id, payload)
        except RouterError as exc:
            return err(exc.code, str(exc), secret, ts, exc.user_msg)
        except SpeechError as exc:
            return err(exc.code, str(exc), secret, ts)
        except Exception as exc:
            return err(CODE_UPSTREAM, f"语音指令异常：{exc}", secret, ts)
    return encrypted_response(secret, ts, data)


@app.get("/api/v1/ota/check")
async def api_ota_check(req: Request, device_id: str = "", current_ver: str = ""):
    """单通道固件升级检查（走标准设备签名 Header）。"""
    raw = await req.body()
    device_id = req.headers.get("X-Device-Id", "") or device_id
    timestamp = req.headers.get("X-Timestamp", "")
    signature = req.headers.get("X-Signature", "")
    secret = _device_secret(device_id) if device_id else None
    if not secret:
        return err(CODE_SIGN, "设备未登记")
    try:
        security.verify_request(req.method, req.url.path, timestamp, raw, signature, secret)
    except security.SecurityError as exc:
        return err(CODE_SIGN, str(exc))

    ota = _ota_manager()
    data = ota.check_update(device_id, current_ver)
    if data.get("has_update"):
        rel_path = ota.latest_rel_path()
        token = security.issue_token(device_id, rel_path, secret)
        # 绝对地址：设备端不能自己拼 base（挂载前缀会变），拿到即可直接下载
        data["bin_url"] = (
            f"{settings.public_base_url}/api/v1/content/download?token={token}"
        )
    return encrypted_response(secret, timestamp, data)


# ================================================================ 天气缓存
def _weather_snapshot(device_id: str = "") -> Dict[str, Any]:
    """
    读 `storage/cache/weather.json`（TTL 2 小时）。失败返回空对象，不报错。

    抓取失败时保留上一次缓存继续对外提供；缓存本身缺失或损坏才返回空对象。
    """
    return read_weather_snapshot(device_id or None)


# ================================================================ Admin 会话
#
# 会话**落盘**：服务重启（固件看门狗重建 host 渲染器后会自动重启网关）
# 不该把管理员踢下线 —— 之前会话只在内存里，重启即失效，
# 管理台「真机画面」轮询拿到 401 就停，画布停在最后一帧
# （常常正好是开机画面），看起来像「卡死」。
_SESSION_FILE = Path(__file__).resolve().parents[1] / "data" / "sessions.json"
SESSION_COOKIE = "sg_session"
SESSION_IDLE_TTL = 7 * 24 * 3600  # 个人自用：与绝对有效期对齐（7 天）
SESSION_ABS_TTL = 7 * 24 * 3600  # 7 天绝对过期


def _sessions_load() -> Dict[str, Dict[str, float]]:
    """读回上次进程留下的会话（过期的直接丢掉）。"""
    try:
        raw = json.loads(_SESSION_FILE.read_text(encoding="utf-8"))
    except Exception:
        return {}
    now = time.time()
    out: Dict[str, Dict[str, float]] = {}
    for token, item in (raw or {}).items():
        try:
            created = float(item["created"])
            last = float(item["last"])
        except Exception:
            continue
        if now - created > SESSION_ABS_TTL or now - last > SESSION_IDLE_TTL:
            continue
        out[str(token)] = {"created": created, "last": last}
    return out


def _sessions_save() -> None:
    """把会话写回磁盘（原子替换）。写失败不致命 —— 只是重启后会掉线。"""
    try:
        _SESSION_FILE.parent.mkdir(parents=True, exist_ok=True)
        tmp = _SESSION_FILE.with_suffix(".tmp")
        tmp.write_text(json.dumps(_SESSIONS), encoding="utf-8")
        tmp.replace(_SESSION_FILE)
    except Exception:
        pass


_SESSIONS: Dict[str, Dict[str, float]] = _sessions_load()


def _session_ok(req: Request) -> bool:
    token = req.cookies.get(SESSION_COOKIE, "")
    sess = _SESSIONS.get(token)
    if not sess:
        return False
    now = time.time()
    if now - sess["created"] > SESSION_ABS_TTL:
        _SESSIONS.pop(token, None)
        _sessions_save()
        return False
    if now - sess["last"] > SESSION_IDLE_TTL:
        _SESSIONS.pop(token, None)
        _sessions_save()
        return False
    sess["last"] = now
    return True


def _require_session(req: Request) -> Optional[JSONResponse]:
    if not _session_ok(req):
        return JSONResponse({"ok": False, "msg": "请先登录"}, status_code=401)
    return None


def _require_csrf(req: Request) -> Optional[JSONResponse]:
    """POST 状态修改必须带 `X-Requested-With: XMLHttpRequest`（05 §6.1 CSRF 防护）。"""
    if req.headers.get("X-Requested-With") != "XMLHttpRequest":
        return JSONResponse({"ok": False, "msg": "请求方式不对"}, status_code=403)
    return None


@app.post("/admin/api/login")
async def admin_login(req: Request):
    """管理员密码登录（密码来自 `.env` 的 `ADMIN_PASSWORD`）。"""
    try:
        data = json.loads((await req.body()).decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError):
        return JSONResponse({"ok": False, "msg": "请求格式不对"}, status_code=400)
    password = data.get("password", "")
    expected = os.environ.get("ADMIN_PASSWORD", "")
    if not expected:
        return JSONResponse({"ok": False, "msg": "服务还没配置好"}, status_code=500)
    if not hmac.compare_digest(password, expected):
        return JSONResponse({"ok": False, "msg": "密码不对"}, status_code=401)

    token = secrets.token_urlsafe(32)
    now = time.time()
    _SESSIONS[token] = {"created": now, "last": now}
    _sessions_save()
    resp = JSONResponse({"ok": True, "msg": "登录成功"})
    resp.set_cookie(
        SESSION_COOKIE, token, httponly=True, samesite="strict", max_age=SESSION_ABS_TTL, path="/"
    )
    return resp


@app.post("/admin/api/logout")
async def admin_logout(req: Request):
    """退出登录（清除 Session Cookie）。"""
    token = req.cookies.get(SESSION_COOKIE, "")
    _SESSIONS.pop(token, None)
    _sessions_save()
    resp = JSONResponse({"ok": True, "msg": "已退出"})
    resp.delete_cookie(SESSION_COOKIE, path="/")
    return resp


@app.get("/admin/api/status")
async def admin_status(req: Request):
    """网关状态、配额统计与已接入设备列表。"""
    if (fail := _require_session(req)):
        return fail
    storage = get_storage()
    devices = storage.read_devices()
    quota = storage.read_quota() or {}
    router = get_router()

    tts_dir = storage.tts_cache_dir
    tts_bytes = sum(f.stat().st_size for f in tts_dir.glob("*.wav")) if tts_dir.exists() else 0

    device_list = []
    for did, dev in devices.items():
        entry = quota.get(did) or {}
        device_list.append(
            {
                "device_id": did,
                "last_seen": dev.get("last_seen", ""),
                "registered_at": dev.get("registered_at", ""),
                # **只有状态，没有密钥** —— 密钥绝不回传浏览器（doc/04 §1.2）
                "status": "已接入",
                "used_count": entry.get("used_count", 0),
                "remaining": router.effective_remaining(did),
                "device_reported_remaining": entry.get("device_reported_remaining"),
            }
        )
    return JSONResponse(
        {
            "ok": True,
            "msg": "ok",
            "data": {
                "uptime_seconds": int(time.time() - _START_TIME),
                "device_count": len(devices),
                "tts_cache_mb": round(tts_bytes / 1024 / 1024, 2),
                "daily_quota": settings.daily_quota,
                "devices": device_list,
                "packs": storage.list_pack_ids(),
                "books": storage.list_book_ids(),
                "ota_versions": [v.get("version") for v in _ota_manager().list_versions()],
            },
        }
    )




@app.post("/admin/api/device/unbind")
async def admin_unbind(req: Request):
    """解绑并吊销指定设备密钥。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    device_id = data.get("device_id", "")
    # 原子读-改-写：设备心跳可能同时在写 devices.json（各写各的会互相覆盖）
    def _drop(devices):
        devices.pop(device_id, None)

    get_storage().update_devices(_drop)
    return JSONResponse({"ok": True, "msg": "已解绑"})


@app.post("/admin/api/device/rotate-secret")
async def admin_rotate_secret(req: Request):
    """轮换指定设备密钥（设备需重新登记）。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    device_id = data.get("device_id", "")
    if get_storage().get_device(device_id) is None:
        return JSONResponse({"ok": False, "msg": "这台设备还没登记"}, status_code=404)
    # 吊销旧密钥 —— 设备需重新登记
    def _drop(devices):
        devices.pop(device_id, None)

    get_storage().update_devices(_drop)
    return JSONResponse({"ok": True, "msg": "旧密钥已吊销，请重新登记"})


# ================================================================ 真机画面（虚拟设备）
def _bridge(device_id: str) -> DeviceBridge:
    """虚拟设备的网络层：回环打本机真实设备 API（签名 + 加密信封全走生产实现）。"""
    return DeviceBridge(
        f"http://{settings.host}:{settings.port}",
        device_id,
        lambda: _device_secret(device_id),
    )


# ---------------------------------------------------------------- 固件回显桥
#
# 模拟屏的**唯一画面来源**：host 编译出来的固件 UI 自己的帧。
# 浏览器不再用 JS 重画一套界面 —— 手写界面与固件长得不一样是必然的，
# 删掉它才能保证「固件改一处，模拟屏自动跟着变」。

# host 渲染器可执行文件位置（固件仓内，由 build.sh 产出）
_HOST_RENDER_BIN = Path(
    os.environ.get(
        "ABBOT_HOST_RENDER_BIN",
        str(Path(__file__).resolve().parents[2] / "firmware" / "test" / "host_render" / "build" / "host_render"),
    )
)

_host_render: Optional[HostRenderBridge] = None
_host_render_lock = threading.Lock()


def _host_render_bridge() -> HostRenderBridge:
    global _host_render
    with _host_render_lock:
        if _host_render is None:
            _host_render = HostRenderBridge(_HOST_RENDER_BIN)
        return _host_render


# WASM 产物（固件 UI 在浏览器内直跑）——
# 管理台终态：浏览器加载这里的 abbotsim.js，直接跑固件 UI 的 WASM 产物，
# 帧不再经服务端中转。产物缺失时前端自动回退 host 链路。
#
# 白名单只放 .js/.wasm；文件名不含分隔符，落盘前再校验一次实际路径。
_WASM_DIST = Path(__file__).resolve().parents[2] / "firmware" / "test" / "wasm_render" / "dist"
_WASM_MIME = {
    ".js": "text/javascript; charset=utf-8",
    ".wasm": "application/wasm",
}


@app.get("/admin/api/device-sim/wasm/{name}")
async def admin_device_sim_wasm(name: str):
    """固件 UI 的 WASM 产物（浏览器直跑用）。

    这是编译出来的公开代码，不含用户数据，故不设会话门槛 ——
    <script src> 加载走不了自定义头，挡住反而让前端无法回退。
    """
    if "/" in name or "\\" in name or ".." in name:
        return JSONResponse({"ok": False, "msg": "非法文件名"}, status_code=400)
    mime = _WASM_MIME.get(Path(name).suffix.lower())
    if not mime:
        return JSONResponse({"ok": False, "msg": "只允许 .js / .wasm"}, status_code=404)
    p = (_WASM_DIST / name).resolve()
    try:
        p.relative_to(_WASM_DIST.resolve())
    except ValueError:
        return JSONResponse({"ok": False, "msg": "路径越界"}, status_code=400)
    if not p.is_file():
        return JSONResponse(
            {"ok": False, "msg": "WASM 产物未构建：先跑 firmware/test/wasm_render/build.sh"},
            status_code=404,
        )
    return FileResponse(str(p), media_type=mime, headers={"Cache-Control": "no-store"})


@app.get("/admin/api/device-sim/bootstrap")
async def admin_device_sim_bootstrap(req: Request):
    """模拟屏用的心跳应答 —— 与设备端 /api/v1/sync/bootstrap 同形状。

    设备端那条路要设备级签名 + 加密，浏览器拿不到设备 secret；
    这里由服务端直接给一份明文应答（`weather` 字段），浏览器喂给固件的
    `ui_router_handle_net_reply()` —— 固件的解析、状态机、显示策略不因此改动。

    天气取服务端自己的真实快照（Open-Meteo，后台定时抓、TTL 2 小时）。
    """
    if (fail := _require_session(req)):
        return fail
    return JSONResponse({"weather": _weather_snapshot(""), "offline": False})


# ------------------------------------------------------------------ 帧 → PNG
#
# 为什么加这个（2026-12-09）：
#   原先每帧都是 **原始 RGB565 = 307200 字节**。实测：服务端渲染一帧只要
#   **5ms**，慢的从来不是渲染，而是**传输** —— 每 700ms 一次轮询就是
#   持续 425 KB/s 的下行；经公网反代后，一个 300KB 的响应能把连接占住
#   几百毫秒，手势请求排在它后面 → 「点了没反应」。
#
#   PNG 让这一帧从 300KB 变成几十 KB；浏览器还能用**原生解码器**
#   （createImageBitmap），省掉前端那段 15 万次迭代的 JS 逐像素转换。
#
#   没有 Pillow / numpy 也能做：**zlib + struct** 是标准库。
#   RGB565 → RGB888 的转换用 slice 赋值走 C 层，比逐像素 Python 循环快一个量级。
#
#   再加一层**帧缓存**：画面没变时直接复用上次的 PNG ——
#   静态看屏时服务端几乎零成本，浏览器每次只下几十 KB。

_PNG_CACHE_LOCK = threading.Lock()
_PNG_CACHE_KEY = b""
_PNG_CACHE_BYTES = b""
_PNG_CACHE_ETAG = ""

# RGB565 分量 → 8bit 的查表（32 / 64 / 32 项）
_R5 = bytes((i * 255 // 31) for i in range(32))
_G6 = bytes((i * 255 // 63) for i in range(64))
_B5 = _R5


def _encode_png_rgb565(raw: bytes) -> bytes:
    """RGB565（线序：byte0=高字节）→ PNG（RGB888）。

    纯标准库（zlib + struct），无 Pillow / numpy 依赖。
    """
    n = FRAME_W * FRAME_H
    hi = raw[0 : 2 * n : 2]   # 高字节：RRRRR GGG
    lo = raw[1 : 2 * n : 2]   # 低字节：GGG BBBBB
    # 高字节里 R 是 bit7..3，G 是 bit2..0；低字节里 G 是 bit7..5，B 是 bit4..0
    r = bytes(map(_R5.__getitem__, (b >> 3 for b in hi)))
    g = bytes(map(_G6.__getitem__, ((b & 0x07) << 3 | (c >> 5) for b, c in zip(hi, lo))))
    b = bytes(map(_B5.__getitem__, (c & 0x1F for c in lo)))
    rgb = bytearray(3 * n)
    rgb[0::3] = r
    rgb[1::3] = g
    rgb[2::3] = b
    # PNG 每行前置一个 filter 字节（0 = None）
    row_bytes = FRAME_W * 3
    lines = [b"\x00" + bytes(rgb[y * row_bytes : (y + 1) * row_bytes]) for y in range(FRAME_H)]
    raw_scan = b"".join(lines)

    def chunk(tag: bytes, data: bytes) -> bytes:
        return (
            struct.pack(">I", len(data))
            + tag
            + data
            + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
        )

    ihdr = struct.pack(">IIBBBBB", FRAME_W, FRAME_H, 8, 2, 0, 0, 0)
    # compress_level=1：这类 UI 图像压缩率本来就一般，高压缩级别只是白烧 CPU
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(raw_scan, 1))
        + chunk(b"IEND", b"")
    )


def _frame_png(raw: bytes) -> bytes:
    """带缓存的 PNG 编码：画面没变就直接复用上一次的结果。"""
    global _PNG_CACHE_KEY, _PNG_CACHE_BYTES, _PNG_CACHE_ETAG
    with _PNG_CACHE_LOCK:
        if raw == _PNG_CACHE_KEY:
            return _PNG_CACHE_BYTES
    png = _encode_png_rgb565(raw)
    with _PNG_CACHE_LOCK:
        _PNG_CACHE_KEY = raw
        _PNG_CACHE_BYTES = png
        _PNG_CACHE_ETAG = hashlib.sha1(raw).hexdigest()[:16]
    return png


def _frame_response(req: Request, raw: bytes) -> Response:
    """一帧的统一出口：默认原始 RGB565（脚本/基准帧在用），`?fmt=png` 走 PNG。

    PNG 走 **ETag**：画面没变时服务端回 304，浏览器不重下 body →
    静态看屏时下行带宽直接归零（每帧 120KB → 0 字节）。
    """
    fmt = str(req.query_params.get("fmt") or "").lower()
    if fmt != "png":
        return Response(
            content=raw,
            media_type="application/octet-stream",
            headers={
                "X-Frame-Width": str(FRAME_W),
                "X-Frame-Height": str(FRAME_H),
                "X-Frame-Byte-Order": FRAME_BYTE_ORDER,
                "Cache-Control": "no-store",
            },
        )
    png = _frame_png(raw)
    etag = _PNG_CACHE_ETAG
    if req.headers.get("if-none-match", "").strip() == etag:
        return Response(status_code=304, headers={"ETag": etag, "Cache-Control": "no-cache"})
    return Response(
        content=png,
        media_type="image/png",
        headers={"ETag": etag, "Cache-Control": "no-cache"},
    )


@app.get("/admin/api/device-sim/frame")
async def admin_device_sim_frame(req: Request):
    """取一帧固件 UI 画面（原始 RGB565 字节）。

    响应体是二进制，不是 JSON —— 浏览器用 `createImageBitmap` + `ImageData` 解。
    字节序说明在 `X-Frame-Byte-Order` 头里：LVGL 8 的 LV_COLOR_16_SWAP 1
    → 内存里就是上屏线序（byte0 = RRRRR GGG，byte1 = GGG BBBBB）。
    """
    if (fail := _require_session(req)):
        return fail
    bridge = _host_render_bridge()
    if not bridge.available():
        return JSONResponse(
            {"ok": False, "msg": "固件回显未就绪：host 渲染器尚未构建"}, status_code=503
        )
    try:
        frame = await run_in_threadpool(bridge.frame)
    except HostRenderError as exc:
        return JSONResponse({"ok": False, "msg": f"固件回显失败：{exc}"}, status_code=503)
    return _frame_response(req, frame)


@app.post("/admin/api/device-sim/gesture")
async def admin_device_sim_gesture(req: Request):
    """把一个摇杆/键盘手势送进**固件自己的**手势入口，返回处理后的新画面。

    手势直接进 `ui_router_handle_gesture()`（固件源码里的真入口），
    不是另写一套导航逻辑 —— 所以模拟屏的交互与真机完全一致。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    gesture = str(data.get("gesture") or "").strip().upper()
    bridge = _host_render_bridge()
    if not bridge.available():
        return JSONResponse(
            {"ok": False, "msg": "固件回显未就绪：host 渲染器尚未构建"}, status_code=503
        )
    try:
        frame = await run_in_threadpool(bridge.gesture, gesture)
    except HostRenderError as exc:
        return JSONResponse({"ok": False, "msg": f"固件回显失败：{exc}"}, status_code=400)
    return _frame_response(req, frame)


@app.post("/admin/api/device-sim/joystick")
async def admin_device_sim_joystick(req: Request):
    """把一个**摇杆事件**送进固件的真入口 `ui_router_handle_joystick()`。

    为什么不是直接发 gesture：
        真机链路是 HAL(hal_joystick.cpp) → joystick_event_t →
        ui_router_handle_joystick() → ui_router_handle_gesture()。
        HAL 那一层负责**按压归类**（30ms 消抖 / 400ms 进连发 / 150ms 连发周期 /
        600ms 长按），UI 层严禁自行计时。浏览器若自己发 gesture，
        就把 HAL 的职责搬到了浏览器 —— 手感迟早与真机分家。
        所以这里收的是**事件**，由 host 侧按同一套规则归类后再进固件。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    event = str(data.get("event") or "").strip().upper()
    hold_ms = int(data.get("hold_ms") or 0)
    bridge = _host_render_bridge()
    if not bridge.available():
        return JSONResponse(
            {"ok": False, "msg": "固件回显未就绪：host 渲染器尚未构建"}, status_code=503
        )
    try:
        frame = await run_in_threadpool(bridge.joystick, event, hold_ms)
    except HostRenderError as exc:
        return JSONResponse({"ok": False, "msg": f"固件回显失败：{exc}"}, status_code=400)
    return _frame_response(req, frame)


@app.post("/admin/api/device-sim/page")
async def admin_device_sim_page(req: Request):
    """直达任意页面（调试用）。

    走固件自己的 `ui_router_go()` / `ui_router_go_book()` ——
    光标复位、数据刷新都在固件函数里，不在这里另造一套。
    id < 100 = 14 个主页面；>= 100 = 书籍子页面（PAGE_BOOKSHELF 起）。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    try:
        page_id = int(data.get("page"))
    except (TypeError, ValueError):
        return JSONResponse({"ok": False, "msg": "页面 id 不合法"}, status_code=400)
    bridge = _host_render_bridge()
    if not bridge.available():
        return JSONResponse(
            {"ok": False, "msg": "固件回显未就绪：host 渲染器尚未构建"}, status_code=503
        )
    try:
        frame = await run_in_threadpool(bridge.go_page, page_id)
    except HostRenderError as exc:
        return JSONResponse({"ok": False, "msg": f"固件回显失败：{exc}"}, status_code=400)
    return Response(
        content=frame,
        media_type="application/octet-stream",
        headers={
            "X-Frame-Width": str(FRAME_W),
            "X-Frame-Height": str(FRAME_H),
            "X-Frame-Byte-Order": FRAME_BYTE_ORDER,
            "Cache-Control": "no-store",
        },
    )


@app.post("/admin/api/device-sim/reply")
async def admin_device_sim_reply(req: Request):
    """灌一条云端应答（调试固件内容用）。

    走固件自己的 `ui_router_handle_net_reply()` —— 与真机收到网关应答时
    的入口是同一个，解析、状态机、显示策略一行不改。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    try:
        biz_code = int(data.get("biz_code") or 0)
    except (TypeError, ValueError):
        return JSONResponse({"ok": False, "msg": "业务码不合法"}, status_code=400)
    payload = data.get("payload")
    if not isinstance(payload, str) or not payload.strip():
        return JSONResponse({"ok": False, "msg": "应答内容为空"}, status_code=400)
    bridge = _host_render_bridge()
    if not bridge.available():
        return JSONResponse(
            {"ok": False, "msg": "固件回显未就绪：host 渲染器尚未构建"}, status_code=503
        )
    try:
        frame = await run_in_threadpool(bridge.net_reply, biz_code, payload)
    except HostRenderError as exc:
        return JSONResponse({"ok": False, "msg": f"固件回显失败：{exc}"}, status_code=400)
    return Response(
        content=frame,
        media_type="application/octet-stream",
        headers={
            "X-Frame-Width": str(FRAME_W),
            "X-Frame-Height": str(FRAME_H),
            "X-Frame-Byte-Order": FRAME_BYTE_ORDER,
            "Cache-Control": "no-store",
        },
    )


@app.post("/admin/api/device-sim/clock")
async def admin_device_sim_clock(req: Request):
    """钉死模拟屏时钟（像素级比对的前提）。

    固件里的日期/课表/宵禁/番茄钟全走 time(NULL)。
    时钟不钉死，host 与真机永远差着几分钟，逐像素比对无从谈起。
    epoch <= 0 → 回到系统实时钟。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    try:
        epoch = int(data.get("epoch") or 0)
    except (TypeError, ValueError):
        return JSONResponse({"ok": False, "msg": "时间戳不合法"}, status_code=400)
    bridge = _host_render_bridge()
    if not bridge.available():
        return JSONResponse(
            {"ok": False, "msg": "固件回显未就绪：host 渲染器尚未构建"}, status_code=503
        )
    try:
        frame = await run_in_threadpool(bridge.set_clock, epoch)
    except HostRenderError as exc:
        return JSONResponse({"ok": False, "msg": f"固件回显失败：{exc}"}, status_code=400)
    return Response(
        content=frame,
        media_type="application/octet-stream",
        headers={
            "X-Frame-Width": str(FRAME_W),
            "X-Frame-Height": str(FRAME_H),
            "X-Frame-Byte-Order": FRAME_BYTE_ORDER,
            "Cache-Control": "no-store",
        },
    )


@app.post("/admin/api/device-sim/device")
async def admin_device_sim_device(req: Request):
    """换一台「设备」：出厂裸机（首次开机流程）/ 已配网已联网。

    改的是**设备的初始状态**（像换了一台新机器），界面与流程仍由固件跑。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    raw = await req.body()
    try:
        data = json.loads(raw.decode("utf-8")) if raw else {}
    except (ValueError, UnicodeDecodeError):
        data = {}
    state = str(data.get("state", "")).strip().lower()
    if state not in ("bare", "online"):
        return JSONResponse({"ok": False, "msg": "未知设备状态"}, status_code=400)
    bridge = _host_render_bridge()
    if not bridge.available():
        return JSONResponse(
            {"ok": False, "msg": "固件回显未就绪：host 渲染器尚未构建"}, status_code=503
        )
    # 模拟 TF 卡里的设备档案也跟着改：裸机 = 未登记，已联网 = 已登记
    try:
        prof = get_storage().root / "sim" / "config" / "profile.json"
        prof.parent.mkdir(parents=True, exist_ok=True)
        doc = {}
        if prof.is_file():
            try:
                doc = json.loads(prof.read_text(encoding="utf-8"))
            except Exception:
                doc = {}
        doc["paired"] = (state == "online")
        prof.write_text(json.dumps(doc, ensure_ascii=False, indent=2), encoding="utf-8")
    except Exception:
        pass
    try:
        frame = await run_in_threadpool(bridge.device_state, state)
    except HostRenderError as exc:
        return JSONResponse({"ok": False, "msg": f"固件回显失败：{exc}"}, status_code=400)
    return Response(
        content=frame,
        media_type="application/octet-stream",
        headers={
            "X-Frame-Width": str(FRAME_W),
            "X-Frame-Height": str(FRAME_H),
            "X-Frame-Byte-Order": FRAME_BYTE_ORDER,
            "Cache-Control": "no-store",
        },
    )


@app.post("/admin/api/device-sim/wifi-aps")
async def admin_device_sim_wifi_aps(req: Request):
    """注入「扫描到的无线热点」—— 模拟无线电环境，不是伪造界面。

    格式：``SSID:信号dBm:是否加密;SSID2:-60:1``（真机扫到什么就是什么）。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    raw = await req.body()
    try:
        data = json.loads(raw.decode("utf-8")) if raw else {}
    except (ValueError, UnicodeDecodeError):
        data = {}
    aps = str(data.get("aps", ""))
    bridge = _host_render_bridge()
    if not bridge.available():
        return JSONResponse(
            {"ok": False, "msg": "固件回显未就绪：host 渲染器尚未构建"}, status_code=503
        )
    try:
        frame = await run_in_threadpool(bridge.wifi_aps, aps)
    except HostRenderError as exc:
        return JSONResponse({"ok": False, "msg": f"固件回显失败：{exc}"}, status_code=400)
    return Response(
        content=frame,
        media_type="application/octet-stream",
        headers={
            "X-Frame-Width": str(FRAME_W),
            "X-Frame-Height": str(FRAME_H),
            "X-Frame-Byte-Order": FRAME_BYTE_ORDER,
            "Cache-Control": "no-store",
        },
    )


@app.post("/admin/api/device-sim/wifi-result")
async def admin_device_sim_wifi_result(req: Request):
    """设定下一次 Wi-Fi 连接的结果（成功 / 失败）。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    raw = await req.body()
    try:
        data = json.loads(raw.decode("utf-8")) if raw else {}
    except (ValueError, UnicodeDecodeError):
        data = {}
    ok = bool(data.get("ok", True))
    bridge = _host_render_bridge()
    if not bridge.available():
        return JSONResponse(
            {"ok": False, "msg": "固件回显未就绪：host 渲染器尚未构建"}, status_code=503
        )
    try:
        frame = await run_in_threadpool(bridge.wifi_result, ok)
    except HostRenderError as exc:
        return JSONResponse({"ok": False, "msg": f"固件回显失败：{exc}"}, status_code=400)
    return Response(
        content=frame,
        media_type="application/octet-stream",
        headers={
            "X-Frame-Width": str(FRAME_W),
            "X-Frame-Height": str(FRAME_H),
            "X-Frame-Byte-Order": FRAME_BYTE_ORDER,
            "Cache-Control": "no-store",
        },
    )


@app.post("/admin/api/device-sim/reset")
async def admin_device_sim_reset(req: Request):
    """复位模拟屏到首页（丢掉当前导航状态）。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    bridge = _host_render_bridge()
    if not bridge.available():
        return JSONResponse(
            {"ok": False, "msg": "固件回显未就绪：host 渲染器尚未构建"}, status_code=503
        )
    try:
        frame = await run_in_threadpool(bridge.reset)
    except HostRenderError as exc:
        return JSONResponse({"ok": False, "msg": f"固件回显失败：{exc}"}, status_code=400)
    return Response(
        content=frame,
        media_type="application/octet-stream",
        headers={
            "X-Frame-Width": str(FRAME_W),
            "X-Frame-Height": str(FRAME_H),
            "X-Frame-Byte-Order": FRAME_BYTE_ORDER,
            "Cache-Control": "no-store",
        },
    )


@app.post("/admin/api/device-sim/activate")
async def admin_device_sim_activate(req: Request):
    """虚拟设备登记：**零码**，服务端直接幂等签发密钥。

    与真机走同一条路（`storage.register_device`）—— 不需要人工配对码。
    密钥**不回传浏览器**（浏览器跑在明文 HTTP 上算不了签名）；密钥留在服务端，
    浏览器只管发意图。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    device_id = str(data.get("device_id") or "").strip()
    if not device_id:
        return JSONResponse({"ok": False, "msg": "缺少设备标识"}, status_code=400)
    # 管理台通道（管理员已登录）→ force：可以无条件取密钥。
    secret_hex, created, refused = get_storage().register_device(device_id, force=True)
    if not secret_hex:
        return JSONResponse({"ok": False, "msg": "登记失败"}, status_code=400)
    return JSONResponse(
        {
            "ok": True,
            "msg": "ok",
            "data": {"device_id": device_id, "created": created},
        }
    )


@app.post("/admin/api/device-sim/call")
async def admin_device_sim_call(req: Request):
    """虚拟设备发起一次真实设备端请求。

    签名、信封加密、响应验签全部在服务端按 05 §3.2 执行；浏览器只收到解密后的
    业务数据与调试层信息（时间戳 / 签名 / 验签结果）。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    device_id = str(data.get("device_id") or "").strip()
    method = str(data.get("method") or "POST").upper()
    path = str(data.get("path") or "").strip()
    payload = data.get("payload") or {}
    if not device_id or not path:
        return JSONResponse({"ok": False, "msg": "参数不全"}, status_code=400)
    try:
        result = await _bridge(device_id).call(method, path, payload)
    except BridgeError as exc:
        return JSONResponse({"ok": False, "msg": str(exc)}, status_code=400)
    return JSONResponse({"ok": True, "msg": "ok", "data": result})


# 最近一次真实扫描（30 秒内复用）：模拟连接时不必再扫一次 `iw`。
_LAST_SCAN = {"t": 0.0, "aps": []}


@app.get("/admin/api/device-sim/wifi")
async def admin_device_sim_wifi(req: Request):
    """扫周边热点（真实调用 `iw` / `nmcli`）。"""
    if (fail := _require_session(req)):
        return fail
    aps = await scan_wifi()
    _LAST_SCAN["t"] = time.time()
    _LAST_SCAN["aps"] = aps
    return JSONResponse({"ok": True, "msg": "ok", "data": {"aps": aps}})


@app.post("/admin/api/device-sim/wifi-connect")
async def admin_device_sim_wifi_connect(req: Request):
    """模拟一次 Wi-Fi 连接（真机是 ESP32 驱动，这里只回结果）。

    判定规则贴近真机：热点必须在**真实扫描结果**里；加密热点必须给密码。
    密码本身无法离线校验，所以「密码错」这一支由扫描结果里找不到该热点来代表。
    """
    if (fail := _require_session(req)):
        return fail
    raw = await req.body()
    try:
        data = json.loads(raw.decode("utf-8")) if raw else {}
    except (ValueError, UnicodeDecodeError):
        data = {}
    ssid = str(data.get("ssid", "")).strip()
    password = str(data.get("password", ""))
    if not ssid:
        return JSONResponse({"ok": False, "msg": "未选择无线网络"}, status_code=400)
    aps = _LAST_SCAN["aps"] if (time.time() - _LAST_SCAN["t"] < 30) else await scan_wifi()
    hit = next((a for a in aps if a.get("ssid") == ssid), None)
    if hit is None:
        return JSONResponse({"ok": False, "msg": "附近没搜到无线网络，靠近路由器再试一次"}, status_code=200)
    if hit.get("locked") and not password:
        return JSONResponse({"ok": False, "msg": "无线网络连接失败，请核对密码"}, status_code=200)
    return JSONResponse({"ok": True, "msg": "ok",
                         "data": {"ssid": ssid, "connected": True}})


@app.get("/admin/api/device-sim/pack-cards")
async def admin_device_sim_pack_cards(req: Request):
    """解出学科包卡片正文（设备侧用 `device_secret[0:16]` 解密 `cards.enc`）。"""
    if (fail := _require_session(req)):
        return fail
    device_id = req.query_params.get("device_id", "")
    pack_id = req.query_params.get("pack_id", "")
    secret = _device_secret(device_id)
    if not secret:
        return JSONResponse({"ok": False, "msg": "设备还没登记"}, status_code=400)
    try:
        cards = read_pack_cards(get_storage().root, pack_id, secret)
    except (FileNotFoundError, ValueError) as exc:
        return JSONResponse({"ok": False, "msg": str(exc)}, status_code=404)
    return JSONResponse({"ok": True, "msg": "ok", "data": {"cards": cards}})


@app.post("/admin/api/quota/reset")
async def admin_quota_reset(req: Request):
    """手动重置指定设备当日导学配额（原子清零）。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    device_id = data.get("device_id", "")
    storage = get_storage()

    # 原子读-改-写：别把刚扣的次数抹掉
    def _reset(ledger):
        entry = ledger.get(device_id) or {}
        entry["date"] = time.strftime("%Y-%m-%d", time.localtime())
        entry["used_count"] = 0
        entry["charged_sessions"] = []
        ledger[device_id] = entry

    storage.update_quota(_reset)
    return JSONResponse({"ok": True, "msg": "配额已重置"})


@app.get("/admin/api/config")
async def admin_config_get(req: Request):
    """读取配置（**脱敏** —— 密钥永不回显完整明文）。"""
    if (fail := _require_session(req)):
        return fail
    return JSONResponse({"ok": True, "msg": "ok", "data": _masked_config()})


@app.post("/admin/api/config")
async def admin_config_post(req: Request):
    """热更新 `config.yaml`（API 地址 / 密钥 / 模型名 / 默认配额）。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    if not data:
        return JSONResponse({"ok": False, "msg": "配置不能为空"}, status_code=400)

    raw = settings.raw
    # 只接受白名单字段，避免前端注入任意配置
    if "api_base_url" in data:
        raw.setdefault("ai", {})["base_url"] = str(data["api_base_url"])
    if "text_model" in data:
        raw.setdefault("ai", {})["text_model"] = str(data["text_model"])
    if "vision_model" in data:
        raw.setdefault("ai", {})["vision_model"] = str(data["vision_model"])
    if "daily_quota" in data:
        try:
            raw.setdefault("quota", {})["daily_limit"] = int(data["daily_quota"])
        except (TypeError, ValueError):
            return JSONResponse({"ok": False, "msg": "配额要填数字"}, status_code=400)
    if not settings.save(raw):
        return JSONResponse({"ok": False, "msg": "保存失败"}, status_code=500)
    return JSONResponse({"ok": True, "msg": "已保存并生效"})


@app.post("/admin/api/cache/tts/clear")
async def admin_clear_tts(req: Request):
    """清空本地 TTS 音频缓存。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    removed = 0
    for f in get_storage().tts_cache_dir.glob("*.wav"):
        try:
            f.unlink()
            removed += 1
        except OSError:
            pass
    return JSONResponse({"ok": True, "msg": f"已清理 {removed} 个缓存"})


@app.get("/admin/api/schedule/get")
async def admin_schedule_get(req: Request):
    """读取服务端保存的课表 JSON。"""
    if (fail := _require_session(req)):
        return fail
    return JSONResponse({"ok": True, "msg": "ok", "data": get_storage().read_schedule() or {}})


@app.post("/admin/api/schedule/parse")
async def admin_schedule_parse(req: Request):
    """
    AI 解析原始课表文本 → 结构化 `days` / `period_times`（**预览第一步**，不落盘）。

    视觉/文本模型尚未配置时如实报错，不返回假数据。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    text = str(data.get("text", "")).strip()
    if not text:
        return JSONResponse({"ok": False, "msg": "没有可解析的内容"}, status_code=400)

    router = get_router()
    system_prompt = (
        "你是课表结构化助手。请把输入的课表文本解析为严格 JSON："
        '{"days": {"周一": [{"period": 1, "subject": "语文", "teacher": ""}]}, '
        '"period_times": [{"period": 1, "start": "08:00", "end": "08:45"}]}。'
        "只输出 JSON，不要解释。"
    )
    try:
        raw = router._text_call(system_prompt, text)
    except RouterError as exc:
        return JSONResponse({"ok": False, "msg": f"解析失败：{exc}"}, status_code=502)
    try:
        parsed = json.loads(raw.strip().strip("`"))
    except json.JSONDecodeError:
        return JSONResponse({"ok": False, "msg": "解析结果不是合法 JSON"}, status_code=502)
    return JSONResponse({"ok": True, "msg": "ok", "data": parsed})


@app.post("/admin/api/schedule/save")
async def admin_schedule_save(req: Request):
    """确认保存正式课表（预览第二步）→ `storage/schedules/latest.json`。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    if not data.get("days"):
        return JSONResponse({"ok": False, "msg": "课表内容不能为空"}, status_code=400)
    # 固件按**数字星期**查 days（`"1"`~""7"），服务端解析出来的是中文键
    # （"周一"）—— 键对不上，设备永远查不到当天的课。保存前统一翻成数字。
    days = get_storage().normalize_schedule_days(data.get("days"))
    if not days:
        return JSONResponse(
            {"ok": False, "msg": "课表的星期键认不出来（要用「周一」或 1~7）"},
            status_code=400,
        )
    schedule = {
        "schema_version": 1,
        "updated_at": int(time.time()),
        "days": days,
        "period_times": data.get("period_times", []),
        "weekend": data.get("weekend", [6, 7]),
        "holidays": data.get("holidays", []),
    }
    # 学期起始日决定单双周（week_type: OD / EV）。AI 解析不一定会给，
    # 没给的话按"每天都上"处理（have_week_parity=false → 不过滤）。
    sem = str(data.get("semester_start_date") or "").strip()
    if sem:
        schedule["semester_start_date"] = sem
    if not get_storage().write_schedule(schedule):
        return JSONResponse({"ok": False, "msg": "保存失败"}, status_code=500)
    return JSONResponse({"ok": True, "msg": "课表已保存，设备下次心跳自动拉取"})


@app.post("/admin/api/packs/preview")
async def admin_packs_preview(req: Request):
    """AI 拆解讲义为阶梯卡片（预览第一步，不打包）。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    text = str(data.get("text", "")).strip()
    if not text:
        return JSONResponse({"ok": False, "msg": "没有可拆解的内容"}, status_code=400)

    router = get_router()
    system_prompt = (
        "你是讲义拆解助手。把输入讲义拆成阶梯教学卡片，输出严格 JSON 数组："
        '[{"id":"c001","q":"题干","h1":"第一层提示","h2":"第二层提示","ans":"答案"}]。'
        "只输出 JSON。"
    )
    try:
        raw = router._text_call(system_prompt, text)
    except RouterError as exc:
        return JSONResponse({"ok": False, "msg": f"拆解失败：{exc}"}, status_code=502)
    try:
        cards = json.loads(raw.strip().strip("`"))
    except json.JSONDecodeError:
        return JSONResponse({"ok": False, "msg": "拆解结果不是合法 JSON"}, status_code=502)
    if not isinstance(cards, list):
        return JSONResponse({"ok": False, "msg": "拆解结果格式不对"}, status_code=502)
    for idx, card in enumerate(cards):
        card.setdefault("id", f"c{idx + 1:03d}")
    return JSONResponse({"ok": True, "msg": "ok", "data": cards})


@app.post("/admin/api/packs/build")
async def admin_packs_build(req: Request):
    """
    加密打包学科包（预览第二步）。

    同时写明文 `source.json`（供语音追问上下文）；
    `device_id` 非空 → 用其 `device_secret[0:16]` 加密、`key_type="device"`；
    否则用 `STUDY_DEMO_KEY_16`、`key_type="demo"`。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    pack_id = str(data.get("pack_id", "")).strip()
    name = str(data.get("name", "")).strip() or pack_id
    device_id = str(data.get("device_id", "")).strip()
    if not pack_id:
        return JSONResponse({"ok": False, "msg": "学科包编号不能为空"}, status_code=400)

    # 卡片来源：前端微调后的列表，或原始文本
    raw_cards = data.get("cards")
    if isinstance(raw_cards, list) and raw_cards:
        # 知识点整理形态（doc/05 §2.4）：正面 = question，背面 = answer，
        # hint = AI 辅助说明（可选），chapter = 章节归属键（可选）。
        # 旧字段（q/ans/h1/h2/analysis）仍然认，提示与解析合并进 hint。
        cards = [
            {
                "id": c.get("id", f"c{i:04d}"),
                "question": c.get("question", c.get("q", "")),
                "answer": c.get("answer", c.get("ans", "")),
                "hint": c.get("hint", "") or " ".join(
                    str(x) for x in (
                        c.get("h1", c.get("hint1", "")),
                        c.get("h2", c.get("hint2", "")),
                        c.get("analysis", ""),
                    ) if str(x).strip()
                ),
                "chapter": c.get("chapter", ""),
            }
            for i, c in enumerate(raw_cards)
        ]
    else:
        cards = parse_source_text(str(data.get("text", "")))
    if not cards:
        return JSONResponse({"ok": False, "msg": "没有可打包的卡片"}, status_code=400)

    if device_id:
        secret = _device_secret(device_id)
        if not secret:
            return JSONResponse({"ok": False, "msg": "这台设备还没登记"}, status_code=404)
        key_type, device_secret = "device", secret
    else:
        key_type, device_secret = "demo", None

    try:
        built = build_pack(
            pack_id=pack_id,
            name=name,
            cards=cards,
            key_type=key_type,
            device_secret_hex=device_secret,
        )
    except PackBuildError as exc:
        return JSONResponse({"ok": False, "msg": f"打包失败：{exc}"}, status_code=400)

    storage = get_storage()
    storage.write_pack_file(pack_id, "cards.enc", built["cards.enc"])
    storage.write_pack_file(pack_id, "index.idx", built["index.idx"])
    storage.write_pack_file(pack_id, "meta.json", built["meta.json"])
    storage.write_pack_file(pack_id, "source.json", built["source.json"])
    # ⚠️ data 里同时给 card_count 与 total_cards：
    #    meta.json 的字段名是 card_count（固件端也读它），
    #    但管理台前端历史上读的是 total_cards —— 不给就会显示「0 张卡片」。
    #    两个都给，前端读哪个都对。
    meta_out = dict(built["meta"])
    meta_out["total_cards"] = meta_out.get("card_count", 0)
    return JSONResponse({"ok": True, "msg": "打包完成", "data": meta_out})


# ── 电子书上传的三道闸 ─────────────────────────────────────────────
#
# 为什么要闸：清洗是**纯 CPU 密集**的本地活（解 zip / 解 PDF / 提文字）。
# 以前它在事件循环里同步跑 —— 一本几百页的书能把整个面板堵死，
# 别的接口（固件回显、天气）一起跟着挂，浏览器只看到 "Failed to fetch"。
#
# 三道闸：① 文件大小  ② 页数（在清洗器里）  ③ 整体超时
# 清洗本身放到**线程池**跑 —— 它再慢也只占一个线程，不占事件循环。
BOOK_UPLOAD_MAX_BYTES = int(
    float(settings.section("books").get("max_upload_mb", 80)) * 1024 * 1024
)
BOOK_CLEAN_TIMEOUT_SECONDS = int(
    settings.section("books").get("clean_timeout_seconds", 180)
)


@app.get("/admin/api/books")
async def admin_books_list(req: Request):
    """已入库的电子书列表（管理台「电子书」页用）。"""
    if (fail := _require_session(req)):
        return fail
    storage = get_storage()
    items = []
    for bid in storage.list_book_ids():
        files = storage.list_book_files(bid)
        chars = 0
        toc_sections = 0
        size = 0
        for fname in files:
            try:
                data = storage.read_book_file(bid, fname)
            except Exception:
                continue
            size += len(data)
            if fname.endswith(".txt"):
                chars = len(data.decode("utf-8", "ignore"))
            elif fname.endswith(".toc"):
                # `.toc` 是**逐行**格式（`标题|字节偏移`）—— 与固件端一致。
                # 数非空行就是章节数。
                toc_sections = sum(
                    1 for ln in data.decode("utf-8", "ignore").splitlines() if ln.strip()
                )
        items.append({
            "book_id": bid,
            "chars": chars,
            "sections": toc_sections,
            "files": files,
            "bytes": size,
        })
    return JSONResponse({"ok": True, "data": items})


@app.post("/admin/api/books/delete")
async def admin_books_delete(req: Request):
    """删掉一本已入库的电子书（`books/<book_id>/` 整个目录）。

    设备端那份不会自动消失 —— 设备下一轮同步时按服务端的书目清单清理。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    book_id = str(data.get("book_id") or "").strip()
    if not book_id:
        return JSONResponse({"ok": False, "msg": "没指定书名"}, status_code=400)
    storage = get_storage()
    if not storage.delete_book(book_id):
        return JSONResponse({"ok": False, "msg": f"删不掉：{book_id}"}, status_code=404)
    return JSONResponse({"ok": True, "msg": f"已删除 {book_id}"})


@app.get("/admin/api/packs")
async def admin_packs_list(req: Request):
    """已打包的学科包列表（管理台「学科包」页用）。

    与电子书列表同一套口径：名字、卡片数、字节数，外加 pack_id（设备端认它）。
    """
    if (fail := _require_session(req)):
        return fail
    return JSONResponse({"ok": True, "data": get_storage().list_pack_infos()})


@app.post("/admin/api/packs/delete")
async def admin_packs_delete(req: Request):
    """删掉一个已打包的学科包（`packs/<pack_id>/` 整个目录）。

    设备端那份不会自动消失 —— 设备下一轮同步时按服务端的包清单清理
    （`packs_manifest`）。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    pack_id = str(data.get("pack_id") or "").strip()
    if not pack_id:
        return JSONResponse({"ok": False, "msg": "没指定学科包编号"}, status_code=400)
    storage = get_storage()
    if not storage.delete_pack(pack_id):
        return JSONResponse({"ok": False, "msg": f"删不掉：{pack_id}"}, status_code=404)
    return JSONResponse({"ok": True, "msg": f"已删除 {pack_id}"})


@app.post("/admin/api/books/clean")
async def admin_books_clean(req: Request, file: UploadFile = File(...)):
    """纯本地清洗电子书（**零 AI 调用**）→ `storage/books/`。

    清洗走线程池 + 大小/页数/超时三道闸 —— 一本厚书不会把面板拖死。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    # ① 大小闸：多读一个字节，超了立刻拒（不把整本书吃进内存）
    raw = await file.read(BOOK_UPLOAD_MAX_BYTES + 1)
    if len(raw) > BOOK_UPLOAD_MAX_BYTES:
        return JSONResponse(
            {
                "ok": False,
                "msg": (
                    f"文件太大（上限 {BOOK_UPLOAD_MAX_BYTES // (1024 * 1024)}MB）"
                    "—— 请拆成几本再传"
                ),
            },
            status_code=400,
        )
    if not raw:
        return JSONResponse({"ok": False, "msg": "文件是空的"}, status_code=400)
    suffix = Path(file.filename or "").suffix.lower()
    book_id = Path(file.filename or "book").stem
    try:
        # ② ③ 线程池 + 超时：清洗再慢也只占一个线程，事件循环始终能应答别的请求
        result = await asyncio.wait_for(
            run_in_threadpool(clean_book_data, raw, suffix, book_id, book_id),
            timeout=BOOK_CLEAN_TIMEOUT_SECONDS,
        )
    except asyncio.TimeoutError:
        return JSONResponse(
            {
                "ok": False,
                "msg": (
                    f"清洗超时（超过 {BOOK_CLEAN_TIMEOUT_SECONDS} 秒）—— "
                    "这份文件太大或太复杂，换一本试试"
                ),
            },
            status_code=504,
        )
    except BookCleanError as exc:
        return JSONResponse({"ok": False, "msg": str(exc)}, status_code=400)

    storage = get_storage()
    storage.write_book_file(result["book_id"], f"{result['book_id']}.txt", result["txt"])
    storage.write_book_file(result["book_id"], f"{result['book_id']}.toc", result["toc"])
    return JSONResponse({"ok": True, "msg": "清洗完成", "data": result["info"]})


@app.post("/admin/api/ota/upload")
async def admin_ota_upload(req: Request, file: UploadFile = File(...), version: str = Form("")):
    """上传新固件 `.bin`（校验版本号、大小 <= 3.9MB、首字节 0xE9、计算 SHA-256）。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    raw = await file.read()
    if not raw:
        return JSONResponse({"ok": False, "msg": "文件是空的"}, status_code=400)
    if not version:
        version = Path(file.filename or "").stem.replace("fw_", "")
    if not version or not all(c.isdigit() or c == "." for c in version):
        return JSONResponse({"ok": False, "msg": "版本号格式不对"}, status_code=400)

    max_bytes = int(float(settings.ota.get("max_size_mb", 3.9)) * 1024 * 1024)
    if len(raw) > max_bytes:
        return JSONResponse({"ok": False, "msg": f"固件太大（上限 {settings.ota.get('max_size_mb')}MB）"}, status_code=400)
    if raw[0] != 0xE9:
        return JSONResponse({"ok": False, "msg": "这不是有效的固件文件"}, status_code=400)

    storage = get_storage()
    target = storage.ota_dir / f"fw_{version}.bin"
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(raw)

    ota = _ota_manager()
    try:
        info = ota.publish(version, target, changelog=str(file.filename or ""))
    except OtaError as exc:
        return JSONResponse({"ok": False, "msg": f"固件校验失败：{exc}"}, status_code=400)

    # 保留最近 5 版
    keep = int(settings.ota.get("keep_versions", 5))
    versions = ota.load_manifest().get("versions") or {}
    ordered = sorted(versions.keys(), key=lambda v: _version_key(v), reverse=True)
    for old in ordered[keep:]:
        (storage.ota_dir / f"fw_{old}.bin").unlink(missing_ok=True)
        versions.pop(old, None)
    ota.save_manifest({"versions": versions, "latest": ota._pick_latest(versions)})
    return JSONResponse({"ok": True, "msg": "固件已发布", "data": info})


@app.post("/admin/api/ota/policy")
async def admin_ota_policy(req: Request):
    """修改分发策略或回滚历史版本。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    strategy = str(data.get("strategy", "")).upper()
    if strategy not in ("PAUSED", "CANARY", "ALL"):
        return JSONResponse({"ok": False, "msg": "策略只能是 PAUSED / CANARY / ALL"}, status_code=400)
    raw = settings.raw
    raw.setdefault("ota", {})["strategy"] = strategy
    raw["ota"]["canary_devices"] = list(data.get("canary_devices") or [])
    settings.save(raw)

    ota = _ota_manager()
    if data.get("active_version"):
        manifest = ota.load_manifest()
        versions = manifest.get("versions") or {}
        if data["active_version"] in versions:
            manifest["latest"] = data["active_version"]
            ota.save_manifest(manifest)
    return JSONResponse({"ok": True, "msg": "策略已更新"})


# ================================================================ 辅助
_START_TIME = time.time()
_ota_mgr: Optional[OtaManager] = None


def _ota_manager() -> OtaManager:
    global _ota_mgr
    if _ota_mgr is None:
        magic_hex = str(settings.ota.get("magic", "e9"))
        try:
            magic = bytes.fromhex(magic_hex)
        except ValueError:
            magic = b"\xe9"
        _ota_mgr = OtaManager(get_storage().ota_dir, magic=magic)
    return _ota_mgr


def _version_key(v: str) -> tuple:
    out = []
    for p in str(v).lstrip("vV").split("."):
        out.append(int(p) if p.isdigit() else 0)
    return tuple(out)


async def _admin_json(req: Request) -> Dict[str, Any]:
    try:
        return json.loads((await req.body()).decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError):
        return {}


def _masked_config() -> Dict[str, Any]:
    """脱敏配置 —— 密钥永不回显完整明文（05 §6.1）。"""
    raw = json.loads(json.dumps(settings.raw, ensure_ascii=False, default=str))

    def mask(section: Dict[str, Any], key: str) -> None:
        if section.get(key):
            section[key] = "sk-••••••••••••"

    for sec in ("ai", "speech"):
        node = raw.get(sec)
        if isinstance(node, dict):
            mask(node, "api_key")
            for sub in node.values():
                if isinstance(sub, dict):
                    mask(sub, "api_key")
    return raw


def clean_book_data(raw: bytes, suffix: str, book_id: str, title: str) -> Dict[str, Any]:
    """`book_cleaner.clean_book` 的内存版（管理台上传用，不落临时文件）。"""
    import tempfile

    from app.book_cleaner import _build_toc, clean_content

    text = clean_content(raw, suffix)
    if not text.strip():
        raise BookCleanError("这份文件没有可提取的文字（可能是扫描图片版），需要另行识别后才能入库")
    toc = _build_toc(text)
    from app.book_cleaner import _toc_to_bytes
    toc_bytes = _toc_to_bytes(toc)
    txt_bytes = text.encode("utf-8")
    return {
        "book_id": book_id,
        "txt": txt_bytes,
        "toc": toc_bytes,
        "info": {
            "book_id": book_id,
            "chars": len(text),
            "sections": len(toc),
            "txt_bytes": len(txt_bytes),
        },
    }


# ================================================================ 全局异常 & 静态页
# ================================================================ 管理台 · 文档中心
"""
把 abbot 相关的 Markdown 文档在管理台里直接读。

**只走白名单**（`ADMIN_DOCS`）—— 不像 `/admin/api/memory/<path>` 那样开放任意路径，
避免把服务端目录结构变成可遍历的资源。
"""

# abbot 仓库根：`server/app/main.py` → 上两级
ABBOT_ROOT = Path(__file__).resolve().parents[2]
# 项目文档区（USER.md 约定：项目 Markdown 一律放 /mnt/openclaw/docs/）
PROJECT_DOCS_ROOT = Path(os.environ.get("ABBOT_DOCS_DIR") or "/mnt/openclaw/docs")

ADMIN_DOCS: list[Dict[str, Any]] = [
    {
        "id": "abbot-service",
        "group": "项目文档",
        "title": "abbot 服务总览",
        "desc": "ESP32-S3 学科盒子固件 + FastAPI 后台：端口 18843、公网 /abbot/、8 个模块重建状态",
        "path": PROJECT_DOCS_ROOT / "services" / "abbot.md",
    },
    {
        "id": "abbot-echo",
        "group": "项目文档",
        "title": "abbot 固件回显调试台",
        "desc": "管理台「真机画面」这一屏：host 渲染固件 UI 源码，逐像素等于真机屏",
        "path": PROJECT_DOCS_ROOT / "abbot-固件回显调试台.md",
    },
    {
        "id": "repo-readme",
        "group": "仓库文档",
        "title": "README · 学科盒子",
        "desc": "本地优先、云端增强的随身学习终端：ESP32-S3-CAM + 树莓派 4B 网关",
        "path": ABBOT_ROOT / "README.md",
    },
    {
        "id": "repo-recovery",
        "group": "仓库文档",
        "title": "abbot 恢复说明",
        "desc": "2026-12-03 数据恢复作业：firmware 来自 GitHub，server 来自 PC 盘 carve",
        "path": ABBOT_ROOT / "README-恢复说明.md",
    },
    {
        "id": "repo-rebuild-spec",
        "group": "仓库文档",
        "title": "服务端重建规格 REBUILD-SPEC",
        "desc": "8 个后端模块重建的唯一口径，逐字对齐 main.py 调用面与固件解析契约",
        "path": ABBOT_ROOT / "server" / "REBUILD-SPEC.md",
    },
    {
        "id": "repo-cloud-contract",
        "group": "仓库文档",
        "title": "云端接口与 AI 推理引擎契约",
        "desc": "云端接口 + AI 推理协议：依 main.py / 测试 / 固件解析器重建",
        "path": ABBOT_ROOT / "server" / "doc" / "05-云端接口与AI推理引擎契约.md",
    },
    {
        "id": "repo-ui-plan",
        "group": "仓库文档",
        "title": "固件 UI 层实现计划",
        "desc": "UI 层实现计划与已修的分页偏移 bug（真页起点反推）",
        "path": ABBOT_ROOT / "firmware" / "PLAN-ui-layer.md",
    },
    {
        "id": "hardware-audit",
        "group": "核查报告",
        "title": "硬件使用现状核查",
        "desc": "逐件核查麦克风/喇叭/摄像头/摇杆的实际接线完成度，定位两条断链",
        "path": PROJECT_DOCS_ROOT / "abbot-硬件使用现状核查.md",
    },
    {
        "id": "hw-modules",
        "group": "核查报告",
        "title": "硬件接线补齐 · 模块拆分清单",
        "desc": "按功能域重组为 10 个功能段 + 4 个公共基础块 + 2 条全局横切规则，含依赖与执行批次",
        "path": PROJECT_DOCS_ROOT / "abbot-硬件接线补齐-模块拆分.md",
    },
]

_ADMIN_DOCS_BY_ID = {d["id"]: d for d in ADMIN_DOCS}


@app.get("/admin/api/docs")
async def admin_docs(req: Request):
    """文档清单：标题 / 分组 / 行数 / 大小 / 更新时间。"""
    if (fail := _require_session(req)):
        return fail
    items = []
    for d in ADMIN_DOCS:
        p: Path = d["path"]
        entry: Dict[str, Any] = {
            "id": d["id"],
            "group": d["group"],
            "title": d["title"],
            "desc": d["desc"],
            "path": str(p),
            "exists": p.exists(),
            "size": 0,
            "lines": 0,
            "mtime": "",
        }
        if p.exists():
            try:
                st = p.stat()
                entry["size"] = st.st_size
                entry["mtime"] = datetime.fromtimestamp(st.st_mtime).strftime("%Y-%m-%d %H:%M")
                with open(p, "r", encoding="utf-8", errors="replace") as f:
                    entry["lines"] = sum(1 for _ in f)
            except OSError:
                pass
        items.append(entry)
    groups: list[str] = []
    for it in items:
        if it["group"] not in groups:
            groups.append(it["group"])
    return JSONResponse({"ok": True, "msg": "ok", "data": {"docs": items, "groups": groups}})


@app.get("/admin/api/docs/{doc_id}")
async def admin_doc_content(req: Request, doc_id: str):
    """单篇文档的 Markdown 原文（只允许白名单里的 .md）。"""
    if (fail := _require_session(req)):
        return fail
    d = _ADMIN_DOCS_BY_ID.get(doc_id)
    if not d:
        return JSONResponse({"ok": False, "msg": "没有这篇文档"}, status_code=404)
    p: Path = d["path"]
    if p.suffix != ".md" or not p.exists():
        return JSONResponse({"ok": False, "msg": "文档还没找到"}, status_code=404)
    try:
        content = p.read_text(encoding="utf-8", errors="replace")
    except OSError as e:
        print(f"[admin] 读取文档失败 {p}: {e}")
        return JSONResponse({"ok": False, "msg": "文档读不出来"}, status_code=500)
    return JSONResponse({"ok": True, "msg": "ok", "data": {"id": doc_id, "title": d["title"], "content": content}})


@app.exception_handler(Exception)
async def global_exception_handler(req: Request, exc: Exception):
    """全局兜底 —— 异常不泄到设备端，只记服务端日志。"""
    print(f"[api] 未捕获异常 {req.url.path}: {exc}")
    return err(CODE_UPSTREAM, str(exc))


WEB_DIR = settings.web_dir

@app.get("/")
async def index():
    """零构建单文件管理台。"""
    page = WEB_DIR / "index.html"
    if not page.exists():
        return JSONResponse({"code": CODE_OK, "msg": "web/index.html 未部署"}, status_code=404)
    return FileResponse(str(page))


# 设计稿原图目录（abbot/ui/）—— 真机把它们编译进固件（boot_image.c / wifi_bg.c），
# 模拟屏引用同一份，避免"再画一版"跟真机长得不一样。
UI_DIR = Path(__file__).resolve().parents[2] / "ui"


@app.get("/ui/{name:path}")
async def ui_asset(name: str):
    """设计稿原图（开机画面 / 配网底图 / 通用背景 / 功能图标）。

    允许子目录（icons/xxx.png）—— 通用背景与功能图标都住在 abbot/ui/ 下，
    模拟屏直接引用同一份，不另存一份拷贝（改了图标不用同步两处）。
    """
    if not name.lower().endswith(".png") or "\\" in name:
        return JSONResponse({"code": CODE_OK, "msg": "not found"}, status_code=404)
    base = UI_DIR.resolve()
    p = (base / name).resolve()
    try:
        p.relative_to(base)          # 拒绝 ../ 越界
    except ValueError:
        return JSONResponse({"code": CODE_OK, "msg": "not found"}, status_code=404)
    if not p.exists() or not p.is_file():
        return JSONResponse({"code": CODE_OK, "msg": "not found"}, status_code=404)
    return FileResponse(str(p))


@app.get("/web/{name}")
async def web_asset(name: str):
    """管理台静态资源（目前只有 markdown 渲染器 marked.min.js）。

    只放行 `web/` 目录下的 `.js`，别的一律不给 —— 目录穿越和任意文件下载都堵掉。
    """
    if not name.endswith(".js") or "/" in name or "\\\\" in name:
        return JSONResponse({"code": CODE_OK, "msg": "not found"}, status_code=404)
    p = (WEB_DIR / name).resolve()
    try:
        p.relative_to(WEB_DIR.resolve())
    except ValueError:
        return JSONResponse({"code": CODE_OK, "msg": "not found"}, status_code=404)
    if not p.exists() or not p.is_file():
        return JSONResponse({"code": CODE_OK, "msg": "not found"}, status_code=404)
    return FileResponse(str(p), media_type="application/javascript")
