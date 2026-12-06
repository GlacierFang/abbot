"""
app/weather.py —— Open-Meteo 天气（服务端权威快照）。

口径来源：REBUILD-SPEC §4（固件侧契约：`firmware/include/net_req.h` 的
`nr_weather_t`、`src/net/net_req.c` 的 `nr_parse_weather()`）。

固件只认两个字段：
    `{"temp": <int>, "text": "<中文描述>"}`
缺 weather / 空对象 / 缺 temp / 缺 text —— 全是**同一个空态**，
所以服务端取不到时返回 **`{}`**（不要返回 0℃ 或破折号那种假数据）。

数据源：Open-Meteo（`https://api.open-meteo.com/v1/forecast`，无需 key）。
缓存：`<storage_root>/cache/weather.json`，TTL 2 小时（7200s）；
      **抓取失败保留上一次缓存**继续对外提供，缓存本身缺失/损坏才返回空对象。

城市是**服务端权威源**：`<storage_root>/settings.json` →
`{"cities": {"<device_id>": "<城市>"}}`（设备上报的英文地名也在内置表里）。

缓存文件形状（顶层 = 最近一次抓取的快照，方便人工直接看这个文件）：
    {
      "city": "北京", "temp": 0, "text": "北京 晴", "code": 0,
      "temp_max": 8, "temp_min": -2,
      "updated_at": "2026-12-04T01:15:00+00:00",
      "fetched_at": 1764818000.0,
      "cities": { "<城市>": { ...同上... } }   # 每城一份，TTL 各自算
    }
"""

from __future__ import annotations

import asyncio
import json
import os
import threading
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

try:  # 依赖在 vendor 里
    import requests  # type: ignore
except Exception:  # pragma: no cover
    requests = None  # type: ignore

try:
    from app.config import settings
except Exception:  # pragma: no cover - 配置模块还没就位时的兜底
    settings = None  # type: ignore

try:
    from app.city_data import lookup_by_code as _lookup_by_code
    from app.city_data import lookup_by_name as _lookup_by_name
except Exception:  # pragma: no cover - 城市库模块缺失时的兜底
    def _lookup_by_code(code: str):  # type: ignore
        return None

    def _lookup_by_name(name: str):  # type: ignore
        return None


# ------------------------------------------------------------------ 常量
WX_URL = "https://api.open-meteo.com/v1/forecast"
WX_TIMEOUT = 10.0
DEFAULT_TTL = 7200          # 2 小时
BACKGROUND_INTERVAL = 900   # 15 分钟一跳
CACHE_FILENAME = "weather.json"
SETTINGS_FILENAME = "settings.json"
MAX_BACKGROUND_CITIES = 8

# 固件 UI_WEATHER_CITY_MAX = 32（>= 32 视为非法）
MAX_CITY_BYTES = 31
# 城市码上限（字节）—— 固件侧 city_code 字段同样是 32 字节
MAX_CITY_CODE_BYTES = 31

# WMO 天气码 → 中文描述（§4）
WMO_TEXT: Dict[int, str] = {
    0: "晴",
    1: "晴间多云",
    2: "多云",
    3: "阴",
    45: "雾",
    48: "雾凇",
    51: "小毛毛雨",
    53: "毛毛雨",
    55: "大毛毛雨",
    56: "冻毛毛雨",
    57: "强冻毛毛雨",
    61: "小雨",
    63: "中雨",
    65: "大雨",
    66: "冻雨",
    67: "强冻雨",
    71: "小雪",
    73: "中雪",
    75: "大雪",
    77: "米雪",
    80: "小阵雨",
    81: "阵雨",
    82: "强阵雨",
    85: "小阵雪",
    86: "大阵雪",
    95: "雷阵雨",
    96: "雷阵雨伴冰雹",
    99: "强雷阵雨伴冰雹",
}
WMO_FALLBACK = "天气待定"

