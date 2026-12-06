# -*- coding: utf-8 -*-
"""
app/city_data.py —— 城市库（服务端侧，与固件**同一份数据**）。

L-4b：服务端按**行政区划码**取坐标。

数据源：`server/data/cities.json` —— 与固件仓 `firmware/data/cities.json`
**逐字节相同**（sha256 `801f550d…`），vendor 进仓，两边不得各改各的。

为什么服务端要自己 vendor 一份，而不是跨仓读固件那份：
- 服务端仓与固件仓是**两个独立的 git 仓库**，部署时也不在同一台机器上
  （服务端跑在树莓派网关，固件仓只在开发机上）→ 跨仓读必然在部署后断掉；
- vendor 一份 + 校验脚本，是「唯一真源」在两个仓库里唯一可行的落地方式。

口径（照数据事实，不做美化）：
- 34 省 / 361 城，每个城市带 `id`（行政区划码）与经纬度；
- **361 个城市 id 全局唯一**，361 个中文名也全局唯一 → 两者都可当查表键；
- 直辖市的城市 id == 省 id（北京 = `11`）；地级市是 4 位码（石家庄 = `1301`）；
- **台湾 22 条的 id 不是行政区划码**，是 GeoNames 侧的第三方 id（形如 `tw1665194`）——
  这里**照原样当查表键**（数据保真），配中文名兜底。

对外两个查表函数：
- `lookup_by_code(code)` —— 按 id 原样查（行政区划码 / 台湾第三方 id 都行）；
- `lookup_by_name(name)` —— 按中文名查（361 个名字唯一）。
"""

from __future__ import annotations

import json
import threading
from pathlib import Path
from typing import Dict, Optional, Tuple

# .../abbot/server/app/city_data.py → 服务端根是它的上一级
CITY_DATA_FILE = Path(__file__).resolve().parents[1] / "data" / "cities.json"

_LOCK = threading.Lock()
_BY_CODE: Optional[Dict[str, Tuple[str, float, float]]] = None
_BY_NAME: Optional[Dict[str, Tuple[str, float, float]]] = None


def _load() -> Tuple[Dict[str, Tuple[str, float, float]], Dict[str, Tuple[str, float, float]]]:
    """读 cities.json，建两张表。文件缺失/损坏 → 空表（不抛，服务端不能因此起不来）。"""
    global _BY_CODE, _BY_NAME
    with _LOCK:
        if _BY_CODE is not None and _BY_NAME is not None:
            return _BY_CODE, _BY_NAME
        by_code: Dict[str, Tuple[str, float, float]] = {}
        by_name: Dict[str, Tuple[str, float, float]] = {}
        error = ""
        try:
            raw = json.loads(CITY_DATA_FILE.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
            raw = []
            error = str(exc)
        if isinstance(raw, list):
            for province in raw:
                if not isinstance(province, dict):
                    continue
                cities = province.get("cities")
                if not isinstance(cities, list):
                    continue
                for city in cities:
                    if not isinstance(city, dict):
                        continue
                    name = str(city.get("name") or "").strip()
                    code = str(city.get("id") or "").strip()
                    try:
                        lat = float(city.get("lat"))
                        lon = float(city.get("lon"))
                    except (TypeError, ValueError):
                        continue
                    if not name:
                        continue
                    entry = (name, lat, lon)
                    if code:
                        by_code.setdefault(code, entry)
                    by_name.setdefault(name, entry)
        _BY_CODE = by_code
        _BY_NAME = by_name
        if error:
            print(f"[city_data] 城市库读取失败（{CITY_DATA_FILE}）：{error} —— 天气将回落到内置表")
        return by_code, by_name


def lookup_by_code(code: str) -> Optional[Tuple[str, float, float]]:
    """按城市 id 原样查 → (中文名, lat, lon)；查不到返回 None。

    行政区划码（`1301`）与台湾第三方 id（`tw1665194`）走同一条路径 ——
    它们都是这张表里的 `id` 字段值。
    """
    key = str(code or "").strip()
    if not key:
        return None
    by_code, _ = _load()
    return by_code.get(key)


def lookup_by_name(name: str) -> Optional[Tuple[str, float, float]]:
    """按中文名查 → (中文名, lat, lon)；查不到返回 None。"""
    key = str(name or "").strip()
    if not key:
        return None
    _, by_name = _load()
    return by_name.get(key)


def stats() -> Dict[str, int]:
    """表的规模（给测试与 /admin 看）。"""
    by_code, by_name = _load()
    return {"codes": len(by_code), "names": len(by_name)}
