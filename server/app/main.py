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
import re
import secrets
import struct
import threading
import time
import zlib
from contextlib import asynccontextmanager
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

from fastapi import FastAPI, File, Form, Request, UploadFile
from fastapi.concurrency import run_in_threadpool
from fastapi.responses import FileResponse, JSONResponse, Response, StreamingResponse

from app import review_cards, security
from app.book_cleaner import BookCleanError, clean_book, clean_content
from app.pdf_render import render_pdf_pages
from app.config import settings
from app.device_bridge import BridgeError, DeviceBridge, read_pack_cards, scan_wifi
from app.ota_manager import OtaError, OtaManager
from app.pack_builder import PackBuildError, build_pack, parse_source_text
from app.router_ai import (
    CODE_ASR,
    CODE_OK,
    CODE_PROFILE,
    CODE_QUOTA,
    CODE_SIGN,
    CODE_UNREGISTERED,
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
    code: int,
    detail: str = "",
    secret_hex: str = "",
    ts: str = "",
    user_msg: str = "",
    status_code: int = 200,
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
    resp = Response(content=body, media_type="application/json", status_code=status_code)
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
        return "", "", err(CODE_UNREGISTERED, f"设备未登记：{device_id}")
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
# 内容下发退避（秒）：同一资产、内容指纹没变时，第 1 次重试等 5 分钟、
# 第 2 次 15 分钟、再往后 1 小时。指纹变了（重洗过书 / 换了包）立刻重发。
# 背景见心跳处理处「内容下发节流」注释。
_DL_BACKOFF_SEC = (300, 900, 3600)

# 内容指纹缓存：rel_path -> (mtime, size, sha256)
# 每次心跳都重算大文件的 sha 太浪费 CPU，按 mtime+size 命中缓存。
_dl_sha_cache: Dict[str, Tuple[float, int, str]] = {}


def _asset_sha(storage, rel_path: str) -> str:
    """文件内容指纹（按 mtime+size 缓存）。"""
    try:
        f = storage.root / rel_path
        st = f.stat()
    except OSError:
        return ""
    hit = _dl_sha_cache.get(rel_path)
    if hit and hit[0] == st.st_mtime and hit[1] == st.st_size:
        return hit[2]
    try:
        sha = hashlib.sha256(f.read_bytes()).hexdigest()
    except OSError:
        return ""
    _dl_sha_cache[rel_path] = (st.st_mtime, st.st_size, sha)
    return sha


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
                    "registered": created,
                    "server_time": int(time.time()),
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

    # ---- 本次要下发什么（学科包 / 书 / 课表）----
    local_packs = set(payload.get("local_packs") or [])
    local_books = set(payload.get("local_books") or [])
    # 管理台点了「重新推送」：这次不信任设备上报的本地清单，全部重新下发一遍。
    resync = storage.take_device_flag(device_id, "resync")
    if resync:
        local_packs = set()
        local_books = set()

    # ---- 内容下发节流（2026-12-29）----
    # 背景：设备只要没上报「本地已有」，服务端就会**每次心跳**把同一个文件再推一遍
    # —— 真机实测：包的 cards.enc 被推 50 次、书的 .toc 被推 147 次。
    # 隧道上长期占着这些连接，OTA 的 3.5MB 传输就被挤断在 70%（2026-12-29 实测）。
    # 规则：
    #   * 内容指纹没变 → 按退避间隔限频（5 分钟 → 15 分钟 → 1 小时）；
    #   * 内容指纹变了（重洗过书 / 换了包）→ 立刻重发；
    #   * 设备已上报「本地已有」→ 正文不再发；目录 .toc 只在指纹变了才发。
    dl_state: Dict[str, Dict[str, Any]] = (
        {} if resync else storage.get_device_dl_state(device_id)
    )
    now = time.time()
    new_state: Dict[str, Dict[str, Any]] = {}
    skipped = 0

    def _should_send(rel_path: str, sha: str) -> bool:
        """这次要不要下发（同时更新新状态）。"""
        nonlocal skipped
        rec = dl_state.get(rel_path)
        if rec is None or rec.get("sha") != sha:
            # 首次，或内容变了（重洗过书 / 换了包）→ 立刻发
            new_state[rel_path] = {"sha": sha, "ts": now, "n": 1}
            return True
        n = int(rec.get("n", 1))
        gap = _DL_BACKOFF_SEC[min(n, len(_DL_BACKOFF_SEC)) - 1]
        if now - float(rec.get("ts", 0)) >= gap:
            new_state[rel_path] = {"sha": sha, "ts": now, "n": n + 1}
            return True
        new_state[rel_path] = rec
        skipped += 1
        return False

    def _confirm(rel_path: str) -> None:
        """设备已确认有它 → 不再记状态（以后也不发）。"""
        new_state.pop(rel_path, None)

    # 课表（按归属：公共 or 指定给本机才下发；内容没变不重复推）
    schedule = storage.read_schedule()
    if schedule and not storage.visible_to("schedule", "", device_id):
        schedule = None
    schedule_download = None
    if schedule:
        _sched_rel = "schedules/latest.json"
        _sched_sha = _asset_sha(storage, _sched_rel)
        if _should_send(_sched_rel, _sched_sha):
            _sched_token = security.issue_token(device_id, _sched_rel, secret)
            schedule_download = {
                "rel_path": _sched_rel,
                "updated_at": schedule.get("updated_at"),
                "token": _sched_token,
                "url": (
                    f"{settings.public_base_url}/api/v1/content/download"
                    f"?token={_sched_token}"
                ),
            }

    # 待更新学科包：**整个包**都要下发（meta.json / index.idx / cards.enc）。
    #   只给 meta.json 的话，设备端拿不到 cards.enc —— 卡片永远解密不出来
    #   （真机与模拟器同一条链路，这里漏了就是真机也翻不了卡）。
    # **归属过滤**：指定给别的设备的包/书，不下发（设备端那份由 manifest 清掉）。
    visible_packs = storage.filter_visible("packs", storage.list_pack_ids(), device_id)
    visible_books = storage.filter_visible("books", storage.list_book_ids(), device_id)
    pending_packs = []
    for pid in visible_packs:
        for fname in storage.list_pack_files(pid):
            rel = f"packs/{pid}/{fname}"
            if pid in local_packs:
                _confirm(rel)
                continue
            if not _should_send(rel, _asset_sha(storage, rel)):
                continue
            pending_packs.append({"pack_id": pid, "rel_path": rel})
    # 电子书：**正文 .txt 与配套目录 .toc 一起下发**。
    #   固件书架按同名 .toc 重建章节（doc/07 §2.2）——
    #   只给 .txt 的话，书能列出来，章节全是空的。
    pending_books = []
    for bid in visible_books:
        in_local = bid in local_books
        for fname in storage.list_book_files(bid):
            rel = f"books/{bid}/{fname}"
            sha = _asset_sha(storage, rel)
            if in_local:
                if fname.endswith(".toc"):
                    # 目录：设备已有这本书 → 只有服务端重洗过（指纹变了）才重发。
                    # （旧逻辑是**每次心跳都重发**，真机一天被推了 147 次，
                    #   隧道被这些小请求占着，OTA 大文件传输就被挤断。）
                    rec = dl_state.get(rel)
                    if rec is not None and rec.get("sha") == sha:
                        _confirm(rel)
                        continue
                    new_state[rel] = {"sha": sha, "ts": now, "n": 1}
                    pending_books.append({"book_id": bid, "rel_path": rel})
                    continue
                _confirm(rel)
                continue
            if not _should_send(rel, sha):
                continue
            pending_books.append({"book_id": bid, "rel_path": rel})
    for item in pending_packs:
        item["token"] = security.issue_token(device_id, item["rel_path"], secret)
        item["url"] = f"{settings.public_base_url}/api/v1/content/download?token={item['token']}"
    for item in pending_books:
        item["token"] = security.issue_token(device_id, item["rel_path"], secret)
        item["url"] = f"{settings.public_base_url}/api/v1/content/download?token={item['token']}"

    # 节流状态落盘（下一轮心跳据此退避重发）
    storage.set_device_dl_state(device_id, new_state)
    # 心跳诊断：设备上报了什么、本次推了什么、节流省了多少 ——
    # 以前这里什么都不打，设备到底上报了哪些包/书只能靠 token 反推（2026-12-29 踩过）。
    print(
        f"[heartbeat] {device_id} 上报 包{len(local_packs)}/书{len(local_books)}"
        f" → 下发 包{len(pending_packs)}/书{len(pending_books)}"
        f"/课表{1 if schedule_download else 0}，节流跳过 {skipped}"
        f"{'（resync 强制全量）' if resync else ''}"
    )
    print(
        f"[heartbeat] {device_id} 上报清单 书={sorted(local_books)[:6]}"
        f" 待下发书={[b['rel_path'] for b in pending_books][:6]}"
    )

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
        "books_manifest": visible_books,
        # **完整学科包清单** —— 同理：服务端删了包，设备上的包目录也要删。
        "packs_manifest": visible_packs,
        "effective_remaining_quota": get_router().effective_remaining(device_id),
        "reading_guard": {
            "curfew_start": str((settings.section("reading") or {}).get("curfew_start") or ""),
            "curfew_end": str((settings.section("reading") or {}).get("curfew_end") or ""),
            "daily_limit_min": int((settings.section("reading") or {}).get("daily_limit_min") or 0),
        },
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
        return err(CODE_UNREGISTERED, f"设备未登记：{device_id}", secret, ts,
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
        return err(CODE_SIGN, "缺少设备标识", status_code=400)
    secret = _device_secret(device_id)
    if not secret:
        return err(CODE_UNREGISTERED, f"设备未登记：{device_id}", status_code=401)
    try:
        rel_path = security.verify_token(token, device_id, secret)
    except security.SecurityError as exc:
        return err(CODE_SIGN, str(exc), status_code=403)

    storage = get_storage()
    # 归属校验：即使设备拿着旧令牌，也不让它拿到指定给别人的内容。
    if rel_path.startswith("packs/") or rel_path.startswith("books/"):
        parts = rel_path.split("/")
        if len(parts) >= 2:
            kind = "packs" if parts[0] == "packs" else "books"
            if not storage.visible_to(kind, parts[1], device_id):
                return err(CODE_SIGN, "这份内容不属于本设备：" + parts[1])
    elif rel_path == "schedules/latest.json":
        if not storage.visible_to("schedule", "", device_id):
            return err(CODE_SIGN, "课表不属于本设备")
    # 语音文件按需合成：响应先回文字，设备来取音频时才合成（通常已由预热线程做好）。
    if rel_path.startswith("cache/tts/"):
        try:
            from app import tts_jobs

            await run_in_threadpool(tts_jobs.ensure, rel_path)
        except Exception as exc:  # noqa: BLE001
            print(f"[download] 语音按需合成失败：{exc}")

    target = (storage.root / rel_path).resolve()
    root = storage.root.resolve()
    # 路径白名单防穿越（verify_token 已查一层，这里再查一层实际落盘路径）
    # 用公共前缀判断包含关系：startswith 会把 /data/storage_evil
    # 误判为 /data/storage 的子路径（前缀相同但实际是兄弟目录）。
    if not target.is_file() or os.path.commonpath([str(root), str(target)]) != str(root):
        # **必须回非 200**：这个接口的正常响应是音频流（固件按「200 + WAV」播放）。
        # 早先这里回的是 200 + JSON 错误体 → 固件把 JSON 当裸 PCM 播了出去
        # （2026-12-18 实测：TTS 对 1 个字的尾段合成不出音频 → 这里回 4001 →
        # 设备端收到 70 字节 JSON，播成一声「咔」，然后这段就没声了）。
        # 回 404 后固件会判失败并重试（重试会再次触发按需合成，有机会补上）。
        return err(CODE_SIGN, f"资源不存在或路径非法：{rel_path}", status_code=404)

    sha = hashlib.sha256(target.read_bytes()).hexdigest()
    size = target.stat().st_size

    # HTTP Range：大文件（漫画 epub）传到一半断了，设备可以从已收字节续传。
    range_hdr = (req.headers.get("range") or "").strip()
    start = 0
    if range_hdr.startswith("bytes="):
        try:
            first = range_hdr[6:].split(",")[0].strip()
            s0 = first.split("-")[0].strip()
            start = int(s0) if s0 else 0
        except (ValueError, IndexError):
            start = 0
    if start < 0 or start >= size:
        return JSONResponse({"ok": False, "msg": "range not satisfiable"}, status_code=416)

    def stream():
        with open(target, "rb") as f:
            if start:
                f.seek(start)
            while True:
                # 16KB 一块：块太大时隧道上一口气灌很多字节，
                # 中途断链就白扔一大段（2026-12-29 OTA 挂在 70% 就是这么来的）。
                chunk = f.read(16 * 1024)
                if not chunk:
                    break
                yield chunk

    headers = {
        "Content-Length": str(size - start),
        "X-File-Sha256": sha,
        "Accept-Ranges": "bytes",
    }
    status_code = 200
    if start > 0:
        headers["Content-Range"] = f"bytes {start}-{size - 1}/{size}"
        status_code = 206
    return StreamingResponse(
        stream(),
        status_code=status_code,
        media_type="application/octet-stream",
        headers=headers,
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


@app.post("/api/v1/study/identify")
async def api_identify(req: Request):
    """识物：拍一张 → 名称 / 类型 / 一句话简介。

    与拍题导学同一条管线（加密信封 + 签名 + 配额 + TTS 播报），
    只是提示词与返回字段更少 —— 设备屏幕只有 320x240。
    """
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
            data = await run_in_threadpool(router.identify, device_id, payload)
        except RouterError as exc:
            return err(exc.code, str(exc), secret, ts, exc.user_msg)
        except SpeechError as exc:
            return err(exc.code, str(exc), secret, ts)
        except Exception as exc:  # 兜底：不让异常泄到设备端
            return err(CODE_UPSTREAM, f"识物异常：{exc}", secret, ts)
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
        return err(CODE_UNREGISTERED, "设备未登记")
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
SESSION_IDLE_TTL = 30 * 24 * 3600  # 个人自用：与绝对有效期对齐（30 天）
SESSION_ABS_TTL = 30 * 24 * 3600  # 30 天绝对过期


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
    except Exception as exc:  # noqa: BLE001
        print(f"[warn] main.py: {type(exc).__name__}: {exc}")


_SESSIONS: Dict[str, Dict[str, float]] = _sessions_load()


def _session_ok(req: Request) -> bool:
    # 会话令牌两种来源都认：cookie，或前端放在 X-Session 头里。
    # 后者不依赖 cookie 策略与反向代理，浏览器重开也能保持登录。
    token = req.cookies.get(SESSION_COOKIE, "") or req.headers.get("X-Session", "")
    sess = _SESSIONS.get(token)
    if not sess:
        print("[auth] 401:", "no-cookie" if not token else "unknown-token")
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
    resp = JSONResponse({"ok": True, "msg": "登录成功", "token": token})
    resp.set_cookie(
        SESSION_COOKIE, token, httponly=True, samesite="strict", max_age=SESSION_ABS_TTL, path="/"
    )
    return resp


@app.post("/admin/api/logout")
async def admin_logout(req: Request):
    """退出登录（清除 Session Cookie）。

    这里**故意不要求有效会话**：会话过期时用户也得能把残留 cookie 清掉，
    否则会卡在「已失效但还是登不出去」。但 CSRF 头要查 —— 否则第三方页面
    可以悄悄把你踢下线（配合 SameSite=Strict 这是第二道闸）。
    """
    if (fail := _require_csrf(req)):
        return fail
    token = req.cookies.get(SESSION_COOKIE, "") or req.headers.get("X-Session", "")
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
                "name": str(dev.get("name") or ""),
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
                "ota_latest": (_ota_manager().load_manifest().get("latest") or ""),
            },
        }
    )