# 城市 → (中文名, 纬度, 经度)
# 固件 ui_weather.c 的候选城市表（中文显示名 + 英文上报名）都在里面，
# 另加一批常见城市。键是「上报名（小写去空格）」→ (中文名, lat, lon)。
CITY_TABLE: Dict[str, Tuple[str, float, float]] = {
    # 固件候选 12 城
    "beijing": ("北京", 39.9042, 116.4074),
    "shanghai": ("上海", 31.2304, 121.4737),
    "guangzhou": ("广州", 23.1291, 113.2644),
    "shenzhen": ("深圳", 22.5431, 114.0579),
    "hangzhou": ("杭州", 30.2741, 120.1551),
    "chengdu": ("成都", 30.5728, 104.0668),
    "nanjing": ("南京", 32.0603, 118.7969),
    "wuhan": ("武汉", 30.5928, 114.3055),
    "xian": ("西安", 34.3416, 108.9398),
    "xi'an": ("西安", 34.3416, 108.9398),
    "chongqing": ("重庆", 29.5630, 106.5516),
    "tianjin": ("天津", 39.3434, 117.3616),
    "suzhou": ("苏州", 31.2989, 120.5853),
    # 其它常见城市
    "changsha": ("长沙", 28.2282, 112.9388),
    "zhengzhou": ("郑州", 34.7466, 113.6254),
    "qingdao": ("青岛", 36.0671, 120.3826),
    "jinan": ("济南", 36.6512, 117.1201),
    "hefei": ("合肥", 31.8206, 117.2272),
    "fuzhou": ("福州", 26.0745, 119.2965),
    "xiamen": ("厦门", 24.4798, 118.0894),
    "kunming": ("昆明", 25.0389, 102.7183),
    "shenyang": ("沈阳", 41.8057, 123.4315),
    "dalian": ("大连", 38.9140, 121.6147),
    "harbin": ("哈尔滨", 45.8038, 126.5349),
    "changchun": ("长春", 43.8171, 125.3235),
    "shijiazhuang": ("石家庄", 38.0428, 114.5149),
    "taiyuan": ("太原", 37.8706, 112.5489),
    "nanchang": ("南昌", 28.6820, 115.8579),
    "guiyang": ("贵阳", 26.6470, 106.6302),
    "lanzhou": ("兰州", 36.0611, 103.8343),
    "urumqi": ("乌鲁木齐", 43.8256, 87.6168),
    "wulumuqi": ("乌鲁木齐", 43.8256, 87.6168),
    "lhasa": ("拉萨", 29.6520, 91.1721),
    "haikou": ("海口", 20.0444, 110.1999),
    "sanya": ("三亚", 18.2528, 109.5119),
    "wenzhou": ("温州", 27.9938, 120.6994),
    "wuxi": ("无锡", 31.4912, 120.3119),
    "ningbo": ("宁波", 29.8683, 121.5440),
    "foshan": ("佛山", 23.0219, 113.1214),
    "dongguan": ("东莞", 23.0207, 113.7518),
    "yantai": ("烟台", 37.4638, 121.4479),
    "zhuhai": ("珠海", 22.2710, 113.5767),
    "quanzhou": ("泉州", 24.8741, 118.6757),
    "xuzhou": ("徐州", 34.2058, 117.2848),
    "tangshan": ("唐山", 39.6303, 118.1804),
    "luoyang": ("洛阳", 34.6197, 112.4540),
    "nanning": ("南宁", 22.8170, 108.3665),
    "guilin": ("桂林", 25.2736, 110.2900),
    "yinchuan": ("银川", 38.4872, 106.2309),
    "hohhot": ("呼和浩特", 40.8414, 111.7519),
    "xining": ("西宁", 36.6171, 101.7782),
    "hongkong": ("香港", 22.3193, 114.1694),
    "hong kong": ("香港", 22.3193, 114.1694),
    "macau": ("澳门", 22.1987, 113.5439),
    "taipei": ("台北", 25.0330, 121.5654),
    # 中文名（设备也可能直接上报中文）
    "北京": ("北京", 39.9042, 116.4074),
    "上海": ("上海", 31.2304, 121.4737),
    "广州": ("广州", 23.1291, 113.2644),
    "深圳": ("深圳", 22.5431, 114.0579),
    "杭州": ("杭州", 30.2741, 120.1551),
    "成都": ("成都", 30.5728, 104.0668),
    "南京": ("南京", 32.0603, 118.7969),
    "武汉": ("武汉", 30.5928, 114.3055),
    "西安": ("西安", 34.3416, 108.9398),
    "重庆": ("重庆", 29.5630, 106.5516),
    "天津": ("天津", 39.3434, 117.3616),
    "苏州": ("苏州", 31.2989, 120.5853),
    "长沙": ("长沙", 28.2282, 112.9388),
    "郑州": ("郑州", 34.7466, 113.6254),
    "青岛": ("青岛", 36.0671, 120.3826),
    "济南": ("济南", 36.6512, 117.1201),
    "合肥": ("合肥", 31.8206, 117.2272),
    "福州": ("福州", 26.0745, 119.2965),
    "厦门": ("厦门", 24.4798, 118.0894),
    "昆明": ("昆明", 25.0389, 102.7183),
    "沈阳": ("沈阳", 41.8057, 123.4315),
    "大连": ("大连", 38.9140, 121.6147),
    "哈尔滨": ("哈尔滨", 45.8038, 126.5349),
    "长春": ("长春", 43.8171, 125.3235),
    "石家庄": ("石家庄", 38.0428, 114.5149),
    "太原": ("太原", 37.8706, 112.5489),
    "南昌": ("南昌", 28.6820, 115.8579),
    "贵阳": ("贵阳", 26.6470, 106.6302),
    "兰州": ("兰州", 36.0611, 103.8343),
    "乌鲁木齐": ("乌鲁木齐", 43.8256, 87.6168),
    "拉萨": ("拉萨", 29.6520, 91.1721),
    "海口": ("海口", 20.0444, 110.1999),
    "三亚": ("三亚", 18.2528, 109.5119),
    "温州": ("温州", 27.9938, 120.6994),
    "无锡": ("无锡", 31.4912, 120.3119),
    "宁波": ("宁波", 29.8683, 121.5440),
    "佛山": ("佛山", 23.0219, 113.1214),
    "东莞": ("东莞", 23.0207, 113.7518),
    "烟台": ("烟台", 37.4638, 121.4479),
    "珠海": ("珠海", 22.2710, 113.5767),
    "泉州": ("泉州", 24.8741, 118.6757),
    "徐州": ("徐州", 34.2058, 117.2848),
    "唐山": ("唐山", 39.6303, 118.1804),
    "洛阳": ("洛阳", 34.6197, 112.4540),
    "南宁": ("南宁", 22.8170, 108.3665),
    "桂林": ("桂林", 25.2736, 110.2900),
    "银川": ("银川", 38.4872, 106.2309),
    "呼和浩特": ("呼和浩特", 40.8414, 111.7519),
    "西宁": ("西宁", 36.6171, 101.7782),
    "香港": ("香港", 22.3193, 114.1694),
    "澳门": ("澳门", 22.1987, 113.5439),
    "台北": ("台北", 25.0330, 121.5654),
}

