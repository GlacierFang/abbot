#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
server/tests/test_weather_city.py —— 天气链路的城市解析（L-4b）。

验证**按行政区划码优先取坐标**这条链路的端到端行为（不联网、不抓天气）：

1. 设备上报「中文名 + 码」→ 服务端权威源存下**两个**字段（`cities` / `city_codes`）；
2. 取坐标时**按码命中**（不是按名字，也不是回落默认城市）；
3. 老固件只报名字（无码）→ 仍走**中文名**路径，**零退化**；
4. 老固件报英文名（`Beijing`）→ 老表仍认，**零退化**；
5. 台湾第三方 id（`tw1665194`）→ **原样查得到**（按 id + 按中文名两条路都行）；
6. 非法码 → 当没上报，不污染权威源。

运行（从 abbot/ 目录）：
    PYTHONPATH=server python3 server/tests/test_weather_city.py
"""

import json
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "server"))

from app import config as app_config  # noqa: E402
from app import weather  # noqa: E402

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
    print("=== 天气链路城市解析自检（L-4b） ===")

    # 把存储根指到临时目录，别碰真实 storage/
    tmp = Path(tempfile.mkdtemp(prefix="abbot_weather_"))
    app_config.settings._raw.setdefault("storage", {})["root"] = str(tmp)
    try:
        # ---- 1. 上报「中文名 + 码」 ----
        ok = weather.set_city("石家庄", "dev1", "1301")
        check("set_city（名字 + 码）成功", ok)

        data = json.loads((tmp / "settings.json").read_text(encoding="utf-8"))
        check("权威源 cities 记下了城市名", data.get("cities", {}).get("dev1") == "石家庄", str(data))
        check(
            "权威源 city_codes 记下了行政区划码",
            data.get("city_codes", {}).get("dev1") == "1301",
            str(data),
        )

        # ---- 2. 按码取坐标（不是按名字） ----
        name, lat, lon = weather._resolve_place("dev1")
        check("按码解析出城市名", name == "石家庄", name)
        check("按码解析出石家庄的坐标", 37.0 < lat < 40.0 and 113.0 < lon < 116.0, f"{lat},{lon}")

        # ---- 3. 老固件：只报中文名，没有码 → 走中文名路径 ----
        ok = weather.set_city("南京", "dev2")
        check("set_city（只有名字，无码）成功", ok)
        name2, lat2, lon2 = weather._resolve_place("dev2")
        check("无码也能按中文名解析出坐标", name2 == "南京" and 31.0 < lat2 < 33.0, f"{name2},{lat2},{lon2}")

        # ---- 4. 老固件：报英文名 → 老表仍认 ----
        weather.set_city("Beijing", "dev3")
        name3, lat3, lon3 = weather._resolve_place("dev3")
        check(
            "英文名（老固件）仍能解析出北京",
            name3 == "北京" and 39.0 < lat3 < 41.0,
            f"{name3},{lat3},{lon3}",
        )

        # ---- 5. 台湾第三方 id：原样查得到 ----
        weather.set_city("云林县", "dev4", "tw1665194")
        name4, lat4, lon4 = weather._resolve_place("dev4")
        check(
            "台湾第三方 id 原样查到云林县",
            name4 == "云林县" and 22.0 < lat4 < 24.5,
            f"{name4},{lat4},{lon4}",
        )
        # 只报中文名（没有码）也要能查到
        weather.set_city("云林县", "dev5")
        name5, _, _ = weather._resolve_place("dev5")
        check("台湾条目按中文名也能查到", name5 == "云林县", name5)

        # ---- 6. 非法码 → 当没上报 ----
        weather.set_city("石家庄", "dev6", "bad code/\"x")
        name6, _, _ = weather._resolve_place("dev6")
        check("非法码被丢弃（仍按名字解析）", name6 == "石家庄", name6)
        data = json.loads((tmp / "settings.json").read_text(encoding="utf-8"))
        check(
            "非法码没写进权威源",
            "dev6" not in data.get("city_codes", {}),
            str(data.get("city_codes")),
        )

        # ---- 7. 码优先于名字：名字改了，码还对 → 坐标跟着码走 ----
        weather.set_city("北京", "dev7", "1301")
        name7, lat7, lon7 = weather._resolve_place("dev7")
        check(
            "码优先于名字（名字与码不一致时按码）",
            name7 == "石家庄",
            name7,
        )

    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print(f"\n=== {CHECKS - len(FAILURES)} PASS / {len(FAILURES)} FAIL ===")
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