@app.post("/admin/api/device/rename")
async def admin_device_rename(req: Request):
    """给设备起名字（管理台显示用；留空 = 清掉名字）。

    名字只影响显示，不参与鉴权。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    device_id = str(data.get("device_id") or "").strip()
    name = str(data.get("name") or "").strip()
    if not device_id:
        return JSONResponse({"ok": False, "msg": "没指定设备"}, status_code=400)
    if len(name) > 32:
        return JSONResponse({"ok": False, "msg": "名字最多 32 个字"}, status_code=400)
    if not get_storage().set_device_name(device_id, name):
        return JSONResponse({"ok": False, "msg": f"设备没登记：{device_id}"}, status_code=404)
    return JSONResponse(
        {"ok": True, "msg": (f"已命名为「{name}」" if name else "已清除名字")}
    )

@app.post("/admin/api/device/repush")
async def admin_device_repush(req: Request):
    """让设备重新下发全部学科包与电子书（下一次心跳生效）。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    device_id = str(data.get("device_id") or "").strip()
    if not device_id:
        return JSONResponse({"ok": False, "msg": "没指定设备"}, status_code=400)
    if not get_storage().set_device_flag(device_id, "resync", True):
        return JSONResponse({"ok": False, "msg": "设备没登记"}, status_code=404)
    return JSONResponse({"ok": True, "msg": "已标记重新推送，设备下次联网同步时生效"})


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
    # 阅读护栏（强制休息时段 / 每日阅读上限）
    if "reading_curfew_start" in data or "reading_curfew_end" in data:
        import re as _re
        rd = raw.setdefault("reading", {})
        a = str(data.get("reading_curfew_start") or "").strip()
        b = str(data.get("reading_curfew_end") or "").strip()
        def _ok_hhmm(x: str) -> bool:
            return x == "" or bool(_re.fullmatch(r"([01]?\d|2[0-3]):[0-5]\d", x))
        if not _ok_hhmm(a) or not _ok_hhmm(b):
            return JSONResponse({"ok": False, "msg": "休息时间格式要 HH:MM"}, status_code=400)
        if (a == "") != (b == ""):
            return JSONResponse({"ok": False, "msg": "休息起止要么都填，要么都留空"}, status_code=400)
        rd["curfew_start"] = a
        rd["curfew_end"] = b
    if "reading_daily_limit_min" in data:
        try:
            lim = int(data["reading_daily_limit_min"])
        except (TypeError, ValueError):
            return JSONResponse({"ok": False, "msg": "阅读上限要填数字"}, status_code=400)
        if lim < 0 or lim > 1440:
            return JSONResponse({"ok": False, "msg": "阅读上限 0~1440 分钟"}, status_code=400)
        raw.setdefault("reading", {})["daily_limit_min"] = lim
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
        "holidays": data.get("holidays", []),
    }
    # 学期起始日决定单双周（week_type: OD / EV）。AI 解析不一定会给，
    # 没给的话按"每天都上"处理（have_week_parity=false → 不过滤）。
    sem = str(data.get("semester_start_date") or "").strip()
    if sem:
        schedule["semester_start_date"] = sem
    storage = get_storage()
    if not storage.write_schedule(schedule):
        return JSONResponse({"ok": False, "msg": "保存失败"}, status_code=500)
    target = str(data.get("device_id") or "").strip()
    if target and not storage.get_device(target):
        return JSONResponse(
            {"ok": False, "msg": f"这台设备还没登记：{target}"}, status_code=404
        )
    storage.set_assign("schedule", "", target)
    msg = "课表已保存"
    msg += f"，只发给 {target}" if target else "，所有设备下次心跳自动拉取"
    return JSONResponse({"ok": True, "msg": msg})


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

    if len(text) > AI_INPUT_MAX_CHARS:
        return JSONResponse(
            {
                "ok": False,
                "msg": (
                    f"讲义太长了（{len(text)} 字，上限 {AI_INPUT_MAX_CHARS} 字）—— "
                    "请分几份再拆"
                ),
            },
            status_code=400,
        )

    system_prompt = (
        "你是讲义拆解助手。把输入讲义拆成阶梯教学卡片，输出严格 JSON 数组："
        '[{"id":"c001","q":"题干","h1":"第一层提示","h2":"第二层提示","ans":"答案"}]。'
        "要求：每张卡的 q（题干）与 ans（答案）都不能为空；只输出 JSON。"
    )
    try:
        cards = await _ai_json_call(system_prompt, text, "讲义拆解")
    except RouterError as exc:
        return JSONResponse({"ok": False, "msg": f"拆解失败：{exc}"}, status_code=502)
    except ValueError:
        return JSONResponse({"ok": False, "msg": "拆解结果不是合法 JSON"}, status_code=502)
    if not isinstance(cards, list):
        return JSONResponse({"ok": False, "msg": "拆解结果格式不对（应该是卡片数组）"}, status_code=502)

    # 模型偶尔会夹带空卡 / 只有 id 的卡。这种卡打包进设备后**翻不开也学不了**
    # （固件把 question 为空视为 CORRUPT），所以在这里就丢掉。
    clean_cards = []
    dropped = 0
    for idx, card in enumerate(cards):
        if not isinstance(card, dict):
            dropped += 1
            continue
        question = str(card.get("question") or card.get("q") or "").strip()
        if not question:
            dropped += 1
            continue
        card.setdefault("id", f"c{idx + 1:03d}")
        clean_cards.append(card)
    if dropped:
        print(f"[admin] 讲义拆解：丢掉 {dropped} 张空卡")
    if not clean_cards:
        return JSONResponse(
            {"ok": False, "msg": "模型没拆出有效卡片，换一段讲义再试"}, status_code=502
        )
    uniq = {c.get("id") or c.get("question") for c in clean_cards}
    meta = {"cards": clean_cards, "dropped": dropped, "count": len(clean_cards)}
    print(f"[admin] 讲义拆解：{len(clean_cards)} 张卡片，{len(uniq)} 个不同标识")
    return JSONResponse({"ok": True, "msg": "ok", "data": clean_cards, "meta": meta})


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
    # 题干为空的卡打进去，设备上就是一张**翻不开的坏卡**
    # （固件 cards_parse_item 把 question 为空视为 CORRUPT）。打包前统一剔掉。
    before = len(cards)
    cards = [c for c in cards if str(c.get("question") or "").strip()]
    if before != len(cards):
        print(f"[admin] 打包：剔除 {before - len(cards)} 张空题干卡片")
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
    # 记录归属：不选设备 = 公共（所有设备同步下发）。
    storage.set_assign("packs", pack_id, device_id)

    meta_out = dict(built["meta"])
    meta_out["total_cards"] = meta_out.get("card_count", 0)
    meta_out["assigned_to"] = device_id
    return JSONResponse({"ok": True, "msg": "打包完成", "data": meta_out})