# 内部锁：抓取串行 + settings.json 读改写串行
_FETCH_LOCK = threading.Lock()
_FILE_LOCK = threading.Lock()


# ------------------------------------------------------------------ 基础工具
def _now_iso() -> str:
    """UTC ISO8601（秒级，带时区）—— 与 storage._now_iso 同口径。"""
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def _round_half_away(value: Any) -> Optional[int]:
    """四舍五入取整（与 C 的 round() 同口径：.5 远离零）。"""
    try:
        number = float(value)
    except (TypeError, ValueError):
        return None
    if number >= 0:
        return int(number + 0.5)
    return -int(-number + 0.5)


def _storage() -> Any:
    """拿 storage 单例（拿不到就 None，不抛）。"""
    try:
        from app.storage import get_storage

        return get_storage()
    except Exception:
        return None


def _storage_root() -> Path:
    """存储根：优先 storage.root，退回 settings.storage_root。"""
    storage = _storage()
    if storage is not None:
        try:
            root = getattr(storage, "root", None)
            if root:
                return Path(root)
        except Exception:
            pass
    if settings is not None:
        try:
            root = getattr(settings, "storage_root", None)
            if root:
                return Path(root)
        except Exception:
            pass
    return Path("storage")


def _settings_file() -> Path:
    return _storage_root() / SETTINGS_FILENAME


def _cache_file() -> Path:
    return _storage_root() / "cache" / CACHE_FILENAME


def _weather_config() -> Dict[str, Any]:
    """读 config.yaml 的 weather 段（拿不到就用默认值）。"""
    raw: Dict[str, Any] = {}
    if settings is not None:
        try:
            candidate = settings.raw
            if isinstance(candidate, dict):
                raw = candidate
        except Exception:
            raw = {}
    section = raw.get("weather")
    if not isinstance(section, dict):
        section = {}
    ttl = section.get("ttl_seconds")
    try:
        ttl = int(ttl)
    except (TypeError, ValueError):
        ttl = DEFAULT_TTL
    if ttl <= 0:
        ttl = DEFAULT_TTL
    return {
        "city": str(section.get("city") or "北京").strip() or "北京",
        "latitude": section.get("latitude"),
        "longitude": section.get("longitude"),
        "ttl_seconds": ttl,
    }


