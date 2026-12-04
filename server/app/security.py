# -*- coding: utf-8 -*-
"""
app/security.py —— 端云双向验签 + AES-128-CTR 业务信封。

契约：REBUILD-SPEC §0.2 / §3，固件侧对端实现见
`abbot/firmware/src/net/net_client.c` 与 `include/net_client.h`。

**逐字节不可改**：

- 设备密钥 = 32 字节。**AES 密钥取前 16 字节**，**HMAC 密钥取完整 32 字节**。
- 请求签名：
      HMAC-SHA256(secret32, f"{METHOD}\n{PATH}\n{TS}\n{SHA256(raw_body)}")
  `PATH` 是纯路径（不含域名、不含 query、不含 /abbot 前缀）。
- 响应签名：
      HMAC-SHA256(secret32, f"{TS}\n{SHA256(resp_body)}")
  （没有 METHOD 和 PATH）
- 业务信封：`{"payload": "<base64(IV||CTR密文)>"}`，IV 每次随机。
- 时间窗 ±60s，超限按 4001（CODE_SIGN）处理。

异常一律抛 `SecurityError`，由 `main.py` 统一映射成温和文案。
"""

from __future__ import annotations

import base64
import hashlib
import hmac
import json
import os
import time
from typing import Any, Optional, Union

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

CODE_SIGN = 4001

IV_LEN = 16
AES_KEY_LEN = 16
TIME_WINDOW_SECONDS = 60
TOKEN_TTL_SECONDS = 3600

SecretLike = Union[str, bytes, bytearray]


class SecurityError(RuntimeError):
    """安全层异常（签名不符 / 时间窗超限 / 信封损坏 / 令牌无效）。"""

    def __init__(self, message: str, code: int = CODE_SIGN) -> None:
        super().__init__(message)
        self.code = int(code)


# ---------------------------------------------------------------- 密钥
def _secret_bytes(secret: SecretLike) -> bytes:
    """把设备密钥（hex 串或 bytes）转成字节；不合法直接抛 SecurityError。"""
    if isinstance(secret, (bytes, bytearray)):
        data = bytes(secret)
    else:
        text = str(secret or "").strip()
        if not text:
            raise SecurityError("设备密钥为空")
        try:
            data = bytes.fromhex(text)
        except ValueError:
            raise SecurityError("设备密钥不是合法 hex")
    if len(data) < AES_KEY_LEN:
        raise SecurityError(f"设备密钥长度不足：{len(data)} 字节（至少 {AES_KEY_LEN}）")
    return data


def aes_key(secret: SecretLike) -> bytes:
    """AES-128 密钥 = 设备密钥**前 16 字节**。"""
    return _secret_bytes(secret)[:AES_KEY_LEN]


def add_counter(iv: bytes, counter: int) -> bytes:
    """大端序 128-bit 进位（与固件 nonce 公式对齐）。

    固件算局部块偏移时用 `block_index = payload_offset // 16`，
    再把 IV 当成大端 128 位整数加上 block_index —— 这里就是那个"加法"。
    """
    raw = bytes(iv)
    if len(raw) != IV_LEN:
        raise SecurityError(f"IV 必须是 {IV_LEN} 字节")
    value = (int.from_bytes(raw, "big") + int(counter)) % (1 << 128)
    return value.to_bytes(IV_LEN, "big")


# ---------------------------------------------------------------- 信封
def encrypt(plaintext: bytes, secret: SecretLike, iv: Optional[bytes] = None) -> str:
    """AES-128-CTR 加密，返回 `base64(IV||密文)`。

    不传 `iv` 时**每次随机**（生产路径两次结果必须不同）；
    测试向量会显式传固定 IV。
    """
    key = aes_key(secret)
    if iv is None:
        iv_bytes = os.urandom(IV_LEN)
    else:
        iv_bytes = bytes(iv)
        if len(iv_bytes) != IV_LEN:
            raise SecurityError(f"IV 必须是 {IV_LEN} 字节")
    encryptor = Cipher(algorithms.AES(key), modes.CTR(iv_bytes)).encryptor()
    ct = encryptor.update(bytes(plaintext)) + encryptor.finalize()
    return base64.b64encode(iv_bytes + ct).decode("ascii")


def decrypt(envelope_b64: str, secret: SecretLike) -> bytes:
    """解密 `base64(IV||密文)` → 明文字节。"""
    try:
        raw = base64.b64decode(str(envelope_b64), validate=True)
    except (ValueError, TypeError) as exc:
        raise SecurityError(f"信封不是合法 base64：{exc}")
    if len(raw) < IV_LEN:
        raise SecurityError("信封长度不足（连 IV 都不够）")
    iv_bytes, ct = raw[:IV_LEN], raw[IV_LEN:]
    decryptor = Cipher(algorithms.AES(aes_key(secret)), modes.CTR(iv_bytes)).decryptor()
    return decryptor.update(ct) + decryptor.finalize()


def encrypt_json(obj: Any, secret: SecretLike) -> str:
    """JSON → 信封（`ensure_ascii=False`，中文原样进 UTF-8 字节流）。"""
    payload = json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    return encrypt(payload, secret)