# ================================================================ 复习卡（复习模式）
#
# 设计见 docs/abbot-学科卡复习模式设计-2026-12-28.md：
#   上传 PDF/图片 → 提取文字 → AI 出知识点卡 + 质检 → 自动打包并下发（所有设备）
#   留档（原文+卡片）→ 手动「综合复习包」按科目+时间范围合并去重，>128 张按章节拆包
# 固件不动 → 卡片只写 question/answer，严格走 pack_builder 的字段上限。

REVIEW_UPLOAD_MAX_BYTES = 12 * 1024 * 1024
REVIEW_UPLOAD_MAX_FILES = 8
REVIEW_MIN_TEXT_CHARS = 60
REVIEW_PDF_MAX_PAGES = 30
# 文字层少于这个字数，就认为是扫描件/图片版 PDF，改走「渲染成图 → 视觉识别」
REVIEW_PDF_TEXT_LAYER_MIN = 200

_IMAGE_MIME = {
    ".png": "image/png",
    ".jpg": "image/jpeg",
    ".jpeg": "image/jpeg",
    ".webp": "image/webp",
}


def _review_stamp() -> str:
    # 短一点：设备端进度文件一条记录约 50 字节，id 短 4 字节能多存十几张卡
    return datetime.now().strftime("%m%d-%H%M") + secrets.token_hex(1)


def _review_today() -> str:
    return datetime.now().strftime("%Y-%m-%d")


def _review_shrink_image(raw: bytes, max_side: int = 1600) -> Optional[bytes]:
    """把手机拍的大图缩到 max_side 以内（视觉模型对 4000px 大图会超时）。

    用 vendor 里已有的 Pillow；成功返回 JPEG 字节，失败返回 None（调用方按原图发）。
    """
    try:
        from io import BytesIO
        from PIL import Image, ImageOps

        im = Image.open(BytesIO(raw))
        im = ImageOps.exif_transpose(im)
        if im.mode not in ("RGB", "L"):
            im = im.convert("RGB")
        w, h = im.size
        if max(w, h) > max_side:
            im.thumbnail((max_side, max_side), Image.LANCZOS)
        buf = BytesIO()
        im.save(buf, format="JPEG", quality=85, optimize=True)
        out = buf.getvalue()
        return out if out else None
    except Exception as exc:  # noqa: BLE001
        print(f"[review] 压缩图片失败（按原图发）：{type(exc).__name__}: {exc}")
        return None


#: Word 内嵌图片的门槛：太小的是图标/装饰，不值得丢一次视觉调用。
REVIEW_DOCX_IMAGE_MIN_SIDE = 200
REVIEW_DOCX_IMAGE_MIN_BYTES = 8000