def _default_city() -> Tuple[str, float, float]:
    """默认城市：config.yaml 的 weather.city/latitude/longitude。

    **config 里显式给的经纬度优先**（那是运维手工指定的坐标），
    查不到才用城市库 / 内置表。
    """
    cfg = _weather_config()
    lat = cfg.get("latitude")
    lon = cfg.get("longitude")
    try:
        lat = float(lat)
        lon = float(lon)
    except (TypeError, ValueError):
        lat = lon = None
    name = cfg["city"]
    if lat is not None and lon is not None:
        return (name, lat, lon)
    known = _lookup_city(name)
    if known is not None:
        return known
    return ("北京", 39.9042, 116.4074)


def _normalize_key(name: str) -> str:
    return "".join(str(name or "").split()).lower()


def _lookup_city(name: str) -> Optional[Tuple[str, float, float]]:
    """查城市：先内置城市库（中文名，361 城全覆盖），再老表（英文拼音键）。

    - **城市库优先**：它是与固件同源的权威数据（34 省 / 361 城，带行政区划码）。
    - 老表 `CITY_TABLE` 保留：老固件上报的是英文拼音（`Beijing`），只有它认。
    - 老表的中文去「市」后缀规则也保留（`北京市` → `北京`）。
    """
    key = _normalize_key(name)
    if not key:
        return None
    hit = _lookup_by_name(key)
    if hit:
        return hit
    hit = CITY_TABLE.get(key)
    if hit:
        return hit
    if key.endswith("市") and len(key) > 2:
        hit = CITY_TABLE.get(key[:-1])
        if hit:
            return hit
    return None


def _coords(city: str) -> Tuple[str, float, float]:
    """城市名 → (中文名, 纬度, 经度)；未知城市回落到默认城市。"""
    hit = _lookup_city(city)
    if hit:
        return hit
    return _default_city()


def _coords_by_code(code: str) -> Optional[Tuple[str, float, float]]:
    """行政区划码 → (中文名, 纬度, 经度)；查不到返回 None。

    码就是城市库里 `id` 字段的原样值：地级市是 4 位行政区划码（`1301`），
    直辖市是 2 位（`11`），**台湾 22 条是 GeoNames 第三方 id**（`tw1665194`）——
    一律按原样查（数据保真）。
    """
    return _lookup_by_code(str(code or "").strip())


# ------------------------------------------------------------------ 城市表（权威源）
def _normalize_cities(data: Any) -> Dict[str, str]:
    """把 settings.json 的内容归一成 {device_id: city}。"""
    if not isinstance(data, dict):
        return {}
    cities = data.get("cities")
    if not isinstance(cities, dict):
        # 老格式：平铺的 {device_id: city}
        cities = {k: v for k, v in data.items() if isinstance(v, str) and k != "cities"}
    out: Dict[str, str] = {}
    for device_id, city in cities.items():
        if isinstance(city, str) and city.strip():
            out[str(device_id)] = city.strip()
    return out


def _read_cities_map() -> Dict[str, str]:
    """读权威城市表：优先用 storage.read_settings()，退回到直接读文件。"""
    storage = _storage()
    if storage is not None:
        reader = getattr(storage, "read_settings", None)
        if callable(reader):
            try:
                return _normalize_cities(reader())
            except Exception:
                pass
    path = _settings_file()
    try:
        with open(path, "r", encoding="utf-8") as fh:
            raw = json.load(fh)
    except (OSError, json.JSONDecodeError, UnicodeDecodeError):
        return {}
    return _normalize_cities(raw)


def _read_city_codes_map() -> Dict[str, str]:
    """读权威表里的城市码：{device_id: city_code}。"""
    storage = _storage()
    if storage is not None:
        reader = getattr(storage, "read_settings", None)
        if callable(reader):
            try:
                data = reader()
            except Exception:
                data = None
            if isinstance(data, dict):
                codes = data.get("city_codes")
                if isinstance(codes, dict):
                    return {
                        str(k): str(v).strip()
                        for k, v in codes.items()
                        if isinstance(v, str) and v.strip()
                    }
    path = _settings_file()
    try:
        with open(path, "r", encoding="utf-8") as fh:
            raw = json.load(fh)
    except (OSError, json.JSONDecodeError, UnicodeDecodeError):
        return {}
    if not isinstance(raw, dict):
        return {}
    codes = raw.get("city_codes")
    if not isinstance(codes, dict):
        return {}
    return {
        str(k): str(v).strip()
        for k, v in codes.items()
        if isinstance(v, str) and v.strip()
    }


