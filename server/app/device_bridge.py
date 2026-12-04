# -*- coding: utf-8 -*-
"""app/device_bridge.py —— 虚拟设备桥（REBUILD-SPEC §6）。

三件事：

1. **DeviceBridge.call** —— 回环打**本机真实设备 API**：
   签名 + {"payload": b64} 加密信封 + 解密响应 + 验签，走的是生产协议本身，
   不是「模拟一下」。管理台的「模拟屏」用它来复现真机的请求。
2. **read_pack_cards** —— 读 <root>/packs/<pack_id>/{meta.json,index.idx,cards.enc}
   并解密出卡片列表（设备侧用 device_secret[0:16] 解密 cards.enc）。
3. **scan_wifi** —— 扫周边热点（真实调用 nmcli / iw，nmcli 优先）。

协议口径（REBUILD-SPEC §0.2，与固件 net_client.h 一致）：

    请求签名 X-Signature = HMAC-SHA256(key=secret32,
        msg="METHOD\nPATH\nX-Timestamp\nSHA256(raw_body).hexdigest()")
        METHOD 大写；PATH = **纯路径**（不含域名 / query / 挂载前缀）。
    响应签名 X-Resp-Signature = HMAC-SHA256(key=secret32,
        msg="X-Timestamp\nSHA256(resp_body).hexdigest()")
        → **用请求时的 ts 验签**（拿当前时间验会差 1~2 秒）。
    业务信封 {"payload": "<base64(IV||CTR密文)>"}，AES-128-CTR，
        密钥 = secret[0:16]，IV 16 字节每次随机。

⚠️ call 是 **async**：main.py 原文是
    result = await _bridge(device_id).call(method, path, payload)
（同步 def 会直接抛 "object dict can't be used in 'await' expression"）。
"""

from __future__ import annotations

import asyncio
import base64
import binascii
import hashlib
import hmac
import json
import os
import re
import struct
import threading
import time
import zlib
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

import httpx

from app.pack_builder import CARDS_MAX_COUNT, DEMO_KEY, aes_ctr_crypt

__all__ = ["BridgeError", "DeviceBridge", "read_pack_cards", "scan_wifi"]


class BridgeError(RuntimeError):
    """设备桥出错（main.py 捕获后回 400）。"""


# ================================================================ 密钥与签名


def _secret_bytes(secret_hex: str) -> bytes:
    """device_secret 的 hex → bytes（32 字节）。"""
    try:
        raw = bytes.fromhex(str(secret_hex or "").strip())
    except (ValueError, TypeError) as exc:
        raise BridgeError("设备密钥不是合法 hex：%s" % exc) from exc
    if len(raw) < 16:
        raise BridgeError("设备密钥至少要 16 字节，收到 %d 字节" % len(raw))
    return raw


def _aes_key(secret_hex: str) -> bytes:
    """AES 密钥 = device_secret 的**前 16 字节**（HMAC 才用完整 32 字节）。"""
    return _secret_bytes(secret_hex)[:16]


def _hmac_hex(key: bytes, message: str) -> str:
    return hmac.new(key, message.encode("utf-8"), hashlib.sha256).hexdigest()


def sign_request(method: str, path: str, timestamp: str, body: bytes, secret_hex: str) -> str:
    """请求签名：HMAC-SHA256(secret32, "METHOD\nPATH\nTS\nSHA256(body)")。"""
    message = "%s\n%s\n%s\n%s" % (
        str(method or "GET").upper(),
        str(path or ""),
        str(timestamp or ""),
        hashlib.sha256(body or b"").hexdigest(),
    )
    return _hmac_hex(_secret_bytes(secret_hex), message)


def sign_response(timestamp: str, body: bytes, secret_hex: str) -> str:
    """响应签名：HMAC-SHA256(secret32, "TS\nSHA256(body)")（没有 METHOD/PATH）。"""
    message = "%s\n%s" % (str(timestamp or ""), hashlib.sha256(body or b"").hexdigest())
    return _hmac_hex(_secret_bytes(secret_hex), message)