def _review_docx_images(raw: bytes) -> List[Tuple[bytes, str]]:
    """从 .docx（zip）里挑出**够大的内嵌图片**，给「看图出卡」用。

    为什么只挑大的：学案里的插图常常就是知识点（示意图/统计图），
    只抽文字会把它整个丢掉；但文档里也一堆小图标，
    逐个丢给视觉模型既慢又可能编出没意义的卡。
    """
    out: List[Tuple[bytes, str]] = []
    try:
        import io
        import zipfile

        with zipfile.ZipFile(io.BytesIO(raw)) as z:
            for name in z.namelist():
                low = name.lower()
                if not low.startswith("word/media/"):
                    continue
                if not low.endswith((".png", ".jpg", ".jpeg", ".webp", ".gif", ".bmp")):
                    continue
                data = z.read(name)
                if len(data) < REVIEW_DOCX_IMAGE_MIN_BYTES:
                    continue
                try:
                    from PIL import Image

                    with Image.open(io.BytesIO(data)) as im:
                        w, h = im.size
                    if max(w, h) < REVIEW_DOCX_IMAGE_MIN_SIDE:
                        continue
                except Exception:  # noqa: BLE001
                    continue
                mime = "image/png" if low.endswith(".png") else "image/jpeg"
                out.append((data, mime))
    except Exception as exc:  # noqa: BLE001
        print(f"[review] 读 Word 内嵌图失败（忽略）：{type(exc).__name__}: {exc}")
    return out


async def _review_ocr_image(raw: bytes, suffix: str) -> str:
    """图片 → 文字（走现有视觉模型，与拍题导学同一套）。"""
    router = get_router()
    vision_model = str(settings.section("ai").get("vision_model") or "MiniMax-M3.1-Flash")
    small = await run_in_threadpool(_review_shrink_image, raw)
    if small:
        b64 = base64.b64encode(small).decode("ascii")
        mime = "image/jpeg"
    else:
        b64 = base64.b64encode(raw).decode("ascii")
        mime = _IMAGE_MIME.get(suffix.lower(), "image/jpeg")

    def _call() -> str:
        return router._call_model(
            review_cards.OCR_IMAGE_PROMPT,
            "请转写这张图片里的全部文字。",
            image_b64=b64,
            model=vision_model,
            disable_thinking=True,
            image_mime=mime,
            timeout_seconds=150,
        )

    # 视觉接口高峰会超时/529 —— 重试两次（每次等 3 秒）
    last_exc: Optional[Exception] = None
    for attempt in range(2):
        try:
            text = await run_in_threadpool(_call)
            return (text or "").strip()
        except RouterError as exc:
            last_exc = exc
            if attempt == 0:
                await asyncio.sleep(3)
    raise last_exc or RouterError("识别失败")


def _review_render_pdf_pages(raw: bytes, max_side: int = 1600) -> List[bytes]:
    """把 PDF 逐页渲染成 JPEG 字节 —— 扫描件/图片版 PDF 只能靠这条路取字。"""
    return render_pdf_pages(raw, max_side=max_side, max_pages=REVIEW_PDF_MAX_PAGES)


async def _review_ocr_pdf(raw: bytes) -> str:
    """扫描版 PDF → 逐页渲染 → 视觉识别 → 合并成一段文字。"""
    pages = await run_in_threadpool(_review_render_pdf_pages, raw)
    sem = asyncio.Semaphore(3)

    async def one(page: bytes) -> str:
        async with sem:
            return await _review_ocr_image(page, ".jpg")

    results = await asyncio.gather(*[one(p) for p in pages], return_exceptions=True)
    texts: List[str] = []
    errors: List[BaseException] = []
    for item in results:
        if isinstance(item, BaseException):
            errors.append(item)
        elif item and item.strip():
            texts.append(item.strip())
    if not texts:
        detail = f"：{errors[0]}" if errors else ""
        raise BookCleanError(f"PDF 逐页识别失败{detail}")
    return "\n\n".join(texts)


async def _review_extract_pdf_text(raw: bytes) -> str:
    """PDF → 文字：先走文字层；文字层太薄（扫描件）→ 渲染成图逐页视觉识别。"""
    text_layer = ""
    try:
        text_layer = str(await run_in_threadpool(clean_content, raw, ".pdf") or "").strip()
    except BookCleanError:
        text_layer = ""
    except Exception as exc:  # noqa: BLE001
        print(f"[review] PDF 文字层提取失败（改走渲染识别）：{type(exc).__name__}: {exc}")
        text_layer = ""
    ocr_text = ""
    if len(text_layer) < REVIEW_PDF_TEXT_LAYER_MIN:
        try:
            ocr_text = await _review_ocr_pdf(raw)
        except BookCleanError as exc:
            if not text_layer:
                raise
            print(f"[review] PDF 渲染识别失败（沿用文字层）：{exc}")
    parts = [part for part in (ocr_text, text_layer) if part]
    return "\n\n".join(parts)


async def _review_cards_from_page_image(
    jpeg: bytes, mime: str = "image/jpeg"
) -> Tuple[List[Dict[str, Any]], str]:
    """看一页作业图 → (这一页的知识点卡, 这一页猜出的科目)。

    比「先逐字 OCR 再出卡」快得多：整页转写要吐几千字，很容易慢到超时；
    而我们要的是知识点，直接看图出卡更准也更快。
    """
    router = get_router()
    vision_model = str(settings.section("ai").get("vision_model") or "MiniMax-M3.1-Flash")
    small = await run_in_threadpool(_review_shrink_image, jpeg)
    payload = small or jpeg
    if small:
        mime = "image/jpeg"
    b64 = base64.b64encode(payload).decode("ascii")

    def _call() -> str:
        return router._call_model(
            review_cards.SCAN_PAGE_CARDS_PROMPT,
            "这是作业/试卷的一页图片，请按要求输出这一页的复习卡 JSON。",
            image_b64=b64,
            model=vision_model,
            disable_thinking=True,
            image_mime=mime,
            timeout_seconds=180,
        )

    last_exc: Optional[Exception] = None
    for attempt in range(2):
        try:
            raw = await run_in_threadpool(_call)
            data = review_cards.extract_json(raw)
            return review_cards.parse_scan_page_result(data)
        except RouterError as exc:
            last_exc = exc
        except ValueError as exc:
            last_exc = exc
        if attempt == 0:
            await asyncio.sleep(3)
    raise last_exc or RouterError("整理失败")


def _review_pick_subject(subjects: Sequence[str]) -> str:
    """多页各猜一个科目 → 取出现最多的那个（看不出就空）。"""
    counts: Dict[str, int] = {}
    for s in subjects:
        s = str(s or "").strip()
        if s:
            counts[s] = counts.get(s, 0) + 1
    if not counts:
        return ""
    return max(counts.items(), key=lambda kv: kv[1])[0]


async def _review_cards_from_scanned_pdf(
    raw: bytes, progress=None
) -> Tuple[List[Dict[str, Any]], str]:
    """扫描版 PDF → 逐页渲染 → 看图出卡 → 合并去重。返回 (卡, 猜出的科目)。"""
    pages = await run_in_threadpool(_review_render_pdf_pages, raw)
    sem = asyncio.Semaphore(2)
    total = len(pages)
    done = 0

    async def one(page: bytes, index: int) -> Tuple[List[Dict[str, Any]], str]:
        nonlocal done
        async with sem:
            if progress:
                progress(f"正在整理第 {index + 1}/{total} 页…")
            cards, subj = await _review_cards_from_page_image(page)
            done += 1
            if progress:
                progress(f"已整理 {done}/{total} 页…")
            return cards, subj

    results = await asyncio.gather(
        *[one(p, i) for i, p in enumerate(pages)], return_exceptions=True
    )
    cards: List[Dict[str, Any]] = []
    subjects: List[str] = []
    errors: List[BaseException] = []
    for item in results:
        if isinstance(item, BaseException):
            errors.append(item)
        else:
            cards.extend(item[0])
            subjects.append(item[1])
    if not cards:
        detail = f"：{errors[0]}" if errors else ""
        raise BookCleanError(f"扫描版 PDF 识别失败{detail}")
    return review_cards.dedupe_cards(cards), _review_pick_subject(subjects)


async def _review_pdf_text_layer(raw: bytes) -> str:
    """PDF 文字层（没有就返回空；不触发任何识别）。"""
    try:
        return str(await run_in_threadpool(clean_content, raw, ".pdf") or "").strip()
    except BookCleanError:
        return ""
    except Exception as exc:  # noqa: BLE001
        print(f"[review] PDF 文字层提取失败：{type(exc).__name__}: {exc}")
        return ""