def _write_city_codes_map(codes: Dict[str, str]) -> bool:
    """写回城市码表（settings.json 的 city_codes）。"""
    storage = _storage()
    if storage is not None:
        writer = getattr(storage, "write_settings", None)
        reader = getattr(storage, "read_settings", None)
        if callable(writer):
            data: Dict[str, Any] = {}
            if callable(reader):
                try:
                    loaded = reader()
                    if isinstance(loaded, dict):
                        data = loaded
                except Exception:
                    data = {}
            data["city_codes"] = dict(codes)
            try:
                if writer(data):
                    return True
            except Exception as exc:
                print(f"[weather] 城市码表写入失败：{exc}")
    path = _settings_file()
    with _FILE_LOCK:
        current: Dict[str, Any] = {}
        try:
            with open(path, "r", encoding="utf-8") as fh:
                loaded = json.load(fh)
            if isinstance(loaded, dict):
                current = loaded
        except (OSError, json.JSONDecodeError, UnicodeDecodeError):
            current = {}
        current["city_codes"] = dict(codes)
        try:
            path.parent.mkdir(parents=True, exist_ok=True)
            tmp = path.with_name(path.name + ".tmp")
            with open(tmp, "w", encoding="utf-8") as fh:
                json.dump(current, fh, ensure_ascii=False, indent=2)
                fh.flush()
                os.fsync(fh.fileno())
            os.replace(tmp, path)
            return True
        except OSError as exc:
            print(f"[weather] 城市码表写入失败：{exc}")
            try:
                tmp.unlink(missing_ok=True)
            except Exception:
                pass
            return False


def _write_cities_map(cities: Dict[str, str]) -> bool:
    """写回权威城市表：优先 storage.write_settings()，退回到自己原子写文件。"""
    storage = _storage()
    if storage is not None:
        writer = getattr(storage, "write_settings", None)
        reader = getattr(storage, "read_settings", None)
        if callable(writer):
            data: Dict[str, Any] = {}
            if callable(reader):
                try:
                    loaded = reader()
                    if isinstance(loaded, dict):
                        data = loaded
                except Exception:
                    data = {}
            data["cities"] = dict(cities)
            try:
                if writer(data):
                    return True
            except Exception as exc:
                print(f"[weather] 城市表写入失败：{exc}")

    path = _settings_file()
    with _FILE_LOCK:
        current: Dict[str, Any] = {}
        try:
            with open(path, "r", encoding="utf-8") as fh:
                loaded = json.load(fh)
            if isinstance(loaded, dict):
                current = loaded
        except (OSError, json.JSONDecodeError, UnicodeDecodeError):
            current = {}
        current["cities"] = dict(cities)
        try:
            path.parent.mkdir(parents=True, exist_ok=True)
            tmp = path.with_name(path.name + ".tmp")
            with open(tmp, "w", encoding="utf-8") as fh:
                json.dump(current, fh, ensure_ascii=False, indent=2)
                fh.flush()
                os.fsync(fh.fileno())
            os.replace(tmp, path)
            return True
        except OSError as exc:
            print(f"[weather] 城市表写入失败：{exc}")
            try:
                tmp.unlink(missing_ok=True)
            except Exception:
                pass
            return False


def _valid_city_code(code: str) -> bool:
    """城市码能不能用。

    码的形态（数据事实）：地级市 4 位数字（`1301`）、直辖市 2 位（`11`）、
    台湾 22 条是 GeoNames 第三方 id（`tw1665194`）—— 一律只允许
    **字母 / 数字 / 下划线 / 连字符**，且长度不超过 32 字节。
    """
    if not code:
        return False
    if len(code.encode("utf-8")) > MAX_CITY_CODE_BYTES:
        return False
    for ch in code:
        if not (ch.isalnum() or ch in "_-"):
            return False
    return True


def _valid_city(city: str) -> bool:
    """城市名是否可用（对齐固件 ui_weather_validate_city 的判定）。"""
    if not city:
        return False
    if len(city.encode("utf-8")) > MAX_CITY_BYTES:
        return False
    for ch in city:
        code = ord(ch)
        if code < 0x20 or code == 0x7F:
            return False
        if ch in '{}":,\\':
            return False
    return True


