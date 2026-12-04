#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
doc/verify/gen_vectors.py —— 生成端云安全信封的锁定向量组。

用法（从 abbot/ 目录）：
    python3 server/doc/verify/gen_vectors.py            # 打印向量
    python3 server/doc/verify/gen_vectors.py --write    # 写 server/tests/vectors.json

**为什么要有这个脚本**：doc/05《云端接口与AI推理引擎契约》§3.4 的向量组原件
在刻盘里是 0 字节（文档丢失，向量随之丢失）。2026-12-04 依据契约重算并固化到
server/tests/vectors.json，闸门思想不变 —— **改实现不改向量必报 FAIL**。

**向量不依赖 app.security**：本脚本用 cryptography + hmac **独立实现**一遍契约
（所以它既是生成器也是第二实现），测试拿 app.security 去比对，两条路径对不上就报错。
"""

from __future__ import annotations

import base64
import hashlib
import hmac
import json
import sys
from pathlib import Path

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

SERVER_DIR = Path(__file__).resolve().parents[2]
VECTORS_PATH = SERVER_DIR / "tests" / "vectors.json"

# ---- 固定输入（确定性向量，必须跨机器一致）
SECRET_HEX = "5a" * 32                      # 32 字节设备密钥
IV_HEX = "0f1e2d3c4b5a69788796a5b4c3d2e1f0"  # 16 字节固定测试 IV
PLAINTEXT = b"0123456789"                   # 10 字节 ASCII
TS = "1795412000"                           # 固定时间戳（只用于纯签名向量）
PATH = "/api/v1/ping"
METHOD = "POST"


def aes_key(secret_hex: str) -> bytes:
    return bytes.fromhex(secret_hex)[:16]


def add_counter(iv: bytes, counter: int) -> bytes:
    return ((int.from_bytes(iv, "big") + counter) % (1 << 128)).to_bytes(16, "big")


def ctr(key: bytes, iv: bytes, data: bytes) -> bytes:
    enc = Cipher(algorithms.AES(key), modes.CTR(iv)).encryptor()
    return enc.update(data) + enc.finalize()


def hmac_hex(secret_hex: str, message: bytes) -> str:
    return hmac.new(bytes.fromhex(secret_hex), message, hashlib.sha256).hexdigest()


def build() -> dict:
    key = aes_key(SECRET_HEX)
    iv = bytes.fromhex(IV_HEX)
    secret = bytes.fromhex(SECRET_HEX)

    ct0 = ctr(key, iv, PLAINTEXT)
    envelope = base64.b64encode(iv + ct0).decode("ascii")

    nonce2 = add_counter(iv, 2)
    ct2 = ctr(key, nonce2, PLAINTEXT)

    raw_body = (b'{"payload":"' + b"A" * 60)[:50]
    raw_resp_body = (b'{"code":0,"msg":"ok","payload":"' + b"B" * 60)[:50]

    request_signature = hmac_hex(
        SECRET_HEX,
        f"{METHOD}\n{PATH}\n{TS}\n{hashlib.sha256(raw_body).hexdigest()}".encode("utf-8"),
    )
    resp_signature = hmac_hex(
        SECRET_HEX,
        f"{TS}\n{hashlib.sha256(raw_resp_body).hexdigest()}".encode("utf-8"),
    )

    return {
        "_comment": (
            "端云安全信封锁定向量组。2026-12-04 依据重建实现 + 独立第二实现重算"
            "（原 doc/05 §3.4 文档在刻盘里是 0 字节，向量丢失）。"
        ),
        "device_secret_hex": SECRET_HEX,
        "aes_key_hex": key.hex(),
        "iv_hex": IV_HEX,
        "plaintext_hex": PLAINTEXT.hex(),
        "ciphertext_hex": ct0.hex(),
        "envelope_base64": envelope,
        "nonce_counter_2_hex": nonce2.hex(),
        "ciphertext_block2_hex": ct2.hex(),
        "timestamp": TS,
        "method": METHOD,
        "path": PATH,
        "raw_body": raw_body.decode("ascii"),
        "raw_body_sha256": hashlib.sha256(raw_body).hexdigest(),
        "request_signature": request_signature,
        "raw_resp_body": raw_resp_body.decode("ascii"),
        "raw_resp_body_sha256": hashlib.sha256(raw_resp_body).hexdigest(),
        "resp_signature": resp_signature,
    }


def main() -> int:
    vectors = build()
    text = json.dumps(vectors, ensure_ascii=False, indent=2)
    if "--write" in sys.argv:
        VECTORS_PATH.parent.mkdir(parents=True, exist_ok=True)
        VECTORS_PATH.write_text(text + "\n", encoding="utf-8")
        print(f"向量组已写入 {VECTORS_PATH}")
    else:
        print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