def verify_response(timestamp: str, body: bytes, signature: str, secret_hex: str) -> bool:
    """用**请求时的 ts** 校验响应签名。"""
    if not signature:
        return False
    try:
        expect = sign_response(timestamp, body, secret_hex)
    except BridgeError:
        return False
    return hmac.compare_digest(expect, str(signature).strip().lower())


def encrypt_envelope(plaintext: bytes, secret_hex: str) -> str:
    """业务信封：base64(IV || AES-128-CTR(明文))。"""
    key = _aes_key(secret_hex)
    iv = os.urandom(16)
    return base64.b64encode(iv + aes_ctr_crypt(key, iv, plaintext)).decode("ascii")


def decrypt_envelope(envelope_b64: str, secret_hex: str) -> bytes:
    """信封 → 明文。"""
    try:
        blob = base64.b64decode(str(envelope_b64 or ""), validate=False)
    except (binascii.Error, ValueError) as exc:
        raise BridgeError("响应 payload 不是合法 base64：%s" % exc) from exc
    if len(blob) < 16:
        raise BridgeError("响应 payload 太短（没有 IV 头）")
    return aes_ctr_crypt(_aes_key(secret_hex), blob[:16], blob[16:])


# ================================================================ 设备桥


class DeviceBridge:
    """虚拟设备的网络层：回环打本机真实设备 API。

    secret_provider：无参可调用 → 返回 device_secret 的 hex（取不到返回 ""）。
    """

    def __init__(self, base_url: str, device_id: str, secret_provider: Callable[[], str]):
        self.base_url = str(base_url or "").rstrip("/")
        self.device_id = str(device_id or "")
        self.secret_provider = secret_provider
        self.timeout = 20.0

    # -------------------------------------------------------------- 内部

    def _secret(self) -> str:
        provider = self.secret_provider
        try:
            raw = provider() if callable(provider) else provider
        except Exception as exc:  # 取密钥失败也要变成 BridgeError
            raise BridgeError("取设备密钥失败：%s" % exc) from exc
        return str(raw or "").strip()

    @staticmethod
    def _split_path(path: str) -> Tuple[str, str]:
        """把路径拆成 (纯路径, 实际请求路径)。

        - **纯路径**（去 query）= 签名口径（固件 net_client.h §3.2：
          签名 PATH 恒为纯 API 路径，不含 query、不含挂载前缀）。
        - **实际请求路径**保留 query —— 固件的 nr_build_ota_url 就是
          "签名用纯路径、请求带 query"，OTA 检查的 device_id / current_ver
          就在 query 里，丢了就拿不到。
        """
        raw = str(path or "").strip()
        if not raw:
            raise BridgeError("路径不能为空")
        if not raw.startswith("/"):
            raw = "/" + raw
        pure = raw.split("?", 1)[0]
        return pure, raw

    @staticmethod
    def _build_body(method: str, payload: Any, secret_hex: str) -> bytes:
        """请求体。

        POST 之类带业务数据的请求：{"payload": "<b64>"}（外层是明文 JSON）。
        GET/HEAD 且没有业务数据时：空 body（固件的 OTA 检查就是空 body，
        签名对空 body 的 sha256 计算）。
        """
        has_payload = bool(payload)
        if method in ("GET", "HEAD") and not has_payload:
            return b""
        plain = json.dumps(
            payload if payload is not None else {},
            ensure_ascii=False,
            separators=(",", ":"),
        ).encode("utf-8")
        envelope = json.dumps(
            {"payload": encrypt_envelope(plain, secret_hex)},
            ensure_ascii=False,
            separators=(",", ":"),
        ).encode("utf-8")
        return envelope

    # -------------------------------------------------------------- 对外

    async def call(self, method: str, path: str, payload: dict) -> Dict[str, Any]:
        """对 base_url + path 发一次**真实设备端请求**。

        返回 {"status", "code", "msg", "data", "ts", "sig", "resp_sig", "verify"}；
        出错抛 BridgeError。

        注意：**验签失败不抛异常**（verify=False），因为这个接口是给管理台
        调试用的 —— 要把签名/验签结果原样显示出来。真正的错误（连不上、
        响应不是 JSON、没密钥）才抛 BridgeError。
        """
        method = str(method or "GET").upper()
        pure_path, request_path = self._split_path(path)
        secret_hex = self._secret()
        if not secret_hex:
            raise BridgeError("设备还没登记，拿不到密钥：%s" % self.device_id)

        ts = str(int(time.time()))
        body = self._build_body(method, payload, secret_hex)
        signature = sign_request(method, pure_path, ts, body, secret_hex)

        headers = {
            "X-Device-Id": self.device_id,
            "X-Timestamp": ts,
            "X-Signature": signature,
            "Content-Type": "application/json",
        }
        # 请求 URL 保留 query（签名才用纯路径）
        url = self.base_url + request_path

        try:
            # trust_env=False：本机回环必须绕开出口代理，否则 403。
            async with httpx.AsyncClient(trust_env=False, timeout=self.timeout) as client:
                response = await client.request(method, url, content=body, headers=headers)
        except Exception as exc:
            raise BridgeError("请求设备接口失败：%s" % exc) from exc

        raw = response.content
        resp_sig = str(response.headers.get("X-Resp-Signature", ""))
        verified = verify_response(ts, raw, resp_sig, secret_hex)

        try:
            envelope = json.loads(raw.decode("utf-8"))
        except (UnicodeDecodeError, ValueError) as exc:
            raise BridgeError(
                "设备响应不是合法 JSON（HTTP %d）：%s" % (response.status_code, exc)
            ) from exc
        if not isinstance(envelope, dict):
            raise BridgeError("设备响应不是 JSON 对象（HTTP %d）" % response.status_code)

        try:
            code = int(envelope.get("code", -1))
        except (TypeError, ValueError):
            code = -1
        msg = str(envelope.get("msg", ""))

        data: Any = None
        payload_b64 = str(envelope.get("payload") or "")
        if payload_b64:
            try:
                data = json.loads(decrypt_envelope(payload_b64, secret_hex).decode("utf-8"))
            except Exception:
                # 解不开就把 data 留空（verify 字段会说明问题出在哪）
                data = None

        return {
            "status": int(response.status_code),
            "code": code,
            "msg": msg,
            "data": data,
            "ts": ts,
            "sig": signature,
            "resp_sig": resp_sig,
            "verify": verified,
        }

    def call_sync(self, method: str, path: str, payload: dict) -> Dict[str, Any]:
        """同步壳（给脚本/命令行小工具用）。

        call 本身是 async（main.py 原文就是 await ... .call(...)），这里只是
        帮不想开事件循环的调用方跑一次而已。
        """
        try:
            asyncio.get_running_loop()
        except RuntimeError:
            return asyncio.run(self.call(method, path, payload))
        # 已经在事件循环里了 → 另起线程跑一个新事件循环，别把当前循环堵死
        box: Dict[str, Any] = {}

        def worker() -> None:
            box["result"] = asyncio.run(self.call(method, path, payload))

        thread = threading.Thread(target=worker, daemon=True)
        thread.start()
        thread.join()
        return box.get("result") or {}