# ------------------------------------------------------------------ 缓存
def _read_cache() -> Dict[str, Any]:
    """读缓存文件；缺失/损坏返回空字典。"""
    path = _cache_file()
    try:
        with open(path, "r", encoding="utf-8") as fh:
            data = json.load(fh)
    except (OSError, json.JSONDecodeError, UnicodeDecodeError):
        return {}
    return data if isinstance(data, dict) else {}


def _write_cache(snapshot: Dict[str, Any]) -> bool:
    """把一次抓取结果写进缓存（顶层 + 每城一份）。"""
    path = _cache_file()
    with _FILE_LOCK:
        cache = _read_cache()
        cities = cache.get("cities")
        if not isinstance(cities, dict):
            cities = {}
        city = str(snapshot.get("city") or "")
        if city:
            cities[city] = dict(snapshot)
        cache["cities"] = cities
        for key, value in snapshot.items():
            cache[key] = value
        try:
            path.parent.mkdir(parents=True, exist_ok=True)
            tmp = path.with_name(path.name + ".tmp")
            with open(tmp, "w", encoding="utf-8") as fh:
                json.dump(cache, fh, ensure_ascii=False, indent=2)
                fh.flush()
                os.fsync(fh.fileno())
            os.replace(tmp, path)
            return True
        except OSError as exc:
            print(f"[weather] 天气缓存写入失败：{exc}")
            try:
                tmp.unlink(missing_ok=True)
            except Exception:
                pass
            return False


def _snapshot_for(cache: Dict[str, Any], city: str) -> Optional[Dict[str, Any]]:
    """从缓存里取某城市的快照（找不到返回 None）。"""
    if not cache:
        return None
    cities = cache.get("cities")
    if isinstance(cities, dict):
        hit = cities.get(city)
        if isinstance(hit, dict) and hit.get("temp") is not None:
            return hit
    if str(cache.get("city") or "") == city and cache.get("temp") is not None:
        return cache
    return None


def _is_fresh(snapshot: Dict[str, Any], ttl: int) -> bool:
    """快照是否还在 TTL 内。"""
    fetched = snapshot.get("fetched_at")
    try:
        fetched = float(fetched)
    except (TypeError, ValueError):
        fetched = 0.0
    if fetched <= 0:
        return False
    return (time.time() - fetched) < ttl


def _view(snapshot: Dict[str, Any]) -> Dict[str, Any]:
    """对外形状固定：{"temp": int, "text": str}。"""
    temp = snapshot.get("temp")
    text = str(snapshot.get("text") or "").strip()
    if temp is None or not text:
        return {}
    try:
        temp = int(round(float(temp)))
    except (TypeError, ValueError):
        return {}
    return {"temp": temp, "text": text}


# ------------------------------------------------------------------ 抓取
def _fetch_weather(lat: float, lon: float, city: str) -> Optional[Dict[str, Any]]:
    """抓一次 Open-Meteo。失败返回 None（不抛）。"""
    if requests is None:
        return None
    params = {
        "latitude": f"{float(lat):.4f}",
        "longitude": f"{float(lon):.4f}",
        "current": "temperature_2m,weather_code",
        "daily": "temperature_2m_max,temperature_2m_min",
        "timezone": "Asia/Shanghai",
        "forecast_days": "1",
    }
    try:
        resp = requests.get(WX_URL, params=params, timeout=WX_TIMEOUT)
    except Exception as exc:
        print(f"[weather] 天气抓取失败（{city}）：{exc}")
        return None
    if int(getattr(resp, "status_code", 0) or 0) != 200:
        print(f"[weather] 天气抓取失败（{city}）：HTTP {getattr(resp, 'status_code', '?')}")
        return None
    try:
        data = resp.json()
    except Exception:
        print(f"[weather] 天气返回不是 JSON（{city}）")
        return None
    if not isinstance(data, dict):
        return None
    current = data.get("current")
    if not isinstance(current, dict):
        print(f"[weather] 天气返回里没有 current（{city}）")
        return None
    temp = _round_half_away(current.get("temperature_2m"))
    if temp is None:
        print(f"[weather] 天气返回里没有温度（{city}）")
        return None
    code = current.get("weather_code")
    try:
        code = int(code)
    except (TypeError, ValueError):
        code = -1
    desc = WMO_TEXT.get(code, WMO_FALLBACK)
    daily = data.get("daily") if isinstance(data.get("daily"), dict) else {}
    tmax_list = daily.get("temperature_2m_max") or []
    tmin_list = daily.get("temperature_2m_min") or []
    tmax = _round_half_away(tmax_list[0]) if isinstance(tmax_list, list) and tmax_list else None
    tmin = _round_half_away(tmin_list[0]) if isinstance(tmin_list, list) and tmin_list else None
    return {
        "city": city,
        "temp": temp,
        # text 里带上城市名：未知城市回落时也要标出来（§4）
        "text": f"{city} {desc}",
        "code": code,
        "temp_max": tmax,
        "temp_min": tmin,
        "updated_at": _now_iso(),
        "fetched_at": time.time(),
    }