async def _review_verify_once(source: str, cards: List[Dict[str, Any]]) -> List[Dict[str, Any]]:
    """质检一轮：模型返回通过的序号数组；失败重试一次，仍失败抛 ValueError。"""
    user_text = review_cards.verify_user_text(source, cards)
    last_exc: Optional[Exception] = None
    for attempt in range(2):
        try:
            kept = await _ai_json_call(
                review_cards.VERIFY_CARDS_PROMPT,
                user_text,
                "复习卡质检",
                timeout_seconds=150,
                retries=2,
            )
            return review_cards.filter_by_indices(cards, kept)
        except ValueError as exc:
            last_exc = exc
            user_text = user_text + "\n（重要：只输出 JSON 数组，例如 [0,1,2]。）"
    raise ValueError(str(last_exc or "质检结果不是合法 JSON"))


async def _review_generate_cards(text: str) -> List[Dict[str, Any]]:
    """长文分块生成 → 每块质检 → 合并去重。"""
    merged: List[Dict[str, Any]] = []
    for chunk in review_cards.split_chunks(text):
        if not chunk.strip():
            continue
        raw = await _ai_json_call(
            review_cards.REVIEW_CARDS_PROMPT,
            chunk,
            "复习卡拆解",
            timeout_seconds=150,
            retries=2,
        )
        cards = review_cards.normalize_cards(raw)
        if not cards:
            print(f"[review] 本块没生成有效卡片（{len(chunk)} 字）")
            continue
        kept = await _review_verify_once(chunk, cards)
        print(f"[review] 本块生成 {len(cards)} 张，质检保留 {len(kept)} 张")
        merged.extend(kept)
    return review_cards.dedupe_cards(merged)


def _review_write_pack(
    pack_id: str,
    name: str,
    cards: List[Dict[str, Any]],
    subject: str,
    kind: str,
    date: str,
    title: str,
    sources: List[str],
    source_text: str,
    device_id: str = "",
    extra: Optional[Dict[str, Any]] = None,
) -> Dict[str, Any]:
    """打包 + 落盘 + 留档（不设归属的默认 = 所有设备）。"""
    device_id = (device_id or "").strip()
    if device_id:
        secret = _device_secret(device_id)
        if not secret:
            raise PackBuildError(f"这台设备还没登记：{device_id}")
        key_type, device_secret = "device", secret
    else:
        key_type, device_secret = "demo", None

    normalized = review_cards.normalize_cards(cards)
    if not normalized:
        raise PackBuildError("没有可打包的卡片")
    # 跨周合并后 id 可能撞（每周都从 c001 开始）→ 重新编号，保证包内唯一
    for i, card in enumerate(normalized):
        card["id"] = "c%03d" % (i + 1)

    built = build_pack(
        pack_id=pack_id,
        name=name,
        cards=normalized,
        key_type=key_type,
        device_secret_hex=device_secret,
    )
    storage = get_storage()
    storage.write_pack_file(pack_id, "cards.enc", built["cards.enc"])
    storage.write_pack_file(pack_id, "index.idx", built["index.idx"])
    storage.write_pack_file(pack_id, "meta.json", built["meta.json"])
    storage.write_pack_file(pack_id, "source.json", built["source.json"])
    storage.set_assign("packs", pack_id, device_id)

    item: Dict[str, Any] = {
        "pack_id": pack_id,
        "name": name,
        "subject": subject,
        "kind": kind,  # week / composite
        "date": date,
        "title": title,
        "sources": list(sources or []),
        "cards": normalized,
        "source_text": str(source_text or ""),
        "created_at": _now_iso(),
    }
    if extra:
        item.update(extra)
    storage.write_review_item(pack_id, item)

    meta_out = dict(built["meta"])
    meta_out["total_cards"] = meta_out.get("card_count", 0)
    meta_out["assigned_to"] = device_id
    meta_out["subject"] = subject
    meta_out["kind"] = kind
    return meta_out


def _review_pack_ids(base: str, count: int) -> List[str]:
    if count <= 1:
        return [base]
    return [f"{base}-{i + 1}" for i in range(count)]


# ================================================================ 复习卡上传任务
#
# 为什么改成异步任务：扫描件一页一次模型调用，整套要几分钟；
# 走隧道/nginx 的**长连接**会被中途掐断（浏览器收到 502 Bad Gateway）。
# 现在：POST 立刻返回 job_id → 前端每几秒轮询一次进度。

_REVIEW_JOBS: Dict[str, Dict[str, Any]] = {}
REVIEW_JOB_TTL = 3600
#: 同时最多跑 2 个整理任务（再多会一起挤视觉接口，容易 529）；其余排队。
_REVIEW_SEM = asyncio.Semaphore(2)


def _review_job_new(total_files: int) -> str:
    now = time.time()
    for key in [
        k for k, v in _REVIEW_JOBS.items() if now - float(v.get("created", 0)) > REVIEW_JOB_TTL
    ]:
        _REVIEW_JOBS.pop(key, None)
    job_id = "job-" + secrets.token_hex(6)
    _REVIEW_JOBS[job_id] = {
        "state": "running",
        "progress": f"已接收 {total_files} 个文件，准备中…",
        "msg": "",
        "card_count": 0,
        "data": None,
        "error": "",
        "created": now,
    }
    return job_id


