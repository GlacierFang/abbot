"""
app/speech_engine.py —— 语音识别（ASR）与语音合成（TTS）。

口径来源：REBUILD-SPEC §8（上游端点与模型见 §0.4）。

设备侧契约（权威）：`firmware/include/voice_capture.h`
    · 录音 = **16kHz / 16bit / 单声道裸 PCM**（不是 WAV，带的是裸采样点）。
    · 所以上传 ASR 前自己包一层 WAV 头（云端 ASR 只认带头的容器）。
    · 合成出来的音频反过来给设备听，必须落成 **16kHz / 单声道 / 16bit WAV**。

协议（§0.4 / §8，**逐字对齐，不自创**）：
    · ASR：`POST {base_url}/v1/speech_to_text`，multipart/form-data，
      文件字段名 **`file`**，模型 `asr-1.0`，
      **语言提示走 `language` 请求头**（不是 form 字段）。
    · TTS：`POST {base_url}/v1/t2a_v2`，
      body = {model, voice, text, response_format:"hex"}，
      返回体里的 **hex** → PCM → 包 WAV 头 → 落盘。

API key 口径（§8）：`speech.api_key` → 空则 `ai.api_key` → 再空则环境变量
`MINIMAX_API_KEY`。（§0.4 另有一句「环境变量优先」的表述，与 §8 冲突，
这里按 §8 与任务口径实现：配置优先、环境变量兜底。）

失败一律抛 `SpeechError`；`main.py` 在 `study/solve` / `study/voice` 里
接住它并映射成业务码（`exc.code`）。
"""

from __future__ import annotations

import array
import hashlib
import io
import json
import math
import os
import struct
import sys
import threading
import time
import wave
from pathlib import Path
from typing import Any, Dict, Optional
from urllib.parse import quote

try:  # 依赖在 vendor 里；缺了也不该把整个网关拖死，调用时再报错
    import requests  # type: ignore
except Exception:  # pragma: no cover - 环境异常兜底
    requests = None  # type: ignore

try:
    from app.config import settings
except Exception:  # pragma: no cover - 配置模块还没就位时的兜底
    settings = None  # type: ignore


# ------------------------------------------------------------------ 常量
DEFAULT_BASE_URL = "https://api.minimaxi.com"
ASR_PATH = "/v1/speech_to_text"
TTS_PATH = "/v1/t2a_v2"

DEFAULT_ASR_MODEL = "asr-1.0"
DEFAULT_TTS_MODEL = "speech-02-hd"
DEFAULT_TTS_VOICE = "male-qn-qingse"
DEFAULT_ASR_LANGUAGE = "zh"
DEFAULT_TIMEOUT = 60.0

# 设备端录音格式（firmware/include/voice_capture.h: 16kHz / 16bit / mono）
SAMPLE_RATE = 16000
CHANNELS = 1
SAMPLE_WIDTH = 2
WAV_HEADER_BYTES = 44

# 本地静音判定的参考阈值（16bit 幅度尺度）。0 = 全静音。
SILENCE_RMS_THRESHOLD = 300.0


class SpeechError(RuntimeError):
    """语音链路错误。`code` 直接映射成设备端业务码。"""

    def __init__(self, message: str, code: int = 4003):
        super().__init__(message)
        self.code = int(code)


# ------------------------------------------------------------------ 配置读取
def _raw_config() -> Dict[str, Any]:
    """读 `settings.raw`；配置模块不可用时返回空字典（不抛）。"""
    if settings is None:
        return {}
    try:
        raw = settings.raw
    except Exception:
        return {}
    if not isinstance(raw, dict):
        return {}
    return raw


def _section(raw: Dict[str, Any], name: str) -> Dict[str, Any]:
    value = raw.get(name)
    return value if isinstance(value, dict) else {}


def tts_cache_key(text: str) -> str:
    """缓存键含音色：换音色后不会命中旧音色的缓存。"""
    cfg = _config()
    voice = str(cfg.get("tts_voice") or "")
    speed = str(cfg.get("tts_speed") or "")
    return hashlib.sha256((voice + "|" + speed + "\n" + str(text or "")).encode("utf-8")).hexdigest()