def _refresh_place(name: str, lat: float, lon: float) -> Optional[Dict[str, Any]]:
    """按确定的坐标抓一次并写缓存。成功返回快照，失败返回 None（旧缓存保持不动）。"""
    snapshot = _fetch_weather(lat, lon, name)
    if snapshot is None:
        return None
    _write_cache(snapshot)
    return snapshot


def _refresh_city(city: str) -> Optional[Dict[str, Any]]:
    """按城市名抓一次并写缓存（后台批量刷新用；坐标走城市库解析）。"""
    name, lat, lon = _coords(city)
    return _refresh_place(name, lat, lon)


# ------------------------------------------------------------------ 对外接口
def read_weather_snapshot(device_id: str | None = None) -> dict:
    """读服务端天气快照。形状固定 `{"temp": <int>, "text": "<中文描述>"}`。

    固件 `nr_weather_t` 只认 temp/text；取不到 → 返回 `{}`（空态）。
    抓取失败时**保留上一次缓存**继续提供；缓存本身缺失/损坏才返回空对象。
    """
    try:
        name, lat, lon = _resolve_place(device_id)
        cache = _read_cache()
        snapshot = _snapshot_for(cache, name)
        ttl = _weather_config()["ttl_seconds"]
        if snapshot is not None and _is_fresh(snapshot, ttl):
            return _view(snapshot)

        with _FETCH_LOCK:
            # 双检：等锁期间可能别的线程已经抓到新的
            cache = _read_cache()
            snapshot = _snapshot_for(cache, name)
            if snapshot is not None and _is_fresh(snapshot, ttl):
                return _view(snapshot)
            fresh = _refresh_place(name, lat, lon)
            if fresh is not None:
                return _view(fresh)
            if snapshot is not None:
                return _view(snapshot)
        return {}
    except Exception as exc:
        print(f"[weather] 读取天气快照失败：{exc}")
        return {}


def _read_city_code(device_id: str | None) -> str:
    """设备上报的城市行政区划码（没有则空串）。"""
    if not device_id:
        return ""
    storage = _storage()
    if storage is not None:
        getter = getattr(storage, "get_city_code", None)
        if callable(getter):
            try:
                return str(getter(str(device_id)) or "").strip()
            except Exception:
                pass
    return _read_city_codes_map().get(str(device_id), "")


def _resolve_place(device_id: str | None) -> Tuple[str, float, float]:
    """设备城市（权威源）→ (显示名, 纬度, 经度)。

    **按行政区划码优先，中文名兜底**（L-4b）：
    1. 设备上报了 `city_code` → 直接按码查城市库（精确命中，含台湾第三方 id）；
    2. 否则按设备上报的城市名查（中文名 → 城市库；英文拼音 → 老表）；
    3. 都没有 → 默认城市（config.yaml）。

    显示名一律是**中文名** —— 天气文案与缓存键都用它。
    """
    code = _read_city_code(device_id)
    if code:
        hit = _coords_by_code(code)
        if hit is not None:
            return hit
    if device_id:
        storage = _storage()
        reported = ""
        if storage is not None:
            getter = getattr(storage, "get_city", None)
            if callable(getter):
                try:
                    reported = str(getter(str(device_id)) or "").strip()
                except Exception:
                    reported = ""
        if not reported:
            reported = _read_cities_map().get(str(device_id), "")
        if reported:
            hit = _lookup_city(str(reported))
            if hit is not None:
                return hit
    return _default_city()


def _resolve_city(device_id: str | None) -> str:
    """设备城市 → 显示名（中文名）；没有就用默认城市。"""
    return _resolve_place(device_id)[0]