@app.post("/admin/api/review/upload")
async def admin_review_upload(
    req: Request,
    files: List[UploadFile] = File(...),
    subject: str = Form(""),
    title: str = Form(""),
    device_id: str = Form(""),
    force: str = Form(""),
):
    """上传 PDF/图片 → 后台整理复习卡（立刻返回 job_id，前端轮询进度）。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    files = files or []
    if not files:
        return JSONResponse({"ok": False, "msg": "先选 PDF / 图片 / Word 文档"}, status_code=400)
    if len(files) > REVIEW_UPLOAD_MAX_FILES:
        return JSONResponse(
            {"ok": False, "msg": f"一次最多传 {REVIEW_UPLOAD_MAX_FILES} 个文件，请分两次"},
            status_code=400,
        )
    device_id = (device_id or "").strip()
    if device_id and not get_storage().get_device(device_id):
        return JSONResponse({"ok": False, "msg": "这台设备还没登记"}, status_code=404)

    payloads: List[Tuple[str, str, bytes]] = []
    for f in files:
        fname = f.filename or "file"
        suffix = Path(fname).suffix.lower()
        if (
            suffix not in review_cards.REVIEW_PDF_SUFFIXES
            and suffix not in review_cards.REVIEW_IMAGE_SUFFIXES
            and suffix not in review_cards.REVIEW_TEXT_SUFFIXES
            and suffix not in review_cards.REVIEW_DOC_SUFFIXES
        ):
            return JSONResponse(
                {"ok": False, "msg": f"不支持这种文件：{fname}（只收 PDF / 图片 / Word 文档）"},
                status_code=400,
            )
        raw = await f.read(REVIEW_UPLOAD_MAX_BYTES + 1)
        if len(raw) > REVIEW_UPLOAD_MAX_BYTES:
            return JSONResponse(
                {"ok": False, "msg": f"{fname} 太大（单个上限 12MB）"}, status_code=400
            )
        if not raw:
            continue
        payloads.append((fname, suffix, raw))
    if not payloads:
        return JSONResponse({"ok": False, "msg": "文件是空的"}, status_code=400)

    job_id = _review_job_new(len(payloads))
    asyncio.create_task(
        _review_job_run(job_id, payloads, subject, title, device_id, force=bool(force))
    )
    return JSONResponse(
        {"ok": True, "job_id": job_id, "msg": "已开始整理，正在后台处理…"}, status_code=202
    )


@app.get("/admin/api/review/job/{job_id}")
async def admin_review_job(req: Request, job_id: str):
    """轮询上传任务的进度/结果。"""
    if (fail := _require_session(req)):
        return fail
    job = _REVIEW_JOBS.get(job_id)
    if not job:
        return JSONResponse({"ok": False, "msg": "任务不存在或已过期"}, status_code=404)
    return JSONResponse(
        {
            "ok": True,
            "data": {
                "job_id": job_id,
                "state": job.get("state", "running"),
                "progress": job.get("progress", ""),
                "msg": job.get("msg", ""),
                "card_count": job.get("card_count", 0),
                "result": job.get("data"),
                "error": job.get("error", ""),
            },
        }
    )


async def _review_finish_job(job_id: str, runner) -> None:
    """跑一个后台任务（runner 返回 (响应体, 状态码)），把进度/结果写回任务表。"""
    job = _REVIEW_JOBS.get(job_id)
    if job is None:
        return

    def progress(text: str) -> None:
        job["progress"] = text

    try:
        if _REVIEW_SEM.locked():
            progress("前面还有任务在整理，排队中…")
        async with _REVIEW_SEM:
            body, status = await runner(progress)
    except Exception as exc:  # noqa: BLE001
        job.update(
            {
                "state": "error",
                "error": f"{type(exc).__name__}: {exc}",
                "msg": f"生成失败：{type(exc).__name__}: {exc}",
            }
        )
        return
    if body.get("ok"):
        data = body.get("data") or {}
        job.update(
            {
                "state": "done",
                "msg": body.get("msg", "已生成"),
                "card_count": int(data.get("card_count", 0) or 0),
                "data": data,
                "progress": "完成",
            }
        )
    else:
        job.update(
            {
                "state": "error",
                "error": body.get("msg", "生成失败"),
                "msg": body.get("msg", "生成失败"),
            }
        )


async def _review_job_run(
    job_id: str,
    payloads: List[Tuple[str, str, bytes]],
    subject: str,
    title: str,
    device_id: str,
    force: bool = False,
) -> None:
    """后台跑上传任务。"""

    async def runner(progress):
        return await _review_process_upload(
            payloads, subject, title, device_id, force=force, progress=progress
        )

    await _review_finish_job(job_id, runner)


def _review_find_duplicate(digests: Sequence[str]) -> Optional[Dict[str, Any]]:
    """这份资料是不是已经生成过（按文件内容哈希比对留档）。"""
    wanted = {str(d) for d in digests if d}
    if not wanted:
        return None
    try:
        items = get_storage().list_review_items()
    except Exception:  # noqa: BLE001
        return None
    for item in items:
        have = item.get("digests") or []
        if isinstance(have, list) and wanted & {str(x) for x in have}:
            return item
    return None


async def _review_process_upload(
    payloads: List[Tuple[str, str, bytes]],
    subject: str,
    title: str,
    device_id: str,
    force: bool = False,
    progress=None,
) -> Tuple[Dict[str, Any], int]:
    """真正干活的地方：提取 → 出卡 → 打包下发。返回 (响应体, HTTP 状态码)。"""
    texts: List[str] = []
    names: List[str] = []
    direct_cards: List[Dict[str, Any]] = []
    scanned_notes: List[str] = []
    seen_subjects: List[str] = []
    digests = [review_cards.file_digest(raw) for _, _, raw in payloads]
    dup = _review_find_duplicate(digests)
    if dup and not force:
        return (
            {
                "ok": False,
                "msg": (
                    f"这份资料已经生成过：「{dup.get('name') or dup.get('pack_id')}」—— "
                    "不用重复传；要重做先在列表里删掉旧包"
                ),
            },
            400,
        )
    for fname, suffix, raw in payloads:
        names.append(fname)
        if progress:
            progress(f"{fname}：识别中…")
        try:
            if suffix in review_cards.REVIEW_IMAGE_SUFFIXES:
                # 图片和扫描版 PDF 走同一条路：直接看图出卡（快、不丢内容）
                mime = _IMAGE_MIME.get(suffix.lower(), "image/jpeg")
                try:
                    page_cards, page_subject = await _review_cards_from_page_image(raw, mime)
                except (RouterError, ValueError) as exc:
                    # 看图出卡失败 → 退路：先 OCR 转文字再走文字路径
                    print(f"[review] {fname}：看图出卡失败，改走整页转写：{exc}")
                    text = await _review_ocr_image(raw, suffix)
                else:
                    direct_cards.extend(page_cards)
                    seen_subjects.append(page_subject)
                    scanned_notes.append(f"{fname}（图片，看图直接出卡）")
                    print(f"[review] {fname}：图片 → {len(page_cards)} 张卡")
                    text = ""
            elif suffix in review_cards.REVIEW_PDF_SUFFIXES:
                # PDF：先看有没有文字层；扫描件（没文字层）→ 渲染成图直接看图出卡
                layer = await _review_pdf_text_layer(raw)
                if len(layer) < REVIEW_PDF_TEXT_LAYER_MIN:
                    try:
                        page_cards, page_subject = await _review_cards_from_scanned_pdf(
                            raw, progress=progress
                        )
                    except (BookCleanError, RouterError, ValueError) as exc:
                        # 看图出卡失败 → 退路：逐页 OCR 转文字，再走文字路径
                        print(f"[review] {fname}：看图出卡失败，改走逐页转写：{exc}")
                        text = await _review_extract_pdf_text(raw)
                    else:
                        direct_cards.extend(page_cards)
                        seen_subjects.append(page_subject)
                        scanned_notes.append(f"{fname}（扫描件，看图直接出卡）")
                        print(f"[review] {fname}：扫描版 → {len(page_cards)} 张卡")
                        text = ""
                else:
                    text = layer
            elif suffix in review_cards.REVIEW_DOC_SUFFIXES:
                # Word 文档：文本走 docx 解析；内嵌的**大图**另走「看图出卡」
                # （学案/讲义里的示意图常常是知识点本身，丢了就没了）。
                text = await run_in_threadpool(clean_content, raw, suffix)
                for img_bytes, img_mime in _review_docx_images(raw):
                    try:
                        page_cards, page_subject = await _review_cards_from_page_image(
                            img_bytes, img_mime
                        )
                    except (RouterError, ValueError) as exc:
                        print(f"[review] {fname}：内嵌图看图出卡失败，跳过：{exc}")
                        continue
                    direct_cards.extend(page_cards)
                    seen_subjects.append(page_subject)
                    scanned_notes.append(f"{fname}（内嵌图，看图直接出卡）")
                    print(f"[review] {fname}：内嵌图 → {len(page_cards)} 张卡")
            else:
                text = await run_in_threadpool(clean_content, raw, suffix)
        except BookCleanError as exc:
            return {"ok": False, "msg": f"{fname}：{exc}"}, 400
        except RouterError as exc:
            return {"ok": False, "msg": f"识别 {fname} 失败：{exc}"}, 502
        text = str(text or "").strip()
        if text == "【无文字】":
            text = ""
        if text:
            texts.append(text)
            print(f"[review] 提取 {fname}：{len(text)} 字")

    source_text = "\n\n".join(texts).strip()
    cards: List[Dict[str, Any]] = []
    if direct_cards:
        # 扫描件 / 内嵌图路径：卡片已经由模型对着图片直接给出（天然有依据），
        # 不必再走「文字 → 出卡 → 质检」那一套。
        cards = list(direct_cards)
    if source_text:
        # 文字路径（有文字层的 PDF / Word / txt / 图片转写退路）。
        # 与 direct_cards **可以共存**（Word 学案既有正文又有插图），最后合并去重。
        if len(source_text) > review_cards.MAX_SOURCE_CHARS:
            return (
                {
                    "ok": False,
                    "msg": (
                        f"资料太多（提取到 {len(source_text)} 字，一次上限 "
                        f"{review_cards.MAX_SOURCE_CHARS} 字）—— 请分两次上传"
                    ),
                },
                400,
            )
        if len(source_text) >= REVIEW_MIN_TEXT_CHARS:
            try:
                text_cards = await _review_generate_cards(source_text)
            except RouterError as exc:
                if not cards:
                    return {"ok": False, "msg": f"整理失败：{exc}"}, 502
                print(f"[review] 文字部分整理失败（图片部分仍可用）：{exc}")
                text_cards = []
            except ValueError:
                if not cards:
                    return {"ok": False, "msg": "整理结果格式不对，请再传一次试试"}, 502
                text_cards = []
            cards.extend(text_cards)
        elif not cards:
            return (
                {
                    "ok": False,
                    "msg": "没提取到足够文字 —— 可能是扫描件或图片不清晰，换清晰点的图/PDF 再试",
                },
                400,
            )
    if scanned_notes:
        source_text = (source_text + "\n" if source_text else "") + "\n".join(scanned_notes)
    cards = review_cards.dedupe_cards(cards)

    cards, leaked = review_cards.filter_answer_leaks(cards)
    if leaked:
        print(f"[review] 过滤掉 {leaked} 张带作业答案的卡")

    subject = review_cards.infer_subject(
        (source_text + "\n" + _review_pick_subject(seen_subjects)).strip(), names, subject
    )
    title = review_cards.infer_title(names, title)
    if not title:
        now = datetime.now()
        title = f"{now.month}月{now.day}日"
    if not cards:
        return {"ok": False, "msg": "没有提炼出有效卡片 —— 换一份资料试试"}, 400

    splits = review_cards.split_packs(cards)
    stamp = _review_stamp()
    pack_ids = _review_pack_ids(review_cards.next_pack_id("w", stamp), len(splits))
    created: List[Dict[str, Any]] = []
    for idx, part in enumerate(splits):
        name = review_cards.pack_display_name(
            subject,
            part["chapter"],
            part["part"],
            part["parts"],
            kind="week",
            title=title,
        )
        try:
            meta = _review_write_pack(
                pack_id=pack_ids[idx],
                name=name,
                cards=part["cards"],
                subject=subject,
                kind="week",
                date=_review_today(),
                title=title,
                sources=names,
                source_text=source_text,
                device_id=device_id,
                extra={"digests": digests},
            )
        except PackBuildError as exc:
            return {"ok": False, "msg": f"打包失败：{exc}"}, 400
        created.append(
            {
                "pack_id": pack_ids[idx],
                "name": meta.get("name"),
                "card_count": meta.get("total_cards", 0),
            }
        )

    total = sum(c["card_count"] for c in created)
    print(f"[review] 上传 {len(names)} 个文件 → {subject}·{title}：{total} 张卡，{len(created)} 个包")
    return (
        {
            "ok": True,
            "msg": f"已生成 {total} 张复习卡，并下发到设备",
            "data": {
                "pack_id": created[0]["pack_id"],
                "pack_ids": [c["pack_id"] for c in created],
                "name": created[0]["name"],
                "card_count": total,
                "subject": subject,
                "packs": created,
            },
        },
        200,
    )


def _review_cards_for_prompt(cards: Sequence[Dict[str, Any]]) -> str:
    lines: List[str] = []
    for i, c in enumerate(cards, 1):
        q = str(c.get("question") or "").strip()
        a = str(c.get("answer") or "").strip()
        ch = str(c.get("chapter") or "").strip()
        lines.append(f"{i}. 问：{q}\n   答：{a}\n   章节：{ch}")
    return "\n".join(lines)


async def _review_consolidate_cards(
    cards: List[Dict[str, Any]], progress=None
) -> List[Dict[str, Any]]:
    """综合包：让 AI 把多周的卡归并（同类合并、留更完整的解释）。

    失败（模型超时 / 返回乱七八糟）就退回纯文本合并的结果，不让整个综合失败。
    """
    if len(cards) < 12:
        return cards
    out: List[Dict[str, Any]] = []
    for i in range(0, len(cards), 100):
        chunk = cards[i : i + 100]
        if progress:
            progress(f"AI 归并中（{i + 1}~{i + len(chunk)}/{len(cards)} 张）…")
        try:
            raw = await _ai_json_call(
                review_cards.CONSOLIDATE_CARDS_PROMPT,
                _review_cards_for_prompt(chunk),
                "综合复习卡归并",
                timeout_seconds=180,
                retries=2,
            )
            merged = review_cards.normalize_cards(raw)
        except Exception as exc:  # noqa: BLE001
            print(f"[review] 综合归并失败（用纯合并结果）：{type(exc).__name__}: {exc}")
            merged = []
        if merged:
            out.extend(merged)
        else:
            out.extend(chunk)
    return review_cards.dedupe_cards(out)


async def _review_composite_process(
    subject: str,
    date_from: str,
    date_to: str,
    device_id: str,
    progress=None,
) -> Tuple[Dict[str, Any], int]:
    """合成综合复习包（后台跑）。返回 (响应体, 状态码)。"""
    storage = get_storage()
    items = storage.list_review_items(kind="week", subject=subject)
    picked = []
    for item in items:
        d = str(item.get("date") or "")
        if date_from and d < date_from:
            continue
        if date_to and d > date_to:
            continue
        picked.append(item)
    if not picked:
        return (
            {"ok": False, "msg": f"这段时间没有「{subject}」的周包 —— 先上传资料生成周包"},
            400,
        )

    if progress:
        progress(f"合并 {len(picked)} 个周包…")
    merged = review_cards.merge_week_cards([item.get("cards") or [] for item in picked])
    if not merged:
        return {"ok": False, "msg": "这些周包里没有卡片"}, 400

    merged = await _review_consolidate_cards(merged, progress=progress)
    merged, leaked = review_cards.filter_answer_leaks(merged)
    if leaked:
        print(f"[review] 综合后过滤掉 {leaked} 张带作业答案的卡")
    if not merged:
        return {"ok": False, "msg": "归并后没有卡片了"}, 400

    splits = review_cards.split_packs(merged)
    stamp = _review_stamp()
    base = review_cards.next_pack_id("c", stamp)
    pack_ids = _review_pack_ids(base, len(splits))
    created: List[Dict[str, Any]] = []
    source_ids = [str(item.get("pack_id") or "") for item in picked]
    for idx, part in enumerate(splits):
        name = review_cards.pack_display_name(
            subject, part["chapter"], part["part"], part["parts"], kind="composite"
        )
        try:
            meta = _review_write_pack(
                pack_id=pack_ids[idx],
                name=name,
                cards=part["cards"],
                subject=subject,
                kind="composite",
                date=_review_today(),
                title="综合复习",
                sources=source_ids,
                source_text="",
                device_id=device_id,
                extra={"date_from": date_from, "date_to": date_to},
            )
        except PackBuildError as exc:
            return {"ok": False, "msg": f"打包失败：{exc}"}, 400
        created.append(
            {
                "pack_id": pack_ids[idx],
                "name": meta.get("name"),
                "card_count": meta.get("total_cards", 0),
            }
        )

    total = sum(c["card_count"] for c in created)
    print(
        f"[review] 综合 {subject}（{date_from or '最早'}~{date_to or '最新'}）："
        f"{len(picked)} 个周包 → {total} 张卡，{len(created)} 个包"
    )
    return (
        {
            "ok": True,
            "msg": f"已合成 {total} 张综合卡，并下发到设备",
            "data": {
                "packs": created,
                "source_count": len(picked),
                "card_count": total,
            },
        },
        200,
    )


@app.post("/admin/api/review/composite")
async def admin_review_composite(req: Request):
    """手动合成「综合复习包」：科目 + 时间范围 → 合并这段时间的周包。

    改成后台任务（AI 归并要几十秒，长连接会被隧道掐断）→ 返回 job_id 轮询。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    subject = str(data.get("subject") or "").strip()
    date_from = str(data.get("date_from") or "").strip()
    date_to = str(data.get("date_to") or "").strip()
    device_id = str(data.get("device_id") or "").strip()
    if not subject:
        return JSONResponse({"ok": False, "msg": "先填科目"}, status_code=400)
    if device_id and not get_storage().get_device(device_id):
        return JSONResponse({"ok": False, "msg": "这台设备还没登记"}, status_code=404)

    job_id = _review_job_new(0)
    _REVIEW_JOBS[job_id]["progress"] = "已接收合成请求，准备中…"

    async def runner(progress):
        return await _review_composite_process(
            subject, date_from, date_to, device_id, progress=progress
        )

    asyncio.create_task(_review_finish_job(job_id, runner))
    return JSONResponse(
        {"ok": True, "job_id": job_id, "msg": "已开始合成，正在后台处理…"}, status_code=202
    )