def _config() -> Dict[str, Any]:
    """把 speech / ai 两段配置合成一份运行期配置（每次调用都重读，支持热更新）。"""
    raw = _raw_config()
    speech = _section(raw, "speech")
    ai = _section(raw, "ai")

    api_key = str(speech.get("api_key") or "").strip()
    if not api_key:
        api_key = str(ai.get("api_key") or "").strip()
    if not api_key:
        api_key = str(os.environ.get("MINIMAX_API_KEY") or "").strip()

    base_url = str(ai.get("base_url") or DEFAULT_BASE_URL).strip().rstrip("/")
    if not base_url:
        base_url = DEFAULT_BASE_URL

    try:
        timeout = float(ai.get("timeout_seconds") or DEFAULT_TIMEOUT)
    except (TypeError, ValueError):
        timeout = DEFAULT_TIMEOUT
    if timeout <= 0:
        timeout = DEFAULT_TIMEOUT

    return {
        "api_key": api_key,
        "base_url": base_url,
        "tts_base_url": str(speech.get("tts_base_url") or "").strip().rstrip("/"),
        "asr_model": str(speech.get("asr_model") or DEFAULT_ASR_MODEL).strip(),
        "tts_model": str(speech.get("tts_model") or DEFAULT_TTS_MODEL).strip(),
        "tts_voice": str(speech.get("tts_voice") or DEFAULT_TTS_VOICE).strip(),
        "tts_speed": float(speech.get("tts_speed") or 1.0),
        "asr_language": str(speech.get("asr_language") or DEFAULT_ASR_LANGUAGE).strip(),
        "timeout": timeout,
    }


# ------------------------------------------------------------------ 小工具
def _ws_url_for(base_url: str) -> str:
    """把 HTTPS base（https://api-bj.minimaxi.com）换成 WS 地址。

    官方 WS 路径是 `/ws/v1/t2a_v2`；base 可能带尾斜杠，统一剥掉。
    """
    base = str(base_url or "").strip().rstrip("/")
    if not base:
        return ""
    if base.startswith("https://"):
        return "wss://" + base[len("https://"):] + "/ws/v1/t2a_v2"
    if base.startswith("http://"):
        return "ws://" + base[len("http://"):] + "/ws/v1/t2a_v2"
    if base.startswith("wss://") or base.startswith("ws://"):
        if base.endswith("/ws/v1/t2a_v2"):
            return base
        return base + "/ws/v1/t2a_v2"
    return "wss://" + base + "/ws/v1/t2a_v2"


def _ws_recv_json(ws: Any) -> Optional[Dict[str, Any]]:
    """读一条 WS 消息并解析成 JSON；超时/断连返回 None。"""
    try:
        raw = ws.recv(timeout=20)
    except Exception:
        return None
    if raw is None:
        return None
    if isinstance(raw, bytes):
        raw = raw.decode("utf-8", errors="replace")
    try:
        msg = json.loads(raw)
    except Exception:
        return None
    return msg if isinstance(msg, dict) else None


def _ws_timed_out(msg: Dict[str, Any]) -> bool:
    """2201 = 服务端超时断开（文档里说的 120s 无新事件）。"""
    return (msg.get("event") == "task_timeout") or (msg.get("base_resp") or {}).get("status_code") == 2201


def _ws_error(msg: Dict[str, Any], cfg: Dict[str, Any]) -> str:
    """检查 WS 消息里的错误码；正常返回 ""。"""
    base = msg.get("base_resp")
    if isinstance(base, dict):
        code = base.get("status_code")
        if code not in (None, 0, "0"):
            return f"语音合成上游报错（{code}）：{base.get('status_msg') or ''}"
    return ""


def wav_stream_header(sample_rate: int = SAMPLE_RATE) -> bytes:
    """流式 WAV 头：长度先写 0（设备只找 data 起点，不依赖长度）。"""
    block = CHANNELS * SAMPLE_WIDTH
    return (
        b"RIFF" + struct.pack("<I", 0) + b"WAVE"
        + b"fmt " + struct.pack("<IHHIIHH", 16, 1, CHANNELS, sample_rate, sample_rate * block, block, SAMPLE_WIDTH * 8)
        + b"data" + struct.pack("<I", 0)
    )


