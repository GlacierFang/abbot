# -*- coding: utf-8 -*-
"""
app/config.py —— 配置单例（`server/config.yaml`）。

契约：REBUILD-SPEC §1。

要点：
- 读不到文件 / YAML 损坏 → 用默认值兜底，**不能抛异常**（否则整个网关起不来）。
- `raw` 是**活的**配置字典（热更新接口直接改它，再 `save()` 落盘）。
- `save()` 原子写（临时文件 + os.replace），避免半截 YAML。
- 厂商名与模型名只出现在 config.yaml 里，代码里不硬编码。
"""

from __future__ import annotations

import copy
import os
import threading
from pathlib import Path
from typing import Any, Dict

import yaml

# .../abbot/server —— 应用包的上一级就是服务端根
SERVER_DIR = Path(__file__).resolve().parents[1]
CONFIG_PATH = Path(os.environ.get("ABBOT_CONFIG") or (SERVER_DIR / "config.yaml"))

DEFAULT_CONFIG: Dict[str, Any] = {
    "server": {
        "host": "0.0.0.0",
        "port": 18843,
        "public_base_url": "http://ruohan.site/abbot",
    },
    "storage": {"root": "storage"},
    "quota": {"daily_limit": 20},
    "ai": {
        "base_url": "https://api.minimaxi.com",
        "api_key": "",
        "text_model": "MiniMax-M3.1-Flash",
        "vision_model": "MiniMax-M3.1-Flash",
        "timeout_seconds": 60,
    },
    "speech": {
        "api_key": "",
        "asr_model": "asr-1.0",
        "tts_model": "speech-2.8-hd",
        "tts_voice": "male-qn-qingse",
        "tts_base_url": "",
        "asr_language": "zh",
    },
    # 电子书上传闸门（2026-12-10 加）—— 厚书不能再把面板拖死
    "books": {
        "max_upload_mb": 80,          # 单本上传上限（MB）
        "clean_timeout_seconds": 180,  # 清洗整体超时（秒）
    },
    "ota": {
        "strategy": "ALL",
        "canary_devices": [],
        "max_size_mb": 3.9,
        "keep_versions": 5,
        "magic": "e9",
    },
    "reading": {
        "curfew_start": "22:00",
        "curfew_end": "06:30",
        "daily_limit_min": 45,
    },
    "weather": {
        "city": "北京",
        "latitude": 39.9042,
        "longitude": 116.4074,
        "ttl_seconds": 7200,
    },
}


def _deep_merge(base: Dict[str, Any], override: Dict[str, Any]) -> Dict[str, Any]:
    """递归合并；override 里的 dict 与 base 同名键合并，其余直接覆盖。"""
    out = copy.deepcopy(base)
    for key, val in (override or {}).items():
        if isinstance(val, dict) and isinstance(out.get(key), dict):
            out[key] = _deep_merge(out[key], val)
        else:
            out[key] = val
    return out


class Settings:
    """配置单例。模块内只导出 `settings` 这一个对象。"""

    def __init__(self, path: Path = CONFIG_PATH) -> None:
        self.path = Path(path)
        self._lock = threading.RLock()
        self._raw: Dict[str, Any] = copy.deepcopy(DEFAULT_CONFIG)
        self.reload()

    # ------------------------------------------------------------ 读
    def reload(self) -> Dict[str, Any]:
        """重新从磁盘读配置；读不到 / 损坏 → 回落默认值（不抛）。"""
        with self._lock:
            loaded: Dict[str, Any] = {}
            try:
                if self.path.is_file():
                    data = yaml.safe_load(self.path.read_text(encoding="utf-8"))
                    if isinstance(data, dict):
                        loaded = data
            except (OSError, UnicodeDecodeError) as exc:
                print(f"[config] 读取 {self.path} 失败，改用默认配置：{exc}")
            except yaml.YAMLError as exc:
                print(f"[config] 解析 {self.path} 失败，改用默认配置：{exc}")
            self._raw = _deep_merge(DEFAULT_CONFIG, loaded)
            return self._raw

    @property
    def raw(self) -> Dict[str, Any]:
        """**活**的配置字典（改它等于改内存配置，改完记得 `save()`）。"""
        return self._raw

    def json(self) -> Dict[str, Any]:
        """配置快照（深拷贝，外部改它不影响内存配置）。"""
        with self._lock:
            return copy.deepcopy(self._raw)

    def section(self, name: str) -> Dict[str, Any]:
        """取某个配置段（永远是 dict，缺键返回空 dict）。"""
        node = self._raw.get(name)
        return node if isinstance(node, dict) else {}

    # ------------------------------------------------------------ 写
    def save(self, raw: Dict[str, Any]) -> bool:
        """原子写回 config.yaml。成功返回 True。"""
        with self._lock:
            merged = _deep_merge(DEFAULT_CONFIG, raw or {})
            try:
                self.path.parent.mkdir(parents=True, exist_ok=True)
                tmp = self.path.with_name(self.path.name + ".tmp")
                tmp.write_text(
                    yaml.safe_dump(merged, allow_unicode=True, sort_keys=False),
                    encoding="utf-8",
                )
                os.replace(tmp, self.path)
            except OSError as exc:
                print(f"[config] 保存 {self.path} 失败：{exc}")
                return False
            self._raw = merged
            return True

    # ------------------------------------------------------------ 派生成员
    @property
    def web_dir(self) -> Path:
        """管理台单文件目录：`server/web/`。"""
        return SERVER_DIR / "web"

    @property
    def ui_dir(self) -> Path:
        """设计稿原图目录：`abbot/ui/`（固件与模拟屏共用同一份）。"""
        return SERVER_DIR.parent / "ui"

    @property
    def storage_root(self) -> Path:
        """存储根：`server/storage/`（相对路径按服务端根解析）。"""
        raw_root = str(self._raw.get("storage", {}).get("root") or "storage").strip()
        root = Path(raw_root)
        if not root.is_absolute():
            root = SERVER_DIR / root
        return root

    @property
    def host(self) -> str:
        return str(self._raw.get("server", {}).get("host") or "0.0.0.0")

    @property
    def port(self) -> int:
        try:
            return int(self._raw.get("server", {}).get("port") or 18843)
        except (TypeError, ValueError):
            return 18843

    @property
    def public_base_url(self) -> str:
        """对外基地址（OTA 的 bin_url 直接拼它，末尾不带斜杠）。"""
        return str(self._raw.get("server", {}).get("public_base_url") or "").rstrip("/")

    @property
    def daily_quota(self) -> int:
        """每日深度导学配额（每设备每天）。"""
        try:
            return int(self._raw.get("quota", {}).get("daily_limit") or 20)
        except (TypeError, ValueError):
            return 10

    @property
    def ota(self) -> Dict[str, Any]:
        """OTA 策略段（`main.py` 直接 `.get()`，必须是 dict）。"""
        return self.section("ota")


settings = Settings()