# ================================================================ 读卡


def _parse_index(idx: bytes) -> List[int]:
    """解析 index.idx（与固件 cards_parse_index 逐条对齐）。"""
    if len(idx) < 12:
        raise ValueError("索引文件太短（%d 字节）" % len(idx))
    if idx[0:4] != b"IDX1":
        raise ValueError("索引魔数不对（不是 IDX1）")
    version, count = struct.unpack(">HH", idx[4:8])
    (crc,) = struct.unpack(">I", idx[8:12])
    if version != 1:
        raise ValueError("索引版本不支持：%d" % version)
    if count == 0:
        raise ValueError("索引张数为 0（没有卡的包不算有效学科包）")
    if count > CARDS_MAX_COUNT:
        raise ValueError("索引张数 %d 超过上限 %d" % (count, CARDS_MAX_COUNT))
    if len(idx) < 12 + count * 4:
        raise ValueError("索引被截断（%d < %d）" % (len(idx), 12 + count * 4))
    area = idx[12 : 12 + count * 4]
    if (zlib.crc32(area) & 0xFFFFFFFF) != crc:
        raise ValueError("索引 CRC32 校验失败")
    offsets = list(struct.unpack(">%dI" % count, area))
    for offset in offsets:
        if offset < 16:
            raise ValueError("索引偏移 %d 越界（不能指到 IV 里去）" % offset)
    return offsets