def pcm_to_wav(pcm: bytes, sample_rate: int = SAMPLE_RATE) -> bytes:
    """裸 PCM（16bit/单声道）→ 标准 WAV 容器字节流。

    已经是 WAV（RIFF....WAVE）就原样返回，避免套两层头。
    """
    data = bytes(pcm or b"")
    if data[:4] == b"RIFF" and data[8:12] == b"WAVE":
        return data
    # WAV 采样必须 16bit 对齐：多出来的那 1 字节丢掉
    if len(data) % SAMPLE_WIDTH:
        data = data[: len(data) - (len(data) % SAMPLE_WIDTH)]
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(CHANNELS)
        w.setsampwidth(SAMPLE_WIDTH)
        w.setframerate(sample_rate)
        w.writeframes(data)
    return buf.getvalue()


def _json_or_none(resp: Any) -> Any:
    """尽量把响应体解析成 JSON；解析不了就返回 None。"""
    if resp is None:
        return None
    try:
        return resp.json()
    except Exception:
        return None


def _dig(payload: Any, path: tuple) -> Any:
    cur = payload
    for key in path:
        if not isinstance(cur, dict):
            return None
        cur = cur.get(key)
    return cur


def _deep_find_text(payload: Any, depth: int = 0) -> str:
    """深度兜底：在返回体里找第一个像「转写文本」的字符串字段。"""
    if depth > 6:
        return ""
    if isinstance(payload, str):
        return ""
    if isinstance(payload, list):
        for item in payload:
            found = _deep_find_text(item, depth + 1)
            if found:
                return found
        return ""
    if not isinstance(payload, dict):
        return ""
    for key in ("text", "transcript", "subtitle", "recognized_text", "content"):
        value = payload.get(key)
        if isinstance(value, str) and value.strip():
            return value.strip()
    for key, value in payload.items():
        if key in ("base_resp", "extra_info", "usage"):
            continue
        if isinstance(value, (dict, list)):
            found = _deep_find_text(value, depth + 1)
            if found:
                return found
    return ""


def _extract_asr_text(payload: Any) -> str:
    """从 ASR 返回体里取转写文本；上游报错则抛 SpeechError。"""
    if payload is None:
        return ""
    if isinstance(payload, str):
        return payload.strip()
    if not isinstance(payload, dict):
        return ""

    base = payload.get("base_resp")
    if isinstance(base, dict):
        code = base.get("status_code")
        if code not in (None, 0, "0"):
            raise SpeechError(
                f"语音识别上游报错（{code}）：{base.get('status_msg') or ''}", 4003
            )

    known_paths = (
        ("text",),
        ("data", "text"),
        ("result", "text"),
        ("response", "text"),
        ("data", "transcript"),
        ("transcript",),
        ("data", "subtitle"),
        ("subtitle",),
        ("data", "result"),
        ("result",),
    )
    for path in known_paths:
        value = _dig(payload, path)
        if isinstance(value, str) and value.strip():
            return value.strip()
    return _deep_find_text(payload)


def _extract_hex(payload: Any) -> str:
    """从 TTS 返回体里取 hex 音频串（认 `data.audio` 等常见位置）。"""
    candidates = []
    if isinstance(payload, dict):
        data = payload.get("data")
        if isinstance(data, dict):
            for key in ("audio", "audio_hex", "hex", "data", "content", "speech"):
                if isinstance(data.get(key), str):
                    candidates.append(data[key])
        for key in ("audio", "audio_hex", "hex", "data", "speech"):
            if isinstance(payload.get(key), str):
                candidates.append(payload[key])
    elif isinstance(payload, str):
        candidates.append(payload)

    for raw in candidates:
        text = raw.strip()
        if text[:2].lower() == "0x":
            text = text[2:]
        text = "".join(text.split())
        if not text or len(text) % 2:
            continue
        if all(ch in "0123456789abcdefABCDEF" for ch in text):
            return text
    return ""