def set_city(city: str, device_id: str, city_code: str = "") -> bool:
    """记录设备上报的城市 → 写 storage/settings.json 的权威城市表。

    `city_code` 是**可选**的行政区划码（L-4b）：
    - 给了 → 一并存进 `city_codes`，取坐标时**按码优先**；
    - 没给 / 非法 → 只记城市名，取坐标走中文名/英文名路径（向后兼容老固件）。

    **只有码、没有名**（L-4b）也接受：按码反查中文名再落库，
    不会把码整条丢掉。

    非法城市返回 False。
    """
    name = str(city or "").strip()
    device = str(device_id or "").strip()
    if not device:
        return False
    for ch in device:
        code = ord(ch)
        if code < 0x20 or code == 0x7F:
            return False
    code_value = str(city_code or "").strip()
    if code_value and not _valid_city_code(code_value):
        code_value = ""   # 码不合法 → 当没上报，不污染权威源
    if not name:
        # **只有码、没有名**（L-4b）：按码反查中文名再落库。
        # 不能就这么返回 False —— 那样码会被整条丢掉，
        # 设备下次心跳再报一次还是丢，等于这条路径空转。
        if not code_value:
            return False
        hit = _coords_by_code(code_value)
        if hit is None:
            return False
        name = hit[0]
    if not _valid_city(name):
        return False
    storage = _storage()
    ok = False
    if storage is not None:
        setter = getattr(storage, "set_city", None)
        if callable(setter):
            try:
                ok = bool(setter(device, name))
            except Exception as exc:
                print(f"[weather] 记录城市失败：{exc}")
                ok = False
        if ok and code_value:
            code_setter = getattr(storage, "set_city_code", None)
            if callable(code_setter):
                try:
                    code_setter(device, code_value)
                except Exception as exc:
                    print(f"[weather] 记录城市码失败：{exc}")
    if not ok:
        cities = _read_cities_map()
        cities[device] = name
        ok = _write_cities_map(cities)
        if ok and code_value:
            codes = _read_city_codes_map()
            codes[device] = code_value
            _write_city_codes_map(codes)
    if ok:
        suffix = f"（码 {code_value}）" if code_value else ""
        print(f"[weather] 记录城市：{device} → {name}{suffix}")
    return ok


# ------------------------------------------------------------------ 后台任务
def _background_places() -> List[Tuple[str, float, float]]:
    """后台要刷新的地点：默认城市 + 设备上报过的城市（按码优先、去重、限量）。"""
    places: List[Tuple[str, float, float]] = []
    seen: List[str] = []
    default_place = _default_city()
    places.append(default_place)
    seen.append(default_place[0])
    codes = _read_city_codes_map()
    names = _read_cities_map()
    for device_id, reported in names.items():
        code = codes.get(str(device_id), "")
        place = None
        if code:
            place = _coords_by_code(code)
        if place is None:
            place = _lookup_city(str(reported))
        if place is None:
            continue
        if place[0] and place[0] not in seen:
            seen.append(place[0])
            places.append(place)
        if len(places) >= MAX_BACKGROUND_CITIES:
            break
    return places


def _refresh_all() -> None:
    """抓一轮所有相关城市（失败只记日志，不崩）。"""
    for name, lat, lon in _background_places():
        try:
            _refresh_place(name, lat, lon)
        except Exception as exc:
            print(f"[weather] 后台抓取失败（{name}）：{exc}")


async def _weather_loop() -> None:
    """后台循环：抓一轮 → 睡 15 分钟 → 再抓。"""
    while True:
        try:
            await asyncio.to_thread(_refresh_all)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            print(f"[weather] 后台天气任务出错：{exc}")
        try:
            await asyncio.sleep(BACKGROUND_INTERVAL)
        except asyncio.CancelledError:
            raise


def start_background_task(app) -> None:
    """启动后台抓取循环（asyncio task）。重复调用不会起第二个。"""
    state = getattr(app, "state", None)
    existing = getattr(state, "weather_task", None)
    if existing is not None and not existing.done():
        return
    try:
        loop = asyncio.get_running_loop()
    except RuntimeError:
        print("[weather] 没有运行中的事件循环，跳过后台天气任务")
        return
    task = loop.create_task(_weather_loop())
    try:
        state.weather_task = task
    except Exception as exc:  # pragma: no cover
        print(f"[weather] 后台任务挂载失败：{exc}")


async def stop_background_task(app) -> None:
    """停止后台任务（可 await）。取消失败也不抛。"""
    state = getattr(app, "state", None)
    task = getattr(state, "weather_task", None)
    if task is None:
        return
    try:
        state.weather_task = None
    except Exception:
        pass
    if task.done():
        return
    try:
        task.cancel()
        await task
    except asyncio.CancelledError:
        pass
    except Exception as exc:
        print(f"[weather] 停止后台任务时出错：{exc}")