def read_pack_cards(root: Path, pack_id: str, secret_hex: str) -> List[Dict[str, Any]]:
    """读 <root>/packs/<pack_id>/{meta.json,index.idx,cards.enc} 并解密出卡片列表。

    文件不存在 → FileNotFoundError；索引/密文损坏 → ValueError。
    （main.py 捕获这两个 → 404。）
    """
    base = Path(root) / "packs" / str(pack_id)
    meta_path = base / "meta.json"
    idx_path = base / "index.idx"
    enc_path = base / "cards.enc"
    for path in (meta_path, idx_path, enc_path):
        if not path.is_file():
            raise FileNotFoundError("学科包文件缺失：%s" % path.name)

    try:
        meta = json.loads(meta_path.read_text("utf-8"))
    except (UnicodeDecodeError, ValueError) as exc:
        raise ValueError("meta.json 坏了：%s" % exc) from exc
    if not isinstance(meta, dict):
        raise ValueError("meta.json 不是 JSON 对象")

    key_type = str(meta.get("key_type", "device")).strip().lower()
    if key_type == "demo":
        key = DEMO_KEY
    else:
        key = _aes_key(secret_hex)

    idx = idx_path.read_bytes()
    offsets = _parse_index(idx)

    enc = enc_path.read_bytes()
    if len(enc) < 16:
        raise ValueError("cards.enc 太短（%d 字节）" % len(enc))
    iv = enc[:16]
    plain = aes_ctr_crypt(key, iv, enc[16:])

    cards: List[Dict[str, Any]] = []
    for index, offset in enumerate(offsets):
        start = offset - 16  # 偏移是文件内偏移 → 载荷区内偏移
        if index + 1 < len(offsets):
            end = offsets[index + 1] - 16
        else:
            end = len(plain)
        if start < 0 or end <= start or end > len(plain):
            raise ValueError("第 %d 张卡的偏移越界" % (index + 1))
        chunk = plain[start:end].strip()
        if not chunk:
            raise ValueError("第 %d 张卡是空的" % (index + 1))
        try:
            card = json.loads(chunk.decode("utf-8"))
        except (UnicodeDecodeError, ValueError) as exc:
            raise ValueError("第 %d 张卡解析失败：%s" % (index + 1, exc)) from exc
        if not isinstance(card, dict):
            raise ValueError("第 %d 张卡不是 JSON 对象" % (index + 1))
        cards.append(card)
    if not cards:
        raise ValueError("学科包里没有卡片")
    return cards


# ================================================================ 扫 Wi-Fi


#: nmcli terse 模式的字段顺序（-f 参数）。
_NMCLI_FIELDS = ("IN-USE", "SSID", "SIGNAL", "SECURITY", "BSSID")

#: 不需要密码的加密方式（OWE 是无密码过渡模式）。
_OPEN_SECURITY = {"", "--", "NONE", "OPEN", "OWE"}


async def _run_cmd(cmd: Sequence[str], timeout: float = 15.0):
    """跑一个外部命令（**不阻塞事件循环**）。返回 (rc, stdout, stderr) 或 None。"""
    try:
        proc = await asyncio.create_subprocess_exec(
            *cmd,
            stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.PIPE,
        )
    except (FileNotFoundError, PermissionError, NotImplementedError, OSError):
        return None  # 工具不存在 / 不可执行
    try:
        out, err = await asyncio.wait_for(proc.communicate(), timeout=timeout)
    except asyncio.TimeoutError:
        try:
            proc.kill()
        except ProcessLookupError:
            pass
        try:
            await proc.wait()
        except ProcessLookupError:
            pass
        return None
    return (
        int(proc.returncode or 0),
        out.decode("utf-8", "replace"),
        err.decode("utf-8", "replace"),
    )


def _terse_split(line: str) -> List[str]:
    """按 nmcli terse 模式的 ':' 切字段（反斜杠转义的冒号不算分隔符）。"""
    fields: List[str] = []
    current: List[str] = []
    index = 0
    while index < len(line):
        char = line[index]
        if char == "\\" and index + 1 < len(line):
            current.append(line[index + 1])
            index += 2
            continue
        if char == ":":
            fields.append("".join(current))
            current = []
            index += 1
            continue
        current.append(char)
        index += 1
    fields.append("".join(current))
    return fields