@app.post("/admin/api/review/rename")
async def admin_review_rename(req: Request):
    """改复习包显示名（重写 meta.json；标记设备重新同步让新名字生效）。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    pack_id = str(data.get("pack_id") or "").strip()
    name = str(data.get("name") or "").strip()
    if not pack_id:
        return JSONResponse({"ok": False, "msg": "没指定复习包"}, status_code=400)
    if not name:
        return JSONResponse({"ok": False, "msg": "名字不能为空"}, status_code=400)
    storage = get_storage()
    try:
        raw = storage.read_pack_file(pack_id, "meta.json")
        meta = json.loads(raw.decode("utf-8"))
    except (OSError, ValueError, UnicodeDecodeError):
        return JSONResponse({"ok": False, "msg": f"找不到这个包：{pack_id}"}, status_code=404)
    if not isinstance(meta, dict):
        return JSONResponse({"ok": False, "msg": "meta 内容不对"}, status_code=400)
    meta["name"] = name[:48]
    raw_new = json.dumps(meta, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    if len(raw_new) > 511:
        meta["name"] = review_cards.trim_with_mark(name, 32)
        raw_new = json.dumps(meta, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    if len(raw_new) > 511:
        return JSONResponse({"ok": False, "msg": "名字太长，设备端放不下"}, status_code=400)
    storage.write_pack_file(pack_id, "meta.json", raw_new)
    review = storage.read_review_item(pack_id)
    if isinstance(review, dict):
        review["name"] = str(meta["name"])
        storage.write_review_item(pack_id, review)
    _review_flag_resync(pack_id)
    return JSONResponse({"ok": True, "msg": "已重命名（设备下次同步时更新）"})


def _review_flag_resync(pack_id: str) -> int:
    """让能看到这个包的设备重新同步一次（设备按清单重新拉 meta/卡片）。"""
    storage = get_storage()
    owner = storage.get_assign("packs", pack_id)
    devices = storage.read_devices()
    targets = [owner] if owner else list(devices.keys())
    count = 0
    for did in targets:
        if did in devices and storage.set_device_flag(did, "resync", True):
            count += 1
    return count


@app.post("/admin/api/review/repush")
async def admin_review_repush(req: Request):
    """手动让设备重新下发（下一次心跳生效）。"""
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    pack_id = str(data.get("pack_id") or "").strip()
    if not pack_id:
        return JSONResponse({"ok": False, "msg": "没指定复习包"}, status_code=400)
    storage = get_storage()
    if not (storage.packs_dir / pack_id / "meta.json").is_file():
        return JSONResponse({"ok": False, "msg": f"找不到这个包：{pack_id}"}, status_code=404)
    count = _review_flag_resync(pack_id)
    if count <= 0:
        return JSONResponse({"ok": True, "msg": "已标记；还没有登记设备，接入后自动下发"})
    return JSONResponse({"ok": True, "msg": f"已标记重新下发（{count} 台设备下次同步生效）"})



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
            if fname.lower().endswith(".epub"):
                try:
                    size += (storage.books_dir / bid / fname).stat().st_size
                except OSError:
                    pass
                continue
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
            "assigned_to": storage.get_assign("books", bid),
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


@app.post("/admin/api/assign")
async def admin_assign(req: Request):
    """改一份内容（学科包 / 电子书 / 课表）的归属设备。

    device_id 留空 = 公共（所有设备同步下发）。
    """
    if (fail := _require_session(req)):
        return fail
    if (fail := _require_csrf(req)):
        return fail
    data = await _admin_json(req)
    kind = str(data.get("kind") or "").strip()
    key = str(data.get("key") or "").strip()
    target = str(data.get("device_id") or "").strip()
    if kind not in ("packs", "books", "schedule"):
        return JSONResponse({"ok": False, "msg": "类型不对"}, status_code=400)
    storage = get_storage()
    if target and not storage.get_device(target):
        return JSONResponse(
            {"ok": False, "msg": "这台设备还没登记"}, status_code=404
        )
    if kind == "packs" and key:
        meta = None
        try:
            meta = json.loads(storage.read_pack_file(key, "meta.json").decode("utf-8"))
        except (OSError, ValueError, UnicodeDecodeError):
            meta = None
        if isinstance(meta, dict) and meta.get("key_type") == "device":
            owner = storage.get_assign("packs", key)
            if target and target != owner:
                return JSONResponse(
                    {
                        "ok": False,
                        "msg": "这个包用设备密钥加密，换设备后打不开 —— 请重新打包到这台设备",
                    },
                    status_code=400,
                )
    if not storage.set_assign(kind, key, target):
        return JSONResponse({"ok": False, "msg": "保存失败"}, status_code=500)
    msg = "已改为只发给这台设备" if target else "已改为所有设备"
    return JSONResponse({"ok": True, "msg": msg})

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
async def admin_books_clean(
    req: Request,
    file: UploadFile = File(...),
    device_id: str = Form(""),
):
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
    book_id = _safe_book_id(Path(file.filename or "book").stem)
    if not book_id:
        return JSONResponse({"ok": False, "msg": "文件名里没有可用的书名"}, status_code=400)
    overwriting = book_id in get_storage().list_book_ids()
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
    # 记录归属：不选设备 = 公共。
    target = (device_id or "").strip()
    if target and not storage.get_device(target):
        return JSONResponse(
            {"ok": False, "msg": f"这台设备还没登记：{target}（书已入库，归属未设置）"},
            status_code=404,
        )
    storage.set_assign("books", result["book_id"], target)
    msg = "清洗完成"
    if overwriting:
        msg = f"清洗完成（覆盖了同名的《{result['book_id']}》）"
    return JSONResponse({"ok": True, "msg": msg, "data": result["info"]})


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


# ================================================================ AI 拆解公共件
#
# 管理台的两次「拆解」（讲义→卡片、课表→结构化）走同一条路，问题也一样：
#
#   1. 模型调用是**同步阻塞**的（httpx 直连，最长 60 秒）。在 async 处理函数里
#      直接调 = 这 60 秒整个网关不响应别人（固件心跳、天气、别的页面全卡住）。
#      所以统一丢进线程池，事件循环始终空着。
#   2. 模型爱把 JSON 包在 ```json 围栏里。只 strip('`') 会把围栏里的
#      "json\n" 留在开头 → json.loads 必然失败，用户看到「不是合法 JSON」。
#
# 两条都由 _ai_json_call 兜住，调用方只关心「拿到结构化结果 / 拿到温和的中文错误」。

AI_INPUT_MAX_CHARS = 60000

AI_TEXT_TIMEOUT_SECONDS = 120


def _extract_json(raw: str) -> Any:
    """从模型返回里抠出 JSON（容忍代码围栏、前后废话、数组/对象两种形态）。

    解析失败抛 ValueError。
    """
    text = str(raw or "").strip()
    # ① 原样
    try:
        return json.loads(text)
    except json.JSONDecodeError:
        pass
    # ② 去 ``` 围栏（```json / ```JSON / ``` 都认）
    fenced = re.sub(r"^```[a-zA-Z]*\s*", "", text)
    fenced = re.sub(r"```\s*$", "", fenced).strip()
    try:
        return json.loads(fenced)
    except json.JSONDecodeError:
        pass
    # ③ 抠最外层的 [] 或 {}（模型常在 JSON 前后加一句解释）
    for opener, closer in ((chr(91), chr(93)), (chr(123), chr(125))):
        i, j = fenced.find(opener), fenced.rfind(closer)
        if i >= 0 and j > i:
            try:
                return json.loads(fenced[i : j + 1])
            except json.JSONDecodeError:
                continue
    raise ValueError("模型返回的不是 JSON")


async def _ai_json_call(
    system_prompt: str,
    user_text: str,
    what: str,
    timeout_seconds: Optional[float] = None,
    retries: int = 0,
) -> Any:
    """调模型并解析 JSON（线程池执行，不堵事件循环）。

    抛 RouterError → 调用方转成 502；抛 ValueError → 转成「结果格式不对」。
    """
    router = get_router()
    started = time.time()
    raw = ""
    for attempt in range(retries + 1):
        try:
            raw = await run_in_threadpool(
                router._text_call, system_prompt, user_text, timeout_seconds
            )
            break
        except RouterError:
            if attempt >= retries:
                raise
            print(f"[admin] {what} 调用失败，{2 * (attempt + 1)} 秒后重试")
            await asyncio.sleep(2 * (attempt + 1))
    parsed = _extract_json(raw)
    print(
        f"[admin] {what} 完成：输入 {len(user_text)} 字，返回 {len(raw or str())} 字符，"
        f"耗时 {time.time() - started:.1f}s"
    )
    return parsed


# 书名同时是**目录名**和**文件名前缀**，所以必须是安全字符。
# 以前直接用 Path(filename).stem：
#   「..\..\x」这类名字能带出奇怪字符（Linux 上反斜杠不是分隔符，
#   会原样进目录名），文件名里的引号/斜杠也可能让后续路径操作出错。
# 统一收敛成「字母数字汉字 - _」，别的字符换成下划线。
_BOOK_ID_BAD = re.compile(r"[^\w\u4e00-\u9fff-]+", re.UNICODE)


def _safe_book_id(stem: str) -> str:
    """把上传文件名收敛成安全的 book_id（空串表示不可用）。"""
    name = _BOOK_ID_BAD.sub("_", str(stem or "").strip()).strip("_")
    name = name[:60]
    if name in ("", ".", ".."):
        return ""
    return name


def clean_book_data(raw: bytes, suffix: str, book_id: str, title: str) -> Dict[str, Any]:
    """`book_cleaner.clean_book` 的内存版（管理台上传用，不落临时文件）。"""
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
    # 管理台是零构建单文件，改了就必须让浏览器拿到新版本；
    # 否则用户看到的是缓存里的旧 JS，改了也「不生效」。
    return FileResponse(str(page), headers={"Cache-Control": "no-store, must-revalidate", "Pragma": "no-cache"})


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
    """管理台静态资源（`web/` 下的 `.js`）。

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