def decrypt_json(envelope_b64: str, secret: SecretLike) -> Any:
    """信封 → JSON 对象。"""
    plain = decrypt(envelope_b64, secret)
    try:
        return json.loads(plain.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise SecurityError(f"解密后不是合法 JSON：{exc}")


# ---------------------------------------------------------------- 签名
def _pure_path(path: str) -> str:
    """取纯路径：去掉 query / fragment / 可能的绝对地址前缀。"""
    text = str(path or "")
    for sep in ("#", "?"):
        if sep in text:
            text = text.split(sep, 1)[0]
    if "://" in text:
        text = "/" + text.split("://", 1)[1].split("/", 1)[1] if "/" in text.split("://", 1)[1] else "/"
    return text


def _hmac_hex(secret: SecretLike, message: bytes) -> str:
    return hmac.new(_secret_bytes(secret), message, hashlib.sha256).hexdigest()


def sign_request(
    method: str, path: str, timestamp: str, body: bytes, secret: SecretLike
) -> str:
    """请求签名（`X-Signature`）。

    msg = f"{METHOD}\n{纯路径}\n{ts}\n{sha256(raw_body).hexdigest()}"
    """
    digest = hashlib.sha256(bytes(body or b"")).hexdigest()
    message = (
        f"{str(method).upper()}\n{_pure_path(path)}\n{timestamp}\n{digest}"
    ).encode("utf-8")
    return _hmac_hex(secret, message)


def sign_response(timestamp: str, body: bytes, secret: SecretLike) -> str:
    """响应签名（`X-Resp-Signature`）。

    msg = f"{ts}\n{sha256(resp_body).hexdigest()}" —— **没有 METHOD 和 PATH**。
    """
    digest = hashlib.sha256(bytes(body or b"")).hexdigest()
    return _hmac_hex(secret, f"{timestamp}\n{digest}".encode("utf-8"))


def verify_request(
    method: str,
    path: str,
    timestamp: str,
    body: bytes,
    signature: str,
    secret: SecretLike,
) -> bool:
    """校验请求签名 + 时间窗（±60s）。

    通过返回 True；不通过抛 `SecurityError`（code=4001）。
    """
    try:
        ts = int(str(timestamp).strip())
    except (TypeError, ValueError):
        raise SecurityError("请求时间戳格式不对")
    drift = abs(int(time.time()) - ts)
    if drift > TIME_WINDOW_SECONDS:
        raise SecurityError(f"请求时间戳超出允许窗口（偏差 {drift} 秒）")
    expected = sign_request(method, path, timestamp, body, secret)
    if not hmac.compare_digest(str(signature or "").lower(), expected):
        raise SecurityError("请求签名校验失败")
    return True


# ---------------------------------------------------------------- 下载令牌
def issue_token(device_id: str, rel_path: str, secret: SecretLike) -> str:
    """签发下载令牌：绑定 (device_id, rel_path) + 有效期。

    令牌对设备端是**不透明串**（固件只原样回传），格式：
        base64url("{device_id}\n{rel_path}\n{exp}") + "." + hmac前32位
    """
    payload = f"{device_id}\n{rel_path}\n{int(time.time()) + TOKEN_TTL_SECONDS}"
    encoded = base64.urlsafe_b64encode(payload.encode("utf-8")).decode("ascii").rstrip("=")
    mac = hmac.new(
        _secret_bytes(secret), payload.encode("utf-8"), hashlib.sha256
    ).hexdigest()[:32]
    return f"{encoded}.{mac}"


def verify_token(token: str, device_id: str, secret: SecretLike) -> str:
    """校验下载令牌，返回它承载的**相对路径**。失败抛 `SecurityError`。"""
    raw = str(token or "")
    if "." not in raw:
        raise SecurityError("下载令牌格式不对")
    encoded, mac = raw.rsplit(".", 1)
    padding = "=" * (-len(encoded) % 4)
    try:
        payload = base64.urlsafe_b64decode(encoded + padding).decode("utf-8")
    except (ValueError, UnicodeDecodeError) as exc:
        raise SecurityError(f"下载令牌解不开：{exc}")
    expected = hmac.new(
        _secret_bytes(secret), payload.encode("utf-8"), hashlib.sha256
    ).hexdigest()[:32]
    if not hmac.compare_digest(str(mac or "").lower(), expected):
        raise SecurityError("下载令牌校验失败")
    parts = payload.split("\n")
    if len(parts) != 3:
        raise SecurityError("下载令牌内容不对")
    tok_device, rel_path, exp_raw = parts
    if tok_device != str(device_id):
        raise SecurityError("下载令牌不属于本设备")
    try:
        exp = int(exp_raw)
    except (TypeError, ValueError):
        raise SecurityError("下载令牌有效期不对")
    if exp < int(time.time()):
        raise SecurityError("下载令牌已过期")
    if not rel_path or rel_path.startswith("/") or ".." in rel_path:
        raise SecurityError(f"下载令牌里的路径非法：{rel_path}")
    return rel_path