# ------------------------------------------------------------------ 引擎
class SpeechEngine:
    """ASR / TTS 引擎。所有配置都在调用时重读（config.yaml 可热更新）。"""

    def __init__(self, timeout: Optional[float] = None) -> None:
        self._timeout = float(timeout) if timeout else None
        self._synth_lock = threading.Lock()

    # ------------------------------------------------------------ 音量
    def rms(self, pcm: bytes) -> float:
        """16bit PCM 的 RMS 音量（本地静音判定用）。

        返回值是 **16bit 幅度尺度**（0 ~ 32768）：全静音 = 0.0。
        裸 PCM 是小端 16bit 有符号（ESP32 I2S 直出）。
        """
        data = bytes(pcm or b"")
        usable = len(data) - (len(data) % SAMPLE_WIDTH)
        if usable <= 0:
            return 0.0
        samples = array.array("h")
        try:
            samples.frombytes(data[:usable])
        except Exception:
            return 0.0
        if samples.itemsize != SAMPLE_WIDTH:
            return 0.0
        if sys.byteorder == "big":
            samples.byteswap()
        total = 0
        for value in samples:
            total += value * value
        if total <= 0:
            return 0.0
        return math.sqrt(total / len(samples))

    # ------------------------------------------------------------ ASR
    def transcribe(self, pcm: bytes) -> str:
        """识别 16kHz/16bit/单声道裸 PCM，返回中文文本。

        失败抛 `SpeechError`（code=4003「没有听清，再说一次好吗」）。
        """
        data = bytes(pcm or b"")
        if len(data) < SAMPLE_WIDTH:
            raise SpeechError("录音太短，没听清", 4003)

        cfg = _config()
        if not cfg["api_key"]:
            raise SpeechError("语音识别未配置 API Key", 4003)
        if requests is None:
            raise SpeechError("语音识别依赖缺失（requests）", 4003)

        url = f"{cfg['base_url']}{ASR_PATH}"
        files = {"file": ("audio.wav", pcm_to_wav(data), "audio/wav")}
        form = {"model": cfg["asr_model"]}
        headers = {
            "Authorization": f"Bearer {cfg['api_key']}",
            # 语言提示走请求头（不是 form 字段）—— §0.4 / §8
            "language": cfg["asr_language"],
        }
        try:
            resp = requests.post(
                url,
                files=files,
                data=form,
                headers=headers,
                timeout=self._timeout or cfg["timeout"],
            )
        except SpeechError:
            raise
        except Exception as exc:
            raise SpeechError(f"语音识别请求失败：{exc}", 4003) from exc

        status = int(getattr(resp, "status_code", 0) or 0)
        if status != 200:
            raise SpeechError(f"语音识别失败（HTTP {status}）", 4003)

        payload = _json_or_none(resp)
        text = _extract_asr_text(payload)
        if not text:
            # 有些部署直接回纯文本
            raw_text = str(getattr(resp, "text", "") or "").strip()
            if raw_text and not raw_text.startswith("{"):
                text = raw_text
        if not text:
            raise SpeechError("没听清，再说一次好吗", 4003)
        return text

    # ------------------------------------------------------------ TTS
    def _tts_settings(self, cfg: Dict[str, Any]) -> tuple:
        return (
            {
                "voice_id": cfg["tts_voice"],
                "speed": cfg.get("tts_speed", 1.0),
                "vol": 1,
                "pitch": 0,
            },
            {
                "sample_rate": SAMPLE_RATE,
                "bitrate": 128000,
                "format": "pcm",
                "channel": 1,
            },
        )

    def _iter_ws_pcm(self, cfg: Dict[str, Any], content: str):
        """WebSocket 流式合成：边收 `task_continued` 分片边 yield PCM。"""
        """
        WebSocket 流式合成（旧整段版保留给 synthesize 用）。

        事件序（2026-12-16 实测）：
        连上 → `connected_success` → `task_start` → `task_started`
        → 发 `task_continue`（文本）→ 若干 `task_continued`（`data.audio` hex 分片，
        `is_final=false`）→ 最后一条 `is_final=true`（通常不带音频）
        → 关连接前发 `task_finish`，等 `task_finished`。

        为什么不用 HTTP 一句话合成：HTTP 要等整句合成完才返回，设备只能整段
        下载完再开播；WS 拿到第一片就能起播（设备端配套改分段播放）。
        """
        ws_url = _ws_url_for(cfg.get("tts_base_url") or cfg.get("base_url") or "")
        if not ws_url:
            raise SpeechError("语音合成未配置 WebSocket 地址", 5001)
        try:
            from websockets.sync.client import connect as _ws_connect
        except Exception as exc:  # pragma: no cover
            raise SpeechError("语音合成依赖缺失（websockets）", 5001) from exc

        voice_setting, audio_setting = self._tts_settings(cfg)
        started: Optional[float] = None
        hello_sent = False
        try:
            with _ws_connect(
                ws_url,
                additional_headers={"Authorization": f"Bearer {cfg['api_key']}"},
                max_size=None,
                open_timeout=self._timeout or cfg["timeout"],
            ) as ws:
                header = {
                    "voice_setting": voice_setting,
                    "audio_setting": audio_setting,
                }
                ws.send(json.dumps({
                    "event": "task_start",
                    "model": cfg["tts_model"],
                    "text_normalization_mode": "basic",
                    **header,
                }, ensure_ascii=False))
                deadline = time.time() + (self._timeout or cfg["timeout"]) + 30
                while True:
                    if time.time() > deadline:
                        raise SpeechError("语音合成超时（等待 task_started）", 5001)
                    msg = _ws_recv_json(ws)
                    if msg is None:
                        raise SpeechError("语音合成连接被关闭", 5001)
                    if _ws_error(msg, cfg):
                        raise SpeechError(_ws_error(msg, cfg), 5001)
                    ev = msg.get("event")
                    if ev == "task_started":
                        break
                    # connected_success / 其它提示事件：继续等
                    if not _ws_timed_out(msg):
                        continue
                ws.send(json.dumps({
                    "event": "task_continue",
                    "text": content,
                    "text_normalization_mode": "basic",
                }, ensure_ascii=False))
                hello_sent = True
                while True:
                    if time.time() > deadline + 120:
                        raise SpeechError("语音合成超时（收音频）", 5001)
                    msg = _ws_recv_json(ws)
                    if msg is None:
                        break
                    err = _ws_error(msg, cfg)
                    if err:
                        raise SpeechError(err, 5001)
                    data = msg.get("data") or {}
                    audio_hex = data.get("audio") if isinstance(data, dict) else None
                    if isinstance(audio_hex, str) and audio_hex:
                        try:
                            chunk = bytes.fromhex(audio_hex)
                        except ValueError:
                            continue
                        if chunk:
                            if started is None:
                                started = time.time()
                            yield chunk
                    if msg.get("is_final"):
                        break
                if hello_sent:
                    try:
                        ws.send(json.dumps({"event": "task_finish"}))
                        _ws_recv_json(ws)
                    except Exception:
                        pass
        except SpeechError:
            raise
        except Exception as exc:
            raise SpeechError(f"语音合成连接失败：{exc}", 5001) from exc

    def _synthesize_ws(self, cfg: Dict[str, Any], content: str) -> bytes:
        """WebSocket 流式合成，返回完整 PCM（一次收齐，供缓存落盘）。"""
        pcm = b"".join(self._iter_ws_pcm(cfg, content))
        if not pcm:
            raise SpeechError(f"语音合成返回里没有音频数据（文本 {len(content)} 字）", 5001)
        return pcm

    def stream_wav(self, text: str, cache_dir: Path):
        """流式合成播报：先给 WAV 头，再随 WS 分片到达边合成边 yield；
        同时把完整 WAV 原子落盘做缓存（下次直接读文件）。

        缓存命中时直接按 32KB 分块读文件（与旧路径一致）。
        """
        content = str(text or "").strip()
        if not content:
            raise SpeechError("合成文本为空", 4003)
        cfg = _config()
        if not cfg["api_key"]:
            raise SpeechError("语音合成未配置 API Key", 5001)
        directory = Path(cache_dir)
        key = tts_cache_key(content)
        target = directory / f"{key}.wav"
        if target.is_file() and target.stat().st_size > WAV_HEADER_BYTES:
            with open(target, "rb") as fh:
                while True:
                    block = fh.read(32768)
                    if not block:
                        break
                    yield block
            return
        with self._synth_lock:
            if target.is_file() and target.stat().st_size > WAV_HEADER_BYTES:
                with open(target, "rb") as fh:
                    while True:
                        block = fh.read(32768)
                        if not block:
                            break
                        yield block
                return
            yield wav_stream_header()
            parts = []
            for chunk in self._iter_ws_pcm(cfg, content):
                parts.append(chunk)
                yield chunk
            pcm = b"".join(parts)
            if not pcm:
                raise SpeechError(f"语音合成返回里没有音频数据（文本 {len(content)} 字）", 5001)
            wav = pcm_to_wav(pcm)
            try:
                directory.mkdir(parents=True, exist_ok=True)
                tmp = directory / f".{key}.wav.tmp"
                with open(tmp, "wb") as fh:
                    fh.write(wav)
                    fh.flush()
                    os.fsync(fh.fileno())
                os.replace(tmp, target)
            except OSError:
                pass

    def synthesize(self, text: str, cache_dir: Path) -> Path:
        """合成语音并落盘，返回 WAV 路径（16kHz / 单声道 / 16bit）。

        缓存键 = 文本 sha256；同名文本不重复合成。
        失败抛 `SpeechError`。
        """
        content = str(text or "").strip()
        if not content:
            raise SpeechError("合成文本为空", 4003)

        cfg = _config()
        if not cfg["api_key"]:
            raise SpeechError("语音合成未配置 API Key", 5001)
        directory = Path(cache_dir)
        key = tts_cache_key(content)
        target = directory / f"{key}.wav"

        with self._synth_lock:
            # 已有缓存就不重复合成（同名不重复合成）
            try:
                if target.is_file() and target.stat().st_size > WAV_HEADER_BYTES:
                    return target
            except OSError:
                pass

            # WebSocket 流式合成（2026-12-16）：拿到第一片就能起播。
            # 原 HTTP 同步合成要等整句合成完才返回，设备只能整段下载完再开播。
            pcm = self._synthesize_ws(cfg, content)
            wav = pcm_to_wav(pcm)
            try:
                directory.mkdir(parents=True, exist_ok=True)
                tmp = directory / f".{key}.wav.tmp"
                with open(tmp, "wb") as fh:
                    fh.write(wav)
                    fh.flush()
                    os.fsync(fh.fileno())
                os.replace(tmp, target)
            except OSError as exc:
                raise SpeechError(f"语音合成落盘失败：{exc}", 5001) from exc
        return target

    # ------------------------------------------------------------ 下载地址
    def audio_url(self, rel_path: str, token: str) -> str:
        """拼签名下载地址（`/api/v1/content/download?token=...`）。

        `rel_path` 是相对存储根的路径（如 `cache/tts/<sha>.wav`），
        `token` 由 `app.security.issue_token()` 签发。
        """
        base = ""
        if settings is not None:
            try:
                base = str(getattr(settings, "public_base_url", "") or "").strip()
            except Exception:
                base = ""
        base = base.rstrip("/")
        query = f"?token={quote(str(token or '').strip(), safe='')}"
        path = "/api/v1/content/download"
        rel = str(rel_path or "").strip()
        if rel:
            print(f"[speech] 音频下载链接：{rel}")
        if base:
            return f"{base}{path}{query}"
        return f"{path}{query}"


_ENGINE: Optional[SpeechEngine] = None
_ENGINE_LOCK = threading.Lock()


def get_speech_engine() -> SpeechEngine:
    """进程级单例。"""
    global _ENGINE
    if _ENGINE is None:
        with _ENGINE_LOCK:
            if _ENGINE is None:
                _ENGINE = SpeechEngine()
    return _ENGINE
