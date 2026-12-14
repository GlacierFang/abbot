# -*- coding: utf-8 -*-
"""app/pack_builder.py —— 学科包打包（REBUILD-SPEC §5）。

产物与固件解析器**逐字节对齐**：

    firmware/include/cards.h   —— 字段形状、字段上限、错误码
    firmware/src/net/cards.c   —— cards_parse_index / cards_parse_item / cards_load
    firmware/include/net_req.h —— 纯路径与签名口径

包格式（三个文件缺一不可）：

    cards.enc = IV(16B) || AES-128-CTR(明文 JSONL 流)
        密钥：key_type=device → device_secret 的**前 16 字节**；
              key_type=demo   → 固定 16 字节演示密钥 b"STUDY_DEMO_KEY16"。
    index.idx = "IDX1"(4) + uint16 版本(1) + uint16 张数 N + uint32 CRC32
                + N × uint32 起始偏移（全大端）
        CRC32 **只算偏移区**（N×4 字节），算法 = zlib.crc32（IEEE 802.3）。
        偏移是**文件内偏移**（含 16 字节 IV 头）→ 第 0 张恒为 16。
    meta.json   = 包的元信息（key_type 决定固件用哪种密钥解密）。
    source.json = **明文**卡片列表（给语音追问当上下文，不加密）。

⚠️ 两个从固件源码里抠出来的硬约束（写在这里免得以后被人改回去）：

1. **字段上限含结尾 NUL**（cards.h 原文：「单卡各字段上限（含结尾 NUL）」）。
   固件的 cards_json_str 最多写 cap-1 字节再补 NUL，所以**可用内容字节 =
   上限 - 1**：id 15 / question 127 / answer 511 / hint 511 / chapter 31。
2. **meta.json ≤ 511 字节**：固件 cards_load 读 meta.json 的缓冲只有 512 字节
   （cards_read_text 最多读 buf_cap-1 字节）。meta.json 超了，设备端读到的是
   被截断的半截 JSON，key_type 大概率落在窗口外 → 固件用错密钥解不开。
   所以这里对 meta.json 做硬校验（超了直接 PackBuildError），宁可打包失败，
   也不能产出一个「服务端看着正常、设备端解不开」的包。
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import struct
import zlib
from datetime import datetime, timezone
from typing import Any, Dict, List, Optional, Sequence

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

__all__ = [
    "PackBuildError",
    "parse_source_text",
    "build_pack",
    "DEMO_KEY",
    "CARDS_MAX_COUNT",
    "CARD_LIMITS",
    "CARD_BUFFER_LIMITS",
    "aes_ctr_crypt",
    "encrypt_with_key",
    "decrypt_with_key",
    "utf8_trim",
]


class PackBuildError(RuntimeError):
    """打包失败。main.py 捕获后回 400（"打包失败：{exc}"）。"""


# ================================================================ 常量

#: 固定演示密钥（key_type=demo 的包用）。
#: 必须与固件 CARDS_DEMO_KEY **逐字节一致**，且恰好 16 字节（AES-128 的硬约束）。
#: 旧服务端写的 b"STUDY_DEMO_KEY_16" 是 17 字节，打包直接崩，已废弃。
DEMO_KEY = b"STUDY_DEMO_KEY16"

#: 固件 cards.h 的 CARDS_MAX_COUNT（内存预算出来的上限）。
CARDS_MAX_COUNT = 128

#: index.idx 的魔数与版本（固件 cards_parse_index 只认这两个）。
IDX_MAGIC = b"IDX1"
IDX_VERSION = 1

#: cards.enc 头部的 IV 长度。
IV_LEN = 16

#: 固件 CARDS_ITEM_MAX：单张卡密文长度上限（超了固件跳过这张卡）。
CARD_ITEM_MAX = 4096

#: 固件读 meta.json 的缓冲 512 字节 → 可用 511 字节。
META_MAX_BYTES = 511

#: 固件 cards.h 的字段缓冲上限（**含结尾 NUL**）。
CARD_BUFFER_LIMITS = {
    "id": 16,
    "question": 384,
    "answer": 512,
    "hint": 512,
    "chapter": 32,
}

#: 真正能写进字段的字节数（= 缓冲上限 - 1，NUL 也占一位）。
CARD_LIMITS: Dict[str, int] = {name: cap - 1 for name, cap in CARD_BUFFER_LIMITS.items()}

#: 卡片字段的固定顺序（固件按键名取值，与顺序无关；这里只是让产物好读）。
CARD_FIELDS = ("id", "question", "answer", "hint", "chapter")


# ================================================================ 基础工具


def trim_with_mark(text: str, limit: int) -> str:
    """超长截断，并在末尾留一个「…」。

    为什么要标记：旧版直接腰斩，屏幕上会出现「… B.了解全国中学生的心理」这种
    半句话 —— 看着像内容坏了，其实是长度上限。留个省略号至少能让人知道「还有下文」。
    标记本身计入 limit（省略号 UTF-8 占 3 字节），保证固件端不会再截第二次。
    """
    text = str(text or "")
    if limit <= 3:
        return utf8_trim(text, limit)
    if len(text.encode("utf-8")) <= limit:
        return text
    return utf8_trim(text, limit - 3) + "…"


def _now_iso() -> str:
    """UTC ISO8601（秒级，带时区）："2026-12-04T09:30:00+00:00"。"""
    return datetime.now(timezone.utc).replace(microsecond=0).isoformat()


def utf8_trim(text: str, limit: int) -> str:
    """按 UTF-8 **字符边界**截断到最多 limit 字节（不切半个字）。

    与固件 cards_utf8_trim 同算法：先剥掉末尾的 continuation 字节，
    再看最后一个首字节的序列是否完整 —— 不完整就整个去掉。
    """
    text = str(text or "")
    if limit <= 0:
        return ""
    raw = text.encode("utf-8")
    if len(raw) <= limit:
        return text
    raw = raw[:limit]
    end = len(raw)
    while end > 0 and (raw[end - 1] & 0xC0) == 0x80:
        end -= 1
    if end > 0:
        lead = raw[end - 1]
        if (lead & 0x80) == 0x00:
            need = 1
        elif (lead & 0xE0) == 0xC0:
            need = 2
        elif (lead & 0xF0) == 0xE0:
            need = 3
        elif (lead & 0xF8) == 0xF0:
            need = 4
        else:
            need = 1
        if (end - 1) + need > len(raw):
            end -= 1
    return raw[:end].decode("utf-8", errors="ignore")


def aes_ctr_crypt(key: bytes, iv: bytes, data: bytes) -> bytes:
    """AES-128-CTR 加/解密（同一函数，CTR 对称）。

    计数器语义与固件 nc_add_counter 一致：**大端 128 位进位**
    （cryptography 的 CTR 模式就是拿整个 16 字节 IV 当大端计数器 +1）。
    """
    if len(key) != 16:
        raise PackBuildError("AES 密钥必须是 16 字节，收到 %d 字节" % len(key))
    if len(iv) != IV_LEN:
        raise PackBuildError("IV 必须是 16 字节，收到 %d 字节" % len(iv))
    encryptor = Cipher(algorithms.AES(key), modes.CTR(iv)).encryptor()
    return encryptor.update(data) + encryptor.finalize()


def encrypt_with_key(plaintext: bytes, key: bytes, iv: Optional[bytes] = None) -> bytes:
    """返回 IV || CTR 密文（不传 iv 时随机 16 字节）。"""
    if iv is None:
        iv = os.urandom(IV_LEN)
    return iv + aes_ctr_crypt(key, iv, plaintext)


def decrypt_with_key(blob: bytes, key: bytes) -> bytes:
    """IV || CTR 密文 → 明文。"""
    if len(blob) < IV_LEN:
        raise PackBuildError("密文长度不足 16 字节（没有 IV 头）")
    return aes_ctr_crypt(key, blob[:IV_LEN], blob[IV_LEN:])


def _secret_bytes(secret_hex: str) -> bytes:
    """device_secret 的 hex → bytes（至少 16 字节，正常是 32 字节）。"""
    try:
        raw = bytes.fromhex(str(secret_hex or "").strip())
    except (ValueError, TypeError) as exc:
        raise PackBuildError("设备密钥不是合法 hex：%s" % exc) from exc
    if len(raw) < 16:
        raise PackBuildError("设备密钥至少要 16 字节，收到 %d 字节" % len(raw))
    return raw


def _resolve_key(key_type: str, device_secret_hex: Optional[str]) -> bytes:
    """按 key_type 取 AES 密钥。

    device → device_secret 的**前 16 字节**；demo → 固定 16 字节演示密钥。
    """
    key_type = str(key_type or "demo").strip().lower()
    if key_type == "demo":
        return DEMO_KEY
    if key_type == "device":
        if not device_secret_hex:
            raise PackBuildError("key_type=device 但没给设备密钥")
        return _secret_bytes(device_secret_hex)[:16]
    raise PackBuildError("未知的 key_type：%s（只支持 device / demo）" % key_type)


# ================================================================ 讲义解析

# 标签别名 → 字段。英文标签大小写不敏感（靠正则的 IGNORECASE）。
_LABEL_FIELDS: Dict[str, str] = {}
for _field, _names in (
    ("question", ("问题", "疑问", "考点", "知识点", "题目", "q", "question")),
    ("answer", ("答案", "解答", "解析", "回答", "a", "answer")),
    ("hint", ("提示", "小贴士", "助记", "hint", "tip")),
    ("chapter", ("章节", "单元", "chapter", "section")),
):
    for _name in _names:
        _LABEL_FIELDS[_name] = _field

# 长别名优先（"Answer:" 不能被 "A:" 抢先匹配）。
_ALIAS_RE = "|".join(re.escape(n) for n in sorted(_LABEL_FIELDS, key=len, reverse=True))

#: "问题: xxx" / "**答案**：xxx" / "Q: xxx" / "知识点:xxx" ……
_TAG_RE = re.compile(
    r"^\s*(?:#{1,6}\s*)?(?:\*\*|__)?\s*(" + _ALIAS_RE + r")\s*(?:\*\*|__)?\s*[:：]\s*(.*)$",
    re.IGNORECASE,
)

#: 行首编号："1." "1、" "1)" "（1）" —— 无标签文本按它切分。
_NUM_RE = re.compile(r"^\s*(?:\d{1,3}\s*[.、)）]|[（(]\s*\d{1,3}\s*[)）])")


def _blank_card() -> Dict[str, List[str]]:
    return {name: [] for name in CARD_FIELDS}


def _finalize(card: Dict[str, List[str]]) -> Optional[Dict[str, str]]:
    """把收集到的行合并成一张卡；全空返回 None（丢掉）。"""
    question = "\n".join(card.get("question") or []).strip()
    answer = "\n".join(card.get("answer") or []).strip()
    hint = "\n".join(card.get("hint") or []).strip()
    chapter = "\n".join(card.get("chapter") or []).strip()
    # 固件 cards_parse_item：question 为空 = 这张卡没法学（CORRUPT）。
    # 所以只有答案没有标题时，用答案的第一行当标题。
    if not question:
        for source in (answer, hint):
            if source:
                question = source.splitlines()[0].strip()
                break
    if not question:
        return None
    return {
        "question": question,
        "answer": answer,
        "hint": hint,
        "chapter": chapter,
    }


def parse_source_text(text: str) -> List[Dict[str, str]]:
    """把原始讲义/知识点文本解析成卡片列表。

    - 识别「问题:」「答案:」「提示:」「章节:」以及「Q:」「A:」「知识点:」等标签行；
      标签大小写不敏感，半角/全角冒号都认，允许 Markdown 的 "**标签**:" 写法。
    - 出现新的「问题/知识点/Q」标签 = 另起一张卡；同一张卡里 answer/hint/chapter
      可以多行（用换行拼接）。
    - **没有标签**时按空行切块；块内再按行首编号（"1." "（1）" …）切分。
      无标签块的第一行当正面（question），其余行当背面（answer）。
    - 每张卡的 id 自动编号 c001、c002……
    """
    if not text or not str(text).strip():
        return []

    lines = str(text).replace("\r\n", "\n").replace("\r", "\n").split("\n")
    cards: List[Dict[str, str]] = []
    current: Optional[Dict[str, List[str]]] = None
    labeled = False  # 当前卡是不是由标签行拼出来的

    def flush() -> None:
        nonlocal current, labeled
        if current is not None:
            card = _finalize(current)
            if card is not None:
                cards.append(card)
        current = None
        labeled = False

    for raw_line in lines:
        line = raw_line.strip()
        if not line:
            # 空行：只结束「无标签块」；标签块靠下一个「问题:」结束。
            if current is not None and not labeled:
                flush()
            continue

        match = _TAG_RE.match(line)
        if match:
            field = _LABEL_FIELDS[match.group(1).lower()]
            value = match.group(2).strip()
            if field == "question":
                # 新问题 = 另起一张卡（当前卡已有内容才切）。
                if current is not None and any(current.values()):
                    flush()
                current = _blank_card()
                labeled = True
                if value:
                    current["question"].append(value)
                continue
            if current is None:
                current = _blank_card()
                labeled = True
            if value:
                current[field].append(value)
            continue

        # ---- 无标签正文 ----
        if current is None:
            current = _blank_card()
            labeled = False
            current["question"].append(line)  # 块首行 → 正面
            continue
        if not labeled:
            # 无标签块：行首编号 → 另起一张卡。
            if _NUM_RE.match(line) and current["question"]:
                flush()
                current = _blank_card()
                labeled = False
                current["question"].append(line)
                continue
            current["answer"].append(line)
            continue
        # 标签卡里的无标签正文：补进 answer（answer 已有就继续追加）。
        if current["answer"] or current["question"]:
            current["answer"].append(line)
        else:
            current["question"].append(line)

    flush()

    # 统一编号（c001 起），保证被丢掉的空卡不会留下编号空洞。
    for idx, card in enumerate(cards):
        card["id"] = "c%03d" % (idx + 1)
    return cards


# ================================================================ 打包


def _check_pack_id(pack_id: str) -> str:
    pack_id = str(pack_id or "").strip()
    if not pack_id:
        raise PackBuildError("学科包编号不能为空")
    if "/" in pack_id or "\\" in pack_id or "\x00" in pack_id or pack_id in (".", ".."):
        raise PackBuildError("学科包编号不能含路径分隔符")
    if len(pack_id.encode("utf-8")) > 64:
        raise PackBuildError("学科包编号太长（最多 64 字节）")
    return pack_id


def _normalize_card(raw: Any, index: int) -> Dict[str, str]:
    """把任意 dict 归一成固件认识的五个字段（并按上限截断）。"""
    if not isinstance(raw, dict):
        raise PackBuildError("第 %d 张卡片不是对象" % (index + 1))

    def pick(*keys: str) -> str:
        for key in keys:
            value = raw.get(key)
            if value not in (None, ""):
                return str(value)
        return ""

    card = {
        "id": pick("id").strip() or "c%03d" % (index + 1),
        "question": pick("question", "q").strip(),
        "answer": pick("answer", "ans").strip(),
        "hint": pick("hint").strip(),
        "chapter": pick("chapter").strip(),
    }
    # 固件要求 question 非空（否则 cards_parse_item 判 CORRUPT）。
    if not card["question"] and card["answer"]:
        card["question"] = card["answer"].splitlines()[0].strip()
    if not card["question"]:
        raise PackBuildError("第 %d 张卡片缺少知识点标题（question）" % (index + 1))
    # 超长按 UTF-8 字符边界截断（不切半个字），并留省略号标记。
    for name in CARD_FIELDS:
        full = len(card[name].encode("utf-8"))
        card[name] = trim_with_mark(card[name], CARD_LIMITS[name])
        if len(card[name].encode("utf-8")) < full:
            print(
                "[pack] 第 %d 张卡片 %s 超长（%d > %d 字节），已截断并标记"
                % (index + 1, name, full, CARD_LIMITS[name])
            )
    return card


def _dump_meta(meta: Dict[str, Any]) -> bytes:
    """序列化 meta.json，并保证 ≤ META_MAX_BYTES（固件只读 511 字节）。"""

    def dump(obj: Dict[str, Any]) -> bytes:
        return json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode("utf-8")

    raw = dump(meta)
    if len(raw) <= META_MAX_BYTES:
        return raw
    # 先砍 name（展示用，长度无所谓），pack_id 是身份不能动。
    trimmed = dict(meta)
    trimmed["name"] = utf8_trim(str(meta.get("name") or ""), 32)
    raw = dump(trimmed)
    if len(raw) <= META_MAX_BYTES:
        return raw
    raise PackBuildError(
        "meta.json 超过设备端可读上限（%d > %d 字节），请缩短学科包编号"
        % (len(raw), META_MAX_BYTES)
    )


def build_pack(
    pack_id: str,
    name: str,
    cards: Sequence[Dict[str, Any]],
    key_type: str = "demo",
    device_secret_hex: Optional[str] = None,
) -> Dict[str, Any]:
    """打一个学科包。

    返回：
        "cards.enc"   -> bytes（IV || AES-128-CTR(JSONL)）
        "index.idx"   -> bytes（IDX1 索引）
        "meta.json"   -> bytes（≤ 511 字节，设备端读它决定用哪种密钥）
        "source.json" -> bytes（明文卡片列表，给语音追问当上下文）
        "meta"        -> dict（给管理台回显；与 meta.json 内容一致）
    """
    pack_id = _check_pack_id(pack_id)
    name = str(name or "").strip() or pack_id
    key_type = str(key_type or "demo").strip().lower()

    if not isinstance(cards, (list, tuple)):
        raise PackBuildError("卡片必须是列表")
    if not cards:
        raise PackBuildError("没有可打包的卡片")
    if len(cards) > CARDS_MAX_COUNT:
        raise PackBuildError("卡片数 %d 超过上限 %d" % (len(cards), CARDS_MAX_COUNT))

    key = _resolve_key(key_type, device_secret_hex)

    normalized: List[Dict[str, str]] = [
        _normalize_card(card, idx) for idx, card in enumerate(cards)
    ]

    # ---- 明文 JSONL + 偏移表 ----
    chunks: List[bytes] = []
    offsets: List[int] = []
    cursor = IV_LEN  # 文件内偏移：第 0 张恒为 16（跳过 IV 头）
    for idx, card in enumerate(normalized):
        line = (json.dumps(card, ensure_ascii=False, separators=(",", ":")) + "\n").encode("utf-8")
        if len(line) > CARD_ITEM_MAX:
            raise PackBuildError(
                "第 %d 张卡片密文 %d 字节，超过固件上限 %d"
                % (idx + 1, len(line), CARD_ITEM_MAX)
            )
        offsets.append(cursor)
        cursor += len(line)
        chunks.append(line)
    plaintext = b"".join(chunks)

    # ---- cards.enc = IV || CTR(明文) ----
    iv = os.urandom(IV_LEN)
    cards_enc = iv + aes_ctr_crypt(key, iv, plaintext)

    # ---- index.idx ----
    area = b"".join(struct.pack(">I", off) for off in offsets)
    crc = zlib.crc32(area) & 0xFFFFFFFF
    index_idx = IDX_MAGIC + struct.pack(">HHI", IDX_VERSION, len(normalized), crc) + area

    # ---- meta.json（固件只读 511 字节，超了必须报错而不是悄悄截断）----
    meta: Dict[str, Any] = {
        "pack_id": pack_id,
        "name": name,
        "card_count": len(normalized),
        "key_type": key_type,
        "created_at": _now_iso(),
        "cards_enc_bytes": len(cards_enc),
        "cards_enc_sha256": hashlib.sha256(cards_enc).hexdigest(),
        "index_idx_bytes": len(index_idx),
        "index_idx_sha256": hashlib.sha256(index_idx).hexdigest(),
    }
    meta_bytes = _dump_meta(meta)

    # ---- source.json（明文，给语音追问用）----
    # 存**截断前**的原文：一旦下次调大字段上限，能直接用它重建，不用用户重传。
    # （2026-12-14 的教训：source.json 存的是截断后的结果，6 张题干没法恢复。）
    raw_list = []
    for src_card in cards:
        if isinstance(src_card, dict):
            raw_list.append(src_card)
        else:
            raw_list.append({"question": str(src_card)})
    source_bytes = json.dumps(raw_list, ensure_ascii=False, indent=2).encode("utf-8")

    return {
        "cards.enc": cards_enc,
        "index.idx": index_idx,
        "meta.json": meta_bytes,
        "source.json": source_bytes,
        "meta": json.loads(meta_bytes.decode("utf-8")),
    }
