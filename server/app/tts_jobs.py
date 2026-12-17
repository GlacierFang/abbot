"""按需 TTS：响应先回文字，音频在设备来取时（或后台预热）合成。

之前 `/study/voice` 在请求里同步合成 TTS，文字也要等 20+ 秒；
现在只登记 (文本 -> sha256 文件名) 并返回签名下载地址，设备显示完文字
立刻来拿音频，下载处理器若发现文件还没生成就现场合成。
"""

import hashlib
import threading
import time
from pathlib import Path
from typing import Dict, Optional, Tuple

_TEXTS: Dict[str, Tuple[str, float]] = {}
_LOCK = threading.Lock()
_TTL_SECONDS = 900
_MAX_ENTRIES = 64


def _key_for(text: str) -> str:
    from app.speech_engine import tts_cache_key

    return tts_cache_key(text)


def register(text: str) -> str:
    """登记待合成文本，返回服务端相对路径 cache/tts/<sha>.wav。"""
    key = _key_for(text)
    now = time.time()
    with _LOCK:
        _TEXTS[key] = (text, now)
        if len(_TEXTS) > _MAX_ENTRIES:
            # 清掉最老的，防止内存长胖
            oldest = sorted(_TEXTS.items(), key=lambda kv: kv[1][1])[: len(_TEXTS) - _MAX_ENTRIES]
            for k, _ in oldest:
                _TEXTS.pop(k, None)
    return f"cache/tts/{key}.wav"


def _lookup(rel_path: str) -> Optional[str]:
    if not rel_path.startswith("cache/tts/") or not rel_path.endswith(".wav"):
        return None
    key = Path(rel_path).stem
    now = time.time()
    with _LOCK:
        item = _TEXTS.get(key)
        if item is None:
            return None
        if now - item[1] > _TTL_SECONDS:
            _TEXTS.pop(key, None)
            return None
        return item[0]


def synthesize_now(text: str) -> str:
    """同步合成（缓存命中直接返回路径）。供下载处理器和预热线程调用。"""
    from app.storage import get_storage  # 延迟导入，避免循环
    from app.speech_engine import get_speech_engine

    storage = get_storage()
    engine = get_speech_engine()
    return str(engine.synthesize(text, storage.tts_cache_dir))


def warm(text: str) -> None:
    """后台预热：立刻开始合成，设备来取时通常已经好了。失败静默（下载时还会再试）。"""
    def _run():
        try:
            synthesize_now(text)
        except Exception as exc:  # noqa: BLE001
            print(f"[tts] 预热合成失败：{exc}")

    threading.Thread(target=_run, name="tts-warm", daemon=True).start()


def warm_many(texts) -> None:
    """按序后台预热多段文本（第一段最先开始合成）。失败静默。"""
    items = [str(t or "").strip() for t in (texts or []) if str(t or "").strip()]

    def _run():
        for text in items:
            try:
                synthesize_now(text)
            except Exception as exc:  # noqa: BLE001
                print(f"[tts] 分段预热失败：{exc}")

    if items:
        threading.Thread(target=_run, name="tts-warm-many", daemon=True).start()


def ensure(rel_path: str) -> None:
    """下载前调用：若目标文件缺失且登记过原文，则现场合成。"""
    text = _lookup(rel_path)
    if text is None:
        return
    synthesize_now(text)