def _is_locked(security: str) -> bool:
    """加密热点 = 需要密码。"""
    text = str(security or "").strip().upper()
    if not text:
        return False
    parts = [p for p in text.replace(",", " ").split() if p]
    if not parts:
        return False
    return any(part not in _OPEN_SECURITY for part in parts)


def _parse_signal(text: str) -> Optional[int]:
    text = str(text or "").strip()
    if not text or text == "--":
        return None
    try:
        return int(float(text))
    except (TypeError, ValueError):
        return None


def _dbm_to_pct(dbm: float) -> int:
    """dBm → 0..100（-100dBm→0，-50dBm→100），和 nmcli 的百分比一个量纲。"""
    pct = (float(dbm) + 100.0) * 2.0
    return int(max(0, min(100, round(pct))))


def _parse_nmcli(text: str) -> List[Dict[str, Any]]:
    aps: List[Dict[str, Any]] = []
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("Error:") or line.startswith("/*"):
            continue
        fields = _terse_split(line)
        if len(fields) < len(_NMCLI_FIELDS):
            continue
        ssid = fields[1].strip()
        if not ssid:
            continue  # 隐藏网络没有名字，跳过
        aps.append(
            {
                "ssid": ssid,
                "locked": _is_locked(fields[3]),
                "signal": _parse_signal(fields[2]),
                "bssid": fields[4].strip() or None,
            }
        )
    return aps


def _parse_iw(text: str) -> List[Dict[str, Any]]:
    aps: List[Dict[str, Any]] = []
    current: Optional[Dict[str, Any]] = None
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if line.startswith("BSS "):
            if current is not None:
                aps.append(current)
            bssid = line[4:].split("(")[0].strip()
            current = {"ssid": "", "locked": False, "signal": None, "bssid": bssid or None}
            continue
        if current is None:
            continue
        if line.startswith("SSID:"):
            current["ssid"] = line[5:].strip()
        elif line.startswith("signal:"):
            found = re.search(r"(-?\d+(?:\.\d+)?)\s*dBm", line)
            if found:
                current["signal"] = _dbm_to_pct(float(found.group(1)))
        elif line.startswith("capability:"):
            if "Privacy" in line:
                current["locked"] = True
        elif line.startswith("RSN:") or line.startswith("WPA:"):
            current["locked"] = True
    if current is not None:
        aps.append(current)
    return [ap for ap in aps if ap.get("ssid")]


async def _scan_nmcli() -> Optional[List[Dict[str, Any]]]:
    result = await _run_cmd(
        ["nmcli", "-t", "-f", ",".join(_NMCLI_FIELDS), "device", "wifi", "list"],
        timeout=25.0,
    )
    if result is None:
        return None
    code, out, _err = result
    if code != 0:
        return None
    return _parse_nmcli(out)


async def _scan_iw() -> Optional[List[Dict[str, Any]]]:
    result = await _run_cmd(["iw", "dev"], timeout=10.0)
    if result is None:
        return None
    code, out, _err = result
    if code != 0:
        return None
    interface = ""
    for line in out.splitlines():
        found = re.match(r"\s*Interface\s+(\S+)", line)
        if found:
            interface = found.group(1)
            break
    if not interface:
        return None
    result = await _run_cmd(["iw", "dev", interface, "scan"], timeout=25.0)
    if result is None:
        return None
    code, out, _err = result
    if code != 0:
        return None
    return _parse_iw(out)


async def scan_wifi() -> List[Dict[str, Any]]:
    """扫周边热点。返回 [{"ssid", "locked", "signal", "bssid"}, ...]。

    真实调用 nmcli / iw（nmcli 优先）；都没有 → 返回 []（不抛异常）。
    locked = 加密热点（需要密码）。
    """
    try:
        aps = await _scan_nmcli()
        if aps is not None:
            return aps
        aps = await _scan_iw()
        if aps is not None:
            return aps
    except Exception as exc:  # 扫描失败不该把管理台带崩
        print("[wifi] 扫描失败：%s" % exc)
    return []
