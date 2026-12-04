# -*- coding: utf-8 -*-
"""
app/security.py 是否逐字节复现端云安全信封的锁定向量组。

**这是 Phase 1 的地基闸门** —— security.py 与向量组任何一方分叉，本测试必报 FAIL。

向量来源：`server/tests/vectors.json`（由 `server/doc/verify/gen_vectors.py`
用**独立第二实现**重算并固化 —— 原 doc/05 §3.4 文档在刻盘里是 0 字节，向量随文档丢失）。
改动 `app/security.py` 而不同步更新向量文件 → 本测试立刻报 FAIL。

运行（从 abbot/ 目录）：
    PYTHONPATH=server python3 server/tests/test_security_vectors.py
"""

import base64
import hashlib
import json
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "server"))

from app import security  # noqa: E402

VECTORS = ROOT / "server" / "tests" / "vectors.json"

FAILURES = []
CHECKS = 0


def check(name: str, ok: bool, detail: str = "") -> None:
    global CHECKS
    CHECKS += 1
    if ok:
        print(f"  PASS  {name}")
    else:
        print(f"  FAIL  {name}" + (f" — {detail}" if detail else ""))
        FAILURES.append(name)


def main() -> int:
    if not VECTORS.exists():
        print(f"找不到向量文件：{VECTORS}")
        print("先跑：python3 server/doc/verify/gen_vectors.py --write")
        return 1
    v = json.loads(VECTORS.read_text(encoding="utf-8"))

    secret_hex = v["device_secret_hex"]
    plaintext = bytes.fromhex(v["plaintext_hex"])
    fixed_iv = bytes.fromhex(v["iv_hex"])

    print("=== app/security.py 对锁定向量组的复算 ===")

    # ---- 密钥派生
    check(
        "AES-128 密钥 = device_secret 前 16B",
        security.aes_key(secret_hex).hex() == v["aes_key_hex"],
        f"impl={security.aes_key(secret_hex).hex()}",
    )

    # ---- AES-CTR block0 与信封
    got_ct = security.encrypt(plaintext, secret_hex, iv=fixed_iv)
    raw = base64.b64decode(got_ct)
    check(
        "AES-CTR block0 密文",
        raw[16:].hex() == v["ciphertext_hex"],
        f"impl={raw[16:].hex()}",
    )
    check(
        "信封 base64(IV||CT)",
        got_ct == v["envelope_base64"],
        f"impl={got_ct}",
    )

    # ---- block2 偏移（大端 128 位进位）
    nonce2_impl = security.add_counter(fixed_iv, 2)
    check(
        "block2 nonce 计数器",
        nonce2_impl.hex() == v["nonce_counter_2_hex"],
        f"impl={nonce2_impl.hex()}",
    )
    ct2_impl = base64.b64decode(security.encrypt(plaintext, secret_hex, iv=nonce2_impl))[16:]
    check(
        "block2 密文",
        ct2_impl.hex() == v["ciphertext_block2_hex"],
        f"impl={ct2_impl.hex()}",
    )

    # ---- 签名
    body_bytes = v["raw_body"].encode("ascii")
    check(
        "请求体字节数",
        len(body_bytes) == 50,
        f"len={len(body_bytes)}",
    )
    check(
        "请求体 SHA-256",
        hashlib.sha256(body_bytes).hexdigest() == v["raw_body_sha256"],
    )
    sig_impl = security.sign_request(
        v["method"], v["path"], v["timestamp"], body_bytes, secret_hex
    )
    check("X-Signature", sig_impl == v["request_signature"], f"impl={sig_impl}")

    rbody_bytes = v["raw_resp_body"].encode("ascii")
    check(
        "响应体 SHA-256",
        hashlib.sha256(rbody_bytes).hexdigest() == v["raw_resp_body_sha256"],
    )
    rsig_impl = security.sign_response(v["timestamp"], rbody_bytes, secret_hex)
    check("X-Resp-Signature", rsig_impl == v["resp_signature"], f"impl={rsig_impl}")

    # ---- 解密回环
    check("解密回环", security.decrypt(v["envelope_base64"], secret_hex) == plaintext)

    # ---- 随机 IV 路径（生产路径）：两次加密必须不同
    a = security.encrypt(plaintext, secret_hex)
    b = security.encrypt(plaintext, secret_hex)
    check("生产路径 IV 随机（两次密文不同）", a != b)

    # ---- 验签路径（用当前时间戳，固定向量里的时间戳早就过期了）
    ts = str(int(time.time()))
    sig = security.sign_request("POST", "/api/v1/ping", ts, body_bytes, secret_hex)
    try:
        security.verify_request("POST", "/api/v1/ping", ts, body_bytes, sig, secret_hex)
        check("verify_request 通过", True)
    except security.SecurityError as exc:
        check("verify_request 通过", False, str(exc))
    try:
        security.verify_request("POST", "/api/v1/ping", ts, body_bytes, "0" * 64, secret_hex)
        check("坏签名被拒", False)
    except security.SecurityError:
        check("坏签名被拒", True)
    try:
        security.verify_request(
            "POST", "/api/v1/ping", str(int(time.time()) - 300), body_bytes, sig, secret_hex
        )
        check("超窗时间戳被拒", False)
    except security.SecurityError:
        check("超窗时间戳被拒", True)

    # ---- 令牌
    token = security.issue_token("esp32s3_test", "packs/m1/cards.enc", secret_hex)
    check(
        "令牌往返",
        security.verify_token(token, "esp32s3_test", secret_hex) == "packs/m1/cards.enc",
    )

    print()
    if FAILURES:
        print(f"RESULT: FAIL — {len(FAILURES)}/{CHECKS} 项未通过：{', '.join(FAILURES)}")
        return 1
    print(f"RESULT: ALL PASS — {CHECKS} 项，security.py 与锁定向量组一致")
    return 0


if __name__ == "__main__":
    sys.exit(main())
