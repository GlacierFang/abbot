# -*- coding: utf-8 -*-
"""
app/weather.py 的城市解析与上报落库测试（L-4b：服务端按行政区划码取坐标）。

覆盖：
  - 按行政区划码查坐标（地级市 4 位码 / 直辖市 2 位码 / 台湾 GeoNames 第三方 id）
  - 按中文名查（老路径）、按英文名查（老表路径）都仍可用
  - 查不到回落默认城市
  - 设备上报：带码 / 不带码 / 只带码 / 码非法 四种情形

本测试**不碰真实存储**：把 weather._storage() 换成 None、settings.json 指向临时目录。

运行（从 abbot/ 目录）：
    PYTHONPATH=server python3 server/tests/test_weather.py
"""

import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "server"))

from app import city_data, weather  # noqa: E402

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


def approx(a: float, b: float) -> bool:
    return abs(float(a) - float(b)) < 1e-6


def same_place(got, name: str, lat: float, lon: float) -> bool:
    """(中文名, lat, lon) 三元组是否与期望一致。"""
    if got is None:
        return False
    return (
        got[0] == name
        and approx(got[1], lat)
        and approx(got[2], lon)
    )


def main() -> int:
    print("=== app/city_data.py 城市库查表 ===")
    hit = city_data.lookup_by_code("1301")
    check(
        "地级市码 1301 → 石家庄",
        same_place(hit, "石家庄", 38.0833, 114.5667),
        f"got={hit}",
    )
    hit = city_data.lookup_by_code("11")
    check(
        "直辖市码 11 → 北京",
        same_place(hit, "北京", 39.8906, 116.4155),
        f"got={hit}",
    )
    hit = city_data.lookup_by_code("tw1665194")
    check(
        "台湾 GeoNames 第三方 id tw1665194 → 云林县（照原样查）",
        same_place(hit, "云林县", 23.707, 120.3848),
        f"got={hit}",
    )
    check("查不到的码返回 None", city_data.lookup_by_code("9999999") is None)
    check("空码返回 None", city_data.lookup_by_code("") is None)
    hit = city_data.lookup_by_name("石家庄")
    check(
        "按中文名查 石家庄",
        same_place(hit, "石家庄", 38.0833, 114.5667),
        f"got={hit}",
    )
    stats = city_data.stats()
    check(
        "城市库规模 34 省 / 361 城",
        stats["names"] == 361 and stats["codes"] >= 361,
        f"got={stats}",
    )

    print("=== app/weather.py 名字 → 坐标（老路径仍在） ===")
    hit = weather._coords("Beijing")
    check(
        "英文名 Beijing 走内置表",
        same_place(hit, "北京", 39.9042, 116.4074),
        f"got={hit}",
    )
    hit = weather._coords("石家庄")
    check(
        "中文名 石家庄 走城市库",
        same_place(hit, "石家庄", 38.0833, 114.5667),
        f"got={hit}",
    )
    default = weather._default_city()
    hit = weather._coords("绝对不存在的城市名xyz")
    check(
        "未知城市回落默认城市",
        same_place(hit, default[0], default[1], default[2]),
        f"got={hit} default={default}",
    )

    print("=== 设备上报落库（隔离存储） ===")
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        orig_storage = weather._storage
        orig_settings = weather._settings_file
        weather._storage = lambda: None
        weather._settings_file = lambda: tmp_path / "settings.json"
        try:
            # --- 带码上报
            ok = weather.set_city("石家庄", "dev_code", "1301")
            check("带码上报落库成功", ok is True)
            place = weather._resolve_place("dev_code")
            check(
                "带码设备按码取坐标",
                same_place(place, "石家庄", 38.0833, 114.5667),
                f"got={place}",
            )
            check(
                "码写进权威源 city_codes",
                weather._read_city_codes_map().get("dev_code") == "1301",
                f"codes={weather._read_city_codes_map()}",
            )

            # --- 不带码上报（老固件）
            ok = weather.set_city("Beijing", "dev_old")
            check("不带码上报落库成功", ok is True)
            check(
                "不带码不写 city_codes",
                "dev_old" not in weather._read_city_codes_map(),
            )
            place = weather._resolve_place("dev_old")
            check(
                "不带码设备按名字取坐标（老行为）",
                same_place(place, "北京", 39.9042, 116.4074),
                f"got={place}",
            )

            # --- 只带码、不带名（不能空转）
            ok = weather.set_city("", "dev_only_code", "6101")
            check("只报码（无名字）也落库成功", ok is True)
            place = weather._resolve_place("dev_only_code")
            check(
                "只报码设备按码反查中文名并取坐标",
                same_place(place, "西安", 34.0689, 108.7858),
                f"got={place}",
            )
            check(
                "只报码时城市名按码反查后落库",
                weather._read_cities_map().get("dev_only_code") == "西安",
                f"cities={weather._read_cities_map()}",
            )

            # --- 码非法：按名字兜底，不污染权威源
            ok = weather.set_city("北京", "dev_bad_code", "bad code!!")
            check("非法码 + 合法城市名 → 仍落库", ok is True)
            check(
                "非法码不写进 city_codes",
                "dev_bad_code" not in weather._read_city_codes_map(),
                f"codes={weather._read_city_codes_map()}",
            )
            place = weather._resolve_place("dev_bad_code")
            check(
                "非法码时按名字兜底取坐标",
                same_place(place, "北京", 39.8906, 116.4155),
                f"got={place}",
            )

            # --- 只报码但码查不到 → 不落库（不是静默成功）
            ok = weather.set_city("", "dev_unknown_code", "9999999")
            check("只报码且码查不到 → 明确失败", ok is False)
            check(
                "查不到的码不写进 city_codes",
                "dev_unknown_code" not in weather._read_city_codes_map(),
            )

            # --- 台湾第三方 id 走完整链路
            ok = weather.set_city("云林县", "dev_tw", "tw1665194")
            check("台湾第三方 id 上报落库成功", ok is True)
            place = weather._resolve_place("dev_tw")
            check(
                "台湾第三方 id 按原样取到坐标",
                same_place(place, "云林县", 23.707, 120.3848),
                f"got={place}",
            )

            # --- 非法城市名仍被拒
            check(
                "非法城市名被拒",
                weather.set_city("坏\"名字", "dev_bad_name") is False,
            )
            check(
                "空城市名且无码 → 失败",
                weather.set_city("", "dev_nothing") is False,
            )

            # --- 设备 id 非法字符被拒
            check(
                "非法 device_id 被拒",
                weather.set_city("北京", "dev\x00bad") is False,
            )
        finally:
            weather._storage = orig_storage
            weather._settings_file = orig_settings

    print("=== main.py 调用点与 set_city 签名自洽 ===")
    main_src = (ROOT / "server" / "app" / "main.py").read_text(encoding="utf-8")
    calls = [
        line.strip()
        for line in main_src.splitlines()
        if "set_weather_city(" in line
    ]
    check(
        "main.py 里 set_weather_city 调用点恰好 2 处",
        len(calls) == 2,
        f"got={calls}",
    )
    check(
        "两处调用点都传了 3 个参数（含 city_code）",
        all(line.count(",") >= 2 for line in calls),
        f"got={calls}",
    )
    import inspect

    sig = inspect.signature(weather.set_city)
    check(
        "set_city 签名是 (city, device_id, city_code='')",
        list(sig.parameters) == ["city", "device_id", "city_code"]
        and sig.parameters["city_code"].default == "",
        f"got={sig}",
    )

    print(f"\nCHECKS={CHECKS}  FAILURES={len(FAILURES)}")
    if FAILURES:
        print("FAIL: " + ", ".join(FAILURES))
        return 1
    print("PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
